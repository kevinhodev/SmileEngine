#ifndef SMILE_RADIANCE_CACHE_HLSLI
#define SMILE_RADIANCE_CACHE_HLSLI

// ============================================================================================
// World Radiance Cache — cache de RADIANCIA DE SAIDA em espaco de mundo, indexado por hash
// espacial multirresolucao.
//
// POR QUE EXISTE
// O atlas do DDGI guarda IRRADIANCIA (ja convoluida com o cosseno) numa grade de posicao fixa,
// e o `ShadeSurfaceHit` amostrava esse atlas no ponto de hit tratando o resultado como se fosse
// radiancia de saida. Sao coisas diferentes: irradiancia e o que CHEGA, radiancia de saida e o
// que PARTE. A aproximacao chapa o 2o bounce e, pior, o espacamento do grid vem da AABB da cena
// (`DDGI.cpp`, `SpacingV = maxExt/23` — ~8 m no Bistro), entao o hit le uma media de um volume
// enorme. Este cache guarda o que o `ShadeSurfaceHit` REALMENTE produziu naquele ponto, em
// celulas de 50 cm perto da camera no preset calibrado atual.
//
// O cache NAO substitui o DDGI. O atlas continua sendo a resposta suave e sempre disponivel que
// o deferred le por pixel; este aqui e o TERMINADOR DE RAIO — o que um raio secundario "ve"
// quando bate em algo. Nas tres fontes de 2025 os dois coexistem (idTech 8: cache alimenta os
// irradiance volumes; AC Shadows: radiance 12x12 + irradiance 7x7 por probe; Cyberpunk: SHaRC
// alimenta o path tracer sem substituir nada).
//
// FONTES
//  [Gautron2020]  "Real-Time Ray-Traced Ambient Occlusion of Complex Scenes using Spatial
//                 Hashing", SIGGRAPH Talks. E a base do esquema de hash: duas chaves 32 bits
//                 independentes (indice + CHECKSUM), sondagem linear na colisao, tamanho de
//                 celula adaptativo embutido na chave (eq. 3-4) e normal na chave (eq. 5).
//  [Sousa2025]    "Fast as Hell: idTech 8 Global Illumination", SIGGRAPH Advances. Cita o
//                 Gautron; celulas de 25 cm + LOD por distancia da camera; 14 MB no DOOM TDA.
//  [SHaRC]        NVIDIA RTXGI 2.0. Mesma familia; de la vem a separacao acumulacao/resolvido,
//                 o teto de frames acumulados e a politica de eviccao por frames sem uso.
//
// POR QUE CHECKSUM DE 32 BITS E NAO CHAVE DE 64
// A SHaRC usa chave de 64 bits e exige `InterlockedCompareExchange64` (SM 6.6 + Int64ShaderOps
// no device). O Gautron resolve o mesmo problema com DUAS funcoes de hash de 32 bits sobre as
// mesmas coordenadas: uma da o indice, a outra o checksum guardado na celula. Colisao de indice
// que tambem colida no checksum e possivel mas raríssima, e o custo e um atomico de 32 bits, que
// nao tem gate de hardware nenhum. A engine nao consulta Int64ShaderOps hoje — este caminho
// evita ter que passar a consultar.
//
// DUAS TABELAS, NAO UMA (anti-realimentacao)
// A escrita vai para `Accum` (deste frame) e a leitura vem de `Resolved` (frames anteriores,
// produzido pelo passe de resolve). Se fosse uma tabela so, uma superficie leria no mesmo frame
// o valor que ela propria acabou de escrever e a energia entraria em laco — o mesmo modo de
// falha que reprovou a correcao de vies do temporal do ReSTIR GI no A/B de 2026-08-07.
// ============================================================================================

#define RC_INVALID_CHECKSUM   0u
// Sentinela legada. A busca atual percorre a janela fixa inteira, como a SHaRC, portanto o resolve
// pode devolver entradas despejadas diretamente a INVALID. Manter o valor aqui permite que um
// shader novo recupere uma tabela criada por um binario anterior sem confundir tombstone com chave.
#define RC_TOMBSTONE_CHECKSUM 0xFFFFFFFFu
// Sondagem linear a partir do slot: [Gautron2020] "a linear search finds the next free space".
// 32 e o BUCKET_SIZE da SHaRC; acima disso o custo da busca supera o ganho de nao descartar.
#define RC_BUCKET_SIZE      32u // multiplo de 8: o RC_Find le em lotes
// Ponto fixo para o InterlockedAdd. A codificacao direcional tem coeficientes com sinal (L1 e
// Co/Cg), portanto o acumulador passa a ser int32. 5e3 preserva boa precisao e mantem o pior caso
// dentro de INT_MAX: 64 * 6500 * 5000 = 2,08e9 < 2,147e9.
#define RC_RADIANCE_SCALE   5e3f
// Teto por amostra ANTES do ponto fixo. Com RC_SAMPLE_NUM_MAX amostras de RC_RADIANCE_MAX, cada
// coeficiente chega no maximo a 2,08e9, logo abaixo do INT_MAX. Sem este teto um unico firefly
// transborda o acumulador e a celula volta com lixo.
#define RC_RADIANCE_MAX     6.5e3f
#define RC_SAMPLE_NUM_MAX   64u
#define RC_STALE_FRAME_MAX  64u
#define RC_ACCUM_FRAME_MAX  64u
#define RC_ACCUM_STRIDE_INTS 8u
// Layout de Resolved.Metadata. O peso de amostras precisa chegar a 64 amostras/frame * 64 frames; limitar
// esse campo a 64 foi o que fazia a resposta temporal depender da densidade de paths. Os dois
// contadores de frame cabem em 8 bits porque ambos tem teto 64 no regime atual.
#define RC_META_SAMPLE_MASK 0xFFFFu
#define RC_META_FRAME_MASK  0xFFu
#define RC_META_ACCUM_SHIFT 16u
#define RC_META_STALE_SHIFT 24u

uint RC_MetadataSampleCount(uint packed) { return packed & RC_META_SAMPLE_MASK; }
uint RC_MetadataAccumulatedFrames(uint packed) {
    return (packed >> RC_META_ACCUM_SHIFT) & RC_META_FRAME_MASK;
}
uint RC_MetadataStaleFrames(uint packed) {
    return (packed >> RC_META_STALE_SHIFT) & RC_META_FRAME_MASK;
}
uint RC_PackMetadata(uint sampleCount, uint accumulatedFrames, uint staleFrames) {
    return min(sampleCount, RC_META_SAMPLE_MASK)
         | (min(accumulatedFrames, RC_META_FRAME_MASK) << RC_META_ACCUM_SHIFT)
         | (min(staleFrames, RC_META_FRAME_MASK) << RC_META_STALE_SHIFT);
}

static const float RC_SQRT_3          = 1.7320508075688772f;
static const float RC_NORMAL_BIAS     = 1e-3f;
// Meia largura, em niveis continuos, da faixa de transicao. So dentro dela uma consulta paga a
// segunda busca; dos dois lados da fronteira o peso e 50/50 e portanto nao ha salto.
static const float RC_LOD_BLEND_WIDTH = 0.125f;
// Idade (em frames sem realimentacao) a partir da qual a proxima consulta REFRESCA a celula em vez
// de aproveita-la: ela devolve "erro" de proposito, o chamador sombreia inteiro e o RC_Update
// zera a idade.
//
// Existe porque o acerto e um RETORNO ANTECIPADO no ShadeSurfaceHit, antes do RC_Update — logo a
// celula que passa a acertar para de ser alimentada, envelhece ate RC_STALE_FRAME_MAX e e
// DESPEJADA. O cache matava exatamente as celulas que estavam funcionando (medido no Bistro
// 2026-08-08: amostras/celula caiu 41,8 -> 16,8 e 2466 despejos/frame ao ligar a leitura).
//
// E o "reaproveitadas por N frames" do [Sousa2025], nao um sorteio: a idade ja esta em
// Resolved[].Metadata, entao a decisao nao custa leitura nenhuma e cada celula refresca em intervalo
// conhecido — que e o que devolve resposta a mudanca de iluminacao (TOD).
// TEM de ser bem menor que RC_STALE_FRAME_MAX, senao a corrida contra o despejo e perdida.
// POTENCIA DE 2: o escalonamento abaixo usa mascara.
#define RC_REFRESH_FRAME_MAX 8u

// Contadores do painel. Os cinco primeiros sao produzidos pelo RESOLVE (varredura da tabela);
// os dois seguintes pelos TRACES, dentro do RC_Query. Ver RadianceCacheResolve.cs.hlsl.
#define RC_STAT_OCCUPIED    0u // celulas com chave valida
// "TEM AMOSTRA" nao e "e confiavel", e o nome antigo (`VALID`) dizia a segunda coisa. A consulta
// so aproveita a celula com `sampleNum >= MinSamples`; entre 1 e o piso ela existe, tem radiancia,
// e mesmo assim devolve WARMING. Com um contador so, o painel — e o futuro Filling/Active, que vai
// ler exatamente isto — contaria como pronta a celula que o raio recusa.
#define RC_STAT_HAS_SAMPLES 1u // celulas com N >= 1
#define RC_STAT_SAMPLES     2u // soma de N — dividido por HAS_SAMPLES da a convergencia media
#define RC_STAT_EVICTED     3u
#define RC_STAT_CONFIDENT   4u // celulas com N >= piso: as que de fato encerram um caminho
#define RC_STAT_QUERIES     5u
#define RC_STAT_HITS        6u
// --- detalhe (RC_FLAG_STATS_DETAIL) ---------------------------------------------------------
// POR QUE OS MISSES SE SEPARAM. Com um so numero de acerto, os cinco motivos de erro chegam ao
// painel somados — e eles pedem coisas OPOSTAS. Chave ausente e capacidade (tabela pequena ou
// balde cheio); celula sem amostra e cobertura (o produtor nao chega ali); aquecendo e so tempo,
// e some sozinho; refresh e a resposta a luz dinamica funcionando; segmento curto e cone estreito
// sao limites geometricos do proprio cache, que nao se conserta aumentando nada. Sem separa-los,
// "acerto de 40%" nao diz se falta memoria, se falta aquecer ou se a cena e assim.
#define RC_STAT_MISS_SHORT   7u  // segmento nao supera a diagonal da celula
#define RC_STAT_MISS_CONE    8u  // cone especular menor que a celula
#define RC_STAT_MISS_NOENTRY 9u  // chave nao encontrada (ausente ou balde cheio)
#define RC_STAT_MISS_EMPTY   10u // celula existe, ainda sem radiancia
#define RC_STAT_MISS_WARMING 11u // tem radiancia, abaixo do piso de confianca
#define RC_STAT_MISS_STALE   12u // tem dado, mas velho: vai refrescar
// Insercao — a saude do hash.
//
// FULL e CONTENDED sao FALHAS DIFERENTES e nao podem compartilhar contador. `FULL` e o balde cheio
// do [Gautron2020] ("fingers crossed we fit") — a cadeia inteira ocupada por outras chaves, que e
// um problema de CAPACIDADE e e sobre ele que o plano poe a meta de 0,1%. `CONTENDED` e perder 32
// disputas de CAS seguidas, que e um problema de CONCORRENCIA no mesmo balde: a tabela pode estar
// vazia e ainda assim acontecer, se muitas threads do mesmo frame caem na mesma celula. Somados,
// o gate de capacidade mediria contencao e mandaria aumentar a tabela, que nao conserta contencao.
//
// PROBES conta a PRIMEIRA varredura — o comprimento da cadeia, que e o que uma consulta paga. As
// varreduras de retry andam na mesma cadeia e so inflariam a media com trabalho de contencao, que
// e o que RETRIES mede em separado.
#define RC_STAT_INS_TRIES    13u
#define RC_STAT_INS_FULL     14u
#define RC_STAT_INS_CONTENDED 15u
#define RC_STAT_INS_RETRIES  16u // disputas de CAS perdidas (soma), inclusive as que venceram depois
#define RC_STAT_INS_PROBES   17u
#define RC_STAT_INS_PROBEMAX 18u
// Amostra DESCARTADA no teto: a celula ja tinha 64 reservas neste frame. Nao e falha de insercao —
// a chave esta la —, e sem este contador `TRIES - FULL - CONTENDED` mentiria como "updates
// aceitos". Aceitos = TRIES - FULL - CONTENDED - CAPPED.
#define RC_STAT_INS_CAPPED   19u
// O PRODUTOR, visto de dentro (escritos pelo RadianceCacheUpdate.cs.hlsl). Sao a outra metade da
// pergunta: os de cima dizem o que a consulta encontrou, estes dizem o que o passe de update
// esteve fazendo. `PATHS` contra a fracao pedida fecha o gate de saida da Fase 3 que nunca foi
// medido ("a taxa de paths e a profundidade media batem com os parametros"), e o TERMINAL por
// tipo responde a pergunta que decide a serie inteira — de onde vem a energia que entra no cache.
// Terminal em CACHE quer dizer realimentacao viva; tudo em SKY quer dizer que o multi-bounce
// ainda nao comecou.
#define RC_STAT_PATHS        20u
#define RC_STAT_PATH_VERTS   21u // soma de vertices sombreados; / PATHS = profundidade media
#define RC_STAT_PATH_DEPTH   22u // maximo do frame
// A ORDEM importa: o shader endereça por `RC_STAT_TERM_SKY + kind`.
//
// Os quatro ultimos eram um `ZERO` so, e ele misturava causas que pedem acoes opostas: miss no
// terminal quer dizer cache frio (passa com o tempo), terminal DESLIGADO e o operador tendo
// pedido isso, lobo invalido e material, e o limite de vertices e o knob. Um numero unico subindo
// nao dizia qual dos quatro.
#define RC_STAT_TERM_SKY      23u
#define RC_STAT_TERM_CACHE    24u
#define RC_STAT_TERM_KILLED   25u // segmento morto pela politica de backface
#define RC_STAT_TERM_MISS     26u // chegou ao terminal, consultou, nao achou
#define RC_STAT_TERM_NOQUERY  27u // chegou ao terminal com a consulta desligada
#define RC_STAT_TERM_LOBE     28u // amostragem de BSDF nao devolveu direcao
#define RC_STAT_TERM_OTHER    29u // residual: teto de vertices sem passar pelo terminal
// --- fonte do terminal do RENDER (RC_FLAG_STATS_SOURCE) --------------------------------------
// QUARTO REGIME, e nao um campo a mais no terceiro. O `Sd` esta CONGELADO: a serie tirada nele
// tem timings, ocupacao e imagem, e acrescentar atomicos ali mudaria custo do trace, contencao no
// UAV de estatisticas e o overlap com o updater — nada disso e neutro, mesmo que o CONTEUDO do
// cache nao mude (com o produtor dedicado os traces de render nao inserem).
//
// O que estes contam e a outra metade da pergunta da Fase 5. Os de MISS dizem por que a consulta
// errou; estes dizem o que respondeu DEPOIS dela — e e essa a curva que o gate de saida pede:
// `cacheHit` subindo e `ddgiFallback` caindo conforme o cache aquece.
//
// DOIS EIXOS ORTOGONAIS, e nao uma particao unica. A primeira versao disto errou exatamente aqui:
// punha INELIGIBLE como alternativa a DDGI, e um raio inelegivel que recebe radiancia do volume e
// as duas coisas ao mesmo tempo. O numero do DDGI passava a medir so os raios que ERAM elegiveis e
// erraram — 8,4% medidos —, enquanto 21,7% de inelegiveis consumiam DDGI escondidos no outro
// contador. Justamente a ilusao que este instrumento existe para desfazer.
//
//   QUEM FORNECEU: SRC_CACHE + SRC_DDGI + SRC_ENVIRONMENT + SRC_ZERO == SRC_TOTAL
//   POR QUE nao foi o cache:    SRC_INELIGIBLE == missShort + missCone   (eixo proprio)
//
// INELIGIBLE cruza com as quatro fontes em vez de competir com eles, e continua obrigatorio pelo
// motivo INVERTIDO do que estava escrito aqui: e ele que diz quanto do DDGI e estrutural — o piso
// que nenhum aquecimento move — em vez de esconder esse piso da conta.
#define RC_STAT_SRC_TOTAL       30u // todo hit sombreado; o denominador
#define RC_STAT_SRC_CACHE       31u
#define RC_STAT_SRC_DDGI        32u // o cache errou e o volume respondeu
#define RC_STAT_SRC_ENVIRONMENT 33u // ambiente hemisferico integrado
#define RC_STAT_SRC_ZERO        34u // Black explicito
#define RC_STAT_SRC_INELIGIBLE  35u // nem chegou a consultar (segmento curto / cone estreito)
#define RC_STAT_COUNT           36u

// Publicado no CB de cada consumidor do HitShading.hlsli, igual ao FReGIRShaderParams.
//
// TUDO por UAV, inclusive o que so e lido. O `ShadeSurfaceHit` consulta (le Entries e Resolved) e
// atualiza (atomico em Entries e Accum) na MESMA invocacao — se a leitura fosse por SRV o recurso
// teria que estar em NON_PIXEL_SHADER_RESOURCE e em UNORDERED_ACCESS ao mesmo tempo, o que nao
// existe. Ler um RWStructuredBuffer e legal; o preco e nao passar pelo caminho de cache
// somente-leitura. A SHaRC faz igual pelo mesmo motivo.
struct FRadianceCacheParams {
    float3 CameraPos;    float BaseCellSize;  // aresta da celula no nivel 0, em metros
    float  LodDistance;  uint  Capacity;      // potencia de 2 (mascara = Capacity - 1)
    uint   EntriesUAV;   uint  AccumUAV;
    uint   ResolvedUAV;  uint  StatsUAV;
    uint   Flags;                             // bit0 = query, bit1 = update, bit2 = stats
    // PISO DE CONFIANCA: amostras minimas para a celula poder ENCERRAR um caminho. Ver o gate no
    // RC_QueryInner. 0 e 1 reproduzem o comportamento anterior a este piso.
    uint   MinSamples;
};

#define RC_FLAG_QUERY  1u
#define RC_FLAG_UPDATE 2u
// Instrumentacao de acerto/erro do query. Separada dos outros dois porque CUSTA: mesmo com a
// reducao por wave, sao dois atomicos disputados por todo o dispatch. Liga so com o painel aberto.
#define RC_FLAG_STATS  4u
// TERCEIRO REGIME, e nao um detalhe do segundo.
//
// A contagem de atomicos do RC_FLAG_STATS e CONGELADA: ela ja e nao-neutra (os atomicos mudam o
// escalonamento das waves e, com ele, quais threads vencem as insercoes — medido, 73.218 celulas
// contra 73.195, 48 dB entre os regimes), e a serie de medidas tirada nela so continua comparavel
// enquanto o numero de atomicos por wave nao muda. Acrescentar contador por Status ALI seria
// mudanca de imagem disfarcada de telemetria.
//
// Entao o detalhe e uma configuracao propria: quem quer o diagnostico paga um regime que se
// declara no manifesto e na etiqueta, e as capturas do regime `S` continuam valendo.
#define RC_FLAG_STATS_DETAIL 8u
// QUARTO REGIME, pelo mesmo argumento aplicado ao terceiro — e com uma diferenca que vale
// registrar, porque ela e a tentacao que este bit recusa.
//
// A telemetria de FONTE e neutra para o CONTEUDO do cache: desde a Fase 3 os traces de render nao
// inserem, entao o escalonamento deles nao decide mais quem vence CAS nenhum. Seria facil concluir
// dai que ela cabe no `Sd`. Nao cabe: ela continua nao sendo neutra para o CUSTO do trace, para a
// contencao no UAV de estatisticas, para o overlap com o updater assincrono e, por consequencia,
// para os TIMINGS ja medidos em `Sd`. "Nao muda a imagem" e menos que "e comparavel".
#define RC_FLAG_STATS_SOURCE 16u
// Contrato de CBUFFER, por NOME — igual ao RayEpsA/RayEpsB e ao GIDistParams. Todo consumidor do
// HitShading.hlsli declara estas tres linhas no b0 dele (anexadas no FIM da struct C++
// correspondente, para nao deslocar offset nenhum) e chama a macro abaixo.
//
// Macro e nao funcao porque o desempacotamento e identico nos cinco traces (DDGI, ReSTIR GI,
// reflexao, reflexao espelhada e agua) e escrever oito atribuicoes cinco vezes e exatamente o
// tipo de lista mantida a dedo que o RenderPass.h existe para extinguir: bastaria UMA delas
// esquecer o ResolvedUAV para aquele consumidor ler lixo, e o sintoma sairia como radiancia
// errada so em um dos caminhos.
//
// Duas formas porque ha dois formatos de destino: os traces guardam a struct dentro do
// FHitShadeParams (`P.Cache`) e o VISUALIZADOR tem um FRadianceCacheParams solto. O visualizador
// mantinha uma copia a dedo das nove atribuicoes — e ela ja seria a decima primeira linha a
// esquecer quando este bloco cresceu com o MinSamples. A lista passa a ser uma so.
#define RC_UNPACK_PARAMS_INTO(C)                                   \
    C.CameraPos    = RadianceCacheCamCell.xyz;                     \
    C.BaseCellSize = RadianceCacheCamCell.w;                       \
    C.LodDistance  = RadianceCacheLodCapFlags.x;                   \
    C.Capacity     = (uint)RadianceCacheLodCapFlags.y;             \
    C.Flags        = (uint)RadianceCacheLodCapFlags.z;             \
    C.MinSamples   = (uint)RadianceCacheLodCapFlags.w;             \
    C.EntriesUAV   = (uint)RadianceCacheResources.x;               \
    C.AccumUAV     = (uint)RadianceCacheResources.y;               \
    C.ResolvedUAV  = (uint)RadianceCacheResources.z;               \
    C.StatsUAV     = (uint)RadianceCacheResources.w;

#define RC_UNPACK_PARAMS(P) RC_UNPACK_PARAMS_INTO(P.Cache)

// --------------------------------------------------------------------------------------------
// Radiancia direcional — formato misto YCoCg SH2 do SHaRC 1.8.3
// --------------------------------------------------------------------------------------------
// Nomenclatura da referencia: "SH2" significa quatro coeficientes de primeira ordem (L0 + L1),
// nao nove coeficientes RGB. So a luminancia Y carrega direcao; Co/Cg ficam em L0. Assim o
// resolved continua em 16 bytes: 6 halfs + metadata. O acumulador usa 6 int32 + N + padding.
struct FRCRadianceData {
    float4 LuminanceSH; // xyz = L1, w = L0
    float2 ChromaL0;    // Co/Cg L0
};

struct FRCResolvedData {
    uint LuminanceSH01; // half2: L1.x, L1.y
    uint LuminanceSH23; // half2: L1.z, L0
    uint ChromaL0;      // half2: Co, Cg
    uint Metadata;      // peso historico + frames acumulados + idade
};

float3 RC_RGBToYCoCg(float3 color) {
    return float3(0.25f * (color.x + 2.0f * color.y + color.z),
                  color.x - color.z,
                  color.y - 0.5f * (color.x + color.z));
}

float3 RC_YCoCgToRGB(float3 color) {
    return float3(color.x + 0.5f * (color.y - color.z),
                  color.x + 0.5f * color.z,
                  color.x - 0.5f * (color.y + color.z));
}

float RC_RadianceY(float3 radiance) {
    return 0.25f * (radiance.x + 2.0f * radiance.y + radiance.z);
}

float3 RC_SafeDirection(float3 direction) {
    const float length2 = dot(direction, direction);
    if (!all(isfinite(direction)) || !(length2 > 1e-12f)) return float3(0.0f, 0.0f, 1.0f);
    return direction * rsqrt(length2);
}

FRCRadianceData RC_EncodeRadiance(float3 radiance, float3 radianceDirection,
                                  float directionWeight) {
    FRCRadianceData data;
    const float3 ycocg = RC_RGBToYCoCg(radiance);
    data.LuminanceSH = float4(ycocg.x * RC_SafeDirection(radianceDirection)
                            * saturate(directionWeight), ycocg.x);
    data.ChromaL0 = ycocg.yz;
    return data;
}

float3 RC_DecodeRadiance(FRCRadianceData data, float3 radianceDirection) {
    const float3 direction = RC_SafeDirection(radianceDirection);
    const float directionalY = min(length(data.LuminanceSH.xyz),
                                   max(data.LuminanceSH.w, 0.0f));
    const float diffuseY = max(data.LuminanceSH.w - directionalY, 0.0f);
    const float luminance = diffuseY + max(dot(data.LuminanceSH.xyz, direction), 0.0f);
    const float chromaScale = data.LuminanceSH.w > 1e-6f
                            ? luminance / data.LuminanceSH.w : 0.0f;
    return max(RC_YCoCgToRGB(float3(luminance, data.ChromaL0 * chromaScale)), 0.0f);
}

uint RC_PackHalf2(float2 value) {
    const float2 clamped = clamp(value, -65504.0f, 65504.0f);
    return (f32tof16(clamped.x) & 0xFFFFu) | (f32tof16(clamped.y) << 16u);
}

float2 RC_UnpackHalf2(uint packed) {
    return float2(f16tof32(packed & 0xFFFFu), f16tof32(packed >> 16u));
}

FRCResolvedData RC_PackResolved(FRCRadianceData data, uint metadata) {
    FRCResolvedData packed;
    packed.LuminanceSH01 = RC_PackHalf2(data.LuminanceSH.xy);
    packed.LuminanceSH23 = RC_PackHalf2(data.LuminanceSH.zw);
    packed.ChromaL0      = RC_PackHalf2(data.ChromaL0);
    packed.Metadata      = metadata;
    return packed;
}

FRCRadianceData RC_UnpackResolved(FRCResolvedData packed) {
    FRCRadianceData data;
    data.LuminanceSH.xy = RC_UnpackHalf2(packed.LuminanceSH01);
    data.LuminanceSH.zw = RC_UnpackHalf2(packed.LuminanceSH23);
    data.ChromaL0       = RC_UnpackHalf2(packed.ChromaL0);
    return data;
}

float RC_GlossyDirectionWeight(float roughness) {
    return saturate(1.0f - roughness);
}

// Peso medio para contribuicoes locais que avaliam difuso + especular juntos. O updater consegue
// usar o lobo efetivamente sorteado para o indireto; direta e fallback legado nao tem essa
// informacao, entao usam a fracao de energia especular do material.
float RC_MaterialDirectionWeight(float3 diffuseColor, float3 specularColor, float roughness) {
    const float diffuseY  = max(RC_RadianceY(diffuseColor), 0.0f);
    const float specularY = max(RC_RadianceY(specularColor), 0.0f);
    const float totalY    = diffuseY + specularY;
    return totalY > 1e-6f
         ? RC_GlossyDirectionWeight(roughness) * (specularY / totalY) : 0.0f;
}

// --------------------------------------------------------------------------------------------
// Hash
// --------------------------------------------------------------------------------------------
// xxHash32 [Jarzynski & Olano 2020], a MESMA familia que o GGXSample.hlsli usa para semear os
// sorteios. Reimplementado aqui em vez de incluir aquele header porque o RadianceCache e incluido
// pelo HitShading, que e incluido por DDGITrace/ReSTIRGITrace/ReflectionTrace — puxar
// GGXSample.hlsli para dentro dessa cadeia acoplaria o cache a um header de amostragem de GGX,
// que nao tem nada a ver. A duplicacao e de 8 linhas e as constantes sao as do paper.
uint RC_XXHash32(uint4 p) {
    const uint PRIME32_2 = 2246822519u, PRIME32_3 = 3266489917u;
    const uint PRIME32_4 = 668265263u,  PRIME32_5 = 374761393u;
    uint h32 = p.w + PRIME32_5 + p.x * PRIME32_3;
    h32 = PRIME32_4 * ((h32 << 17) | (h32 >> (32 - 17)));
    h32 += p.y * PRIME32_3;
    h32 = PRIME32_4 * ((h32 << 17) | (h32 >> (32 - 17)));
    h32 += p.z * PRIME32_3;
    h32 = PRIME32_4 * ((h32 << 17) | (h32 >> (32 - 17)));
    h32 = PRIME32_2 * (h32 ^ (h32 >> 15));
    h32 = PRIME32_3 * (h32 ^ (h32 >> 13));
    return h32 ^ (h32 >> 16);
}

// Nivel de detalhe pela distancia a camera [Sousa2025]: celulas crescem em potencias de 2 para
// que uma parede a 100 m nao consuma mil celulas de 25 cm. O `1.0 +` garante nivel 0 colado na
// camera. O log2/floor e o `s_wd = 2^floor(log2(s_w/s_min))` da eq. 3 do [Gautron2020].
float RC_GridLevelContinuous(float3 samplePos, float3 cameraPos, float lodDistance) {
    const float d = length(cameraPos - samplePos);
    return max(log2(1.0f + d / max(lodDistance, 1e-3f)), 0.0f);
}

uint RC_GridLevel(float3 samplePos, float3 cameraPos, float lodDistance) {
    return (uint)floor(RC_GridLevelContinuous(samplePos, cameraPos, lodDistance));
}

float RC_CellSize(uint level, float baseCellSize) {
    return baseCellSize * exp2((float)level);
}

// Monta indice e checksum a partir de posicao quantizada + normal quantizada + nivel.
//
// A normal entra na chave porque sem ela os dois lados de uma parede fina caem na MESMA celula.
// O octante segue o Listing 7.6 do SHaRC: separa faces opostas sem fragmentar superficies curvas
// em dezenas de combinacoes instaveis, especialmente em folhagem.
void RC_HashKey(float3 samplePos, float3 sampleNormal, uint level, float cellSize,
                uint capacity, out uint slot, out uint checksum) {
    const int3  posInt = (int3)floor(samplePos / cellSize);
    // SHaRC Listing 7.6: keep only the normal octant. This separates opposing faces without
    // fragmenting curved surfaces into many unstable normal buckets.
    // O bias da referencia estabiliza componentes numericamente proximas de zero: pequenas
    // variacoes de interpolacao nao podem alternar a chave entre dois octantes a cada frame.
    const uint normalBits = (sampleNormal.x + RC_NORMAL_BIAS >= 0.0f ? 1u : 0u)
                          | (sampleNormal.y + RC_NORMAL_BIAS >= 0.0f ? 2u : 0u)
                          | (sampleNormal.z + RC_NORMAL_BIAS >= 0.0f ? 4u : 0u);
    const uint4 key    = uint4((uint)posInt.x, (uint)posInt.y, (uint)posInt.z,
                               level | (normalBits << 8));
    slot = RC_XXHash32(key) & (capacity - 1u);
    // Segunda funcao sobre AS MESMAS coordenadas [Gautron2020]. O `key.w ^ 0x9E3779B9` (razao
    // aurea de Knuth) descorrelaciona os dois hashes; sem isso o checksum seria uma funcao
    // deterministica do indice e nao detectaria colisao nenhuma.
    checksum = RC_XXHash32(uint4(key.xyz, key.w ^ 0x9E3779B9u));
    // 0 marca slot que nunca foi usado e 0xFFFFFFFF marca tombstone. Nenhum checksum legitimo
    // pode assumir os sentinelas.
    checksum = (checksum == RC_INVALID_CHECKSUM || checksum == RC_TOMBSTONE_CHECKSUM)
             ? 1u : checksum;
}

// --------------------------------------------------------------------------------------------
// Busca (sem atomicos) — caminho de QUERY
// --------------------------------------------------------------------------------------------
bool RC_Find(RWStructuredBuffer<uint> entries, uint slot, uint checksum, uint capacity,
             out uint entryIndex) {
    entryIndex = 0u;
    // Lotes de 8: as leituras de um lote saem juntas e esperam a memoria uma vez so. Uma por
    // iteracao, cada posicao esperava a anterior, e esta linha sozinha era 9% do trace do ReSTIR
    // GI. A ordem de busca e a mesma: vale a primeira posicao que casar.
    [loop]
    for (uint i = 0u; i < RC_BUCKET_SIZE; i += 8u) {
        const uint4 idxA = (slot + i + uint4(0u, 1u, 2u, 3u)) & (capacity - 1u);
        const uint4 idxB = (slot + i + uint4(4u, 5u, 6u, 7u)) & (capacity - 1u);
        const bool4 hitA = uint4(entries[idxA.x], entries[idxA.y],
                                 entries[idxA.z], entries[idxA.w]) == checksum;
        const bool4 hitB = uint4(entries[idxB.x], entries[idxB.y],
                                 entries[idxB.z], entries[idxB.w]) == checksum;
        if (any(hitA)) {
            entryIndex = hitA.x ? idxA.x : hitA.y ? idxA.y : hitA.z ? idxA.z : idxA.w;
            return true;
        }
        if (any(hitB)) {
            entryIndex = hitB.x ? idxB.x : hitB.y ? idxB.y : hitB.z ? idxB.z : idxB.w;
            return true;
        }
        // A janela e fixa: INVALID nao encerra a busca. Isto permite ao resolve reciclar uma
        // entrada expirada para zero sem esconder uma colisao valida que esteja depois dela.
    }
    return false;
}

// --------------------------------------------------------------------------------------------
// Insercao (atomica) — caminho de UPDATE
// --------------------------------------------------------------------------------------------
// POR QUE O RETORNO NAO E BOOL. As duas maneiras de falhar sao problemas diferentes e pedem acoes
// opostas: `FULL` e a cadeia inteira ocupada por outras chaves (capacidade — tabela maior, celula
// maior, LOD mais agressivo), e `CONTENDED` e perder 32 disputas de CAS seguidas no mesmo balde
// (concorrencia — acontece com a tabela longe de cheia se muitas threads do frame caem na mesma
// celula, e aumentar a tabela nao muda nada). Com um bool os dois viravam o mesmo contador, e o
// gate de capacidade do plano estaria medindo, em parte, uma coisa que ele nao conserta.
#define RC_INSERT_OK        0u
#define RC_INSERT_FULL      1u
#define RC_INSERT_CONTENDED 2u

// `chainProbes` conta so a PRIMEIRA varredura: e o comprimento da cadeia de sondagem, que e o que
// uma consulta paga. As varreduras de retry andam na MESMA cadeia — soma-las inflaria a media com
// trabalho de contencao, e e `retries` que mede isso, em separado.
//
// Este e o unico lugar em que a cadeia e observavel de graca: a busca da query percorre a mesma,
// entao a distribuicao daqui descreve as duas, e medir so aqui poupa atomicos no caminho quente
// (a insercao roda em 4% dos pixels; a consulta, em todo raio secundario).
uint RC_Insert(RWStructuredBuffer<uint> entries, uint slot, uint checksum, uint capacity,
               out uint entryIndex, out uint chainProbes, out uint retries) {
    entryIndex  = 0u;
    chainProbes = 0u;
    retries     = 0u;
    // Primeiro PROCURA a chave na janela fixa inteira, guardando o primeiro slot reutilizavel. Nao
    // podemos parar no primeiro INVALID: a mesma chave pode continuar viva mais adiante depois de
    // uma eviccao. Depois tenta publicar no slot escolhido por CAS; se outra chave ganhar, recomeca.
    [loop] for (uint attempt = 0u; attempt < RC_BUCKET_SIZE; ++attempt) {
        uint reusable = 0xFFFFFFFFu;
        uint expected = RC_INVALID_CHECKSUM;
        uint walked   = 0u;

        for (uint i = 0u; i < RC_BUCKET_SIZE; ++i) {
            const uint idx    = (slot + i) & (capacity - 1u);
            const uint stored = entries[idx];
            ++walked;
            if (stored == checksum) {
                entryIndex = idx;
                if (attempt == 0u) chainProbes = walked;
                return RC_INSERT_OK;
            }

            if ((stored == RC_TOMBSTONE_CHECKSUM || stored == RC_INVALID_CHECKSUM) &&
                reusable == 0xFFFFFFFFu) {
                reusable = idx;
                expected = stored;
            }
        }
        if (attempt == 0u) chainProbes = walked;

        // Balde cheio: descarta a amostra. [Gautron2020] aceita o mesmo ("fingers crossed we fit,
        // else we have to drop some results") — perder uma amostra e melhor que despejar uma
        // celula viva de outra regiao.
        if (reusable == 0xFFFFFFFFu) return RC_INSERT_FULL;

        uint prev;
        InterlockedCompareExchange(entries[reusable], expected, checksum, prev);
        if (prev == expected || prev == checksum) {
            entryIndex = reusable;
            return RC_INSERT_OK;
        }
        // Outra chave tomou o candidato entre a leitura e o CAS. A nova varredura encontra tanto
        // ela quanto uma insercao concorrente da NOSSA chave e escolhe o proximo reutilizavel.
        ++retries;
    }
    // Trinta e duas disputas de CAS perdidas. A cadeia pode estar longe de cheia — isto e
    // CONTENCAO, e nao capacidade, e por isso nao conta como balde cheio.
    return RC_INSERT_CONTENDED;
}

// --------------------------------------------------------------------------------------------
// API de alto nivel
// --------------------------------------------------------------------------------------------
// ONDE a consulta parou. Um bool respondia "aproveitei?" e perdia o resto — e o resto e o que a
// telemetria de miss da Fase 4 vai querer separar: miss por chave, por celula fria, por segmento
// curto e por cone estreito sao problemas DIFERENTES (capacidade, aquecimento, geometria do
// caminho, e um limite espacial da voxelizacao). Com um bool, os quatro chegam ao painel
// como o mesmo numero.
//
// Ordenado pelo ponto de desistencia, do mais cedo ao mais tarde.
#define RC_QUERY_DISABLED      0u // flag de query off: nem olhou a tabela
#define RC_QUERY_SHORT_SEGMENT 1u // segmento nao supera a diagonal: seria auto-referencia
#define RC_QUERY_NARROW_CONE   2u // cone especular menor que a celula: o RGB apagaria a direcao
#define RC_QUERY_NO_ENTRY      3u // chave nao encontrada (ausente ou balde cheio)
#define RC_QUERY_NO_SAMPLES    4u // celula existe, ainda sem radiancia
#define RC_QUERY_WARMING       5u // tem radiancia, mas abaixo do piso de confianca
#define RC_QUERY_STALE         6u // tem dado, mas velho: o chamador sombreia e o update refresca
#define RC_QUERY_HIT           7u // aproveitavel

// Os seis ESTADOS DE CELULA da Fase 4 saem daqui, sem buffer novo: `ausente` = NO_ENTRY,
// `presente sem amostra` = NO_SAMPLES, `aquecendo` = WARMING, `confiavel` = HIT, `precisa refresh`
// = STALE. O sexto (`despejada`) nao e observavel pela consulta por construcao — o resolve troca a
// chave por tombstone no mesmo passe, entao a busca seguinte cai em NO_ENTRY.

struct FRCQueryResult {
    float3 Radiance;    // zerada em tudo que nao for HIT (ver a nota no RC_QueryEx)
    float  CellSize;    // aresta da celula no nivel resolvido; 0 se nem chegou a calcular
    uint   SampleCount; // N da celula (0 quando nao ha entrada)
    uint   Age;         // frames sem realimentacao
    uint   Status;      // RC_QUERY_*
};

bool RC_QueryHit(FRCQueryResult R) { return R.Status == RC_QUERY_HIT; }
// O raio nem chegou a olhar a tabela, e nao vai chegar: os dois limites sao GEOMETRICOS (segmento
// menor que a celula, cone mais estreito que ela) e nenhum aquecimento os move. Existe para a
// telemetria de fonte poder separa-los do "o cache errou" de verdade — somados aos misses, eles
// poriam no fallback um piso que nunca desce. `DISABLED` fica de fora de proposito: ali o cache
// podia ter respondido e o operador o desligou, que e outra coisa.
bool RC_QueryIneligible(FRCQueryResult R) {
    return R.Status == RC_QUERY_SHORT_SEGMENT || R.Status == RC_QUERY_NARROW_CONE;
}

// Aresta da celula no ponto — a conta que a chave usa, exposta para quem precisa dela ANTES de
// montar a chave (o gate de cone abaixo, e a elegibilidade do vertice no updater).
float RC_CellSizeAt(FRadianceCacheParams P, float3 samplePos) {
    return RC_CellSize(RC_GridLevel(samplePos, P.CameraPos, P.LodDistance), P.BaseCellSize);
}

// O cone do lobo que gerou o raio cobre ao menos uma celula?
//
// A SHaRC so reusa radiancia cacheada para raio glossy depois que o cone dele cobre um voxel;
// antes disso um cache RGB apagaria o detalhe direcional. Roughness NEGATIVA = transporte difuso,
// que sempre passa.
//
// Isto vive numa funcao, e nao inline no RC_QueryInner, porque o PRODUTOR precisa da mesma
// pergunta: um vertice alcancado por lobo estreito tem radiancia de saida que so vale para
// aquela direcao, e grava-la seria mentir para todo mundo que consultar a celula depois. Duas
// copias da regra divergiriam na primeira calibracao — e o sintoma seria o cache aceitar na
// escrita o que recusa na leitura, ou o contrario.
// A forma do teste e a do bloco original, e nao a inversao mais curta (`if (r < 0) return true`).
// Nao e estilo: `>=` e `<` diferem sob NaN, e a inversao trocaria `fcmp ult` por `fcmp olt` no
// DXIL — com roughness NaN, o gate deixaria de tratar o raio como difuso e passaria a rejeita-lo
// como cone estreito. Mudanca de comportamento num caso que "nao deveria acontecer" e exatamente
// o tipo de aposta que esta base ja perdeu antes; escrito assim, a extracao sai byte a byte igual
// nos tres shaders de reflexao, que sao os unicos que passam roughness positiva.
bool RC_ConeCoversCell(float segmentLength, float rayRoughness, float cellSize) {
    if (rayRoughness >= 0.0f) {
        const float alpha  = saturate(rayRoughness) * saturate(rayRoughness);
        const float alpha2 = alpha * alpha;
        const float coneSpread = 2.0f * segmentLength
                               * sqrt(0.5f * alpha2 / max(1.0f - alpha2, 1e-6f));
        if (coneSpread < cellSize) return false;
    }
    return true;
}

// Consulta um nivel especifico. Dois pontos no mesmo voxel podem estar separados pela DIAGONAL,
// nao apenas pela aresta; por isso a guarda segue o sample RTXGI (`voxelSize * sqrt(3)`). Aceitar
// o intervalo entre aresta e diagonal deixa origem e hit compartilharem a chave e realimentarem a
// propria superficie.
FRCQueryResult RC_QueryLevel(FRadianceCacheParams P, float3 samplePos, float3 sampleNormal,
                             float3 radianceDirection, float segmentLength,
                             float rayRoughness, uint level) {
    FRCQueryResult R = (FRCQueryResult)0;

    const float cellSize = RC_CellSize(level, P.BaseCellSize);
    R.CellSize = cellSize;
    if (segmentLength <= cellSize * RC_SQRT_3) {
        R.Status = RC_QUERY_SHORT_SEGMENT;
        return R;
    }

    // Mesma regra que o produtor usa para decidir se um vertice e gravavel — ver RC_ConeCoversCell.
    if (!RC_ConeCoversCell(segmentLength, rayRoughness, cellSize)) {
        R.Status = RC_QUERY_NARROW_CONE;
        return R;
    }

    uint slot, checksum;
    RC_HashKey(samplePos, sampleNormal, level, cellSize, P.Capacity, slot, checksum);

    RWStructuredBuffer<uint> entries =
        ResourceDescriptorHeap[NonUniformResourceIndex(P.EntriesUAV)];
    uint entryIndex;
    if (!RC_Find(entries, slot, checksum, P.Capacity, entryIndex)) {
        R.Status = RC_QUERY_NO_ENTRY;
        return R;
    }

    RWStructuredBuffer<FRCResolvedData> resolved =
        ResourceDescriptorHeap[NonUniformResourceIndex(P.ResolvedUAV)];
    const FRCResolvedData packed = resolved[entryIndex];
    const uint  sampleNum = RC_MetadataSampleCount(packed.Metadata);
    // Idade em frames sem realimentacao — o MESMO campo que o resolve incrementa e usa para
    // despejar. Ja veio no `packed`: a decisao de refrescar nao custa leitura extra.
    const uint  age       = RC_MetadataStaleFrames(packed.Metadata);
    R.SampleCount = sampleNum;
    R.Age         = age;
    if (sampleNum == 0u) { R.Status = RC_QUERY_NO_SAMPLES; return R; }

    // PISO DE CONFIANCA. Um acerto aqui ENCERRA o caminho de quem perguntou: o chamador para de
    // sombrear e adota este RGB como toda a radiancia que vem dali para a frente. Com o teste
    // sendo so `sampleNum == 0`, uma celula de UMA amostra fazia isso — uma unica amostra de path
    // tracer, com toda a variancia dela, servida como radiancia convergida a todos os raios que
    // caissem naquela celula, e por ate RC_STALE_FRAME_MAX frames.
    //
    // O piso vem do CB (nao e constante) porque `1` reproduz exatamente o comportamento anterior:
    // e assim que o A/B do knob se faz sem recompilar. Ele vale igual para a consulta do RENDER e
    // para o TERMINAL do passe de update — de proposito, e pelo mesmo motivo da politica de
    // backface: o cache alimenta quem o consulta, e dois pisos diferentes fariam a mesma celula
    // valer como confiavel de um lado e nao do outro. No terminal ele importa ate mais: ali a
    // amostra ruim nao e consumida uma vez, e GRAVADA na celula seguinte da cadeia de multi-bounce.
    //
    // Custo do piso: durante o aquecimento o terminal devolve zero por mais alguns frames, entao a
    // tabela demora um pouco mais a virar multi-bounce. E o lado certo do erro — escuro e
    // transitorio, contra ruido gravado e servido.
    if (sampleNum < P.MinSamples) { R.Status = RC_QUERY_WARMING; return R; }

    // O limiar de refresh e escalonado pelo checksum. Sem isso todas as celulas nascidas no mesmo
    // frame vencem no mesmo frame e o custo do refresh vira um pico periodico em vez de um piso
    // constante — o mesmo motivo pelo qual o secondary shadow map do AC Shadows e time-sliced.
    const uint threshold = RC_REFRESH_FRAME_MAX + (checksum & (RC_REFRESH_FRAME_MAX - 1u));
    R.Radiance = RC_DecodeRadiance(RC_UnpackResolved(packed), radianceDirection);
    R.Status   = (age >= threshold) ? RC_QUERY_STALE : RC_QUERY_HIT;
    return R;
}

// Le a radiancia resolvida (frames ANTERIORES) na posicao. Perto de uma fronteira de LOD consulta
// tambem o nivel do outro lado e mistura os dois continuamente. A SHaRC consegue reprojetar no
// resolve porque guarda a chave espacial reversivel; a Smile guarda apenas checksum, entao faz o
// equivalente no lookup. Se so um nivel estiver pronto ele responde sozinho — importante no
// primeiro frame depois que a camera cruza a fronteira.
FRCQueryResult RC_QueryInner(FRadianceCacheParams P, float3 samplePos, float3 sampleNormal,
                             float3 radianceDirection, float segmentLength,
                             float rayRoughness) {
    const float levelContinuous = RC_GridLevelContinuous(samplePos, P.CameraPos, P.LodDistance);
    const uint  level           = (uint)floor(levelContinuous);
    const float levelFraction   = frac(levelContinuous);

    FRCQueryResult primary = RC_QueryLevel(P, samplePos, sampleNormal, radianceDirection,
                                           segmentLength, rayRoughness, level);

    uint  adjacentLevel = level;
    float primaryWeight = 1.0f;
    bool  blendAdjacent = false;
    if (level > 0u && levelFraction < RC_LOD_BLEND_WIDTH) {
        adjacentLevel = level - 1u;
        const float t = smoothstep(0.0f, RC_LOD_BLEND_WIDTH, levelFraction);
        primaryWeight = 0.5f + 0.5f * t;
        blendAdjacent = true;
    } else if (levelFraction > 1.0f - RC_LOD_BLEND_WIDTH) {
        adjacentLevel = level + 1u;
        const float t = smoothstep(1.0f - RC_LOD_BLEND_WIDTH, 1.0f, levelFraction);
        primaryWeight = 1.0f - 0.5f * t;
        blendAdjacent = true;
    }
    if (!blendAdjacent) return primary;

    const FRCQueryResult adjacent = RC_QueryLevel(P, samplePos, sampleNormal, radianceDirection,
                                                   segmentLength, rayRoughness, adjacentLevel);
    const bool primaryHit  = RC_QueryHit(primary);
    const bool adjacentHit = RC_QueryHit(adjacent);
    if (!primaryHit) {
        if (adjacentHit) return adjacent;
        return primary;
    }
    if (!adjacentHit) return primary;

    primary.Radiance = lerp(adjacent.Radiance, primary.Radiance, primaryWeight);
    primary.SampleCount = min(primary.SampleCount + adjacent.SampleCount, RC_META_SAMPLE_MASK);
    primary.Age = min(primary.Age, adjacent.Age);
    return primary;
}

// As classes de FONTE como valor, para quem quer o dado e nao o contador. A ordem espelha os
// RC_STAT_SRC_* (o enderecamento e `RC_STAT_SRC_CACHE + kind`), e as tres ultimas nao tem contador
// porque nao passam pelo ShadeSurfaceHit — quem as conhece e o trace.
// Nao ha `RC_SRC_INELIGIBLE`: inelegibilidade nao e uma FONTE de radiancia — e o motivo de a fonte
// ter sido outra. Ela vive no eixo dos contadores, e um raio inelegivel se pinta como DDGI, ENVIRONMENT ou ZERO,
// que e o que de fato acendeu aquele pixel.
#define RC_SRC_CACHE       0u
#define RC_SRC_DDGI        1u
#define RC_SRC_ENVIRONMENT 2u
#define RC_SRC_ZERO        3u
#define RC_SRC_SKY         4u // o raio SECUNDARIO escapou: nao houve hit para classificar
#define RC_SRC_KILLED      5u // segmento morto pela politica de backface
// Nao ha superficie primaria neste pixel (ceu na tela). Distinto do SKY: la o raio saiu e nao
// achou nada; aqui nem chegou a existir raio secundario. Sem esta classe, os dois casos se
// confundiriam na imagem e o operador leria ceu de fundo como falha do estimador.
#define RC_SRC_NOSURFACE 6u

// Cor por classe, aqui e nao no consumidor: o visualizador de fonte e o contador tem de falar da
// MESMA particao, e duas tabelas de cor divergiriam na primeira classe nova.
float3 RC_SourceColor(uint kind) {
    switch (kind) {
        case RC_SRC_CACHE: return float3(0.15f, 0.85f, 0.25f); // o cache respondeu
        case RC_SRC_DDGI:        return float3(1.00f, 0.55f, 0.10f); // volume
        case RC_SRC_ENVIRONMENT: return float3(0.15f, 0.65f, 1.00f); // ambiente integrado
        case RC_SRC_ZERO:        return float3(0.75f, 0.10f, 0.10f); // Black explicito
        case RC_SRC_SKY:       return float3(0.55f, 0.60f, 0.70f);
        case RC_SRC_NOSURFACE: return float3(0.04f, 0.04f, 0.05f); // ceu na tela: nao ha o que medir
        default:               return float3(0.35f, 0.10f, 0.45f); // morto
    }
}

// Contagem por WAVE, como todo o resto — nao por lane. Um atomico por classe presente na wave.
//
// CONTRATO, por EIXO — e ele deixou de ser "uma chamada por lane" quando os eixos se separaram:
//
//   eixo FONTE (este): cada lane passa por exatamente UMA chamada, em pontos diferentes do
//     ShadeSurfaceHit. Quem sai pelo retorno antecipado do cache hit e contado antes de sair; os
//     demais se classificam depois do fallback. E isso que faz `cache + ddgi + zero == total`.
//   eixo ELEGIBILIDADE (RC_CountEligibility, abaixo): uma lane inelegivel chama TAMBEM ali, ou
//     seja faz duas chamadas no total. Nao ha contradicao — sao dois eixos —, mas quem ler
//     "exatamente uma" e for somar tudo vai errar.
//
// `WaveActiveCountBits(true)` conta as lanes ativas NAQUELE ponto, e sob divergencia isso e
// precisamente a classe que ali se decidiu.
//
// O TOTAL e contado no topo, antes de qualquer divergencia, para ser um denominador de verdade —
// e nao a soma dos que sobreviveram ate o fim.
void RC_CountSource(FRadianceCacheParams P, uint statIndex) {
    [branch] if ((P.Flags & RC_FLAG_STATS_SOURCE) == 0u) return;
    const uint n = WaveActiveCountBits(true);
    if (WaveIsFirstLane()) {
        RWStructuredBuffer<uint> stats =
            ResourceDescriptorHeap[NonUniformResourceIndex(P.StatsUAV)];
        uint ignored;
        InterlockedAdd(stats[statIndex], n, ignored);
    }
}

// O SEGUNDO eixo, com nome proprio para o call site nao parecer uma quarta classe de fonte. Ele
// cruza com `SRC_DDGI` e `SRC_ZERO` — nunca com `SRC_CACHE`, por construcao: um raio inelegivel
// nem chega a olhar a tabela.
//
// O que ele NAO diz, e vale registrar para ninguem afirmar de graca: quanto da inelegibilidade
// caiu especificamente no DDGI. Isso seria um contador de `ineligible && ddgiAnswered`, e ele nao
// existe — os totais marginais nao respondem interseccao.
void RC_CountEligibility(FRadianceCacheParams P) {
    RC_CountSource(P, RC_STAT_SRC_INELIGIBLE);
}

FRCQueryResult RC_QueryEx(FRadianceCacheParams P, float3 samplePos, float3 sampleNormal,
                          float3 radianceDirection, float segmentLength, float rayRoughness) {
    FRCQueryResult R = (FRCQueryResult)0;
    R.Status = RC_QUERY_DISABLED;
    if ((P.Flags & RC_FLAG_QUERY) == 0u) return R;

    R = RC_QueryInner(P, samplePos, sampleNormal, radianceDirection,
                      segmentLength, rayRoughness);
    const bool hit = RC_QueryHit(R);
    // A celula tem dado, mas quem pediu vai sombrear do zero: devolver a radiancia velha junto
    // seria um pe no caminho de quem ler isto depois. O SampleCount e a Age SOBREVIVEM ao STALE de
    // proposito — sao diagnostico, e "velha ha quantos frames" e justamente o que se quer saber.
    if (!hit) R.Radiance = float3(0.0f, 0.0f, 0.0f);

    // RC_STAT_HITS conta o RETORNO ANTECIPADO, nao a cobertura da tabela — e o numero que mapeia
    // para custo economizado, e o que mantem a serie comparavel com as medidas de antes do
    // refresh. Cobertura seria `Status >= RC_QUERY_STALE`, e hoje nao e reportada.
    //
    // A contagem de atomicos DESTE BLOCO e CONGELADA: um a mais mudaria o escalonamento das waves
    // e, com ele, quais threads vencem as insercoes do cache — medido, 73.218 celulas contra
    // 73.195 entre os regimes com e sem instrumentacao. E por isso que o detalhe por Status entra
    // no bloco SEGUINTE, sob flag propria, e nao aqui: com ele aqui, toda a serie de medidas ja
    // tirada no regime `S` deixaria de ser comparavel com as proximas.
    [branch] if ((P.Flags & RC_FLAG_STATS) != 0u) {
        // UM atomico por WAVE, nao por lane: sao milhoes de consultas por frame e dois enderecos
        // so. WaveActiveCountBits conta as lanes ATIVAS, entao vale sob divergencia — que e a
        // regra aqui, ja que o ShadeSurfaceHit so roda em quem acertou geometria.
        const uint waveQueries = WaveActiveCountBits(true);
        const uint waveHits    = WaveActiveCountBits(hit);
        if (WaveIsFirstLane()) {
            RWStructuredBuffer<uint> stats =
                ResourceDescriptorHeap[NonUniformResourceIndex(P.StatsUAV)];
            uint ignored;
            InterlockedAdd(stats[RC_STAT_QUERIES], waveQueries, ignored);
            if (waveHits > 0u) InterlockedAdd(stats[RC_STAT_HITS], waveHits, ignored);
        }

        // POR QUE ISTO EXIGE OS DOIS BITS. O detalhe descreve a mesma populacao de raios que o
        // QUERIES/HITS acima — os raios de RENDER. O passe de update recebe o bit de detalhe (ele
        // conta as INSERCOES dele, que sao outra populacao e outro contador) mas nunca o de STATS,
        // e sem esta conjuncao o terminal dele somaria os misses aqui e as duas populacoes
        // chegariam ao painel misturadas. Mesma regra do UpdatePassParams, aplicada ao contador
        // certo em vez de ao passe inteiro.
        [branch] if ((P.Flags & RC_FLAG_STATS_DETAIL) != 0u) {
            // Um atomico por MOTIVO PRESENTE na wave, nao por lane e nao por motivo possivel: uma
            // wave coerente (o caso comum, porque raios vizinhos caem em celulas vizinhas) paga um
            // ou dois. O laco desenrola sobre constantes, entao nao ha indice dinamico.
            RWStructuredBuffer<uint> stats =
                ResourceDescriptorHeap[NonUniformResourceIndex(P.StatsUAV)];
            const uint status = R.Status;
            uint ignored;
            [unroll] for (uint s = RC_QUERY_SHORT_SEGMENT; s <= RC_QUERY_STALE; ++s) {
                const uint n = WaveActiveCountBits(status == s);
                if (n > 0u && WaveIsFirstLane()) {
                    // RC_STAT_MISS_SHORT e o primeiro slot e RC_QUERY_SHORT_SEGMENT o primeiro
                    // status contado: as duas sequencias andam juntas de proposito, e o
                    // static_assert do C++ trava o par.
                    InterlockedAdd(stats[RC_STAT_MISS_SHORT + (s - RC_QUERY_SHORT_SEGMENT)],
                                   n, ignored);
                }
            }
        }
    }
    return R;
}

// Forma booleana, mantida para quem so quer "aproveitei?" — hoje, todos os consumidores.
bool RC_Query(FRadianceCacheParams P, float3 samplePos, float3 sampleNormal,
              float3 radianceDirection, float segmentLength, float rayRoughness,
              out float3 radiance) {
    const FRCQueryResult R = RC_QueryEx(P, samplePos, sampleNormal, radianceDirection,
                                        segmentLength, rayRoughness);
    radiance = R.Radiance;
    return RC_QueryHit(R);
}

// Acumula a radiancia de saida que o ShadeSurfaceHit produziu. Ponto fixo + InterlockedAdd
// porque varias threads escrevem a mesma celula no mesmo frame.
void RC_Update(FRadianceCacheParams P, float3 samplePos, float3 sampleNormal, float3 radiance,
               float3 radianceDirection, float directionWeight) {
    if ((P.Flags & RC_FLAG_UPDATE) == 0u) return;

    const uint  level    = RC_GridLevel(samplePos, P.CameraPos, P.LodDistance);
    const float cellSize = RC_CellSize(level, P.BaseCellSize);

    uint slot, checksum;
    RC_HashKey(samplePos, sampleNormal, level, cellSize, P.Capacity, slot, checksum);

    RWStructuredBuffer<uint> entries =
        ResourceDescriptorHeap[NonUniformResourceIndex(P.EntriesUAV)];
    uint entryIndex, chainProbes, retries;
    const uint ins = RC_Insert(entries, slot, checksum, P.Capacity, entryIndex,
                               chainProbes, retries);

    // Telemetria de INSERCAO — a saude do hash, que e o que decide se a capacidade esta certa.
    //
    // Sem o bit de STATS junto, ao contrario do detalhe da consulta: aqui a populacao e "quem
    // ESCREVE na tabela", e com o produtor dedicado quem escreve e so o passe de update — que
    // nunca recebe RC_FLAG_STATS, porque o QUERIES/HITS descreve raios de render. Os dois
    // contadores medem coisas diferentes e por isso tem gates diferentes.
    //
    // Contado ANTES do retorno da falha, e nao depois: o balde cheio e justamente o caso que
    // interessa, e um `return` acima dele mediria zero exatamente quando o numero importa.
    // FULL e CONTENDED em contadores SEPARADOS — ver RC_Insert.
    [branch] if ((P.Flags & RC_FLAG_STATS_DETAIL) != 0u) {
        const uint waveTries   = WaveActiveCountBits(true);
        const uint waveFull    = WaveActiveCountBits(ins == RC_INSERT_FULL);
        const uint waveCont    = WaveActiveCountBits(ins == RC_INSERT_CONTENDED);
        const uint waveRetries = WaveActiveSum(retries);
        const uint waveProbes  = WaveActiveSum(chainProbes);
        const uint waveMax     = WaveActiveMax(chainProbes);
        if (WaveIsFirstLane()) {
            RWStructuredBuffer<uint> stats =
                ResourceDescriptorHeap[NonUniformResourceIndex(P.StatsUAV)];
            uint ignored;
            InterlockedAdd(stats[RC_STAT_INS_TRIES],  waveTries,  ignored);
            InterlockedAdd(stats[RC_STAT_INS_PROBES], waveProbes, ignored);
            if (waveFull    > 0u) InterlockedAdd(stats[RC_STAT_INS_FULL],      waveFull,    ignored);
            if (waveCont    > 0u) InterlockedAdd(stats[RC_STAT_INS_CONTENDED], waveCont,    ignored);
            if (waveRetries > 0u) InterlockedAdd(stats[RC_STAT_INS_RETRIES],   waveRetries, ignored);
            // Max, e nao Add: o pior caso do frame nao e uma soma. Sem ele so haveria a media, e
            // uma media de 2 sondagens convive tranquilamente com uma cadeia de 32 numa regiao —
            // que e exatamente a que vai comecar a perder amostras.
            InterlockedMax(stats[RC_STAT_INS_PROBEMAX], waveMax, ignored);
        }
    }
    if (ins != RC_INSERT_OK) return;

    // NaN/Inf viram 0 aqui e nao no resolve: um asuint de NaN somado ao acumulador contamina a
    // celula para sempre (o resolve nao teria como distinguir depois).
    // Ternario ESCALAR por componente: `select` e o ternario com condicao VETORIAL so existem em
    // HLSL 2021, e o DXC aqui compila no modo anterior (a engine nao passa -HV 2021).
    float3 safe;
    safe.r = isfinite(radiance.r) ? radiance.r : 0.0f;
    safe.g = isfinite(radiance.g) ? radiance.g : 0.0f;
    safe.b = isfinite(radiance.b) ? radiance.b : 0.0f;
    safe = clamp(safe, 0.0f, RC_RADIANCE_MAX);

    const FRCRadianceData encoded = RC_EncodeRadiance(
        safe, radianceDirection, saturate(directionWeight));

    RWStructuredBuffer<int> accum = ResourceDescriptorHeap[NonUniformResourceIndex(P.AccumUAV)];
    const uint base = entryIndex * RC_ACCUM_STRIDE_INTS;

    // O teto do Resolved nao limita quantas threads podem somar no Accum neste frame. Reserve uma
    // das 64 vagas por CAS ANTES de tocar os coeficientes; quem chega depois descarta a amostra
    // sem contaminar a media. A barreira UAV antes do resolve garante que contagem e canais
    // terminaram.
    // O descarte no teto e CONTADO. Sem isto, `TRIES - FULL - CONTENDED` se leria como "updates
    // aceitos" e estaria errado: a chave existe, a insercao deu certo, e a amostra foi jogada fora
    // mesmo assim. Aceitos = TRIES - FULL - CONTENDED - CAPPED.
    //
    // O contador fica AQUI e nao no chamador porque este e o unico ponto que sabe a diferenca —
    // e um `return` no meio de um laco de reserva, indistinguivel de fora de um retorno normal.
    [loop] for (;;) {
        const int count = accum[base + 6u];
        if (count >= (int)RC_SAMPLE_NUM_MAX) {
            [branch] if ((P.Flags & RC_FLAG_STATS_DETAIL) != 0u) {
                const uint waveCapped = WaveActiveCountBits(true);
                if (WaveIsFirstLane()) {
                    RWStructuredBuffer<uint> stats =
                        ResourceDescriptorHeap[NonUniformResourceIndex(P.StatsUAV)];
                    uint ignored;
                    InterlockedAdd(stats[RC_STAT_INS_CAPPED], waveCapped, ignored);
                }
            }
            return;
        }
        int prevCount;
        InterlockedCompareExchange(accum[base + 6u], count, count + 1, prevCount);
        if (prevCount == count) break;
    }

    const int4 luminanceSH = (int4)(encoded.LuminanceSH * RC_RADIANCE_SCALE);
    const int2 chromaL0    = (int2)(encoded.ChromaL0 * RC_RADIANCE_SCALE);
    int ignored;
    InterlockedAdd(accum[base + 0u], luminanceSH.x, ignored);
    InterlockedAdd(accum[base + 1u], luminanceSH.y, ignored);
    InterlockedAdd(accum[base + 2u], luminanceSH.z, ignored);
    InterlockedAdd(accum[base + 3u], luminanceSH.w, ignored);
    InterlockedAdd(accum[base + 4u], chromaL0.x, ignored);
    InterlockedAdd(accum[base + 5u], chromaL0.y, ignored);
}

#endif
