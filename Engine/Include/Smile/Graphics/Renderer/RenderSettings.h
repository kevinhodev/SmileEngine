#pragma once

#include <string>
#include "Smile/Core/Types.h"
#include "Smile/Math/Math.h"
#include "Smile/Graphics/PostProcess/Upscaler.h"
#include "Smile/Graphics/RayTracing/RayEpsilons.h"
#include "Smile/Graphics/Renderer/HistoryDomain.h"
// Enums por VALOR nos getters de politica; o header e folha (so Core/Types.h), sem ciclo.
#include "Smile/Graphics/GI/IndirectPolicy.h"

// Fachada unica dos knobs de render.
//
// Antes disto o editor alcancava o mesmo tipo de estado por QUATRO caminhos diferentes
// (ver Docs/KNOBS-AUDIT.md): metodo no Renderer, Renderer->GetSubsistema().SetX(),
// referencia local ligada ao subsistema, e — no FWeather — atribuicao direta em campo
// publico. O criterio que separava "sobe pro Renderer" de "fica no subsistema" era real
// (o knob sobe quando tem invalidacao de historico junto) mas nunca esteve escrito, e ja
// vazou em quatro pontos: knob que passou a entrar no sinal gravado sem o setter acompanhar.
//
// Aqui existe UM caminho. O valor continua morando no subsistema — esta classe nao duplica
// estado, so roteia e carrega a politica de invalidacao. Fora daqui ficam de proposito:
//   - acesso ESTRUTURAL (GetScene, GetMaterials, GetDevice, GetGpuProfiler, GetSRVHeap,
//     GetDebugDraw), que nao e knob;
//   - selecao, picking, camera e carga de cena, que sao comandos do editor;
//   - o visualizador de render targets e a instrumentacao (BVH debug, timer de RT,
//     GBufferDebugMode, flicker), que sao ferramenta e merecem fachada propria.
//
// NOTA DE TRANSICAO. Esta classe guarda uma referencia ao Renderer e e friend dele, em vez
// de possuir os proprios membros. E deliberado e temporario: o passo 1 do desmembramento
// exige que os corpos sejam movidos BIT A BIT (nao ha teste que pegue regressao visual, so
// dois executaveis de matematica isolada), entao mover a POSSE do estado no mesmo commit
// tiraria o criterio de aceite binario "se a imagem mudou, e bug de digitacao". Com todos os
// acessos passando por aqui, mover as flags de modo para dentro desta classe vira uma
// mudanca local — e o proximo passo.
namespace Smile {

    class Renderer;
    // So a referencia de retorno precisa do tipo aqui; a definicao chega pelo Renderer.h no .cpp.
    struct FRadianceCacheStats;
    struct FRadianceCacheStatsMeta;
    struct FRadianceCacheSnapshot;

    class FRenderSettings {
    public:
        explicit FRenderSettings(Renderer& Owner) : R(Owner) {}

        FRenderSettings(const FRenderSettings&)            = delete;
        FRenderSettings& operator=(const FRenderSettings&) = delete;

        // === Apresentacao e escala ======================================================
        void SetVSync(bool Enabled);
        bool GetVSync() const;
        // SSAA manual: >1.0 supersampla. IGNORADO com o denoiser em DLSS_RR (a resolucao de
        // entrada e ditada pelo modo de qualidade; ver Renderer::SetRenderScale).
        void SetRenderScale(f32 V);
        f32  GetRenderScale() const;

        // === Upscaler e denoiser ========================================================
        // Eixos independentes {None,FSR,DLSS} e {None,NRD,DLSS_RR}, com um acoplamento: o RR
        // faz denoise E upscale num eval so, entao selecionar RR forca o upscaler p/ DLSS, e
        // sair de DLSS derruba o RR de volta p/ NRD.
        void      SetUpscaler(EUpscaler U);
        EUpscaler GetUpscaler() const;
        bool      UpscalerAvailable(EUpscaler U) const;
        void      SetUpscalerQuality(int Q);
        int       GetUpscalerQuality() const;
        void      SetUseTAA(bool V);
        bool      GetUseTAA() const;
        void      SetDenoiser(EDenoiser D);
        EDenoiser GetDenoiser() const;
        bool      RRAvailable() const;
        // Compat: o toggle NRD antigo do viewport mapeia p/ o eixo {None, NRD}.
        void SetUseNrdDenoise(bool V);
        bool GetUseNrdDenoise() const;

        // === Culling e geometria ========================================================
        void SetFrustumCulling(bool Use);
        bool GetFrustumCulling() const;
        void SetOcclusionCulling(bool Use);
        bool GetOcclusionCulling() const;

        // Material bindless no raster (Fase 3). O A/B do plano: mesmo executavel, mesmas listas
        // de CPU, mesmas draws — so o caminho pelo qual o pixel shader alcanca o material muda.
        // O setter RECUSA quando o device ou as PSOs nao suportam, e o getter devolve o estado
        // efetivo, entao ligar num device sem Tier 3 nao mente para a UI.
        void SetBindlessMaterials(bool Use);
        bool GetBindlessMaterials() const;
        // "Da para ligar?" — para a UI desabilitar o controle em vez de deixar o usuario tentar.
        bool BindlessMaterialsAvailable() const;
        // Fase 4: transform bindless no vertex shader. Depende do de material estar disponivel.
        void SetBindlessTransforms(bool Use);
        bool GetBindlessTransforms() const;
        bool BindlessTransformsAvailable() const;
        // Fase 5: troca apenas a submissao dos opacos suportados; masked/two-sided/Blend continuam
        // no fallback. Exige material+transform bindless ligados.
        void SetGpuIndirectMainView(bool Use);
        bool GetGpuIndirectMainView() const;
        bool GpuIndirectMainViewAvailable() const;
        void SetGpuCulling(bool Use);
        bool GetGpuCulling() const;
        void SetSpatialMainView(bool Use);
        bool GetSpatialMainView() const;
        void SetGpuTemporalDepth(bool Use);
        bool GetGpuTemporalDepth() const;
        void SetGpuDrawListCache(bool Use); // A/B against per-frame CPU assembly
        void SetGpuIndirectSun(bool Use);
        bool GetGpuIndirectSun() const;
        void SetGpuIndirectLocal(bool Use);
        bool GetGpuIndirectLocal() const;
        // Diagnostic A/B policy only. Actual use is proved by sourceImports/sourceExpansions;
        // changing it preserves both shadow consumers, resources and temporal history.
        void SetGpuShadowSourceSharing(bool Use);
        bool GetGpuShadowSourceSharing() const;
        // Experimental A/B for Phase 4 temporal reprojection. The three consumers move
        // together so a mixed frame cannot be mistaken for a valid comparison.
        void SetDerivedTemporalTransforms(bool Use);
        bool GetDerivedTemporalTransforms() const;
        bool DerivedTemporalTransformsAvailable() const;
        void SetDepthPrepass(bool Use);
        bool GetDepthPrepass() const;
        void SetUseAsyncCompute(bool V);
        bool GetUseAsyncCompute() const;

        // === Iluminacao global ==========================================================
        void SetUseGI(bool V);
        bool GetUseGI() const;
        void SetUseReGIR(bool V);
        bool GetUseReGIR() const;
        bool ReGIRActive() const;

        // --- World radiance cache -------------------------------------------------------
        // Enabled e Query sao knobs separados de proposito: o A/B util e ligar so a ESCRITA,
        // deixar a tabela encher alguns segundos, e so entao ligar a LEITURA. Ligando os dois
        // juntos, os primeiros frames consultam uma tabela vazia e o resultado parece bug.
        void SetRadianceCacheEnabled(bool V);
        bool GetRadianceCacheEnabled() const;
        void SetRadianceCacheQuery(bool V);
        bool GetRadianceCacheQuery() const;
        // QUEM alimenta a tabela: o passe dedicado da Fase 3 (true) ou os hits do render (false).
        // Nao e ajuste de qualidade — sao dois ESTIMADORES. O antigo aprendia um sinal cujo
        // terminador era o DDGI; o dedicado traca do G-buffer e nunca le sonda. Invalida.
        void SetRadianceCacheDedicatedUpdate(bool V);
        bool GetRadianceCacheDedicatedUpdate() const;
        // Scheduling do produtor dedicado: compactacao analitica da Fase 7 (true) ou dispatch de
        // tela cheia anterior (false). E um eixo de A/B, nao muda a semantica do estimador.
        void SetRadianceCacheCompactUpdate(bool V);
        bool GetRadianceCacheCompactUpdate() const;
        // Fracao dos pixels que lanca caminho por frame no passe dedicado (0,04 = o numero
        // publicado do Cyberpunk). Quantizada em 1/25 pela permutacao do tile 5x5. NAO invalida:
        // muda so a taxa de amostragem, e o que ja esta na tabela continua valendo.
        void SetRadianceCacheUpdateFraction(f32 V);
        f32  GetRadianceCacheUpdateFraction() const;
        // Terminal do caminho de update no cache resolvido: e o que torna o update multi-bounce
        // NO TEMPO (L = direta + f*L_anterior). Desligar isola a realimentacao — o raio do
        // terminal e o ceu continuam saindo, so a consulta ao Resolved fecha. Invalida: a energia
        // guardada nos dois regimes e diferente, e a media que misturasse os dois nao seria nenhum.
        void SetRadianceCacheUsePrevTerminal(bool V);
        bool GetRadianceCacheUsePrevTerminal() const;
        // Vertices SOMBREADOS por caminho de update (1..4). Custo em raios = V + 1. Com 1 o passe
        // reproduz o produtor de um bounce, e e esse o A/B do multi-bounce. Invalida: o que a
        // celula guarda em cada regime e diferente.
        void SetRadianceCacheMaxVertices(u32 V);
        u32  GetRadianceCacheMaxVertices() const;
        // Piso de roughness do lobo que CHEGA para o vertice ser gravavel. INVALIDA: o que muda e
        // o que a celula promete conter, e as amostras estreitas ja aceitas continuariam na media.
        void SetRadianceCacheMinCacheableRoughness(f32 V);
        f32  GetRadianceCacheMinCacheableRoughness() const;
        // Piso de CONFIANCA (1..16): amostras minimas para a celula poder ENCERRAR um caminho. Com
        // 1 o cache volta ao comportamento anterior a Fase 4, em que uma unica amostra de path
        // tracer era servida como radiancia convergida. INVALIDA: o terminal do updater consulta
        // com este piso, entao ele decide tambem o que a celula GUARDA.
        void SetRadianceCacheMinSampleCount(u32 V);
        u32  GetRadianceCacheMinSampleCount() const;
        // Aquecimento GLOBAL automatico (Resetting -> Filling -> Active): a consulta de render so
        // abre quando a tabela ja tem celulas confiaveis suficientes. Desligar reproduz o regime
        // anterior, em que a consulta seguia so o toggle acima — e esse e o braco de A/B. Invalida
        // os CONSUMIDORES, nao a tabela, pelo mesmo motivo do toggle de query.
        void SetRadianceCacheAutoWarmup(bool V);
        bool GetRadianceCacheAutoWarmup() const;
        // Estado atual do aquecimento e ha quantos frames ele esta enchendo (0 fora de Filling).
        const char* RadianceCacheWarmupName() const;
        u32  RadianceCacheWarmupFrames() const;
        // A consulta ao cache mudou sem passar por setter nenhum — o aquecimento a abriu, ou um
        // reload de shader a fechou. Chamada pelo Renderer no TOPO do frame: derruba o historico
        // dos CONSUMIDORES, porque o terminador do raio secundario acabou de trocar. Mesma
        // invalidacao do toggle manual de leitura, nos dois sentidos.
        void NotifyRadianceCacheQueryChanged();
        // Politica do indireto (Fase 6). Os getters de EFETIVO devolvem o que o pipeline fez —
        // pedido degradado pelo que existe. Ver IndirectPolicy.h.
        //
        // Os SETTERS nao invalidam nada, e isso e desenho e nao esquecimento: o valor efetivo muda
        // sem passar por setter nenhum (basta o volume aparecer ou sumir), entao a invalidacao mora
        // no DETECTOR DE BORDA do topo do frame, que cobre os dois caminhos com uma regra so.
        // Invalidar aqui tambem produziria invalidacao dupla no caminho que passa pelo setter.
        void SetIndirectPrimary(EIndirectPrimary V);
        EIndirectPrimary  GetIndirectPrimary() const;
        EIndirectPrimary  EffectiveIndirectPrimary() const;
        void SetIndirectFallback(EIndirectFallback V);
        EIndirectFallback GetIndirectFallback() const;
        EIndirectFallback EffectiveIndirectFallback() const;
        // A politica EFETIVA mudou entre dois frames. Chamada pelo Renderer no topo do frame, com
        // o que de fato diferiu — a MASCARA mora aqui, como a de todos os outros eventos, para as
        // tres bordas nao poderem divergir uma da outra.
        //
        // Sao TRES e nao duas, e a diferenca custou um achado: `Terminator` (o fallback trocou —
        // move os cinco traces E o atlas, e por isso leva a nevoa junto) e `Route` (trocou quem
        // produz na tela — nao move raio nenhum, entao o atlas fica). Junta-las derrubava o atlas
        // por troca de primario. As tres sao independentes e podem vir juntas no mesmo frame.
        void NotifyIndirectPolicyChanged(bool Terminator, bool Route, bool Volumetric);
        // Mapa por pixel da FONTE do candidato tracado pelo ReSTIR GI (cache / DDGI / zero / ceu /
        // morto). E do FReSTIRGI, e nao do cache, mas mora aqui junto do resto do diagnostico de
        // GI. Nao invalida historico — so pinta um alvo de debug. Re-registra os alvos, porque o
        // alvo so e oferecido enquanto alguem o enche.
        void SetGISourceDebug(bool V);
        bool GetGISourceDebug() const;
        // Desliga o mapa quando o passe que o escreve para de rodar (ReSTIR GI ou GI global
        // desligados). Publico porque as duas bordas chamam; ver o corpo para o porque de desligar
        // em vez de calcular um estado efetivo.
        void DropGISourceDebugIfOrphaned();
        // Instrumentacao de acerto/erro: custa atomicos em todo trace do frame. Nao invalida
        // historico — so mede.
        void SetRadianceCacheStatsEnabled(bool V);
        bool GetRadianceCacheStatsEnabled() const;
        // Detalhe: misses por MOTIVO e saude da insercao (balde cheio, sondagens). Terceiro
        // regime de medicao, nao um detalhe do segundo — soma atomicos por cima e por isso entra
        // no manifesto e na etiqueta. Nao invalida historico; cancela captura em curso.
        void SetRadianceCacheStatsDetailEnabled(bool V);
        bool GetRadianceCacheStatsDetailEnabled() const;
        // FONTE do terminal por hit de render: cache / DDGI / zero / inelegivel, mutuamente
        // exclusivos e com denominador proprio. QUARTO regime de medicao — o `Sd` fica congelado
        // como referencia historica. Nao invalida historico; cancela captura em curso.
        void SetRadianceCacheStatsSourceEnabled(bool V);
        bool GetRadianceCacheStatsSourceEnabled() const;
        // Mudam a CHAVE do hash: todo valor guardado passa a viver noutra celula, entao o
        // conteudo antigo vira lixo enderecado errado. Invalidam.
        void SetRadianceCacheCellSize(f32 V);
        f32  GetRadianceCacheCellSize() const;
        void SetRadianceCacheLodDistance(f32 V);
        f32  GetRadianceCacheLodDistance() const;
        // So visualizacao: nao toca no que os traces leem.
        void SetRadianceCacheDebugMode(u32 V);
        u32  GetRadianceCacheDebugMode() const;
        void ResetRadianceCache();
        const FRadianceCacheStats& RadianceCacheStats() const;
        // Validade e regime DO SNAPSHOT acima. Ler os dois juntos nao e recomendacao: o snapshot
        // vem de frames atras e pode ter sido tirado sob outro regime, ou ter sido invalidado
        // depois por reset/desligamento.
        const FRadianceCacheStatsMeta& RadianceCacheStatsMeta() const;
        // Contadores + meta + capacidade + bytes, por VALOR e numa leitura so. E o acessor certo
        // para quem chama de outra thread: os dois de cima devolvem REFERENCIA, e uma referencia
        // sobrevive ao lock temporario do RendererHandle — o par voltaria de frames diferentes.
        FRadianceCacheSnapshot RadianceCacheSnapshot() const;
        u64  RadianceCacheBytes() const;
        u32  RadianceCacheCapacity() const;
        void SetUseReSTIRGI(bool V);
        bool GetUseReSTIRGI() const;
        void SetGIHalfRes(bool V);
        bool GetGIHalfRes() const;
        void SetUseReSTIRDI(bool V);
        bool GetUseReSTIRDI() const;
        bool ReSTIRDIActive() const;

        // Matriz da Fase 0 do MESH-LIGHTS-PLAN.md. Os quatro sao EIXO DE MEDICAO, e nao tuning:
        // existem para o sweep de candidatas e os A/B do plano rodarem sem build descartavel a
        // cada degrau — a engine nao tem settings persistidos, entao sem estes acessores a unica
        // forma de mover os valores seria recompilar.
        //
        // Todos invalidam o historico como o SetUseReSTIRDI: o reservoir, o NRD direto e o
        // resolve acumulam sobre o sinal anterior, e o A/B existe justamente para separar os dois.
        void SetDIInitialCandidates(u32 V);
        u32  GetDIInitialCandidates() const;
        void SetDIMeshCandidates(u32 V);
        u32  GetDIMeshCandidates() const;
        void SetDIMeshLightsInPool(bool V);
        bool GetDIMeshLightsInPool() const;
        void SetDIInitialVisibility(bool V);
        bool GetDIInitialVisibility() const;
        // Residual local de BRDF aplicado somente depois do RELAX direto. Nao altera reservoir nem
        // historico do denoiser, portanto serve como toggle A/B imediato.
        void SetDIBrdfRatioDemodulation(bool V);
        bool GetDIBrdfRatioDemodulation() const;

        // Compactacao do pool para o SUPORTE POSITIVO (fluxo > 0). A/B da Fase 0.5, passo 3:
        // isola TAMANHO DO DOMINIO agora que a residencia ja esta fixa em VRAM.
        void SetDIMeshCompactSupport(bool V);
        bool GetDIMeshCompactSupport() const;
        // Chamado pelo Renderer quando o dominio de mesh lights e PUBLICADO. O clear mora aqui,
        // e nao no setter, porque entre o pedido e a tabela nova passam varios frames — e com a
        // compactacao o dominio muda de tamanho, entao o indice do reservoir muda de significado.
        void NotifyMeshDomainChanged();
        void NotifyGIMeshCoverageChanged();


        // Perfil unico de epsilons de raio. Invalidacao PESADA: os reservoirs guardam Lo/x2
        // medidos com o epsilon velho e o NRD acumula sobre eles.
        const FRayEpsilonProfile& GetRayEpsilons() const;
        void SetRayEpsilons(const FRayEpsilonProfile& P);

        // Knobs de amostragem do DDGI. Todos entram no ShadeSurfaceHit, portanto mudam o que
        // fica GRAVADO (atlas, reservoirs, historico de reflexao, inscatter do fog), nao so o
        // que aparece na tela — ver OnGIHitSamplingChanged.
        f32  GetGISurfaceBiasMax() const;
        void SetGISurfaceBiasMax(f32 V);
        f32  GetGISurfaceBiasScale() const;
        void SetGISurfaceBiasScale(f32 V);
        f32  GetGIVolumeFadeProbes() const;
        void SetGIVolumeFadeProbes(f32 V);
        void OnGIHitSamplingChanged();

        // Detector de mudanca por sonda: o update do atlas mede o quanto a sonda mudou e
        // derruba a histerese dela sozinho, sem depender de alguem chamar invalidacao.
        bool GetGIAdaptiveHysteresis() const;
        void SetGIAdaptiveHysteresis(bool V);

        // Numero de CASCATAS do DDGI. Recria o volume — a contagem dimensiona atlas,
        // ProbesTrace, buffers e dispatch. Default 2; 1 preserva o modo historico mais barato.
        u32  GetGICascadeCount() const;
        void SetGICascadeCount(u32 V);

        // Atualiza a fina todo frame e, com duas cascatas, a grossa em frames alternados.
        // Default ON. Nao muda o estimador nem o layout; so a cadencia, portanto o toggle nao
        // limpa historia. Com 1/3/4 cascatas o scheduler usa update completo.
        bool GetGIInterleavedUpdates() const;
        void SetGIInterleavedUpdates(bool V);

        // Teto de ray queries do update DDGI (0 = scheduler legado/sem teto explicito).
        u32  GetGIUpdateRayBudget() const;
        void SetGIUpdateRayBudget(u32 V);

        // Compacta na GPU as sondas amostraveis e usa dispatch indireto nos tres passes pesados.
        // Experimental/default OFF ate o A/B Bistro + Emerald Square.
        bool GetGIProbeCompaction() const;
        void SetGIProbeCompaction(bool V);

        // Raios por sonda variaveis com a proximidade de geometria: sonda em espaco aberto
        // decima para MinRays, sonda encostada em geometria fica no teto. E a alavanca de CUSTO
        // do DDGI — o orcamento hoje e 64 raios fixos vezes NumProbes.
        bool GetGIAdaptiveRays() const;
        void SetGIAdaptiveRays(bool V);

        // Gate de MEDICAO (nao e knob de qualidade): corta o DDGI como terminador dos hits de RT
        // sem desmontar nada, para medir o que ele entrega. Ver Renderer::GIMeasureTerminatorOff.
        bool GetGIMeasureTerminatorOff() const;
        void SetGIMeasureTerminatorOff(bool V);

        bool GetGIBackfacePolicy() const;
        void SetGIBackfacePolicy(bool V);

        // Alpha-test nos raios do GI (folhagem sombreia em vez de bloquear como opaca).
        // Fan-out para os TRES consumidores do HitShading — era o editor que sabia disso.
        // O FDDGI e a fonte da verdade na leitura, como antes.
        bool GetGIFoliageShadows() const;
        void SetGIFoliageShadows(bool V);

        // OMM em 2-state forcado nos raios do GI (DDGI, ReSTIR GI, radiance cache): o hardware
        // resolve o UNKNOWN do micro-map sem alpha-test. Reflexos e ReSTIR DI ficam em 4-state.
        // O knob so PEDE: liga de fato apenas com zero triangulos mascarados sem micro-map na
        // cena (Renderer::RefreshOmmGI2State). Active diz se esta valendo agora.
        bool GetGIOmm2State() const;
        void SetGIOmm2State(bool V);
        bool IsGIOmm2StateActive() const;
        u64  GetOmmUnknownTriangles() const;

        // Reuso de visibilidade do ReSTIR GI. Nao toca o reservoir (so o Pass B e o resolve),
        // por isso nao limpa reservoir — ver ReSTIRGI.h.
        bool GetGIVisibility() const;
        void SetGIVisibility(bool V);

        // === Reflexoes ==================================================================
        void SetUseReflections(bool V);
        bool GetUseReflections() const;
        bool GetReflectionsCullBackface() const;
        void SetReflectionsCullBackface(bool V);

        // === Oclusao de ambiente ========================================================
        void SetUseAO(bool V);
        bool GetUseAO() const;
        void SetAOHalfRes(bool V);
        bool GetAOHalfRes() const;

        // === Sombras do sol =============================================================
        void SetUseSunShadows(bool Use);
        bool GetUseSunShadows() const;
        void SetShadowMaxDistance(f32 V);
        f32  GetShadowMaxDistance() const;
        void SetShadowDepthBias(f32 Texels);
        f32  GetShadowDepthBias() const;
        // Em TEXELS da cascata, como o bias — logo 4x maior em metros a cada cascata.
        void SetShadowNormalOffset(f32 Texels);
        f32  GetShadowNormalOffset() const;
        void SetShadowMinCasterTexels(f32 V);
        f32  GetShadowMinCasterTexels() const;
        void SetShadowCascadeCache(bool V);
        bool GetShadowCascadeCache() const;
        void SetShadowDebugCascades(bool V);
        bool GetShadowDebugCascades() const;
        void SetShadowCascadeBiasScale(u32 Cascade, f32 Scale);
        f32  GetShadowCascadeBiasScale(u32 Cascade) const;
        void SetSunAngularSize(f32 Degrees);
        f32  GetSunAngularSize() const;

        // === Sol e ceu ==================================================================
        void SetSunDirection(const Vec3& Dir);
        Vec3 GetSunDirection() const;
        void SetSunColor(const Vec3& Color);
        Vec3 GetSunColor() const;
        void SetSunAzimuthElevation(f32 AzimuthDeg, f32 ElevationDeg);
        void SetPerPixelAtmoTransmittance(bool Use);
        bool GetPerPixelAtmoTransmittance() const;
        void SetSkyAmbientSH(bool Use);
        bool GetSkyAmbientSH() const;

        // === Fog e sun shafts ===========================================================
        void SetUseVolumetricFog(bool Use);
        bool GetUseVolumetricFog() const;
        void SetFogHeightSkyContribution(f32 V);
        f32  GetFogHeightSkyContribution() const;
        // Froxel: MaxDistance/Temporal/ConservativeDepth resetam o proprio historico porque
        // mudam o slicing ou o conteudo de froxel oculto, ou seja, invalidam a REPROJECAO.
        // Os demais nao resetam de proposito: o blend exponencial dilui o valor velho.
        void SetVolFogMaxDistance(f32 V);
        f32  GetVolFogMaxDistance() const;
        void SetVolFogTemporal(bool V);
        bool GetVolFogTemporal() const;
        void SetVolFogConservativeDepth(bool V);
        bool GetVolFogConservativeDepth() const;
        void SetVolFogPhaseG(f32 V);
        f32  GetVolFogPhaseG() const;
        void SetVolFogExtinctionScale(f32 V);
        f32  GetVolFogExtinctionScale() const;
        void SetVolFogAmbientIntensity(f32 V);
        f32  GetVolFogAmbientIntensity() const;
        void SetVolFogLightsIntensity(f32 V);
        f32  GetVolFogLightsIntensity() const;

        void SetUseSunShafts(bool Use);
        bool GetUseSunShafts() const;
        void SetShaftsIntensity(f32 V);
        f32  GetShaftsIntensity() const;
        void SetShaftsPhaseG(f32 V);
        f32  GetShaftsPhaseG() const;
        void SetShaftsSteps(f32 V);
        f32  GetShaftsSteps() const;
        void SetShaftsMaxDist(f32 V);
        f32  GetShaftsMaxDist() const;
        void SetShaftsDust(f32 V);
        f32  GetShaftsDust() const;
        void SetShaftsTemporal(bool V);
        bool GetShaftsTemporal() const;

        // === Nuvens volumetricas ========================================================
        void SetUseClouds(bool Use);
        bool GetUseClouds() const;
        void SetCloudsHalfRes(bool HalfRes); // recria o RT (flush da fila)
        bool GetCloudsHalfRes() const;
        void SetCloudsTemporal(bool V);
        bool GetCloudsTemporal() const;
        void SetCloudCoverage(f32 V);
        f32  GetCloudCoverage() const;
        void SetCloudDensityScale(f32 V);
        f32  GetCloudDensityScale() const;
        void SetCloudErosion(f32 V);
        f32  GetCloudErosion() const;
        void SetCloudPhaseG(f32 V);
        f32  GetCloudPhaseG() const;
        void SetCloudPowder(f32 V);
        f32  GetCloudPowder() const;
        void SetCloudWindSpeed(f32 V);
        f32  GetCloudWindSpeed() const;
        void SetCloudAmbientScale(f32 V);
        f32  GetCloudAmbientScale() const;
        void SetCloudTypeBias(f32 V);
        f32  GetCloudTypeBias() const;
        void SetCloudPeakVariation(f32 V);
        f32  GetCloudPeakVariation() const;
        void SetCloudMarchSteps(f32 V);
        f32  GetCloudMarchSteps() const;
        void SetCloudShadowsEnabled(bool V);
        bool GetCloudShadowsEnabled() const;
        void SetCloudShadowStrength(f32 V);
        f32  GetCloudShadowStrength() const;
        void SetCloudAltitude(f32 BottomKm, f32 ThicknessKm);
        f32  GetCloudBottomAltitude() const;
        f32  GetCloudThickness() const;
        // Weather map: bake procedural (re-bakeia na hora — flush + dispatch sincrono) ou
        // textura autorada.
        void SetCloudWeatherSeed(u32 Seed);
        u32  GetCloudWeatherSeed() const;
        void SetCloudWeatherCells(u32 Mult);
        u32  GetCloudWeatherCells() const;
        bool LoadCloudWeatherTexture(const std::wstring& Path);
        void ClearCloudWeatherTexture();
        bool CloudWeatherAuthored() const;

        // === Agua =======================================================================
        void SetUseWater(bool Use);
        bool GetUseWater() const;
        // NAO e knob de look: sem escrita de depth a agua deixa de ocluir quem le o depth.
        // Ver Renderer.h para o A/B que ele serve sob Ray Reconstruction.
        void SetWaterGuideInvisible(bool V);
        bool GetWaterGuideInvisible() const;
        void SetWaterWindSpeed(f32 V);
        f32  GetWaterWindSpeed() const;
        void SetWaterWindDirection(f32 Rad);
        f32  GetWaterWindDirection() const;
        void SetWaterWavesAmount(f32 V);
        f32  GetWaterWavesAmount() const;
        void SetWaterSwell(f32 V);
        f32  GetWaterSwell() const;
        void SetWaterSpectrumFetch(f32 Kilometres);
        f32  GetWaterSpectrumFetch() const;
        void SetWaterOceanDepth(f32 Metres);
        f32  GetWaterOceanDepth() const;
        void SetWaterFFTDisplacementScale(f32 V);
        f32  GetWaterFFTDisplacementScale() const;
        void SetWaterFFTChoppyScale(f32 V);
        f32  GetWaterFFTChoppyScale() const;

        // === Terreno ====================================================================
        void SetUseTerrain(bool Use);
        bool GetUseTerrain() const;

        // === Clima ======================================================================
        // RainAmount e DriveSky mudam a RADIANCIA DO CEU e a cor da luz-chave vistas pelos
        // passes de trace (ver Renderer.cpp: DDGI.SetSkyIntensity, reflexoes, ReSTIR GI). Sao
        // tier C — entram no atlas do DDGI, que tem hysteresis 0,99 — e por isso invalidam
        // (coalescido; ver o .cpp). Os de wetness reescrevem BaseColor/normal/roughness no
        // G-buffer, ou seja, os guides do RR: sao tier B e derrubam reflexoes/NRD/RR/TAA.
        void SetRainAmount(f32 V);
        f32  GetRainAmount() const;
        void SetRainDriveSky(bool V);
        bool GetRainDriveSky() const;
        void SetRainPuddleAmount(f32 V);
        f32  GetRainPuddleAmount() const;
        void SetRainPuddleScale(f32 V);
        f32  GetRainPuddleScale() const;
        void SetRainRippleStrength(f32 V);
        f32  GetRainRippleStrength() const;
        void SetRainWetDarkening(f32 V);
        f32  GetRainWetDarkening() const;
        void SetRainOcclusion(bool V);
        bool GetRainOcclusion() const;
        void SetRainCurtainAmount(f32 V);
        f32  GetRainCurtainAmount() const;

        // === Notificacoes de edicao =====================================================
        // Versao COALESCIDA: use estas nos setters do editor. Arrastar um slider dispara o
        // setter a cada tick, e cada notificacao imediata custa um Flush da fila + reset de
        // todos os historicos.
        void MarkMaterialRTStateDirty();
        // So a linha da tabela canonica de materiais. Chamada por TODA edicao de constante de
        // material, inclusive as que nao mexem no estado de RT: o custo de uma linha que nao mudou
        // e zero (a tabela suja por conteudo), e o custo de esquecer o canal e um campo lido pelo
        // path tracer que para de ser atualizado — ver MaterialsBridge::TouchSelected.
        void MarkMaterialRowsDirty();
        // Uma ENTRADA do bake de micro-map mudou. Chamar no COMMIT da edicao (controle solto), e
        // nao por tick: o consumo rebakeia o par e reconstroi BLAS.
        void MarkOmmInputsDirty();
        void MarkIndirectLightingDirty();
        // Conteudo da cena mudou sem a lista mudar de tamanho: visibilidade de objeto, edicao de
        // luz puntual. NAO derruba o atlas do DDGI — quem chama isto tambem chama
        // Renderer::NotifyGIRegionChanged com a caixa afetada, que e a versao por REGIAO. Ver
        // HistoryDomain::SceneContent.
        void MarkSceneContentDirty();
        // Imediatas. Chame so fora do caminho de arraste.
        void NotifyIndirectLightingChanged();
        void NotifyMaterialRTStateChanged();
        void NotifySceneContentChanged();
        // A lista de renderaveis mudou de tamanho. So a parte de HISTORICO: o refresh (capacidades
        // de GPU, snapshot do InstanceGeo, TLAS, reancoragem da selecao) e lifecycle de cena e mora
        // no Renderer::OnSceneStructureChanged, que e quem chama isto no fim.
        void NotifySceneStructureChanged();
        // A camera SALTOU (foco do editor, carga de cena). Unico caminho que reseta os filtros de
        // tela — ver HistoryDomain::CameraCut. Nao chame em mudanca de conteudo: era isso que
        // fazia a cena piscar a cada knob.
        void NotifyCameraCut();
        // Comeco de uma captura deterministica: derruba TODO acumulador (inclusive os caches de
        // mundo, que o corte de camera preserva de proposito) e zera a semente de amostragem
        // temporal. NAO e knob nem navegacao — o custo e reconverger a GI do zero, entao so o
        // capturador chama. Ver HistoryDomain::DeterministicCapture e Docs/CAPTURE-PROTOCOL.md.
        void NotifyDeterministicCapture();

    private:
        // Executor UNICO do grafo de invalidacao. Recebe uma mascara de HistoryDomain (ou uma
        // combinacao ad-hoc de EHistoryTarget, para o caso genuinamente pontual) e derruba
        // exatamente esses historicos. Todo setter que invalida passa por aqui — se aparecer
        // uma lista escrita a mao num setter novo, e regressao.
        void Invalidate(EHistoryTarget Targets);

        Renderer& R;
    };
}
