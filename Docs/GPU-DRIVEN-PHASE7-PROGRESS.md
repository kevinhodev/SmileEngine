# Fase 7 — streams de sombras e classes restantes

Estado em 2026-11-13: **implementada funcionalmente, A/B visual aprovado e promoção
reprovada pelo custo**. O A/B com tempos válidos na RTX 3060 Ti repetiu o verde visual
na Bistro e Emerald. Com GI e movimento combinado, a submissão GPU acrescentou
0,441/0,552 ms ao CSM. A mediana do frame inteiro ficou dentro da variação entre
repetições CPU. O caso isolado de objetos dinâmicos ultrapassou o teto de p95
nas duas cenas. CSM CPU é o padrão e o indireto fica opt-in.
A seleção DDGI da captura foi observada por IDs durante o aquecimento: o CAS do orçamento
admitia conjuntos diferentes mesmo com contagens e constantes b0 iguais. Capturas com reset
agora usam desempate por ordinal na GPU; gameplay preserva o seletor paralelo. O contrato de
reset é 3. No controle instrumentado, os 18 pares têm conjuntos iguais em todas as 129
amostras. Persistem diferenças numéricas pequenas no volume/iluminação, documentadas abaixo;
isso não é determinismo bit a bit da engine nem diagnóstico de defeito no NRD.
Os três blocos instrumentados Emerald e os seis blocos CPU sem sondas (três Bistro, três
Emerald) passaram no gate PNG original, build `f557839c`. O A/B CPU↔GPU completo sem sondas,
build `100c3429`, também passou nas duas cenas: 7.680 pares de frames e 34 capturas,
com repouso, câmera/objetos/sol em movimento e GI/NRD. A concorrência de CPU tornou
os tempos daquela rodada inelegíveis. A repetição com tempos válidos, build
`73689b8e`, está registrada ao fim deste documento.
CSM e sombras locais suportam
casters `OpaqueOneSided`, `OpaqueTwoSided` e `Masked`. O main view também passou a consumir as três
classes nos dois ramos do prepass e no G-buffer. A primeira fatia descrita abaixo migrou somente
os opacos. O CSM já compartilha uma máscara das metades de cascata ativas por frame; as point
lights compartilham a máscara das seis faces dentro de cada luz.
Spot/point também compartilham a expansão bruta dentro do owner Local por frame.
O protocolo 19 expõe complemento por motivo/material e recusas acumuladas por owner; o
protocolo 20 acrescenta expansões/importações da fonte Local. A partilha CSM→Local está
implementada; main view independente e gates de custo continuam abertos.
O protocolo 21 permite A/B somente da partilha, sem desligar nenhum dos dois owners.
O toggle `gpuIndirectSun` nasce
desligado, independente de `gpuIndirectMainView`, exigindo os mesmos materiais/transforms
bindless e tabelas publicadas. O trabalho de OMM do Opus está preservado no histórico até
`8675bc5`; esta fatia não altera bake, sidecar nem travessia de alpha.

## Contrato desta fatia

- `IndirectSun` é um segundo owner da cadeia existente. As oito views são as quatro cascatas
  vezes as metades estática/dinâmica. Cada uma tem CB, descritores e readback próprios por frame
  slot. Os recursos DEFAULT são compartilhados: gravar cadeia, consumir seus argumentos, só
  então gravar a próxima view, na mesma fila direta. Não são oito buffers de argumentos de 1M.
- A signature de sombras é criada junto à sua root signature, com o root index próprio do CSM.
  Depois de `ExecuteIndirect`, o cache de submissão CPU começa vazio: as duas constantes
  alteradas pelo command processor não podem continuar consideradas amarradas.
- A GPU usa os cinco planos do CSM, **sem near plane**, preservando o pancaking, o filtro de
  tamanho e a divisão de mobilidade. Um objeto estático em arraste pertence à metade dinâmica.
  A comparação de planos tem margem conservadora para arredondamento de float.
- O refresh do mapa estático continua decidido pelo cache existente. Em cena estática estável
  não há cadeia, draw ou cópia novos. Casters dinâmicos GPU acordam a metade dinâmica de modo
  conservador; uma cópia adicional apaga sua contribuição quando o último deixa de ser dinâmico.
- Uma recusa CPU antes da cadeia ou da gravação indireta mantém o intervalo completo na CPU.
  Só se exclui o complemento elegível depois de gravar o indireto com sucesso. Contadores GPU
  continuam diagnóstico; nunca roteiam draws ou refresh de cache.
- Memória é criada na primeira ativação, com dreno das duas filas nessa ação de editor. Desligar
  mantém a alocação para A/B; troca de cena a libera/reconstrói sob o dreno estrutural existente.
  Não há dreno nem criação de buffers dentro do passe de sombras; gravar a cadeia não aloca.
  A segunda fatia descrita abaixo substitui a lista completa pelo complemento no caminho normal.

## Observabilidade e cobertura

Contrato inicial no protocolo MCP **16**: `settings.gpuIndirectSun`, override correspondente e bloco obrigatório
`cpu.sunIndirect` (estado efetivo, cadeias, recusa, views concluídas, canários, máscara de refresh
e bytes). A captura registra o braço efetivamente ativo. Contagens/flags são u32; bytes e
acumulados são inteiros exatos até `Number.MAX_SAFE_INTEGER`.

As linhas de cascata separam draws CPU de comandos GPU da **última execução concluída de cada
view**. Os últimos não são contagem do frame corrente, especialmente com cache dormindo.

`Smile.GpuIndirectMainView` cobre planos, tamanho, ausência de near plane, mobilidade, arraste,
duas views gravadas antes da execução, bancos distintos, coleta em repouso, recusa de banco
duplicado/frame slot divergente e incompatibilidade com o par depth/late. A gravação permanece
sem alocação. `Smile.RendererIdentity` exercita cache desligado, repouso estático, nascimento de
caster dinâmico, movimento e retorno à metade estática. A borda MCP testa campos ausentes,
limites u32 e valores de bytes/acumulados acima de u32.

Três mutações temporárias, restauradas, ficaram vermelhas no WARP:

- ignorar o slot em arraste troca os conjuntos estático/dinâmico;
- acrescentar near plane elimina o caster pancaked;
- usar o mesmo banco de constantes para duas views altera a contagem estática de 1 para 2.

Ferramentas versionadas: `npm run validate:gpu-driven:phase7-sun` (Emerald; `-- --1m` inclui
a sintética no bookmark interno 1) e `compare-gpu-driven-phase7-sun.py`. OFF-A/ON/OFF-B usam cache desligado e exigem
chamadas indiretas apenas em ON. Depois há ON com cache dormindo e CSM desligado como controle
de imagem. O comparador mede contra o ruído OFF/OFF, além de exigir mudança visível sem CSM.

Por padrão, a ferramenta desliga DDGI e a política indireta **depois** de cada preset, conferindo
o estado efetivo e o manifesto. Isso isola o CSM. `--full-lighting` preserva o regime completo;
não são duas medições intercambiáveis, e os limites do comparador permanecem iguais.

O shakedown inicial da Emerald passou; o relatório `phase7-sun-2026-11-02T00-50-49-380Z`
está em `build/bin/Release/Captures/Validation/phase7-sun/`. Pixels ON: meanAbs 0,171 contra
0,208 de OFF/OFF; sem CSM: 8,837. É execução de árvore suja e não baseline de promoção.

A repetição `phase7-sun-2026-11-02T01-01-51-306Z`, no commit `2b80a3a`, **reprovou** o gate
de pixels da Emerald: ON teve 0,500% dos pixels acima de 5 contra 0,266% de OFF/OFF. Os
manifestos mostraram agendas/estado DDGI diferentes. Não afrouxei o limite nem descartei o
resultado. Na sintética os comandos e o cache passaram, mas isso não prova paridade de imagem.
O A/B de iluminação completa continua pendente.

O ensaio isolado `phase7-sun-2026-11-02T01-08-04-371Z` deu **zero diferença de pixels** em
OFF/ON/OFF e cache ligado/desligado na Emerald. Sem CSM, meanAbs 7,728 e 22,0% dos pixels
acima de 5: o controle comprova sombras visíveis. Esse ensaio ainda é shakedown de árvore suja.

O log de escala também revelou um defeito desta implementação: rótulos concatenados temporários
eram passados ao `VramTracker`, que guarda o ponteiro. Corrigido usando duas famílias de literais
estáticos e um enum de owner; não há mais parâmetro de prefixo arbitrário. O teste consulta os
treze rótulos no tracker real depois de cada Setup, para os dois owners.

Validação final de código após a correção dos rótulos: build Release completo e suíte **72/72**;
editor Debug compila e os três testes da cadeia/renderer passam nele (4/4 contando o fixture).

## Rodada limpa desta fatia

Código `7701ea6`, manifesto sem `-dirty`, RTX 3060 Ti, Release, 1300x730 nativo, TOD 16h.
Nenhum teste/build concorrente. Emerald no bookmark 0 e 1M no bookmark interno 1, iluminação
indireta desligada e readback efetivo conferido. Relatórios:

- `build/bin/Release/Captures/Validation/phase7-sun/phase7-sun-2026-11-02T01-24-50-679Z.json`
- o mesmo nome com sufixo `-compared.json`.

O comparador passou nas duas cenas, sem alterar tolerâncias. Na Emerald, meanAbs ON contra a
média OFF foi 0,00000158, com cache ligado/desligado idêntico. Em 1M foi 0,000726, contra
0,000608 de OFF/OFF; 0,000843% dos pixels passaram de 5 níveis. Desligar CSM mudou 22,0%
dos pixels na Emerald e 83,9% em 1M, comprovando sombras visíveis nos dois bookmarks.

Em todas as amostras ON sem cache: owner ativo, quatro views concluídas, recusa/canários zero
e chamadas indiretas presentes. Com cache: máscara de refresh zero, nenhuma chamada indireta
e acumulado de cadeias constante. Logs sem erro D3D12/DXGI/device removal. Os recursos de
stream em 1M somaram 45.000.960 B de conteúdo DEFAULT, 18.001.632 B de staging persistente,
20.532 B de uploads auxiliares e 1.536 B de readback — um conjunto DEFAULT, não oito.
Arredondamento de alocação continua no breakdown de VRAM, não nesses bytes de conteúdo.

É a evidência limpa do **CSM opaco isolado**, não promoção da Fase 7 nem aprovação do regime de
iluminação completa que reprovou acima. Custos do critical path e a remoção das varreduras CPU
continuam no gate da fase integrada.

## Trabalho restante — gate da fase continua aberto

A segunda fatia retira a montagem, ordenação e varredura integral adicionais do **CSM opaco**.
O laço compartilhado de `BuildDrawLists` ainda visita a cena inteira. A terceira fatia descrita
abaixo estende o complemento às sombras locais; o gate da fase integrada continua aberto. Também falta:

- geração de pass masks compartilhada entre views e avaliação do orçamento máximo de sombras;
- masked/two-sided com PSOs e política de culling corretas, preservando blend ordenado na CPU;
- fallback por motivo/top offenders e revisão dos consumidores picking/selection;
- A/B de escala e critical path com a fase integrada, incluindo memória e cache estático.

Reprojeção de receivers não foi introduzida. Qualquer adoção continua dependendo de A/B próprio.

## Segunda fatia — complemento CPU do CSM (2026-11-02)

`BuildDrawLists` resolve a elegibilidade uma vez por item sobre as linhas canônicas publicadas.
O bit transitório atende tanto o main view quanto o CSM: ligar só um dos dois eixos continua
válido. No mesmo laço já existente saem o complemento CPU e as contagens estática/dinâmica,
incluindo o objeto estático em arraste. Não foi introduzida outra varredura integral de cena.

No CSM normal, montagem/sort, consulta de dinâmicos por cascata e submissão direta recebem apenas
as exceções. O flag `FShadowDrawItem::GpuIndirect` e o ramo que visitava todos para pular os
elegíveis foram removidos. `All` continua existindo para outros consumidores (locais, chuva,
picking/caminho clássico); isto não encerra o custo CPU proporcional à cena no renderer inteiro.
O bit em `FDrawItem` aumenta seu tamanho transitório de 24 para 32 B; o complemento tem o mesmo
tipo. Não é memória GPU nem uma coluna persistente adicional.

Uma recusa CPU de `RecordView`/`GpuRecordIndirectDraws` chama `FullFallback`, que materializa
e ordena a lista completa **uma vez por frame**. Cada cascata seleciona a metade estática ou
dinâmica por busca binária; não há duplicação com uma cadeia aceita daquela view. Desligar o
toggle mantém o caminho clássico. Canários/readback GPU continuam sem decidir roteamento.
Na recusa excepcional, o tempo dessa montagem está dentro de `SubmitMs` e também de
`ShadowListsMs`; tais frames são identificados pelos contadores e não servem como amostra de
regime estável. As alocações CPU de listas continuam existindo; não é uma promessa de frame
inteiro sem alocações.

Protocolo **17**, amostra e resumo: `cpu.sunIndirect.cpuListItems`, `fullListBuilds`,
`fullListItems`, `staticCandidates`, `dynamicCandidates` (todos u32). Os três primeiros são
zerados por frame: um valor de uma execução CPU anterior não pode contaminar a rodada GPU ou
continuar aparecendo com o CSM desligado. Contagens da GPU permanecem atrasadas e separadas.

O teste do renderer lê as **quatro cascatas D16 reais**. Exige clear e geometria na baseline;
compara o depth exato CPU versus indireto e CPU versus recusa. A recusa é produzida por um
owner com capacidade de lotes zero, depois de `Prepare` aceitar a cena: nenhum comando daquela
view é gravado e a lista completa precisa voltar. Também cobre ida/volta de mobilidade, arraste,
repouso do cache, main view indireto com CSM desligado e a telemetria ao desligar as sombras.

Três regressões temporárias, restauradas, reprovaram:

- esquecer o main view ao resolver elegibilidade: draws elegíveis duplicados no G-buffer;
- montar `All` em vez do complemento: partição perdeu/duplicou caster;
- pular o draw na recusa e incrementar seu contador à mão: os números passam, mas o depth real
  reprova com `CSM refusal lost actual shadow geometry`.

Dois defeitos do aparelho novo foram corrigidos antes da evidência: assumir depth de 32 bits
quando o CSM é D16 (causou leitura fora do readback), e uma resposta simulada ainda no protocolo
16. O teste também acusou a falta de reset por frame dos contadores de lista completa.

Na primeira suíte completa desta fatia, 71 testes passaram e o OMM expirou durante um salto
de quase 15 minutos em uma preparação de alpha. O timeout e o código OMM foram preservados;
a repetição passou **72/72**, com o mesmo bake em 44,6 s. Build completo Release e editor Debug
compilam; os três testes afetados de renderer/cadeia passaram em Debug (4/4 com o fixture).

### Evidência limpa da segunda fatia

Implementação `ce69c26`, aparelho reforçado em `b787f83`. Capturas registram **`b787f83` sem
`-dirty`**, RTX 3060 Ti, 1300x730, TOD 16h, CSM isolado e sem builds/testes concorrentes.
Relatório em `build/bin/Release/Captures/Validation/phase7-sun/phase7-sun-2026-11-02T15-09-16-603Z.json`
e comparação no mesmo nome com `-compared.json`. O editor encerrou normalmente ao terminar.

- Emerald: clássico com 2.479 casters; indireto com **1.016 exceções CPU + 1.463 candidatos GPU**.
- 1M interna: clássico com 1.000.000 casters; indireto com **250.000 CPU + 750.000 GPU**.
- Em cada amostra ON: soma igual ao clássico, `fullListBuilds == fullListItems == 0`, quatro
  views válidas e canários/recusas zero. OFF constrói a lista completa uma vez por frame.
- Com cache estático: máscara de refresh zero, nenhuma chamada indireta e acumulado de cadeias
  constante. Não se conclui isso apenas de draws zero.
- Pixels aprovados com as tolerâncias anteriores: meanAbs ON/média OFF de 0,000000351 na
  Emerald e 0,000770 em 1M. O controle sem CSM mudou respectivamente 22,0% e 83,9% dos pixels.
  Logs sem erro D3D12/DXGI/device removal.

Medianas CPU, em ms, OFF-A -> ON -> OFF-B:

- `shadowLists`: Emerald **0,113 -> 0,032 -> 0,127**; 1M **39,151 -> 11,943 -> 38,517**.
- `submit` (todos os passes instrumentados): 1M **49,643 -> 12,173 -> 50,071**.
- A preparação comum `buildDrawLists` não ficou gratuita: 1M **151,700 -> 157,173 -> 152,357**.
  A partição foi deslocada para esse laço, e esse aumento faz parte do custo da solução.

O A/B compara CPU clássica com o CSM indireto já incluindo as duas fatias; **não** é um bisect
que atribui todo ganho a `ce69c26`. Os tempos GPU também não são apresentados como ganho geral:
na Emerald `Frame (GPU)` foi **16,150 -> 16,765 -> 16,426 ms**; em 1M foi
**67,980 -> 66,591 -> 69,295 ms**, com p95 **72,896 -> 73,691 -> 72,023 ms**. Há custo adicional
no caso pequeno e a cauda de 1M não melhorou. A fatia permanece opt-in; isso não fecha o gate
de critical path da fase nem o A/B de iluminação completa. O próximo consumidor são as sombras
locais, implementado na terceira fatia abaixo.

## Terceira fatia — opacos nas sombras locais (2026-11-02)

`gpuIndirectLocal` é independente dos toggles do main view e CSM, desligado por padrão. O
primeiro uso aloca sob dreno de editor; desligar conserva recursos para A/B. Resize estrutural
reconstrói sob o dreno já existente. Não há novo dreno nem criação de buffers dentro do passe.

`IndirectLocal` reaproveita a cadeia e tem **39 views físicas**: nove slices de spot (oito ativos
e um de transição) e trinta faces de point (quatro cubos ativos e um de transição). A chave é o
slice/cubo persistente, não a posição do job no ranking. DEFAULT é um conjunto só, consumido antes
da próxima view na fila direta; CB/descritores/readback são por view/frame slot. Os rótulos de
memória usam outra família de literais estáticos, `GpuLocal...`.

O cache de slots, histerese, orçamento e fade-out não foram alterados. Aqui não há cache estático
de depth como no CSM: todo job produzido continua redesenhado, inclusive quem está saindo em
fade. Point mantém seis faces e o near de perspectiva. CULL_NONE, depth clip, slope bias e PSOs
existentes foram preservados; a command signature é criada junto à root signature local.

A GPU usa esfera AABB/luz e **seis planos**, incluindo near. Esfera desligada é um flag separado:
raio zero não desliga o filtro. A margem considera tanto a aritmética da distância quanto a perda
ao converter min/max em centro/extensão. Um teste com caixa em X=100.000.000 contém a luz mas a
primeira fórmula a rejeitava; ficou vermelho antes do ajuste. Sem isso, erro de arredondamento
maior que um raio pequeno virava falso culling.

`ShadowCpuFallback` é compartilhado pelos dois passes de sombra, produzido no laço comum.
O caminho local normal só monta/ordena as exceções e só as percorre na broad phase por luz.
Uma recusa CPU materializa a lista completa uma vez por frame; sua broad phase fica em scratch
separado, uma vez por luz, para não contaminar as faces seguintes que aceitem o indireto.
O cache de bind começa vazio após `ExecuteIndirect`. Readback/canários continuam diagnóstico.

Protocolo **18**: toggle/manifesto `gpuIndirectLocal`, bloco obrigatório `cpu.localIndirect`
(jobs, views gravadas no frame, views com último resultado concluído, motivo/canários,
complemento/lista completa/candidatos e memória). Sem jobs o frame reporta `active:false`, mesmo
com o toggle pronto. `validViews` retém resultados de views que já rodaram; não é o número de
luzes ativas. O override `restirDI:false` é aplicado depois do preset, para validar a direta
raster que consome esses mapas, sem confundir com shadow rays de RT.

Cobertura do renderer: fixture privada com um spot e um point, baseline D32 com geometria e
clear, comparação exata CPU/indireto dos dois recursos, sete views, luz em movimento, recusa
de capacidade e retorno à CPU uma vez, e zero novos jobs/cadeias com `castShadows:false`.
O teste recusou inicialmente a fixture fora da influência da câmera; ela foi posicionada para
de fato produzir ambos os tipos de job, sem aceitar zero trabalho como prova.

Negativos temporários, restaurados:

- esfera removida: candidato fora da esfera vira comando;
- near local omitido: candidato atrás da luz vira comando;
- todos os bancos locais compartilhados: falta a contabilidade independente de sete views;
- **só CBs compartilhados, com contadores preservados:** `spot/cube indirect depth differs from
  classic geometry` — a prova depende do depth real, não só de números de comandos.

O WARP também usa o banco físico final 38 e cobre raio zero, AABB com centro fora do raio mas
interseção válida, e origem grande. A borda MCP testa todos os campos novos ausentes, limites
u32 e bytes/acumulados exatos acima de u32.

Ferramentas: `npm run validate:gpu-driven:phase7-local` (`-- --1m` acrescenta 1M) e
`compare-gpu-driven-phase7-local.py`. Copiam o bundle sintético para `build/Tests/LocalShadowValidation`,
criam sidecars de luz com o loader de produção e não editam assets do usuário. OFF/ON/OFF usa o
mesmo processo. O controle negativo abre uma cópia idêntica com `castShadows:false`, mantendo
direta raster, CSM desligado, GI desligada, TOD e bookmark fixos. Logs são exigidos e auditados
nos dois processos. O shakedown de 10k aprovou pixels/controle; a evidência limpa vem abaixo.

Validação de código final, incluindo a margem em origem grande: build Release completo e
**72/72**; editor Debug compila e renderer/WARP/classify passam nele (4/4 com o fixture).

### Evidência limpa das locais

Código/capturas **`6aed10c` sem `-dirty`**, RTX 3060 Ti, 1300x730, TOD 22h, bookmark interno,
direta raster, CSM e indireto desligados. Sem builds/testes concorrentes. Relatórios:

- `build/bin/Release/Captures/Validation/phase7-local/phase7-local-2026-11-02T16-52-36-623Z.json`
- o mesmo nome com sufixo `-compared.json`.

OFF-A -> ON -> OFF-B, com um spot e um point: sete views por frame, resultado concluído de
sete views, canários/recusas zero. Em 10k, a partição foi **2.500 CPU + 7.500 GPU**; em 1M,
**250.000 CPU + 750.000 GPU**. ON não construiu lista completa; OFF construiu uma por frame.
No controle `castShadows:false`, nenhum job/cadeia novo foi gravado e `active` foi falso.

Pixels passaram nos limites anteriores: diferença zero em 10k; em 1M meanAbs ON/média OFF de
0,00001194, erro máximo de 2 níveis e nenhum pixel acima de 5. O controle sem sombras mudou
9,82% dos pixels em 10k e 10,59% em 1M, confirmando o consumo dos mapas locais na direta raster.
Os logs exigidos dos dois processos não tiveram erro D3D12/DXGI/device removal; ambos encerraram
normalmente. Em 1M o owner usa 45.000.960 B DEFAULT de conteúdo, 18.001.632 B de staging,
99.892 B de uploads auxiliares e 7.488 B de readback; o número de views não multiplica os args.

Medianas em ms, OFF-A -> ON -> OFF-B:

- montagem CPU de sombras: 10k **0,217 -> 0,037 -> 0,224**; 1M **38,648 -> 10,939 -> 36,240**;
- submit CPU instrumentado em 1M: **29,177 -> 8,741 -> 28,612**;
- preparação comum CPU em 1M: **144,373 -> 147,869 -> 142,616**;
- escopo GPU local: 10k **0,296 -> 0,526 -> 0,297**; 1M **0,852 -> 12,942 -> 0,825**;
- `Frame (GPU)` em 1M: mediana **56,458 -> 48,752 -> 63,000**, p95
  **80,411 -> 97,209 -> 71,026**. Em 10k a mediana subiu **2,316 -> 2,558 -> 2,325**.

**Correção funcional e redução de CPU aprovadas; promoção de custo não aprovada.** Repetir a
cadeia sobre todos os candidatos por view ficou caro na GPU, e a cauda não melhorou. O caso
medido tem só sete views, não o orçamento de 39. Continua opt-in: pass masks/broad phase GPU
compartilhada entre views, masked/two-sided, orçamento máximo e o gate integrado permanecem
abertos. A mediana de frame menor não apaga o aumento do escopo local nem do p95.

A tentativa anterior `phase7-local-2026-11-02T16-45-20-885Z.json` foi interrompida e ficou
`passed:false`. O Windows confirmou suspensão automática de 13:04 a 13:45 (São Paulo); o usuário
também a confirmou. A repetição usou `SetThreadExecutionState` só durante o processo, restaurando
o estado em `finally`, sem alterar o plano de energia. O mesmo método está versionado em
`Tools/SmileMCP/scripts/validate-phase7-awake.ps1 -Pass local -Scale1M` para próximas rodadas.

### Broad phase compartilhada dos points

Fatia seguinte, ainda opt-in e sem promover o gate: as seis faces de cada point compartilham
uma lista compactada na GPU por esfera. Expand e teste da esfera rodam uma vez por luz; a
compactação descarta somente a sentinela de rejeição espacial. Sentinelas inválidas continuam
canários, e qualquer falha do expand invalida todas as faces que compartilham a fonte.

Cada face lê a lista compacta imutável e escreve sua própria saída de culling. Não há cópia da
lista inteira entre faces, nem readback de contagem. Um passo de GPU prepara quatro CBs DEFAULT
(classify, scatter, finalização e cull) e os argumentos de `DispatchIndirect` a partir da mesma
contagem. O frustum de seis planos e seu near continuam independentes por face. Os spots mantêm
o caminho anterior nesta fatia.

O cache guarda só a luz consecutiva, é invalidado por Prepare/Release e por uma view sem esse
modo, e compara esfera além da chave. DEFAULT e CBs temporários são compartilhados sequencialmente
na fila direta; templates UPLOAD e descritores permanecem separados por view/frame slot. As
capacidades das regiões continuam derivadas da associação estável das linhas publicadas, não
da visibilidade ou da contagem compactada. Nenhuma alocação ou recusa nova ocorre após a porta.

A compactação reserva posições e soma rejeições por wave, sem um atomic global por objeto.
Tem dois acumuladores (retidos/rejeitados), zerados por luz. Sua soma é conferida
contra o número original de candidatos, além da âncora do expand. A finalização de cada face
recebe uma âncora compactada e preserva a supressão de DrawCounts sob canário. Os contadores
expand/classify das faces compactadas passam a descrever a lista compacta, não a cena inteira;
`Stats().Outputs` continua sendo o tamanho original preparado na CPU. `SphereCompactions` e
`SharedSphereViews` são acumulados do owner, disponíveis aos testes, sem alteração do protocolo.

O WARP confere multiconjuntos exatos, faces opostas, esfera alterada com a mesma chave, raio zero,
origem grande, canário do produtor e reset entre frames, além de ausência de alocação no Record.
Com 137 candidatos e cinco sobreviventes da esfera, pipeline statistics da segunda face exige
**194 CSInvocations**: três grupos de 64 (cull/classify/scatter), um prepare e um finalize. Isso
distingue processamento compacto de relançar a cena inteira com early-out. O renderer compara
os mapas D32 reais contra CPU, incluindo movimento e fallback forçado.

Oito mutações temporárias foram restauradas após reprovar: refazer a compactação em toda face,
ler a saída mutada da face anterior, relançar compute pelo tamanho da cena inteira, deixar o CB
do classify ou do scatter com o tamanho original, e omitir o reset dos acumuladores da
compactação. O negativo de dispatch completo preserva os pixels, mas dá **578**, em vez de
194, invocações; o de refazer a broad phase dá **770**. Assim o teste cobre custo estrutural,
além da equivalência dos argumentos. Os dois negativos da reserva por wave removem o prefixo
entre lanes e incluem as lanes de cauda; o teste também exige 137 retidos quando a esfera larga
abrange todos os candidatos, atravessando várias waves e um último grupo parcial.

Build Release completo, suíte **72/72**; editor Debug compila e os quatro testes afetados
(incluindo fixture) passam nele. A medição de custo desta fatia é registrada abaixo após o A/B;
essas provas de correção e de invocações não promovem, sozinhas, o gate de performance.

### Medição da broad phase compartilhada

Baseline limpo **`f79ed64`**, mesma RTX 3060 Ti e metodologia raster local isolada em 1300x730,
sem builds/testes concorrentes. Relatório de 2026-11-02:
`build/bin/Release/Captures/Validation/phase7-local/phase7-local-2026-11-02T23-47-56-233Z.json`
e seu `-compared.json`. A execução terminou e fechou seus editores normalmente, com proteção
temporária contra suspensão restaurada em finally. Durante a rodada foi conferido um único
SmileEditor, sem outro editor concorrente.

As sete views passaram, com canários/recusas zero, partição 2.500/7.500 em 10k e 250.000/750.000
em 1M, sem lista completa no braço ON. A cópia sem sombras não produziu jobs/cadeias. Logs dos
dois processos de cada escala foram exigidos e auditados sem erro de D3D12/DXGI/device removal.
Pixels idênticos em 10k; em 1M meanAbs ON/média OFF **0,00001159**, máximo **1** e nenhum pixel
acima de cinco níveis. O controle sem sombras alterou 9,82%/10,59% dos pixels, respectivamente.

Medianas em ms, OFF-A -> ON -> OFF-B:

- montagem CPU das sombras: 10k **0,213 -> 0,048 -> 0,281**; 1M **35,912 -> 9,982 -> 34,376**;
- submit CPU em 1M: **28,385 -> 8,402 -> 29,031**;
- preparação comum CPU em 1M: **146,899 -> 155,479 -> 150,374**;
- escopo GPU local: 10k **0,298 -> 0,508 -> 0,301**; 1M **0,971 -> 7,175 -> 1,068**;
- frame GPU em 1M: mediana **67,589 -> 60,689 -> 69,283**, p95
  **71,359 -> 81,311 -> 76,275**. Em 10k: mediana **2,322 -> 2,531 -> 2,331**.

A mediana local ON anterior era 12,942 ms; agora é 7,175 ms. Isso é comparação entre rodadas,
não A/B isolando só a compactação; a prova estrutural isolada é a contagem de invocações acima.
A variabilidade da nova amostra de 1M também é grande (GPU local ON entre 2,513 e 11,498 ms).
Não promover custo: o escopo local ainda custa mais que o clássico e o p95 do frame ainda piora.
O toggle continua desligado por default. Compactação dos spots, compartilhamento do CSM, masked/two-sided e
orçamento máximo de views seguem pendentes.

Owner local em 1M: **49.502.020 B** DEFAULT de conteúdo, **18.001.632 B** staging,
**119.860 B** uploads auxiliares e **7.488 B** readback. A diferença DEFAULT para a rodada anterior
é 4.501.060 B: uma lista de slots compartilhada e controles/CBs pequenos, sem multiplicar args
por seis faces. Essas contas são conteúdo; o alinhamento real das alocações permanece no tracker.

### Compactação dos spots

Fatia seguinte: o spot passa pelo mesmo armazenamento de compactação, sem recurso ou descritor
adicional. Como tem uma view só, o primeiro culling aplica esfera **e os seis planos**, incluindo
near, antes de compactar. O passo seguinte copia apenas os slots compactados; classify/scatter
não percorrem a cena inteira nem recebem as rejeições espaciais do spot. Dispatch e âncoras
continuam dimensionados pela GPU; capacidades estáveis e fallback CPU permanecem iguais.

`CompactSingleView` é contrato explícito e recusa sem gravação se não houver fonte de
compactação habilitada. Fonte filtrada por planos não entra no cache compartilhável. Um spot
sempre reavalia os próprios planos, e um point posterior não pode herdar a fonte de um spot,
mesmo com chave e esfera iguais. No renderer as chaves físicas são disjuntas: cubes primeiro,
spots depois. O point continua compartilhando só a esfera entre suas faces.

O WARP fixa três casters literais tanto no caminho anterior quanto no spot compacto: cinco
sobrevivem à esfera, mas só quatro slots (três comandos e um masked) chegam ao classify após
o near. Cobre o último slot de spot, dois cones opostos, spot->point e point->spot com chave
igual, recusa de fonte ausente e canário atrás do near que deve suprimir todo o count buffer.
O teste de renderer exige duas compactações e sete views em um frame com spot+point, além de
zero rejeições de frustum no classify do spot e mapas D32 reais idênticos à CPU, inclusive
depois de mover as luzes e de forçar fallback.

Sete regressões temporárias ficaram vermelhas e foram restauradas: spot não conectado no
renderer; spot compactando só esfera; planos omitidos antes da compactação; spot reutilizando
fonte de point; point reutilizando fonte de spot; copy-only escapando para faces do point; e
single-view aceito sem fonte habilitada. As duas primeiras são verificadas pelo renderer real;
as demais confrontam a leitura GPU e/ou a recusa sem efeito com os casos WARP. As transições
cruzadas testam cada proteção do cache separadamente, não só a queda das duas ao mesmo tempo.

Build Release completo e suíte **72/72**; editor Debug compila e os quatro testes afetados
(com fixture) passam. O protocolo continua 18 e a memória do owner não muda nesta fatia. A
promoção de custo permanece aberta até a rodada de medição abaixo.

### Evidência do spot compacto

Baseline limpo **`b668f72`**, RTX 3060 Ti, 1300x730 e o mesmo perfil raster local isolado.
Relatório `build/bin/Release/Captures/Validation/phase7-local/phase7-local-2026-11-03T00-11-15-487Z.json`
e seu `-compared.json` (rodada de 02/11 em São Paulo; nome do arquivo em UTC). Nenhum build ou
teste concorrente, zero editores antes, um editor conferido durante a execução e zero depois.
Proteção temporária contra suspensão restaurada; logs dos processos exigidos e sem erros de
D3D12/DXGI/device removal.

As sete views fecharam com canários/recusas zero. As partições continuam 2.500/7.500 e
250.000/750.000, sem lista completa ON. O controle sem sombras não emitiu jobs. Pixels idênticos
em 10k; em 1M meanAbs ON/média OFF **0,00000878**, máximo **1**, nenhum pixel acima de cinco
níveis. OFF/OFF teve meanAbs 0,00000983 e máximo 2. O controle sem sombras alterou 9,82%/10,59%
dos pixels: os mapas continuam sendo consumidos pela direta raster.

Medianas em ms, OFF-A -> ON -> OFF-B:

- montagem CPU das sombras: 10k **0,198 -> 0,031 -> 0,202**; 1M **33,754 -> 9,411 -> 32,963**;
- submit CPU em 1M: **27,570 -> 7,075 -> 27,153**;
- preparação comum CPU em 1M: **139,813 -> 143,402 -> 139,617**;
- escopo GPU local: 10k **0,292 -> 0,512 -> 0,293**; 1M **0,395 -> 1,678 -> 1,294**;
- frame GPU em 1M: mediana **19,030 -> 32,324 -> 71,414**, p95
  **77,733 -> 76,378 -> 76,921**. Em 10k: mediana **2,314 -> 2,544 -> 2,319**.

**Gate de custo não promovido.** O OFF/OFF de 1M oscila de 19 a 71 ms na mediana do frame;
não há base estável para atribuir ganho de tempo à compactação dos spots ou comparar sua
mediana com a rodada anterior. O escopo local ON também variou de 1,069 a 8,919 ms (p95 8,441).
Em 10k o overhead GPU continua acima do clássico. A redução das listas CPU confirma o braço
indireto existente, não isola o efeito desta fatia. Não foi repetida a rodada até obter um
resultado favorável.

Memória idêntica à fatia anterior: **49.502.020 B** DEFAULT de conteúdo, **18.001.632 B** staging,
**119.860 B** uploads auxiliares e **7.488 B** readback em 1M. O toggle continua opt-in. Próximos
blocos: compartilhamento do CSM, masked/two-sided, fallback por motivo e orçamento máximo de
views, além de medição estável para fechar o gate de custo.

### Expansão compartilhada e compactação do CSM

As views CSM ativas compartilham uma expansão imutável por `Prepare`. A primeira view grava
expand e guarda os slots brutos e seus contadores; as seguintes leem a mesma fonte. Cada view
aplica os próprios cinco planos **sem near**, mobilidade/slot em arraste e tamanho antes de
compactar. Classify/scatter e suas âncoras usam só a lista compacta, com dispatch dimensionado
na GPU. Os testes mantêm uma API sem compactação como braço de referência.

O culling e a compactação continuam percorrendo os candidatos por view; esta fatia compartilha
a expansão, e ainda não calcula pass masks globais para todas as cascatas numa passagem.
O cache existente decide quais views atualizam. Em repouso não há expansão, compactação ou
draw novos. Uma recusa CPU anterior à gravação continua materializando o fallback completo
uma vez por frame, sem usar readback para decidir draw.

O owner Sun ganha duas listas DEFAULT por capacidade (fonte bruta e scratch compactado),
controles/CBs de 1.060 B e cinco descritores adicionais por banco. Conteúdo adicional:
**8 B por slot + 1.060 B**; args/counts continuam únicos, compartilhados sequencialmente na fila
direta. A fonte bruta recebe uma cópia por frame ativo; cada view lê sua SRV, sem copiar N slots
entre cascatas. Nomes do tracker têm lifetime estático e Release/Prepare invalidam a fonte.
Local/main não ganham buffers nem descritores adicionais nesta fatia.

Raw expand canaries ficam guardados junto à fonte e invalidam todas as views consumidoras.
Compactação descarta só as políticas de frustum, mobilidade e tamanho, preservando sentinelas
inválidas. Os contadores expand/classify das views compactadas descrevem seus sobreviventes;
`Stats().Outputs` continua sendo o total bruto preparado na CPU. `SunSourceExpansions` e
`SunViewsCompacted` são acumulados do owner usados nos testes, sem mudança do protocolo 18.

O WARP confronta slots/argumentos como multiconjuntos e exige um caster estático pancaked e
dois dinâmicos (incluindo o estático em arraste), com 137 candidatos em dois pools. A segunda
view executa **578 CSInvocations**: dois dispatches de 192 (cull/compact), três de 64
(copy/classify/scatter), prepare e finalize. Reexpandir essa view gera **770** e reprova.
Há cobertura da primeira view por telemetria e readback do count buffer, mudança de candidatos
entre frames, canário compartilhado, footprint e recusa de um sexto plano/mobilidade ausente.
O renderer exige uma expansão para quatro views estáticas, zero rejeições espaciais no classify
e depth D16 real idêntico à CPU; mantém os casos de fallback, cache, arraste e movimento.

Nove negativos temporários foram restaurados após reprovar: renderer sem o modo novo; expansão
repetida por view; SRV apontando à lista compacta em vez da fonte bruta; fonte reaproveitada de
outro frame; mobilidade ou tamanho não removidos antes do classify; contadores da fonte
substituídos por zeros; sexto plano aceito; mobilidade não especificada aceita. O caso de fonte
velha reprova também após mudar a membresia, mesmo que o objeto ocultado já estivesse fora do
frustum: a âncora do novo frame deixa de bater com a expansão anterior.

A ferramenta de validação do CSM exige logs não vazios e registra a auditoria. O perfil
isolado também força `restirDI:false` e confere o readback/manifesto, como a ferramenta local,
para medir a direta raster junto a GI desligada. A comparação com rodadas antigas deve
considerar essa mudança de isolamento.

Build Release completo e suíte **72/72**; editor Debug compila e os quatro testes afetados
(incluindo fixture) passam. Node valida a sintaxe da ferramenta de captura. O modo continua
opt-in; a medição de custo desta fatia é registrada abaixo, separada da prova funcional.

### Evidência do CSM com expansão compartilhada

Baseline limpo **`26a541b`**, RTX 3060 Ti, 1300x730, TOD 16h, GI e ReSTIR DI desligados.
Relatório `build/bin/Release/Captures/Validation/phase7-sun/phase7-sun-2026-11-03T02-20-05-471Z.json`
e seu `-compared.json`. Rodada de 02/11 em São Paulo (23:16–23:20), sem builds/testes concorrentes.
Zero editores antes/depois; um editor conferido durante. A espera anterior ao lançamento não
entrou na medição: o próprio relatório começou em 02:16:58 UTC e terminou em 02:20:05 UTC.
Logs exigidos: 285 linhas na Emerald e 213 em 1M, sem erros D3D12/DXGI/device removal. Proteção
temporária contra suspensão restaurada ao fim.

As quatro views estáticas tiveram canários/recusas zero. Partições: Emerald **1.016 CPU +
1.463 GPU**; sintética **250.000 CPU + 750.000 GPU**. ON não construiu lista completa. Com cache
em repouso as cadeias pararam de avançar, sem novas chamadas indiretas nem refresh estático.
Desligar CSM mudou 22,00%/83,93% dos pixels: o controle confirma o consumo efetivo dos mapas.

Paridade dentro dos limites existentes:

- Emerald: meanAbs ON/média OFF **0,00000597**, máximo **1**, nenhum pixel acima de cinco
  níveis. Cache/sem cache: diferença zero.
- 1M: meanAbs ON/média OFF **0,00067878**, máximo **6**, um pixel acima de cinco níveis;
  OFF/OFF teve meanAbs **0,00090868**, máximo **9**, dez pixels acima de cinco.
- Cache/sem cache em 1M: meanAbs **0,00129013**, máximo **25**, 24 pixels acima de cinco níveis.
  O teste de renderer compara os mapas D16 diretamente e exige igualdade exata; a captura
  final colorida usa os limites de ruído registrados, sem alegar igualdade bit a bit.

Medianas em ms, OFF-A -> ON -> OFF-B:

- listas CPU de sombras: Emerald **0,128 -> 0,026 -> 0,127**; 1M **37,073 -> 10,377 -> 36,702**;
- submit CPU em 1M: **45,316 -> 10,665 -> 45,453**;
- preparação comum CPU em 1M: **136,030 -> 140,760 -> 134,629**;
- GPU CSM: Emerald **4,669 -> 4,844 -> 4,692**; 1M **45,826 -> 45,004 -> 41,574**;
- frame GPU em 1M: mediana **71,640 -> 69,408 -> 65,549**, p95
  **97,741 -> 71,549 -> 99,370**. Emerald: mediana **11,990 -> 12,347 -> 12,209**, p95
  **12,422 -> 12,642 -> 12,412**.

Cache em repouso: mediana GPU CSM **0 ms** nas duas cenas; p95 **0,001024/0,000256 ms**.
O preparo CPU do complemento ainda ocorre: em 1M marcou **10,734 ms** mesmo com cache dormindo.

**Correção e preservação do cache aprovadas; fase não promovida.** O p95 de 1M melhorou nesta
rodada junto à redução de CPU, mas o tempo do passe GPU permanece próximo do clássico e Emerald
tem overhead de cerca de 0,15–0,18 ms no CSM. A rodada não isola a expansão compartilhada contra
a implementação indireta anterior e mudou o isolamento de ReSTIR DI; não atribuir todo ganho
a esta fatia. Masked/two-sided, fallback por motivo, pass masks globais e orçamento máximo de
views continuam pendentes. O toggle permanece desligado por default.

Owner Sun em 1M: **54.002.020 B** DEFAULT de conteúdo, **18.001.632 B** staging,
**24.628 B** uploads auxiliares e **1.536 B** readback. O custo extra de conteúdo é
**9.001.060 B** sobre o owner anterior, em vez de oito cópias dos argumentos. O custo real com
alinhamento continua no tracker de VRAM.

## Masked e two-sided nos streams de sombras — 2026-11-03

CSM e spot/point agora aceitam as três classes raster. Cada owner declara uma máscara de
classes: o default continua `OpaqueOneSided` para o main view; Sun/Local usam também
`OpaqueTwoSided` e `Masked`. `Blend` e classes desconhecidas nunca entram. O layout inclui a
política em sua chave de versão; capacidades, classify, scatter e complemento CPU usam a
mesma política sobre as linhas publicadas. Nenhum formato de material/malha nem descriptor
bank aumenta nesta fatia, e os buffers de argumentos continuam compartilhados entre views.

As duas classes opacas usam a PSO sem pixel shader. A masked usa a PSO existente de alpha-clip,
com o material recebido pela command signature. Ambas preservam `CULL_NONE`, política dos
casters de sombras. Nessa fatia o main view ainda mantinha masked/two-sided no complemento CPU;
a continuação abaixo registra sua migração.

`GpuRecordIndirectBatches` valida o conjunto completo de classes, PSOs e views de pools antes
da primeira chamada. PSO ausente, classe duplicada/Blend ou consumidor faltante recusam tudo;
o chamador pode então desenhar a lista CPU completa sem duplicar um lote já gravado. O owner
também exige signatures consumidoras para toda classe elegível antes da cadeia compute.
Depois dos indiretos, o cache do fallback continua nascendo vazio para reamarrar as duas root
constants que `ExecuteIndirect` reseta.

Cobertura adicionada:

- WARP do owner: quatro opacos, dois two-sided e um masked em dois pools, confronto de todos
  os argumentos/contadores; troca isolada de máscara refaz layout e capacidades; Blend fica
  recusado; consumidor faltante reprova antes da gravação.
- WARP gráfico: conjunto completo desenha as 40 primitivas e tags esperadas; falta da última
  PSO/classe, duplicação ou Blend desenham zero primitivas e zero tags sobre argumentos válidos.
  O negativo de validação dentro do laço zera o contador de chamadas, mas ainda desenha 40
  primitivas: é a execução que reprova a gravação parcial.
- Renderer na 3060 Ti: mapas D16 do CSM e D32 de spot/cube iguais ao clássico. Além da sintética,
  fixture privado usa cards, textura RGBA com metade transparente e OMM válido, luz de spot
  pela frente e point pelo verso. Desligar alpha-test muda os três mapas; restaurar recompõe
  os recortes; esconder o card Blend não muda nenhum mapa. Há três candidatos e zero itens no
  complemento CPU. Cache, mobilidade e fallback por recusa continuam cobertos.

Nove negativos temporários, restaurados: PSO masked trocada pela opaca no CSM e nas locais;
complemento CPU antigo; máscara ausente da chave de layout; consumidor omitido aceito pelo
owner; conjunto incompleto aceito pela gravação; validação tardia com draw parcial; máscara
ignorada no classify e no scatter. Cada um reprovou pelo motivo esperado.

Um defeito do fixture apareceu antes do A/B: reconstruir RT sem renovar bindings dos seus
consumidores derrubava o device ainda no clássico. O fixture agora executa o setup de GI após
o rebuild, como o caminho de produção. O teste não altera o baker nem a implementação de OMM.

Build Release completo e suíte **72/72**; editor Debug compila e os cinco testes afetados passam
(6/6 incluindo o fixture). `git diff --check` limpo. As nove mutações foram restauradas antes
dessas verificações.

A medição limpa desta fatia fica registrada separadamente abaixo. Esta cobertura não promove
a fase: masked/two-sided no main view, pass masks globais, motivos de fallback e orçamento de
views ainda precisam das próximas fatias.

### Evidência limpa das três classes nos streams de sombras

Código **`aef1cde`**, todos os manifestos sem `-dirty`, RTX 3060 Ti, Release, 1300x730 nativo,
iluminação indireta e ReSTIR DI desligados. Sem build/teste concorrente. Zero editores antes
e depois, um conferido durante cada rodada; proteção contra suspensão restaurada. Relatórios
e respectivos `-compared.json`:

- CSM: `build/bin/Release/Captures/Validation/phase7-sun/phase7-sun-2026-11-03T03-11-26-158Z.json`;
  Emerald e sintética de 1M, TOD 16h, 00:08–00:11 em São Paulo. Logs de 286/213 linhas, zero erros.
- Locais: `build/bin/Release/Captures/Validation/phase7-local/phase7-local-2026-11-03T03-14-49-771Z.json`;
  fixtures privados de 10k/1M com um spot e um point, TOD 22h, 00:12–00:14. Logs de 213/213/214/212
  linhas nos processos com/sem sombras, zero erros.

Todos os braços ON têm canários/recusas zero, nenhuma lista CPU completa e **zero itens no
complemento CPU**: CSM migra 2.479/1.000.000 candidatos; locais 10.000/1.000.000. As quatro
views estáticas do CSM e as sete locais fecham. Em repouso o cache CSM não avança cadeias nem
grava chamadas novas, com mediana GPU de zero. `castShadows:false` deixa zero jobs locais.

Pixels dentro dos limites existentes:

- CSM Emerald: meanAbs ON/média OFF **0,00000632**, máximo **1**, nenhum pixel acima de cinco
  níveis. Em 1M: **0,00081261**, máximo **7**, seis pixels acima de cinco contra quatorze no
  OFF/OFF. Sem CSM mudam **22,00%/83,93%** dos pixels.
- Locais 10k: diferença exata zero. Em 1M: meanAbs **0,00001001**, máximo **2**, nenhum pixel
  acima de cinco; OFF/OFF máximo 1. Sem sombras locais mudam **9,82%/10,59%** dos pixels.

Medianas em ms, OFF-A -> ON -> OFF-B:

- CSM, lista CPU: Emerald **0,113 -> 0,0001 -> 0,102**; 1M **37,766 -> 0,0003 -> 46,195**.
- CSM, submit CPU em 1M: **47,518 -> 5,064 -> 48,065**. A preparação comum ainda custa
  **147,830 -> 147,314 -> 151,208**: o laço geral da cena continua na CPU.
- GPU CSM: Emerald **4,754 -> 4,841 -> 4,757**; 1M **40,997 -> 42,376 -> 44,619**.
- Frame GPU em 1M com CSM: mediana **64,263 -> 64,466 -> 69,816**; p95
  **97,197 -> 71,482 -> 96,989**.
- Locais, lista CPU: 10k **0,197 -> 0,0001 -> 0,202**; 1M **32,766 -> 0,0002 -> 32,950**.
- Locais, submit CPU em 1M: **26,963 -> 4,738 -> 26,973**; preparo comum
  **138,664 -> 138,960 -> 140,191**.
- GPU local: 10k **0,304 -> 0,508 -> 0,308**; 1M **1,234 -> 6,929 -> 1,400**.
- Frame GPU em 1M com locais: mediana **67,560 -> 56,268 -> 74,682**; p95
  **88,979 -> 57,259 -> 87,629**. Em 10k a mediana sobe **2,317 -> 2,528 -> 2,332**.

**Correção aprovada; gate de custo não promovido.** A CPU deixa de preparar o complemento
dessas sombras, mas o custo GPU local em 1M aumenta cerca de 5,5 ms nesta rodada e em 10k
também há overhead. O frame completo oscila entre os braços OFF; não atribuir ganho global
à máscara de classes nem esconder o escopo local sob o p95 do frame. As rodadas comparam o
clássico com a implementação atual, não isolam esta fatia contra o indireto anterior.

Memória nominal em 1M permanece igual: Sun **54.002.020 B** DEFAULT, **18.001.632 B** staging,
**24.628 B** uploads auxiliares, **1.536 B** readback; Local **49.502.020 B** DEFAULT,
**18.001.632 B** staging, **119.860 B** uploads auxiliares, **7.488 B** readback. O custo com
alinhamento continua no tracker de VRAM. Os toggles permanecem desligados por default.

## Três classes raster no main view — 2026-11-03

O owner principal agora usa a mesma máscara raster das sombras. O prepass preserva seus
escopos: `OpaqueOneSided` vai à família cull-back; `OpaqueTwoSided` e `Masked` vão à família
cull-none com PS de material (o alpha-clip só roda quando a linha pede). Há variantes tanto
depth-only quanto depth-normal. O G-buffer usa cull-back para a primeira classe e a família
two-sided existente para as outras duas, incluindo seu depth compare original. Nenhum corpo
de shader, formato de tabela, signature ou buffer novo foi criado.

`FPipelineState::IndirectBatches` é a única seleção das PSOs para a validação e os draws.
O frame confere as duas famílias consumidoras antes do `BuildDrawLists`: uma recusa mantém
as listas CPU completas, publica `RecordRefused`/detalhe e grava log. Só então pode dispensar
os objetos elegíveis na lista de visibilidade CPU. Os draws também validam seus subconjuntos
antes da primeira chamada; os caches CPU seguintes continuam vazios após o reset das root
constants do indireto.

A cadeia late do HZB agora declara os três consumidores. Seu culling conservador usa o depth
que já inclui os recortes; recusa continua preservando o stream de depth. `Blend` e malhas
bloqueadas pelo contrato mantêm o complemento CPU, usando a mesma imagem publicada do
classify. A ordenação do G-buffer fica restrita a esse complemento; transparência preserva
seu caminho ordenado.

`SubmitMs` passa a incluir o custo CPU da gravação das chamadas indiretas do main view, além
dos laços CPU existentes. Os timers das três gravações ficam separados do sort e do compute.
Antes essas chamadas estavam fora do timer; comparar o valor histórico exige considerar
essa mudança de cobertura. A preparação geral da cena continua sendo um laço CPU.

O teste de renderer lê de volta **seis recursos**: depth, G-buffer A/B/C, normal do prepass e
velocity. Os cards têm cores/metallic/roughness distintos, metade de alpha transparente e OMM
válido. O baseline exige pixels de cada classe, e vê o verso de two-sided/masked enquanto
o opaco one-sided desaparece. OFF -> ON -> OFF é byte a byte idêntico com AO ligado/desligado
e GPU culling ligado/desligado. O Blend fica visível, fora do G-buffer e desenhado uma vez
na CPU. Todos os três passes migrados têm zero draws CPU duplicados.

Desligar alpha-test aumenta os pixels de material e preenche o depth; restaurá-lo recupera
os recursos originais. Outro A/B move o card masked a partir do mesmo estado publicado:
exige velocity não zero no clássico e igualdade completa com o indireto, evitando uma
comparação vazia de dois frames já assentados.

Oito negativos temporários, restaurados: owner voltando à máscara opaca; complemento CPU
antigo; masked usando PSO opaca no depth; two-sided ou masked usando cull-back no G-buffer;
variante normal trocada por depth-only; late HZB declarando só uma classe; e lote two-sided
omitido no prepass. Os casos de PSO/normal/lote são detectados pelo readback real dos recursos.

Ferramentas versionadas: `npm run validate:gpu-driven:phase7-main`, com `-- --1m` para os dois
bookmarks da sintética; `compare-gpu-driven-phase7-main.py`; wrapper awake aceitando `main`.
A ferramenta mede OFF/ON/OFF com CPU culling e um braço adicional com GPU culling, verifica
os três passes por amostra, o manifesto efetivo e logs não vazios. GI, ReSTIR DI e CSM ficam
desligados. A comparação do braço adicional usa os mesmos limites OFF/OFF existentes.

Build Release completo e suíte **72/72**; editor Debug compila e os cinco testes afetados passam
(6/6 incluindo o fixture). Os oito negativos foram repetidos com o Blend visível, restaurados
e seguidos dessas verificações. Sintaxe Node/Python das ferramentas conferida. A evidência de
runtime e o custo desta continuação são registrados abaixo, sem promover o gate da fase.

### Evidência limpa do main view

Código **`4be1ae0`**, manifestos sem `-dirty`, RTX 3060 Ti, Release, 1300x730 nativo, TOD 16h,
GI/ReSTIR DI/CSM desligados. Relatório
`build/bin/Release/Captures/Validation/phase7-main/phase7-main-2026-11-03T14-18-00-904Z.json`
e seu `-compared.json`. Rodada de 03/11, **11:12–11:18 em São Paulo**, sem builds/testes
concorrentes. Um editor conferido por vez, zero antes/depois; proteção contra suspensão
restaurada. Logs exigidos: 233/212/213 linhas, nenhum erro nas três cenas.

OFF-A/ON/OFF-B isolam a submissão com CPU culling. `on_culled` adiciona frustum + HZB na GPU.
Todos os perfis contêm 16 frames CPU e GPU distintos. ON tem status/canários/recusas válidos,
zero draws CPU nos três passes e chamadas indiretas em todos eles. OFF tem draws CPU reais
nos três e zero chamadas indiretas; o coletor passou a exigir também essa pré-condição, e
todos os samples já gravados foram reconferidos contra ela. Os contadores GPU exibidos em
OFF-B pertencem à última execução ON, não significam trabalho novo do controle CPU.

Na sintética sem GPU culling há **1.000.000 de comandos em cada amostra**, incluindo os masked.
Com GPU culling o stream final tem aproximadamente **1.623** comandos na Emerald, **91.001**
no bookmark interno e **941.949** no bookmark aberto. Na visão interna a mediana de rejeições
é 901.618 por frustum e 7.369 por HZB; essas medianas são independentes, não devem ser somadas
como se pertencessem ao mesmo frame. O caso aberto rejeita 58.051 pelo HZB e zero por frustum.

Paridade de pixels, dentro dos mesmos limites OFF/OFF existentes:

- Emerald: meanAbs ON/média OFF **0,00002476**, máximo **4**, nenhum pixel acima de cinco níveis.
  Com GPU culling: meanAbs **0,00000018**, máximo **0,5**.
- 1M interna: meanAbs ON **0,00052529**, máximo **23**, oito pixels acima de cinco níveis;
  OFF/OFF máximo 13 com três pixels acima de cinco. Com GPU culling: meanAbs **0,00035529**,
  máximo **7**, quatro pixels acima de cinco. O gate aplica a tolerância existente, não exige
  igualdade exata da imagem final; a prova de recursos do fixture exige byte a byte.
- 1M aberta: **diferença exata zero** nos dois braços ON e no OFF/OFF.

Medianas em ms, OFF-A -> ON sem GPU culling -> OFF-B -> ON com GPU culling:

- Submit CPU: Emerald **1,574 -> 0,014 -> 1,512 -> 0,016**; 1M interna
  **17,663 -> 0,012 -> 18,618 -> 0,011**; 1M aberta **237,129 -> 0,011 -> 238,603 -> 0,011**.
- Sort CPU do G-buffer em 1M aberta: **55,101 -> 0,0003 -> 54,086 -> 0,0003**.
  Cull/sort CPU da mesma cena: **60,954 -> 56,501 -> 61,033 -> 1,308**.
- Preparo geral CPU em 1M interna: **157,547 -> 160,737 -> 164,284 -> 138,679**;
  em 1M aberta: **156,883 -> 162,035 -> 157,191 -> 139,330**. Esse laço ainda limita a escala.
- Frame GPU: Emerald **7,009 -> 7,301 -> 7,070 -> 7,057**; 1M interna
  **62,134 -> 78,938 -> 58,682 -> 51,764**; 1M aberta **79,528 -> 96,503 -> 79,937 -> 95,527**.
- P95 do frame GPU: Emerald **7,126 -> 7,581 -> 7,127 -> 7,274**; 1M interna
  **98,109 -> 79,393 -> 96,109 -> 55,969**; 1M aberta **93,907 -> 96,709 -> 94,248 -> 95,769**.

O GPU culling custa aproximadamente **0,039 + 0,020 ms** nas duas cadeias da Emerald,
**3,891 + 1,718 ms** na visão interna e **1,599 + 1,476 ms** na aberta. Na última, o controle
CPU desenha 752.415 objetos no G-buffer; o stream GPU conservador deixa passar 941.949, e o
prepass GPU inicial recebe o milhão inteiro. Há mais trabalho gráfico além do compute. Não
afrouxei o culling para buscar o mesmo número de draws, nem atribuo todo o delta a esse fator.

**Correção aprovada; custo não promovido.** Usando a regra de critical path da Fase 6 como
referência (p95 OFF maior + drift das medianas OFF), os tetos são **7,188 / 101,561 / 94,657 ms**.
O braço com GPU culling passa na visão interna e reprova na Emerald e na visão aberta. O braço
sem GPU culling também continua caro em 1M. Estes ensaios comparam a implementação atual com
o clássico, sem isolar o efeito deste commit contra o indireto anterior. O ganho de CPU não
fecha sozinho o gate; a regressão de custo das sombras locais registrada acima também segue
aberta. GPU-driven permanece opt-in.

Owner principal em 1M: **45.000.960 B** DEFAULT de conteúdo, **18.001.632 B** staging,
**6.196 B** uploads auxiliares e **384 B** readback. O buffer de argumentos já tinha capacidade
por slot: ampliar as classes aumenta a emissão usada, sem aumentar a alocação. `ObjectCB`
continua com zero bytes escritos/reservados nos quatro braços.

## Máscara compartilhada das cascatas do CSM — 2026-11-03

O culling do CSM agora calcula uma máscara de oito bits por candidato: `2*cascata + dinâmico`.
Um dispatch lê meta/bounds e avalia os cinco planos e o limite de tamanho das cascatas ativas.
Não há near plane. A máscara separa mobilidade/arraste, preserva bounds inválidos de forma
conservadora e evita carregar bounds da população estática numa atualização só dinâmica.
Cada view compacta seus bits a partir da expansão bruta imutável, então usa a cadeia existente
classify/scatter/finalização e os mesmos argumentos DEFAULT compartilhados.

As views ativas vêm da política CPU já existente: refresh estático por cascata e presença de
casters dinâmicos. Não dependem de readback. Em repouso do cache não há chamada de construção,
dispatch novo ou máscara nova. Main view e luzes locais mantêm seus recursos e seus caminhos;
pass masks entre luzes locais/owners e fallback por motivo continuam pendentes.

`FGpuSunPassMaskPlan` contém as quatro regiões e o slot em arraste. `FSunShadows` o constrói
antes das views; o renderer deriva de lá os parâmetros de cada uma. A mesma preparação não
pode mudar o plano depois da primeira view: a recusa ocorre antes de comandos/escritas. O CB
de 400 bytes usa dois slices UPLOAD alinhados a 512, escritos depois da espera do frame slot;
uma atualização posterior não pode sobrescrever o slice que uma view anterior ainda vai ler.
O cache também confere a versão do layout e o acumulado de bytes publicados das instâncias.
As tabelas permanecem congeladas durante a gravação das views do frame.

As máscaras são indexadas pela posição na expansão bruta, não pelo slot. `Prepare` invalida
o cache e a fonte; mudança de ordem/membresia, bounds ou plano gera dados novos. O shader
escreve também os zeros. Slots inválidos recebem os bits ativos para alcançar a validação,
e os canários brutos do expand continuam suprimindo todos os count buffers consumidores.

O modo antigo de cull independente permanece como referência (`SunPassMasks == nullptr`).
O compactador novo é uma permutação do shader existente, com dois SRVs; o original conserva
seu binding. Não houve mudança nos descritores dos owners main/local nem nos formatos de
material/malha. O protocolo MCP continua 18: os campos públicos existentes medem os bytes,
e `SunMaskBuilds` é contador interno usado nos testes.

Orçamento adicional do owner Sun: **4 B por slot DEFAULT**, **1.024 B UPLOAD** e **8 descritores
por banco** (128 slots a mais com oito views e dois frames). O banco Sun passa de 47 para 55.
Args/counts continuam únicos; não são oito cópias de 28 MB. O tracker usa rótulo estático
`GpuSunPassMasks`, conferido depois do Setup, e o orçamento inclui o buffer e os dois CBs.

Prova WARP: dois pools, 137 candidatos, cascatas estática/dinâmica com volumes distintos,
caster pancaked de extensão cheia 0,6 contra corte 0,5, objeto em arraste e masked. Uma máscara
e uma expansão servem às duas views; a segunda tem **386 CSInvocations**, contra **578** no
caminho anterior. Slots/args são comparados por multiconjunto, e a leitura real das máscaras
exige bits apenas de views ativas. Mudança de bounds/membresia entre frames atualiza os dados;
mudar um plano com upload ainda em uso é recusado sem estragar o resultado da primeira view.
O renderer exige uma máscara para quatro views estáticas e nenhuma no cache em repouso,
mantendo paridade exata dos mapas D16, o arraste e o caso dinâmico de oito views.

Treze negativos temporários foram restaurados após reprovar: cascata errada, arraste ignorado,
extensão pela metade, bits inativos, máscara velha no Prepare, plano alterado aceito, renderer
no modo antigo, recálculo por view, fonte mutável no compactador, bit da view errado, near plane
indevido e omissão dos bytes DEFAULT/UPLOAD. O teste de bits inativos pega um erro que as
views desenhadas não mostram; o de upload confere os 1.024 bytes adicionais.

Um erro do teste de rótulo foi corrigido durante a verificação: a flag do fixture que escolhe
capacidade de múltiplas views também vale para Local, então ela sozinha não identifica Sun.
O owner Local não tem nem deve ter esse buffer.

Build Release completo e suíte **72/72** depois da correção do teste; editor Debug compila e
os três testes afetados passam (4/4 com fixture). `git diff --check` limpo. A comparação de
runtime usa o binário de referência anterior (`4be1ae0`) e o desta fatia nas mesmas cenas,
além dos controles CPU. O swap ocorre só com editor fechado e preserva/restaura o executável
atual; o binário de referência foi copiado e hasheado antes do primeiro build desta fatia.

### Comparação na GPU: referência e máscara compartilhada

Ensaios em 03/11/2026, aproximadamente 21:02–21:10 (America/Sao_Paulo): referência limpa
`4be1ae0` e implementação limpa `d60e30b`. Cada braço tem 16 frames CPU e GPU distintos.
Os cinco manifestos de cada cena conferem entre versões: câmera, dimensões, iluminação,
TAA/denoiser, warmup/fase temporal e toggles efetivos. GI e ReSTIR DI desligados; main view
indireto com GPU culling ligado. O CSM sem cache é medido OFF-A → ON → OFF-B; cache ligado
e CSM desligado são controles separados. Houve somente um editor por execução, sem builds
ou testes concorrentes; ambos os logs ficaram sem erros. O executável atual foi restaurado
e seu SHA-256 confere com a cópia feita antes do ensaio de referência. Editor fechado ao fim.

Relatórios locais (mais os respectivos `-compared.json`):

- Referência: `build/bin/Release/Captures/Validation/phase7-sun/phase7-sun-2026-11-04T00-05-48-485Z.json`.
- Atual: `build/bin/Release/Captures/Validation/phase7-sun/phase7-sun-2026-11-04T00-10-26-920Z.json`.

O comparador passou nas duas versões, incluindo cache e controle negativo sem CSM. Na Emerald
atual, ON contra a média OFF difere em 0,00000246 níveis RGB em média, máximo 1; cache contra
sem cache é exato. Em 1M, as médias são 0,000951 e 0,000603, respectivamente, máximo 38;
10 e 11 pixels passam de cinco níveis. Desligar o CSM muda 22,00% dos pixels da Emerald e
83,93% de 1M acima de cinco níveis: a sombra sob teste efetivamente contribui à imagem.

CSM agregado ON, referência → atual, em ms:

- Emerald: mediana **4,7913 → 4,7831**; p95 **5,2567 → 4,7887**.
- 1M: mediana **27,4964 → 27,1775**; p95 **33,2114 → 31,4854**.
- Frame GPU ON: Emerald **11,9352 → 11,8932**; 1M **43,7243 → 43,4012** (medianas).

A redução observada de 0,319 ms em 1M é pequena diante da variação das amostras; este ensaio
não demonstra um ganho estatístico grande. A redução de trabalho tem prova isolada nas
invocações do teste. A construção compartilhada é cobrada na primeira cascata ativa, então
o comparável é o agregado CSM, não cada cascata separadamente. O cache em repouso continua
com mediana zero de CSM e sem novas views indiretas.

Na versão atual, CSM OFF-A / ON / OFF-B em 1M: GPU **44,8369 / 27,1775 / 44,2291 ms**;
submit CPU **38,1810 / 0,2075 / 38,4292 ms**. O preparo CPU geral continua aproximadamente
140 ms. As cadeias ON fecharam com motivos CPU/GPU zero e sem complemento CPU. Estes números
não encerram os gates de custo anteriores: a regressão de sombras locais e o custo da main
view aberta continuam registrados. GPU-driven permanece opt-in e a fase não é promovida.

Conteúdo do owner Sun em 1M: **58.502.020 B DEFAULT**, **18.001.632 B staging**,
**25.652 B UPLOAD** e **1.536 B readback**. Contra a referência, o incremento é exatamente
**4.500.000 B DEFAULT + 1.024 B UPLOAD**, consistente com a capacidade com folga e os dois
slices do CB. São bytes de conteúdo; o breakdown do tracker responde pelo alinhamento real.
Não houve aumento do heap global de descritores. Continuam pendentes as máscaras entre
owners/luzes locais, os diagnósticos de fallback por motivo e os gates de desempenho.

## Máscara compartilhada das faces de point lights — 2026-11-03

Cada point light agora calcula os seis bits de visibilidade sobre a lista já compactada pela
esfera. Um dispatch indireto lê bounds uma vez por sobrevivente e testa os seis frusta; os seis
passes posteriores leem slot + máscara, sem buscar bounds/meta novamente. Os seis planos de
cada face incluem near e far. A margem de arredondamento e a aceitação conservadora de bounds
inválidos são as do filtro anterior. Spots conservam o caminho que compacta esfera e planos
numa única view; a máscara não acrescenta trabalho a eles.

`FLocalShadows` monta as seis matrizes e `FGpuLocalPassMaskPlan` antes de gravar a primeira face.
O renderer passa esse plano completo ao owner. O cache só vale para faces consecutivas da
mesma esfera/grupo, dentro de um Prepare. Trocar a luz ou preparar outro frame invalida a
máscara; alterar plano/versão de instâncias/publicação enquanto a fonte é reutilizada recusa
antes de comandos. As tabelas continuam congeladas durante a gravação. O modo sem plano
permanece como referência com culling independente por face.

`BuildLocalPassMasks` usa a contagem e o DispatchIndirect derivados da compactação na GPU.
Nenhum readback decide trabalho. Os bits são indexados pela posição na lista compactada,
nunca pelo slot. `ApplyLocalPassMask` usa o CB de classify cuja contagem foi corrigida na GPU;
seu último dword reservado carrega o bit da face. Slot inválido permanece visível para os
validadores, e os canários brutos da esfera continuam suprimindo todos os count buffers.

O buffer DEFAULT de máscaras custa **4 B por slot**, compartilhado sequencialmente por todas
as luzes. O CB de 592 B tem slices UPLOAD de 768 B por banco view/frame: uma luz posterior não
pode sobrescrever o CB que uma anterior ainda lerá. No owner de 39 views e dois frames isso
acrescenta **59.904 B UPLOAD**. O banco Local passa de 42 para 49 descritores, **546 slots**
adicionais no conjunto de bancos; o heap global conserva sua capacidade. As contas públicas
incluem ambos os recursos, e o tracker tem rótulo estático `GpuLocalPassMasks`. Protocolo MCP
continua 18; `LocalMaskBuilds` é diagnóstico interno usado pelos testes.

O WARP mantém a referência de culling independente e compara os mesmos comandos por
multiconjunto. O caso compartilhado tem dois pools, 137 candidatos, 5 sobreviventes da esfera,
duas faces opostas, near-crossing e masked. A leitura real dos bits exige o multiconjunto
`{0x10, 0x2F, 0x2F, 0x2F, 0x3F}`. Uma construção serve a duas faces. O resultado da primeira
é lido antes de a segunda sobrescrever args/counts; a tentativa de trocar o plano é recusada.
Outro caso grava duas luzes antes de executar, com volumes diferentes, e confere a primeira.
Movimento, novo Prepare e canário de candidato obsoleto têm casos próprios. A gravação
continua sob o contador de zero alocações.

O teste de renderer exige uma máscara por point light e nenhuma para o spot, mantendo sete
views e igualdade exata de profundidade contra o clássico. Os testes anteriores de alpha
e two-sided continuam ativos. Nesta fatia, a máscara não reduz a contagem de dispatches por
face: substitui a leitura repetida de bounds e os testes de plano; não é correto anunciar
menos CSInvocations na segunda face como no ensaio anterior do CSM.

Um erro do preparo do teste foi corrigido: a restauração de um movimento ainda pendente
remontava candidatos junto da injeção `RaytracingOnly`, removendo legitimamente o objeto.
Agora um frame publica a restauração antes de injetar a lista obsoleta; o canário é real.

Dez regressões temporárias ficaram vermelhas e foram restauradas: face errada, near removido,
bit de aplicação errado, plano alterado aceito, recálculo por face, máscara reutilizada entre
luzes, CB compartilhado entre luzes, bytes DEFAULT/UPLOAD omitidos e renderer no modo antigo.
No caso de upload compartilhado, a primeira luz publica 2 comandos em vez dos 3 esperados;
o teste detecta a leitura tardia do CB, não apenas um contador de construção.

Build Release completo e repetição integral **72/72** (95,69 s). A primeira execução integral
teve timeout de 240 s no `RendererIdentity`, embora seu log já contivesse `PASS` e "Renderer
encerrado" após aproximadamente oito segundos. Os outros 71 testes passaram. Sem alterar o
código, o renderer isolado passou em 7,95 s e depois na repetição integral em 11,72 s. O log
original foi preservado em `build/phase7-localmask-final-release-tests.log`; o da repetição
é `build/phase7-localmask-release-repeat.log`. Causa da espera pós-encerramento não confirmada.

Editor Debug compila; os três testes afetados passam (**4/4** com fixture). A espera de captura
reapareceu no Debug depois de o processo do renderer terminar: onze `nvngx_update.exe` criados
por ele continuavam vivos. Encerrar somente esses auxiliares órfãos liberou imediatamente o
ctest, que registrou sucesso (124,23 s incluindo a espera). A lista restrita de PIDs, pai,
horários e caminhos foi salva em `build/phase7-localmask-debug-helper-cleanup.json`. Isso
identifica um mecanismo da espera no Debug; não houve alteração no runtime NVIDIA, nos
serviços ou no código da engine para contornar o teste. O log de timeout Release é mantido.

Continuam pendentes a partilha entre luzes/owners, fallback por motivo e a promoção de custo.

### Comparação na GPU desta fatia

Rodadas em 03/11/2026, 21:40–21:46 (America/Sao_Paulo), RTX 3060 Ti. Referência limpa
`d60e30b` contra implementação limpa `6e9912d`; os quatro manifestos por cena conferem câmera,
dimensões, configurações, luz/horário, warmup e fase temporal entre versões. Cenas privadas
10k e 1M, um spot e um point, 1300x730 nativo; DDGI, iluminação indireta, CSM e ReSTIR DI
desligados. Main view indireto e GPU culling ligados. Houve no máximo um editor e nenhum
build/teste concorrente. Cada braço OFF-A/ON/OFF-B contém 16 frames CPU/GPU distintos; o
controle sem sombras contém oito. As duas execuções passaram nos checks de jobs, partição e
streams, com sete views válidas, motivos CPU/GPU zero e nenhuma lista completa no braço ON.

Relatórios locais, com os respectivos `-compared.json`:

- Referência: `build/bin/Release/Captures/Validation/phase7-local/phase7-local-2026-11-04T00-43-21-729Z.json`.
- Atual: `build/bin/Release/Captures/Validation/phase7-local/phase7-local-2026-11-04T00-46-06-715Z.json`.
- Resumo cruzado: `build/phase7-localmask-hardware-summary.json`.

O comparador passou nas duas versões. Em 10k, OFF/OFF e ON contra a média OFF são exatos.
Em 1M atual, a média absoluta ON é **0,00001405**, máximo **2**, nenhum pixel acima de cinco
níveis; o piso OFF/OFF é 0,00001054. Desligar `castShadows` muda **9,82% / 10,59%** dos pixels
em 10k/1M acima de cinco níveis, confirmando contribuição real das sombras locais.
Os quatro logs atuais têm zero erros, assim como os quatro da referência.

GPU de sombras locais ON, referência → atual, em ms:

- 10k: mediana **0,5094 → 0,5079**; p95 **0,5164 → 0,5164**.
- 1M: mediana **1,9246 → 1,9451**; p95 **6,4005 → 6,6744**.
- Frame GPU ON em 1M: mediana **29,7661 → 29,2168**; p95 **60,4360 → 62,3498**.

**Sem ganho de tempo demonstrado.** O delta de mediana é pequeno e as caudas variam muito;
esta mudança reduz buscas repetidas de bounds, mas não demonstra menor critical path. Os
números de 1M anteriores, de outras rodadas, não são um braço de comparação desta fatia.
Na rodada atual, sombras locais CPU OFF-A/OFF-B dão medianas **0,8131 / 0,7567 ms**, contra
**1,9451 ms** ON. O submit CPU cai de **23,0521 / 22,8896 ms** para **0,2648 ms**, enquanto
o preparo geral CPU ON ainda fica em **145,43 ms**. A questão de custo GPU contra o clássico
permanece aberta; GPU-driven continua opt-in.

Memória de conteúdo Local em 1M: **54.002.020 B DEFAULT**, **18.001.632 B staging**,
**179.764 B UPLOAD** e **7.488 B readback**. Delta contra a referência: **4.500.000 B DEFAULT**
e **59.904 B UPLOAD**; staging/readback intactos. Em 10k, DEFAULT é 542.020 B. Alinhamento real
continua no breakdown do tracker. O executável atual foi restaurado com SHA-256 conferido
antes de sua rodada; ficou instalado ao final e o editor foi fechado.

## Expansão bruta compartilhada entre luzes locais — 2026-11-03

O owner Local agora valida slot/generation e expande candidatos uma vez por Prepare ativo,
antes de qualquer esfera ou frustum. Spot e point leem a mesma fonte imutável e filtram sua
própria esfera/planos. Point continua compartilhando a lista da esfera entre faces e a máscara
das seis faces; spot continua compactando seus seis planos junto da esfera. Luzes diferentes,
inclusive com a mesma chave/esfera e planos opostos, não herdam uma fonte já filtrada.

O expand local grava **diretamente** no buffer `GpuLocalExpandedSource` via UAV. Não há cópia
de 4 B por candidato após a expansão. Os contadores brutos são copiados uma vez para o
`BroadCounters` já existente e ficam imutáveis até o Prepare seguinte. A finalização de cada
luz recebe esses canários: uma inconsistência bruta não some porque uma esfera ou face a
descartou. A geração do trabalho segue na GPU; nenhum readback roteia luzes ou draws.

`SunExpandedSource_`/`SunSourceReady_` foram renomeados internamente para `ShadowExpandedSource_`
e `ShadowSourceReady_`, porque ambos os owners usam a mesma política. O caminho CSM conserva
seus recursos, orçamento e construção. Não há partilha entre os owners Main/Sun/Local nesta
fatia. O cache de origem confere versão de layout e acumulado publicado das instâncias antes
de qualquer comando ao reutilizar a fonte; as tabelas permanecem congeladas durante as views.
Prepare e Release invalidam a origem. Se não há jobs locais, nenhuma expansão é gravada.

Orçamento adicional Local: **4 B por slot DEFAULT**, sem staging/upload/readback novo. O banco
passa de 49 para **56 descritores**: quatro SRVs e uma UAV para o cull da fonte, mais duas UAVs
para o expand direto. Com 39 views e dois frames são mais 546 slots lógicos. O heap global
conserva a capacidade. As contas públicas incluem o buffer; o tracker usa rótulo estático.
`LocalSourceExpansions` é contador interno de diagnóstico/teste; protocolo MCP permanece 18.

Prova WARP: leitura real da fonte bruta confrontada posição por posição com a expansão de
referência, incluindo todos os candidatos rejeitados pelas luzes. A conferência é feita depois
das duas views, para pegar destruição por qualquer uma. O fixture de 137 candidatos e dois
pools mede a segunda point light: **642 CSInvocations**, contra **834** quando a expansão é
reintroduzida por luz. São três grupos de 64 threads removidos, sem mudar args/counts. O teste
de renderer exige uma expansão para spot + point no mesmo frame, mantendo igualdade exata
dos mapas de profundidade e a máscara única das seis faces.

Há casos para dois spots com planos opostos, spot → point e point → spot, duas point lights,
mesma chave com esfera alterada, novo frame, movimento e um canário bruto que suprime duas
luzes diferentes. A primeira luz é lida antes de a segunda sobrescrever args/counts; a fonte
bruta é lida depois das duas. A gravação continua sob a guarda de zero alocações.

Um erro do harness foi corrigido durante a implementação: o recurso novo era copiado para
readback, mas faltava incluí-lo no laço de `Map`. A comparação devolvia zeros por falta de
bytes lidos. Além do Map, agora há uma pré-condição exigindo bytes suficientes antes de
comparar os slots. A primeira versão fazia cópia integral após expand; a implementação final
grava diretamente na fonte para evitar esse custo.

Oito negativos temporários foram restaurados depois de reprovar: expansão repetida por luz,
cull lendo o buffer mutável, seletor de fonte desligado, cache sobrevivendo ao Prepare,
contadores brutos zerados, contadores brutos sobrescritos pela segunda luz, UAV de expansão
apontando para o recurso errado e bytes da fonte fora do orçamento. Reintroduzir expansão
por luz dá **834**, não 642, no query da segunda luz; portanto o teste confere trabalho GPU,
além do contador CPU. O caso que zera contadores reprova também frames válidos por perder a
âncora; não prova isoladamente uma defesa de canário redundante com o classify.

Build Release completo e suíte **72/72**, 101,37 s, incluindo renderer em 8,38 s. Editor Debug
compila e os três testes afetados passam (**4/4** com fixture), 32,72 s. Nesta execução não
houve timeout nem limpeza de auxiliares. `git diff --check` limpo. A medição de runtime desta
fatia usa a implementação anterior `6e9912d` como referência e continua sendo registrada
separadamente da prova de redução de invocações.

### Comparação GPU concluída — 2026-11-06

A tentativa anterior em 03/11 não foi promovida: a referência terminou, mas o relatório atual
`phase7-local-2026-11-04T01-17-26-011Z.json` ficou `passed=false` no startup do controle sem
sombras de 1M. O log `SmileEditor-20261104T011225.896Z-p35568.log` registra renderer pronto
e encerramento normal antes de atender à pipe; a causa desse encerramento não foi confirmada.
Os braços principais haviam passado, mas o protocolo incompleto foi preservado e não entra
nos resultados abaixo. Não houve correção de código para transformar essa rodada em sucesso.

Nova comparação completa em **06/11/2026, 09:17–09:23** (America/Sao_Paulo), referência
`6e9912d` contra implementação `57bf551`, ambas limpas. Mesma RTX 3060 Ti, cenas privadas
10k/1M com um spot e um point, 1300x730 nativo. DDGI, iluminação indireta, CSM e ReSTIR DI
desligados; main view indireto e GPU culling ligados. Os quatro manifestos por cena conferem
câmera, dimensões, iluminação/horário, configurações, warmup e fase temporal entre versões.
Um editor por vez, sem builds/testes concorrentes. OFF-A/ON/OFF-B têm 16 frames CPU/GPU
distintos cada; o controle `castShadows:false` tem oito.

Relatórios locais, mais os respectivos `-compared.json`:

- Referência: `build/bin/Release/Captures/Validation/phase7-local/phase7-local-2026-11-06T12-20-02-946Z.json`.
- Atual: `build/bin/Release/Captures/Validation/phase7-local/phase7-local-2026-11-06T12-23-11-601Z.json`.
- Resumo cruzado: `build/phase7-local-source-hardware-summary-nov06.json`.

O protocolo e o comparador passaram nas duas versões, sem alterar tolerâncias. Em 10k, OFF/OFF
e ON contra a média OFF são exatos. Em 1M atual, a média absoluta ON é **0,00001282**, máximo
**2**, nenhum pixel acima de cinco níveis; piso OFF/OFF **0,00000808**. Desligar `castShadows`
muda **9,82% / 10,59%** dos pixels em 10k/1M acima de cinco níveis, confirmando sombras reais.
Todos os logs têm zero erros. Em ON há sete views válidas, motivos CPU/GPU zero e nenhuma
reconstrução da lista completa CPU; sem sombras, não há jobs locais.

GPU de sombras locais ON, referência → atual, em ms:

- 10k: mediana **0,5094 → 0,5053**; p95 **0,5184 → 0,5140** — diferença pequena.
- 1M: mediana **2,4294 → 1,8719** (**−23,0%** nesta rodada); p95 **6,8367 → 5,9807**.
- Frame GPU ON em 1M: mediana **38,8132 → 29,9402**; p95 **68,9590 → 63,5200**.

O ganho observado no passe é consistente com o trabalho removido, mas a variação do frame
inteiro não pode ser atribuída toda a ele: o delta do passe é **0,5575 ms**, enquanto os
controles OFF também variam entre rodadas. O preparo geral CPU ON praticamente não mudou,
**140,66 → 140,11 ms**. O submit CPU ON fica **0,2559 → 0,2522 ms**; na versão atual OFF-A/OFF-B
custam **22,4436 / 22,4660 ms**. O custo GPU local ainda supera o clássico nessa rodada:
**1,8719 ms** ON contra **1,1274 / 1,3204 ms** OFF-A/OFF-B. O gate de custo geral permanece
aberto; este resultado não promove a Fase 7 nem torna GPU-driven o padrão.

Memória de conteúdo Local em 1M: **58.502.020 B DEFAULT**, **18.001.632 B staging**,
**179.764 B UPLOAD**, **7.488 B readback**. Delta contra a referência: **4.500.000 B DEFAULT**;
os demais orçamentos permanecem iguais. Em 10k, DEFAULT é **587.020 B**. O executável atual
foi preservado/restaurado com SHA-256 conferido e permanece instalado; editor fechado ao fim.

Esta fatia compartilha a expansão e sua validação de identidade, não todos os testes espaciais:
cada luz ainda percorre a fonte bruta para sua esfera. A partilha entre owners, os diagnósticos
de fallback por motivo e os gates de desempenho continuam pendentes.

## Diagnósticos de fallback — 2026-11-06

O novo `cpu.rasterFallback` do **protocolo 19** separa dois fenômenos que não devem ser somados:

- `main` e `shadows`: itens únicos na partição CPU/GPU, **antes** do frustum/oclusão e dos
  filtros de cada cascata/luz. `scope = preCullPartition` é obrigatório. Não são draws nem
  comandos GPU. Main inclui Blend, que continua no caminho CPU; sombras excluem Blend por
  completo, pois ele não é caster. Itens ocultos, só-RT ou com malha CPU inválida já ficaram
  fora da lista de raster e não entram nesse denominador.
- `chainRefusals.main/sun/local`: totais por motivo desde a construção do owner, incluindo
  suas preparações/gravações recusadas e os consumidores que recusaram o ExecuteIndirect.
  Persistem ao trocar cena/Setup e não são deltas do frame; o resumo publica a última amostra,
  sem somar totais históricos. Desligar o toggle não transforma toda a cena em fallback de
  política: o grupo fica desabilitado e zerado. Uma recusa inteira continua observável nos
  totais e nos campos existentes de estado/último motivo.

Cada grupo fecha `sum(reasons) == considered`. A lista de motivos é fechada:
`eligible`, `blend`, `unsupportedClass`, `meshOffsets`, `meshIndexCount`, `missingInstance`,
`invalidMaterial`, `invalidMesh`. Blend/classe/flags de malha são política; os três últimos
são inconsistências de identidade/tabelas. A precedência dá exatamente um motivo por item:
valida identidade e ids antes de ler linhas; depois elegibilidade, Blend, classe e flags.
`GpuRasterFallbackFor` consulta o mesmo `GpuIndirectEligible` usado antes e os testes
confrontam a equivalência; a escolha dos desenhos permanece a mesma. Um bit novo de política
de malha exige atualizar explicitamente a atribuição, por `static_assert`.

`topMaterials` contém até oito linhas canônicas com mais itens do complemento, contagem
exata, ordem decrescente e empate por linha crescente. Main e sombras têm rankings separados;
não se somam os dois para contar objetos. Linha de material é uma referência da tabela da
cena/publicação corrente, não um Id persistente do editor. Identidade/material desconhecido
continua contado no motivo, mas não é atribuído falsamente à linha cinza/default. Por isso
o ranking pode cobrir menos que o complemento inteiro, além do limite de oito entradas.

A contagem entra no laço de produção de `BuildDrawLists`, reutilizando meta/linhas que ele já
consulta. Não há outra varredura de renderáveis nem mapa por objeto. Dois vetores de u32 por
linha de material crescem/zeram antes do `BeginFrame`; contagem e seleção top-8 usam spans e
arrays, sem alocação. A seleção custa O(materiais × 8), não sort de objetos. A memória desses
vetores aparece em `scratchBytesReserved`, calculada pelas capacidades reais: aproximadamente
8 B por linha, podendo continuar reservada com os toggles desligados. Não é VRAM e não está
escondida dentro do footprint das tabelas GPU.

As recusas vêm dos próprios owners e dos pontos de decisão do consumidor; sucesso não
incrementa recusa. Chaves estáveis em inglês acompanham os índices; `GpuMainViewReasonCount`
é amarrado ao snapshot por assert. Os canários GPU atrasados continuam em seus blocos
existentes e não roteiam fallback. Não houve novo readback, shader ou formato de argumentos.

Painel: seção **FALLBACK · ITENS ANTES DO CULLING**, com motivos, materiais, reserva CPU e
recusas acumuladas. MCP: o snapshot e o resumo de `smile_profile_gpu` publicam o mesmo bloco
da última amostra CPU. A borda exige grupos/chaves completos, tipos exatos, soma fechada,
ranking válido/ordenado/sem duplicatas e limite da tabela. Contagens por frame são u32;
bytes e acumulados aceitam inteiros exatos até `Number.MAX_SAFE_INTEGER`. Cliente/editor
anteriores são recusados pelo protocolo, sem alterar o nome da pipe.

`Smile.RasterFallback` é CPU puro e cobre decisão, precedência, ids fora da tabela, igualdade
da porta em classes/flags, partição, ranking exato de oito, empates, grupo desligado, reset e
recusas de consumidor. `RendererIdentity` confere a partição real, Blend real no ranking,
Blend fora de sombras e a recusa local forçada chegando aos totais. A suíte de borda tem
positivos (incluindo acumulados acima de u32) e negativos para as novas estruturas. Um caso
inicial usava linha 1 como inválida num fixture com três materiais: corrigido para usar a
capacidade exata. Outro payload cru ainda carregava protocolo 18; foi atualizado para 19.

Nove regressões foram reintroduzidas e restauradas: perder a porta de malha, contar elegível
no ranking, inverter empate, desligar a contagem real do main view, contar Blend como caster,
remover a validação de borda, perder a cópia do snapshot Qt, perder a projeção do resumo e
aceitar contagens fracionárias. O caso fracionário fecha a soma de propósito: só a guarda de
inteiros o rejeita, em vez de uma inconsistência acidental da partição.
As perdas do snapshot Qt e do resumo foram provadas no editor vivo: os testes de tipos sozinhos não alcançariam
esses erros de fiação. Ferramenta versionada: `npm run validate:gpu-driven:phase7-fallback`
(`-- --1m` inclui escala); verifica OFF→ON→OFF, amostras e resumo, sem modificar cenas ou
sidecars. Requer editor inicialmente fechado e encerra somente sua sessão de validação.

Build completo e suíte Release **73/73**, 152,13 s (incluindo QML lint e borda MCP); renderer
em 8,81 s. Editor Debug compila e os dois testes afetados passam (**3/3** com fixture),
34,49 s. As frações e o respectivo negativo foram acrescentados e verificados na suíte de
borda separadamente depois da rodada integral; código de produção sem mudança funcional.
Não houve timeout ou limpeza de auxiliares nesta rodada. O smoke inicial foi ajustado para
cinco amostras, mínimo exigido pela API; a primeira tentativa com quatro foi recusada antes
de medir. Os smokes de desenvolvimento são shakedown; a rodada final registra o commit limpo.

Os diagnósticos não promovem os gates de custo: o overhead de CPU desta instrumentação não
foi isolado por A/B, e o painel não recebeu inspeção visual automatizada. Compilação/QML lint,
dados do renderer e transporte MCP são as provas realizadas. Partilha entre owners e custo
geral continuam pendentes.

### Smoke final dos diagnósticos — 2026-11-08

Commit de execução **`b021881`**, limpo, protocolo **19**, editor Release recompilado.
Ferramenta versionada executada com `--1m`, das 12:36:26 às 12:37:14 (São Paulo).
Relatório local:
`build/bin/Release/Captures/Validation/phase7-fallback/phase7-fallback-2026-11-08T15-37-14-034Z.json`.

As cenas 10k e 1M passaram **OFF→ON→OFF**, cinco amostras de cinco frames CPU distintos
por etapa, trinta amostras no total. Em ON, main e sombras contaram respectivamente
10.000 e 1.000.000 itens por grupo, todos elegíveis; em OFF, grupos desabilitados e
contagens zero. Cada resumo corresponde exatamente ao diagnóstico da última amostra.
Os 144 B de scratch CPU apareceram ao ligar e permaneceram reservados ao desligar,
como determina o contador de capacidade. Logs auditados sem os erros de device/renderer
procurados pela ferramenta. As duas sessões foram encerradas pela validação.

O fixture sintético não tem ofensores: top vazio nessa rodada é o resultado esperado,
não prova de transporte de um ranking não vazio. Blend real no ranking e a recusa local
forçada estão cobertos no `RendererIdentity`; ordenação/top-8 e todos os motivos, no teste
CPU e na borda MCP. A nona regressão (frações) reprovou com 52 falhas e a borda restaurada
passou. Este smoke valida dados e transporte em escala; não é benchmark do overhead,
inspeção visual do painel nem promoção da Fase 7.

## Expansão bruta entre CSM e Local — 2026-11-08

Quando uma view compactada do CSM já gravou sua fonte bruta no mesmo frame, o owner Local
pode importá-la antes da primeira luz. As demais luzes continuam reutilizando a fonte Local.
O main view permanece independente. Não se compartilham lista compactada, culling, máscaras,
argumentos, count buffer ou readback entre owners.

`FGpuMainViewCull::ShadowSource` é opcional. A importação exige fonte construída e pronta,
mesma cena, mesmas versões do produtor de candidatos, mesmo número de saídas, mesma tabela
de instâncias e sua publicação (versão de layout + total de bytes), mesma command list,
mesmo slot protegido por fence e **mesmo ticket de frame**. O renderer passa seu FrameIndex
às preparações; chamadas que omitem o ticket conservam a expansão independente. Endereço de
lista/slot sozinho se repete e aceitaria conteúdo de dois frames atrás com o CSM desligado.
Prepare e Release invalidam a prontidão. Fonte incompatível não invalida a cadeia: apenas
mantém o caminho independente já existente, sem readback decidindo draw.

A importação copia na fila direta os slots **brutos** e os quatro contadores **brutos** para
o scratch já pertencente ao Local. Os dois owners voltam ao repouso SRV antes dos filtros
seguintes. Os dispatches locais seguintes não referenciam descritor, buffer nem cbuffer do
CSM. A cópia gravada ainda exige a fonte viva até sua fence: Setup/Release conservam o
contrato de dreno anterior, sem antecipar liberação por causa da importação.
Não há alocação, dreno, descritor novo ou memória GPU adicional. O custo adicional de banda
é **4 × candidatos + 16 B por frame importado**; em 1M, aproximadamente 4 MB. Troca-se um
dispatch de expansão/validação e seus incrementos atômicos por uma cópia, não por trabalho
gratuito. As três listas CPU de candidatos e seus uploads continuam independentes.

`ShadowSourceImports` conta importações no owner; `LocalSourceExpansions` conta expansões
próprias efetivamente gravadas. Snapshot/MCP **20** publica os dois totais acumulados como
`localIndirect.sourceImports` e `sourceExpansions`, com inteiros exatos até 2^53−1. O resumo
usa a última amostra, sem somar totais históricos. A borda cobre ausência, tipos inválidos,
fração, sinal, limite exato e valores válidos acima de u32. Ferramenta versionada:
`npm run validate:gpu-driven:phase7-cross-owner -- --1m`; cria somente fixtures privados,
preserva editor preexistente e exige deltas por ticket, além de conferir as sete views.

O WARP confronta a fonte copiada e todos os argumentos/contagens com a referência independente,
em dois pools. A cascata doadora rejeita todos os objetos, enquanto a luz local mantém seis
comandos: ler o resultado filtrado ou os contadores corrigidos pela view fica vermelho.
Pipeline statistics mede apenas o consumidor Local, depois da construção do CSM: **386 →
322 CSInvocations**, exatamente um grupo de 64 threads removido, sem mudar os comandos.
Isso não mede o custo da cópia nem o tempo total do frame.

Os casos incluem fonte preparada mas não gravada, frame antigo com slot/lista repetidos,
ticket diferente, slot diferente, cena diferente com os mesmos números de versão, fonte
liberada e canário de expansão. Gravação segue sob contagem de zero alocações. O teste de
renderer liga CSM e Local juntos, exige uma importação e zero expansões próprias naquele
frame, confere igualdade exata dos mapas spot/cube, desliga o CSM e exige a expansão própria
com os mesmos mapas. A comparação de profundidade precede e sucede a troca de disponibilidade.

Oito regressões temporárias foram detectadas e restauradas: importação desligada, cópia de
slots filtrados, cópia de contadores corrigidos, cópia dos contadores omitida, ticket ignorado,
cena ignorada, slot ignorado e fiação do renderer removida. A omissão dos contadores altera
o motivo bruto (3072 → 512), embora outro canário ainda suprima os draws; não é prova de que
essa cópia sozinha impeça desenho indevido. O script de negativos inicialmente esperava a
asserção de status nesse caso; foi corrigido para exigir a divergência real do motivo e a
rodada inteira foi refeita. As fontes e binários restaurados passaram novamente.

Build completo e suíte Release **73/73**, 138,10 s; renderer em 11,30 s e borda MCP em
45,92 s. Editor Debug compila e os dois testes afetados passam (**3/3** com fixture),
37,39 s. A prova negativa da borda, acrescentada separadamente, retira a validação dos dois
totais: ausência, valores inexatos e tipos inválidos deixam o teste vermelho. Não houve
timeout ou limpeza de auxiliares nesta rodada.

Esta fatia não promove desempenho só pela redução de invocações: ela não mede a largura de
banda da cópia. A comparação líquida, com ambas as famílias indiretas ativas, está registrada
na seção de A/B isolado abaixo; partilha com main view e os gates gerais continuam pendentes.

### Evidência do editor em escala — 2026-11-08

Editor Release limpo **`4c142e7`**, protocolo **20**, executado das 12:59:13 às 13:00:25
(America/Sao_Paulo), um editor por vez e sem build/teste concorrente. Relatório local:
`build/bin/Release/Captures/Validation/phase7-cross-owner/phase7-cross-owner-2026-11-08T16-00-25-941Z.json`.
Fixtures privados 10k/1M, um spot e um point. Oito frames CPU distintos em cada um dos quatro
braços por cena: independente-A, compartilhado, independente-B e CSM cacheado. **64 amostras**.

As sete views locais fecharam sem recusa/canário e o resumo coincidiu com a última amostra.
No braço compartilhado, o delta de importações foi exatamente o delta dos tickets CPU, e
expansões próprias não avançaram. Nos braços independentes e cacheados ocorreu o inverso.
Entre primeira e última amostras, em 10k os deltas de frames/importações/expansões foram
453/0/453, 459/459/0, 391/0/391 e 520/0/520; em 1M, 7/0/7, 14/14/0, 7/0/7 e 14/0/14.
Os números diferentes de frames não são medição de velocidade: os braços mudam também o
caminho do CSM. A prova é a igualdade por ticket dentro de cada braço.

O refresh estático ficou em zero no braço cacheado; Local voltou à expansão independente
sem usar uma fonte guardada do frame anterior. Os bytes residentes **de conteúdo** do Local
permaneceram iguais nos quatro braços: 587.020 B em 10k e 58.502.020 B em 1M. Não são bytes
de alocação alinhada do driver. Logs auditados sem os erros de device/renderer buscados pela
ferramenta. As sessões de validação foram encerradas.

O nono negativo (borda MCP sem a validação dos dois totais) produziu 16 falhas; o validador
restaurado passou. A igualdade exata dos mapas spot/cube está no teste de hardware; este
smoke não captura nem compara imagens. O A/B de tempo com CSM e Local indiretos ativos nos
dois lados, necessário para medir a cópia, foi executado na seção seguinte.

## Controle isolado da partilha — 2026-11-08

`gpuShadowSourceSharing` expõe a política já existente através de `FRenderSettings`, perfil
MCP e manifesto da captura, com protocolo **21**. Default true; false apenas retira a fonte
opcional do cull Local. Não altera classes, owners, recursos, PSOs nem histórico e não exige
dreno. O readback da política não prova importação: a prova continua sendo o delta por frame
de `sourceImports`/`sourceExpansions`. Ambos os valores booleanos são válidos; ausência ou
outro tipo no snapshot é recusado na borda.

O teste de hardware alterna OFF→ON com CSM e Local indiretos sempre ativos, exige o caminho
correto pelos totais internos e confronta exatamente os mapas CSM, spot e cube antes/depois.
A ferramenta `validate:gpu-driven:phase7-cross-owner-ab -- --1m` usa OFF-A/ON-A/OFF-B/ON-B,
24 frames CPU e GPU-direct distintos por braço, warmup de seis segundos e intervalo de
250 ms. Os dois owners permanecem indiretos, o cache CSM desligado e as quatro cascatas
regravadas. Cada braço também produz captura científica em fase temporal 64, com reset de
histórico, pose e horário fixados.

`compare-gpu-driven-phase7-cross-owner.py` exige mesma configuração entre amostras, exceto
a política de partilha, e os mesmos campos de câmera/resolução/iluminação/fase temporal nos
quatro manifestos. Confronta ON-A e ON-B com a média dos OFFs e seu piso visual. Mede somente
`rawMilliseconds` da fila direta, sem substituir por timestamps suavizados. Publica mediana,
p95 interpolado e extremos dos passes Local, CSM+Local e Frame GPU, mais CPU e footprint.
Os deltas dos contadores são conferidos novamente pelo comparador.

Checks do controle: Release completo **73/73**, 111,44 s (renderer 8,62 s; borda 46,68 s).
Editor Debug compila e o renderer passa (**2/2** com fixture), 32,86 s. Dois negativos
restaurados: ignorar a política reprova no caminho realmente executado; remover a validação
da política reprova na borda. Nenhum timeout ou limpeza de auxiliares nesta rodada.

### A/B isolado medido — 2026-11-08

RTX 3060 Ti, Release limpo **`e3506ea`**, protocolo **21**, 13:21:10–13:24:18
(America/Sao_Paulo). Um editor por vez, sem builds ou testes concorrentes. CSM e Local
indiretos ativos nos quatro braços, cache CSM desligado, mesma câmera/horário 16h,
1300×730 nativo, iluminação indireta e ReSTIR DI desligados. São 24 frames CPU e GPU-direct
distintos por braço: **192 amostras** no total e oito capturas científicas. Manifestos,
configurações e deltas dos contadores passaram no comparador versionado.

Relatório local e análise (mesmo nome com sufixo `-compared`):
`build/bin/Release/Captures/Validation/phase7-cross-owner-ab/phase7-cross-owner-2026-11-08T16-24-18-608Z.json`.
Os dois ONs importaram uma vez por ticket e não expandiram; os dois OFFs fizeram o inverso.
Em 1M, cada intervalo entre primeira/última amostras cobriu 46 frames, com deltas 0/46
importações/expansões em OFF e 46/0 em ON. Conteúdo DEFAULT, staging, upload e readback do
Local permaneceram idênticos em todos os braços, nas duas cenas.

Tempos **brutos** de Local, reunindo 48 amostras por estado:

- **10k:** mediana 0,505856 → 0,505856 ms; p95 0,516045 → 0,516096 ms. Sem ganho mensurável.
- **1M:** mediana 1,143808 → 1,088512 ms (**−0,055296 ms, −4,83%**);
  p95 1,359923 → 1,339597 ms. OFF-A/ON-A dão 1,143808/1,098752 ms; OFF-B/ON-B,
  1,135616/1,071104 ms. Ambas as repetições reduzem Local. O desvio de mediana entre os
  OFFs é 0,008192 ms e entre os ONs 0,027648 ms. O ON também contém um outlier de 4,112384 ms
  (máximo OFF 1,487872 ms); a conclusão é sobre a mediana, não ausência de stalls.

**Não houve ganho global demonstrado.** Em 1M, CSM+Local tem mediana 38,341120 →
38,797312 ms; o deslocamento de +0,456192 ms é menor que a variação entre repetições OFF
(0,731648 ms) e ON (1,611776 ms). O Frame GPU-direct vai de 59,661824 → 59,928064 ms,
também dentro do deslocamento entre repetições, mas o p95 observado sobe de 66,877491 para
69,570202 ms. Esses dados não autorizam promover um ganho do frame, nem atribuir a variação
global à cópia. Em 10k, o Frame vai de 3,040256 → 3,048448 ms, com p95 3,067750 →
3,571098 ms: tampouco há ganho global a declarar.

O custo grande desta cena permanece em outros lugares: medianas do CSM entre 36,57 e
38,79 ms e de `BuildDrawLists` na CPU entre 155,94 e 157,52 ms nos quatro braços de 1M.
A partilha economiza uma expansão e paga a cópia; não elimina a varredura CPU nem o trabalho
de raster/culling do CSM. Não é uma correção de FPS para esse fixture.

Pixels: 10k ficou idêntico nos quatro braços. Em 1M, OFF-A↔OFF-B tem erro médio 0,000463
(canais 0–255), ON-A↔média OFF 0,000459 e ON-B↔média OFF 0,000518; máximos 8/6/11.
Ambos os ONs passam no piso/tolerância adotados. As imagens ON de ambas as escalas também
foram inspecionadas: contêm a geometria sintética e céu, sem falso-verde de viewport preto.
Os mapas CSM/spot/cube continuam com comparação exata no teste de hardware.

Seis relatórios derivados inválidos foram recusados pelo comparador: timestamp bruto
ausente, CSM desligado numa amostra, frame GPU repetido, resolução divergente no manifesto,
política de captura errada e deltas de fonte incoerentes. Originais e manifestos preservados.
O helper dos negativos inicialmente esbarrou no encoding cp1252 do console; foi refeito
com saída UTF-8 e as seis recusas foram verificadas pelo motivo específico. Não houve
modificação de código para melhorar os números da rodada.

A medição líquida desta partilha está concluída: benefício local pequeno em 1M, neutro em
10k e **sem promoção do custo global da Fase 7**. Partilha com main view e o custo restante
de CPU/CSM continuam pendentes. As sessões de validação foram encerradas.

## Auditoria de picking e outline após reuso — 2026-11-08

O picking já captura `{GpuHandle, Id}` em uma tabela própria do passe; o texel guarda seu
índice compacto. A resolução passa por `FScene::ResolveCapturedIdentity`. A seleção guarda
Id e reobtém o índice por `FindObject` em `OnSceneStructureChanged`. Esta fatia acrescenta
prova no hardware, sem alterar o algoritmo de produção. As únicas mudanças nos headers dos
passes são os friends do acesso de teste já usado pelo renderer.

O bloco novo é autocontido no fim de `Smile.RendererIdentity`: esconde o fixture anterior e
cria três cubos privados, sem salvar cena/sidecar. O cubo precedente é removido pela API do
renderer, o selecionado muda de índice e seu vizinho recebe a residência realmente reciclada
(slot igual, generation maior). As máscaras R8 de seleção são lidas de volta e comparadas
byte a byte com referências de submissão CPU (transforms bindless já ativos). As duas
referências precisam ser não vazias, conter
fundo, diferir entre si e ocupar os lados de tela previstos independentemente da engine.
Depois de habilitar main view/GPU culling, o objeto correto continua com a mesma máscara.

Na remoção do próprio selecionado, há um clique copiado e ainda não consumido. O helper lê
o texel GPU após a fence e exige hit não zero, linha válida da tabela, Id e handle do objeto
que será removido. Só então ocorre remoção, coleta e duplicação pelo caminho de produção.
O ocupante novo recebe o mesmo slot com generation maior e é colocado na mesma posição de
tela do antigo. O clique antigo precisa chegar com índice −1, sem ser cancelado ou aceito
como a nova identidade. Um clique novo precisa resolver o novo Id. A inspeção do texel drena
as filas para mapear com segurança; esta prova é de resultado **não consumido** atravessando
a mutação, não de GPU ainda em voo durante a leitura de teste.

Após excluir a seleção, o backbuffer final precisa coincidir com um tonemap de referência,
sem overlays, feito sobre o **mesmo HDR do mesmo frame**. Com seleção ativa, precisa diferir.
O controle positivo impede um helper que compare o mesmo backbuffer duas vezes de ficar
verde. A primeira versão comparava frames distintos (intensidade normal/zero) e falhou;
igualar só a fase temporal não bastou. O teste final não relaxa tolerância: elimina a variação
entre frames usando o mesmo conteúdo HDR e exige igualdade exata quando não há seleção.

Há uma razão funcional para manter o caminho CPU limitado do outline: a silhueta selecionada
é intencionalmente desenhada sem depth e deve aparecer através de um oclusor. O teste move
um cubo maior para a frente, confirma por picking que ele cobre o centro e lê o slot exato
do selecionado no resultado do main view GPU. Esse slot precisa conter **0xFFFFFFFD**, rejeição
por HZB atual. Mesmo fora da lista visível GPU, sua máscara selecionada deve continuar idêntica
à referência. Alimentar o outline pela lista pós-HZB perderia esse comportamento.

O picking conserva a lista CPU frustum-cullada sob demanda; o outline recebe somente o item
selecionado por Id, montado no laço existente, com MVP sem jitter e CB próprio. Não há nova
varredura, formato de superfície, shader, readback em produção nem readback roteando draws.
A migração para visible stream só cabe onde preservar esses contratos; não é justificável
substituir indiscriminadamente esses dois consumidores pela lista pós-oclusão.

Seis regressões temporárias foram detectadas pelo motivo esperado e restauradas: manter o
índice anterior à remoção (máscara do vizinho), resolver pick só pelo slot (ocupante novo),
usar modelo identidade para o selecionado (referências inválidas), omitir outline no caminho
com culling GPU (máscara errada), omitir o draw fullscreen de composição e falsificar a
referência copiando o próprio backbuffer. Os dois últimos reprovam pelo controle positivo de
cor, mesmo com máscaras corretas. Um negativo inicial zerava apenas o alpha da borda, mas o
shader conserva o preenchimento via FillStrength: isso não omite composição. Foi substituído
pela omissão do draw, e as seis mutações foram refeitas contra os fontes finais.

O gate de identidade de picking/outline após reuso fica coberto. Não há promoção de custo,
migração cega para a lista visível GPU ou alteração do comportamento de seleção nesta fatia.

Build completo e suíte Release **73/73**, 131,32 s. Editor Debug compila e o renderer passa
(**2/2** com fixture), 35,24 s, sendo 34,67 s no renderer. Após restaurar as seis mutações,
o teste alvo também passou novamente em Release. Não houve timeout ou limpeza de auxiliares.
Esta é prova do renderer nativo em hardware, não automação dos cliques/bridge Qt. Os snapshots,
texturas de referência e inspeções de slots existem somente no teste; a operação normal do
editor não ganha esses readbacks. Os gates de custo e a avaliação de partilha com main view
continuam abertos, conforme os resultados de desempenho acima.

## Separação do custo do CSM — 2026-11-08

A rodada de partilha isolada encontrou 36–39 ms no CSM da sintética de 1M, mas o tempo
agregado não distingue geração de comandos de rasterização. `DrawCasters` agora grava
intervalos disjuntos `CSM stream S0..S3/D0..D3` e `CSM raster S0..S3/D0..D3`. S/D indicam
estático/dinâmico. O primeiro envolve a chamada Build do stream (incluindo a expansão/máscara
compartilhada na primeira view); o segundo envolve ExecuteIndirect e o complemento CPU.
Clears, cópias de cache e terreno externo a DrawCasters ficam no restante do tempo pai.
Não se deve atribuir automaticamente esse restante a largura de banda.

O diagnóstico revelou um defeito anterior no profiler: acima de 96 escopos, Begin era
descartado sem registrar sua contrapartida. O End do filho descartado podia fechar o pai
antes da hora. `DroppedScopeDepth` conserva esses pares sem consultas ou alocações extras.
`Smile.GpuProfiler` reproduz o defeito em WARP com timestamps independentes ao redor de uma
cópia de 4 MiB: o timestamp final do pai precisa vir depois dessa cópia. O código antigo
reprova; a correção também preserva hierarquia, frame de origem e o próximo frame RAII.

O teste do renderer exige marcadores nos quatro casters estáticos, diferencia o caminho
clássico (sem geração de stream) e exige ausência dos dois grupos no cache estático em
repouso. O negativo que omite o marcador de geração foi detectado e restaurado.

`validate:gpu-driven:phase7-csm-breakdown -- --1m` reutiliza o A/B de partilha no mesmo
executável, mantendo ambos os owners indiretos, câmera, iluminação e cache desligado.
O relatório marca `csmBreakdown`; coleta e comparação exigem oito escopos distintos em
cada amostra estática, `rawMilliseconds` e soma dos filhos dentro do pai. A comparação
publica medianas/p95 por etapa e cascata, sem interpretar EMA como amostra independente.
O protocolo continua 21: a lista de timestamps já aceita nomes de passes variáveis.
Esta instrumentação não muda geometria, culling, resolução de sombra ou política de cache.

### Medição na RTX 3060 Ti

Executável limpo **0723cdb**, protocolo 21, uma instância de editor por vez e nenhum build
ou teste concorrente. Foram 192 amostras distintas, 96 por cena (quatro braços de 24),
oito capturas e os mesmos controles da rodada anterior: 1300×730, bookmark 1, 16h,
GI/DI desligadas, CSM e Local indiretos e cache de cascatas desligado. O A/B altera somente
a partilha da expansão CSM→Local; não é um A/B de uma nova otimização de raster.

Em **10k**, as medianas por braço do CSM ficaram em 0,367–0,369 ms. Agrupando as 96
amostras, a mediana da geração é 0,0848 ms, da etapa de draws 0,2587 ms e do restante
0,0242 ms. Raster/draws representa mediana de 70,39% do tempo pai.

Em **1M**, as medianas por braço do CSM ficaram em 31,506–33,038 ms. Agrupando as 96:

- CSM inteiro: mediana **32,638 ms**, p95 36,343 ms;
- geração de comandos: mediana **1,165 ms**, p95 1,748 ms;
- etapa de draws: mediana **31,385 ms**, p95 35,150 ms;
- restante do pai: mediana **0,0287 ms**, p95 0,0329 ms.

São medianas calculadas independentemente, não parcelas que devam somar a mediana do pai.
A proporção calculada **por amostra** tem mediana **96,52%** na etapa de draws. Só o raster
da cascata 2 representa **66,49%** do CSM inteiro; sua mediana por braço foi 20,923–22,351 ms,
contra 8,830–9,254 ms da cascata 1, 0,620–0,650 ms da 0 e cerca de 0,002 ms da 3.
Essa etapa contém processamento dos comandos, vértices e rasterização; os timestamps
não isolam fill rate, tráfego, shader de vértice ou command processor entre si.

O alcance da conclusão é concreto: reduzir apenas o custo de gerar streams tem pouco
espaço para corrigir o CSM dessa cena. Isso orienta onde otimizar **se o orçamento de cenas
representativas exigir**: casters, especialmente na cascata 2, com rejeição conservadora de
receivers e A/B visual/de profundidade. Primeiro é preciso medir cache ativo e movimento em
cenas reais. O estresse 1M sem cache, isoladamente, não decide essa prioridade.
A lista pós-HZB do main view não serve de lista de casters:
objetos fora da câmera ainda podem projetar sombra nela. A política de pancaking e o
cache estático continuam obrigatórios. Não alterei esses algoritmos nesta medição.

A partilha Local repetiu ganho pequeno: 1,011→0,950 ms de mediana (−0,061 ms, −6,03%).
A soma CSM+Local mudou apenas 0,027 ms, menor que o drift de repetição de 0,847/1,218 ms.
Não há ganho global demonstrado. Os 31–33 ms desta rodada e os 36–39 ms da sessão anterior
também não são prova de ganho: são sessões diferentes, sem um controle que isole a diferença.

As capturas 10k são idênticas. Em 1M, erro RGB médio dos braços ON contra a média OFF foi
0,000390/0,000400, abaixo do ruído OFF↔OFF de 0,000462 (canais 0–255). As capturas ON das
duas escalas foram inspecionadas: geometria presente, sem viewport vazio. Todos os filhos
ficaram dentro do pai. Três mutações adicionais do relatório medido foram recusadas:
remover uma etapa, sobrepor sua duração ao pai e remover o timestamp bruto deixando a EMA.
Um relatório antigo válido sem etapas também é recusado quando exige breakdown.

Artefatos locais: `build/bin/Release/Captures/Validation/phase7-cross-owner-ab/`:
`phase7-cross-owner-2026-11-09T00-38-19-825Z.json` e o correspondente `-compared.json`.
A data do nome é UTC; a coleta ocorreu em 08/11 à noite em São Paulo. O comparador publica
os agregados em `csmBreakdownPooled`, além dos resultados por braço e por cascata.

Build completo e suíte Release **74/74**, 114,05 s. Editor Debug compila; renderer e
profiler passam com o fixture (**3/3**, 33,65 s). TypeScript/check de sintaxe e diff limpos.
O editor criado para a coleta foi fechado. A Fase 7 continua **não promovida**: diagnóstico
e correção do profiler estão fechados; a redução de custo dos casters e a avaliação de
partilha com main view continuam abertas.

## Gate de uso representativo — 2026-11-08

O estresse de 1M com cache desligado não define sozinho o orçamento de um jogo. Antes de
alterar o algoritmo de culling, o benchmark manual `SmileShadowWorkloadBenchmark` mede as
cenas autoradas Bistro exterior e Emerald, no bookmark 1 de cada uma, sem salvar alterações.
Usa somente APIs públicas do renderer e roda em janela nativa oculta, sem Qt nem simulação
de gameplay. Não cria novos readbacks que decidam draws nem altera código de produção.

Cada comparação é OFF/ON/OFF/ON da submissão CSM, mantendo main view/culling e sombras locais
indiretos. A partilha de fonte CSM→Local fica desligada nos quatro braços para não confundir
troca de submissão com disponibilidade da fonte. Cada braço aquece pelo menos 64 frames
e dois segundos de parede, depois mede 120 frames consecutivos. Isso evita uma janela de
aquecimento de só poucos milissegundos quando o renderer isolado está muito rápido.
Os inputs avançam num percurso virtual de 60 Hz, independentemente do throughput medido:
câmera a 1,5 m/s com rotação de 3°/s, até oito renderáveis próximos não emissivos oscilando
0,5 m, e sol avançando à taxa de um dia de 600 segundos. O relógio de parede continua livre;
o benchmark não limita FPS nem pressupõe que a engine sustente 60 Hz.

As peças dinâmicas são escolhidas por distância e tamanho no conteúdo existente. Sua
mobilidade muda uma vez por braço; os ticks atualizam transform/bounds e notificam as regiões
GI, sem invalidar indevidamente o cache estático. Os nomes e identidades ficam no relatório.
Isso representa props rígidos animados, não personagens com skinning ou vegetação com wind.

O regime isolado cobre repouso, câmera, peças dinâmicas, sol e os três juntos, com cache
ligado. Há um controle estático sem cache. O regime `raster_gi` repete repouso e combinado
com GI ReSTIR/SHaRC, reflexos, AO e NRD; DI continua raster para consumir os mapas de sombra.
Ambos usam 1300×730 nativo, sem TAA/upscaling, chuva, água, nuvens ou fog volumétrico.
Esses controles tornam a comparação reproduzível, mas não representam todas as features
ou todos os jogos possíveis em produção.

CPU e timestamps GPU são associados pelo frame global de origem, depois da latência do
profiler, sem parear F com F−2. O CSV conserva a identidade efetiva das duas fontes, inputs
observados, refresh mask, draws/chamadas, canários, tempos de preparação CPU, fila direta GPU
e duração de RenderFrame+Present incluindo esperas. Esse último número não inclui Qt,
animação do benchmark fora do renderer, física, scripts ou o resto de um game loop.
Não se deve somar CPU e GPU como se fossem etapas necessariamente seriais.

Repouso exige cache sem redraw. Movimento exige atualização real de sombra, e o regime GI
exige scopes efetivos de GI e reflexos. Os braços recebem a mesma trajetória observada.
O contador periódico interno do cache não é reiniciado artificialmente: a repetição OFF/ON
permite observar sua variação. P95 descreve os frames do percurso; não é um intervalo de
confiança que trate frames consecutivos como observações independentes.

Capturas dos estados finais de repouso/combinado usam o preset Gameplay (não altera NRD),
reset determinístico e 128 frames fixos de aquecimento. São provas do estado final assentado,
separadas da medição em movimento; não provam paridade visual de cada frame do percurso.
Um controle com CSM desligado tem de mudar a imagem. A comparação verifica proveniência,
ruído de repetição OFF↔OFF e os dados brutos antes de publicar medianas/p95.

Comandos: compilar `SmileShadowWorkloadBenchmark` em Release e executar
`npm run validate:gpu-driven:phase7-production` em `Tools/SmileMCP`; o comparador é
`compare-gpu-driven-phase7-production.py <run.json>`. `--smoke` é apenas desenvolvimento:
dois percursos curtos, aceita build dirty e não produz evidência visual promovível.
O runner recusa uma sessão de editor/benchmark já aberta e exige árvore/build limpos na
medição completa. O benchmark não entra no ctest normal, pois é uma coleta longa no hardware.

Na validação do aparato, Bistro e Emerald passaram os dois percursos curtos em Release;
Bistro também passou em Debug, sem erros registrados. Os testes existentes de renderer e
profiler passaram novamente (3/3 com fixture). Nove mutações isoladas dos dados de coleta
foram recusadas pelo motivo esperado: associação CPU/GPU incorreta, passo duplicado, câmera,
objetos ou sol congelados, cache estático acordado, caminho efetivo errado, GI vazando no
regime isolado e peças dinâmicas que nunca chegam a um draw. Os contadores GPU de casters
dinâmicos são explicitamente telemetria atrasada, usados só como controle de atividade;
não entram na associação temporal das durações. As amostras smoke não promovem desempenho.

### Auditoria da pose de captura — 2026-11-09

A rodada completa inicial em `da07274` terminou com 7.680 pares de frames e 34 imagens,
mas o gate inicial só comparava igualdade dos ângulos entre braços. Ao passar a confrontar
o manifesto com a orientação solicitada, ela foi recusada: `CollectCaptureState` convertia
para graus uma câmera cujos getters já devolvem graus. Câmera, pixels e tempos estavam no
ponto de vista correto; os ângulos registrados estavam multiplicados por aproximadamente
57,3. É um defeito de proveniência anterior ao benchmark, agora reproduzido no teste do
coletor de produção dentro de `Smile.RendererIdentity`.

O produtor foi corrigido; o comparador também exige FOV e baseline efetivos e confere cada
captura contra posição, orientação e hora finais do braço medido. A rodada inicial em
`phase7-production/2026-11-09T01-09-49-961Z` tem um `INVALIDATED.txt`; seus arquivos brutos
foram preservados. Ela não é o baseline final. A coleta limpa será repetida, sem corrigir
os JSONs históricos por fora. O teste negativo original ficou vermelho pelo motivo exato,
sem depender de inspeção da imagem. Ver também a correção no protocolo de captura.

Após a correção: build completo e suíte Release **74/74**, 115,52 s; editor/benchmark Debug
compilam e o teste do renderer passa com fixture (**2/2**, 36,26 s). O novo caso reproduziu
primeiro o código antigo em vermelho e passou nos dois builds com os getters em graus.

### Suspensão durante a coleta — 2026-11-09

A repetição em `4ce4c91` corrigiu os ângulos, mas a Emerald atravessou uma suspensão:
um frame registrou 13.818.103,19 ms de parede e 13.819.980,65 ms no timestamp GPU. Mediana
e p95 sozinhos esconderiam esse frame numa sequência de 120. O artefato
`phase7-production/2026-11-09T15-40-15-567Z` foi preservado com `INVALIDATED.txt`; nenhuma
amostra foi excluída para fazer o relatório passar. A Bistro desse processo teve máximo
de 17,0113 ms de parede, mas a rodada completa de duas cenas não é promovida por partes.

O comparador agora publica também mínimo/máximo e recusa o gate inteiro se um frame de
parede ou GPU alcançar 1.000 ms. Esse é um limite de validade do benchmark de regime
estável depois do aquecimento, não uma maneira de esconder stalls de um jogo: a medição
bruta continua no arquivo e exige nova rodada. O próprio artefato interrompido reproduz
a recusa, sem precisar fabricar o caso.

O executável manual pede `ES_SYSTEM_REQUIRED | ES_CONTINUOUS` apenas para sua thread e
restaura o estado anterior ao sair, inclusive por exceção. Não altera o plano global de
energia nem força a tela ligada. Isso evita suspensão automática por inatividade durante
a coleta; uma suspensão solicitada pelo usuário continua sendo respeitada e invalida a
rodada se atravessar uma amostra. A repetição final usa essa proteção temporária, conforme
o [contrato de SetThreadExecutionState](https://learn.microsoft.com/en-us/windows/win32/api/winbase/nf-winbase-setthreadexecutionstate).

### Restauração diferida da captura no aparato — 2026-11-09

A entrega do PNG não é uma barreira de restauração dos settings: o renderer devolve
relógio/settings no próximo `UpdateFrameCapture`, antes de gravar o frame. Meu helper
retornava assim que recebia o resultado. No próximo braço, ele configurava 16h e o
primeiro frame do aquecimento podia restaurar a hora final do braço anterior (16,0793h).
O percurso medido ainda aplicava os inputs corretos, mas o estado de aquecimento não
era o mesmo. O gate anterior não conferia essa pré-condição.

Uma asserção após o aquecimento reproduziu o defeito no caminho real da Bistro: o
primeiro braço combinado terminava; o seguinte falhava com
`capture restore changed benchmark warmup time`. O helper agora executa o frame de
restauração antes de devolver controle ao próximo braço. `warmupHours` é observado,
exigido igual a 16h e registrado em cada linha do CSV. O comparador também confere esse
campo e respeita os marcadores `INVALIDATED.txt` dos predecessores. A rodada em
`2026-11-09T19-44-37-868Z` foi preservada como predecessora, sem promoção.

### Resultado da repetição controlada — 2026-11-09

**Tempos e controles válidos; gate visual completo reprovado.** Build limpo **c7b97ff**,
RTX 3060 Ti, duas cenas, 7.680 pares CPU/GPU e 34 PNGs. A coleta de 16:55–16:59 (São Paulo)
terminou sem suspensão. Cada CSV registra 3.840 frames e `warmupHours = 16` em todos eles.
O máximo de parede/GPU foi 18,056/18,073 ms na Bistro e 19,355/18,639 ms na Emerald, muito
abaixo do limite de interrupção. Pose final, FOV, hora, caminho efetivo e execução de GI/
reflexos foram conferidos pelo comparador. Nenhum erro foi registrado pelo renderer.

A Bistro tem 1.592 renderáveis, a Emerald 2.479; portanto estas são referências de conteúdo
real com poucos milhares de instâncias, não cobertura de todo jogo ou hardware possível.
Medianas GPU do CSM no braço indireto:

- repouso com cache: **0 ms** nas duas cenas (p95 até 0,001 ms);
- só oito peças dinâmicas: **0,364 ms** na Bistro e **0,301 ms** na Emerald;
- câmera + peças + sol, regime isolado: **1,473 / 1,439 ms**;
- mesma combinação com GI/reflexos/NRD: **1,772 / 1,696 ms**, p95 **3,397 / 3,400 ms**;
- controle sem cache: **3,472 / 2,895 ms**.

O caminho indireto não ganhou universalmente. Com apenas as peças dinâmicas, o CSM clássico
custava 0,241/0,073 ms: o indireto acrescentou 0,123/0,228 ms. No combinado com GI, o CSM
clássico custava 1,343/1,322 ms, contra 1,772/1,696 ms do indireto. A preparação CPU das
listas caiu de aproximadamente 0,10–0,12 ms para 0,0001 ms, mas isso não autoriza somar CPU
e GPU nem declarar que o frame melhorou.

No combinado com GI, o frame GPU inteiro foi 15,949→15,916 ms na Bistro, diferença menor
que o drift de repetição de 0,108 ms. Na Emerald foi 16,249→16,457 ms (+0,208 ms; drift
até 0,131 ms). RenderFrame+Present foi 15,937→15,907 e 16,264→16,420 ms, respectivamente.
Não há ganho global demonstrado; a escala testada revela custo adicional pequeno na GPU.
Esses números são a 1300×730, sem Qt/game loop, e não certificam 60 FPS de um jogo completo.

Há uma hipótese concreta para o próximo diagnóstico de custo pequeno: além da geração de
streams, o caminho GPU usa `HasDynamic` conservadoramente para copiar as quatro cascatas
estáticas para runtime. O clássico usa a visibilidade CPU por cascata e pode copiar menos.
Isso está no código de CopyMask, mas esta rodada não isola causalmente o custo dessas cópias.
Não se deve atribuir toda a diferença a dispatch, fill rate ou quantidade de triângulos.

**Resultado visual, sem relaxar tolerâncias:** todas as capturas da Bistro passaram. Na
Emerald, o regime isolado passou (repouso idêntico; combinado com erro RGB médio máximo
0,001686, em canais 0–255). O controle CSM desligado alterou fortemente ambas as imagens,
confirmando consumo real das sombras. As capturas com GI passaram exceto **Emerald /
raster_gi / combined / on_b**: 0,526870% dos pixels tiveram erro máximo de canal acima de 5,
contra limite de 0,519362%, calculado sobre o OFF↔OFF de 0,415490% com fator 1,25.
O erro RGB médio foi 0,187335, frente a 0,187988 no OFF↔OFF. As imagens foram inspecionadas:
há geometria e sombras, sem viewport preto. A origem dessa cauda ainda não foi determinada;
variação do indireto e interação com a troca do caminho continuam hipóteses, não diagnósticos.

O comparador agora preserva os tempos num relatório explicitamente vermelho:
`runtimePassed: true`, `comparisonPassed: false`, `passed: false`, com `imageFailures`
nomeando caso, braço, métrica e limite. O CLI continua saindo com código 1. O positivo
Bistro, analisado separadamente como teste do status, sai com código 0; isso não substitui
o resultado da matriz completa. Não houve aumento de tolerância, descarte de amostra ou
nova rodada escolhida até ficar verde.

Artefato final: `build/bin/Release/Captures/Validation/phase7-production/2026-11-09T19-55-19-135Z/`
(`run.json`, `compared.json`, CSVs, manifestos e PNGs por cena). O executável de benchmark
encerrou e devolveu a requisição temporária de energia ao estado anterior.

**Decisão de escopo:** os 32 ms da sintética 1M sem cache ficam como estresse de escala,
sem impor por si uma grande reformulação de culling. A medição de uso representativo está
registrada com o custo adicional observado e a falha visual aberta. GPU CSM continua opt-in;
o padrão CPU não mudou. A Fase 7 permanece não promovida: faltam resolver o gate visual
com GI, a política/custo das cargas pequenas e a avaliação de partilha com main view.

## Controle da diferença com GI — 2026-11-09

Antes de atribuir a cauda da Emerald a uma regressão de CSM, o diagnóstico acrescenta um
controle **CPU↔CPU**, com o mesmo percurso combinado e GI/reflexos/NRD do experimento original.
O roteiro e os limites de imagem permanecem iguais. Cada bloco tem quatro braços
`cpu_a/cpu_b/cpu_c/cpu_d`: todos mantêm CSM clássico, com estado efetivo conferido em cada
frame e manifesto. O piso vem de `a↔c`, e `b/d` são comparados à média de `a/c`, exatamente
nas mesmas posições usadas antes para os dois braços indiretos.

O número foi fixado antes da coleta: **três blocos independentes**, cada um abrindo a Emerald,
com quatro capturas de 128 frames e os mesmos 120 passos medidos. Todas as saídas, verdes
ou vermelhas, são preservadas. O modo é declarado em metadata/run e os nomes dos braços
não fingem que houve uma troca GPU. Os tempos do controle são agrupados por posição de
referência/repetição, sem rotulá-los como ganho de submissão.

Comando: `npm run validate:gpu-driven:phase7-visual-control`. O controle não altera o renderer,
não promove a rodada original e não aumenta tolerâncias. A fonte também foi conferida:
GI, reflexos e NRD recebem `TemporalSampleIndex`, e o setter CSM não reinicia outros
históricos a cada troca; não há evidência, até aqui, para culpar um contador absoluto no NRD.

### Controle CPU e entrada temporal do NRD — 2026-11-09

Os três blocos predefinidos terminaram no build limpo `c0eb4a9`, sem editor concorrente.
Artefato: `build/bin/Release/Captures/Validation/phase7-production/2026-11-09T20-23-17-080Z-cpu-control/`.
O primeiro e o terceiro passaram; o segundo reprovou no limite visual (0,386723% acima
de 5, limite 0,359852%). Todos os braços usaram CSM CPU. Logo uma falha do comparador
também ocorre sem trocar o caminho de sombras; isso não absolve a implementação GPU nem
promove a matriz original.

Uma entrada não controlada foi confirmada na versão local do SDK (`NRDSettings.h` e
`InstanceImpl.cpp`): `timeDeltaBetweenFrames == 0` seleciona o relógio interno suavizado.
`FNrdDenoiser::SetFrame` deixava o valor em zero. O SDK usa esse intervalo para a escala de
framerate e acumulação; semente determinística, sozinha, não controla esses parâmetros.

A sessão de captura agora passa o mesmo 1/60 s do protocolo (em ms) aos dois NRDs.
Fora da sessão, zero preserva o comportamento existente. O teste observa os valores
efetivamente enviados ao SDK e versões de aplicação, incluindo retorno ao modo automático.
Antes da correção, ficou vermelho em `indirect NRD capture uses wall-clock timing`.

Próxima coleta predefinida após a correção: novamente três blocos CPU de controle, seguidos
de uma matriz representativa completa Bistro/Emerald. Mesma contagem de frames, mesmos
limites e retenção de todos os resultados. Isso mede o efeito da correção; não autoriza
descartar uma repetição vermelha ou subir tolerância. A origem inteira da variação com GI
ainda não está fechada, e a Fase 7 permanece não promovida.

### Resultado após controlar o relógio NRD — 2026-11-09

Build limpo `8a013f8`, RTX 3060 Ti, sem editor, compilação ou testes concorrentes. Os dois
experimentos previstos foram executados uma vez cada, sem escolher uma rodada até passar:

- Controle de três blocos CPU: `phase7-production/2026-11-09T20-33-21-925Z-cpu-control/`.
  O bloco 0 reprovou em `cpu_b` e `cpu_d`; os blocos 1 e 2 passaram. No bloco 0 os valores
  acima de 5 foram 0,323288% e 0,817597%, contra limite de 0,312039%. O CLI saiu com 1.
- Matriz representativa Bistro/Emerald: `phase7-production/2026-11-09T20-34-56-379Z/`.
  **7.680 pares de frames e 34 capturas; todos os controles de runtime e de imagem passaram.**
  `runtimePassed`, `comparisonPassed` e `passed` são verdadeiros; o CLI saiu com 0.

Os caminhos são relativos a `build/bin/Release/Captures/Validation/`. Os artefatos anteriores,
inclusive o A/B vermelho, permanecem intactos. Nenhuma tolerância foi aumentada e nenhum
frame foi descartado. As capturas ON finais de ambas as cenas foram inspecionadas: geometria,
folhagem, iluminação e sombras presentes, sem viewport preto.

No combinado Emerald+GI, o piso OFF↔OFF teve 0,380927% dos pixels acima de 5; ON-A/ON-B
contra a média OFF deram 0,208219%/0,242571%, abaixo do limite de 0,476159%. Erro RGB médio
0,132437/0,149222, contra 0,180799 no OFF↔OFF. Na Bistro, os mesmos percentuais foram
0,004636%/0,007060%, contra piso 0,007060% (prevalece o limite mínimo de 0,05%).

Isso aprova **a matriz coletada**, não prova que o relógio NRD era a única causa nem torna
o comparador imune a falso positivo. O controle CPU vermelho permanece uma limitação da
régua para essa cauda do GI. Não é evidência de regressão específica de CSM GPU. Ainda
não foi isolado se o restante vem das inserções concorrentes do cache, de outro estado
temporal ou de outra fonte; o comentário existente do radiance cache documenta sensibilidade
ao escalonamento, mas não estabelece causalidade para esta rodada.

No combinado com GI, medianas CSM CPU→GPU: **1,335808→1,806336 ms** na Bistro e
**1,303552→1,795072 ms** na Emerald. Frame GPU: 15,344128→15,318016 e
15,425536→15,502848 ms. Os deslocamentos de −0,026112/+0,077312 ms ficam dentro da
variação das repetições (ON Bistro 0,057856; OFF Emerald 0,317440 ms). Portanto **não há
ganho global demonstrado**. `ShadowLists` CPU cai de 0,102000/0,106550 para 0,000100 ms;
isso não autoriza somar economia CPU com custo GPU. CSM em repouso continua com mediana zero.

Release completo **74/74**, 75,40 s. Editor Debug compila e o renderer passa com fixture
(**2/2**, 33,24 s). Os negativos anterior ao conserto e direto com tempo zero ficaram
vermelhos nos respectivos denoisers. Fora da captura, ambos voltam a receber zero.
Todos os processos de benchmark foram encerrados; a requisição temporária de energia
foi devolvida pelo encerramento normal dos executáveis.

### Política para cenas pequenas e avaliação da fonte do main view

**Política mantida: CSM CPU por padrão, GPU opt-in por perfil medido.** A matriz acima não
justifica habilitar GPU automaticamente nessas duas cenas. Não entra um limiar arbitrário
por quantidade de objetos: tamanho de casters, classes, pools, cascatas e atividade do cache
também alteram o custo. Isso define a rota segura atual; não finge corrigir o overhead GPU
nem promove o gate global de custo. A promoção de defaults continua sujeita à medição.

A avaliação de partilha com main view não identificou justificativa para adicionar outra
cópia agora. `IndirectMainView.Record` grava antes das sombras; seu `ExpandedSlots` é depois
alterado pelo frustum e reutilizado no late HZB. Exportar essa lista já filtrada perderia
casters fora da câmera. Uma fonte compartilhável teria de preservar a expansão **anterior**
ao culling, imutável, junto dos contadores e tickets de frame/publicação/candidatos; não é
ligar o ponteiro já usado por CSM→Local. Preservá-la custa até 4 B por candidato e cópias/
barreiras adicionais, ou exige extrair a posse para um produtor comum.

A evidência disponível não mede essa nova arquitetura: a partilha CSM→Local existente
economizou cerca de 0,055–0,061 ms em 1M, sem ganho global demonstrado; no estresse CSM,
96,52% do tempo estava nos draws. Logo não atribuí à partilha global uma economia medida,
nem a implementei para tentar resolver o custo de raster. O produtor espacial da Fase 8
é o ponto previsto para reavaliar uma fonte bruta comum, com A/B próprio antes de adotá-la.
O main view permanece independente. A Fase 7 segue **não promovida**: há cobertura funcional
e um A/B representativo verde, mas o custo global e a robustez visual sob GI continuam sem
aprovação geral.

## Continuação: reset DDGI da captura — 2026-11-10

A inspeção dos manifestos do controle CPU anterior encontrou uma entrada ainda diferente:
no bloco `2026-11-09T20-33-21-925Z-cpu-control/emerald_cpu_control_0`, as janelas DDGI finais
começavam em **16576, 16896, 15168 e 13440**, apesar da mesma pose e semente. Isso era possível
porque o reset de histórico só armava histerese zero, preservando o agendador e os dados de
relocação/classificação. É defeito de controle de captura confirmado, não atribuição da
causa inteira da cauda visual.

`5fdc4ab` separa o reset forte da captura da invalidação normal. O teste de hardware foi
escrito primeiro e ficou vermelho em `DDGI deterministic reset preserved previous scheduler
phase`. Depois da correção, lê os atlas e os dois buffers de sondas após semear conteúdo
não zero, exige os valores iniciais e executa duas capturas após quantidades diferentes de
frames anteriores. Os quatro primeiros agendamentos reais e o início do serial devem ser
iguais; a gravação pendente precisa ser consumida pelo renderer.

`0917b63` acrescenta `captureResetContract: 2` ao benchmark. O comparador exige que os
agendamentos e as configurações DDGI concordem. Um controle antigo verde continua verde
sob contrato 1; declarar contrato 2 sobre ele é recusado por agendamentos diferentes.
`true` não é aceito como número de versão. Os artefatos originais não foram alterados.

Há alterações paralelas em ReSTIR DI no checkout principal. Foram preservadas, sem staging,
rollback ou inclusão nestes commits. A compilação e as medições desta rodada usam o commit
limpo `0917b63` em `build/phase7-capture-isolated`, com os assets originais disponíveis para
leitura e outputs próprios. Isso impede que shaders em edição entrem no A/B por acidente.

Coleta fixada antes de medir: três blocos CPU de quatro capturas na Emerald e uma matriz
completa Bistro/Emerald, com os mesmos 120 passos e 128 frames de captura dos experimentos
anteriores. Todas as saídas serão preservadas; nenhum limite visual foi alterado.

### Validação concluída; coleta impedida por concorrência

Release isolado completo: **74/74**, 70,57 s. Debug: build do editor/renderer/cooker e
**2/2** com fixture, 70,87 s. Esses tempos são duração dos checks, não evidência de ganho
de renderização. A duração maior em Debug não é usada como benchmark.

Seis regressões injetadas e restauradas foram detectadas: cursor global preservado, limpeza
do volume omitida, payload de limpeza não zero, chamada do renderer removida, limpeza dos
dados de relocação/classificação omitida e contagens adaptativas reiniciadas em zero em vez
de 64. As três últimas comprovam, respectivamente, a ligação no caminho real e a leitura
independente dos dois buffers. A árvore isolada voltou ao commit limpo `0917b63`.

O proprietário informou que Fable está testando DI. A checagem de concorrência, após os
checks e **antes de iniciar o benchmark**, detectou `SmileEditor` (PID 27348 naquela sessão)
e recusou a coleta com `Concurrent work blocks performance collection`. Nenhum bloco CPU
nem A/B novo foi iniciado; não há resultado visual ou de custo novo a publicar. A sessão
de Fable foi preservada. O trabalho de DI e esta correção não foram misturados no build.

**Retomada:** com o editor/testes DI encerrados e sem compilação concorrente, executar os
três controles CPU e o A/B completo na cópia isolada, usando seus próprios executável,
shaders e comparador. Conferir o stamp `0917b63`, contrato de reset 2 e agendamento igual
entre braços. Registrar todos os resultados. A Fase 7 permanece não promovida: o defeito
de reset foi reproduzido/corrigido/testado, mas seu efeito visual ainda não foi medido.

### Retomada medida e isolamentos — 2026-11-10

Com os testes DI encerrados e nenhum editor/processo de teste concorrente, a coleta foi
retomada na cópia isolada. O primeiro braço não conseguiu gravar o PNG: o caminho aninhado
chegava a 259 caracteres **antes** do `.tmp`, ultrapassando o limite do stream WIC.
Não houve captura completa nem resultado visual nesse conjunto, preservado em
`build/phase7-capture-isolated/build/bin/Release/Captures/Validation/phase7-production/2026-11-11T00-03-03-200Z-cpu-control/`
com `INVALIDATED.txt`. `ae49c03` permite `--out-root`, sem mudar o renderer ou o formato
da imagem, e as saídas seguintes usam `build/p7-ddgi/`.

Os nomes abaixo usam UTC; a coleta ocorreu em **10/11, 21:05–21:24, São Paulo**. Houve
pausas de compilação entre experimentos, nunca durante suas amostras. Todos usam a 3060 Ti,
contrato de reset 2, 120 passos por braço e 128 frames por captura. Todas as rodadas foram
preservadas. Somam **13.440 pares de frames e 82 capturas**; nenhuma amostra foi removida
ou tolerância alterada. O maior tempo de parede observado foi 25,2392 ms, sem suspensão.

- **Controle CPU normal**, build `ae49c03`, `2026-11-11T00-05-26-931Z-cpu-control/`:
  três blocos, 1.440 pares/12 PNGs. Os blocos 0 e 2 passaram; o 1 reprovou em B/D
  (0,793678%/0,331928% acima de 5, limite 0,265938%). A janela DDGI final agora é **12992**,
  contagem **2048**, igualmente em A/B/C/D. A entrada corrigida realmente ficou igual;
  a cauda visual continuou variando.
- **A/B representativo**, mesmo build, `2026-11-11T00-07-04-322Z/`:
  7.680 pares/34 PNGs. Emerald passou inteiro. Bistro reprovou em GI/repouso/ON-A
  (0,052055%) e GI/combinado/ON-B (0,056270%), ambos contra mínimo 0,05%.
  Todos os casos isolados de sombras passaram. `runtimePassed` é verdadeiro,
  `comparisonPassed`/`passed` falsos; CLI 1. Não substitui nem apaga o verde de `8a013f8`.
- **Cache desligado**, build `77911bc`, `2026-11-11T00-11-59-972Z-cpu-no-cache/`:
  três blocos CPU; NRD/GI/reflexos ativos e cache update/query efetivamente desligados.
  Blocos 0/2 passaram; bloco 1/B reprovou: 0,610221%, limite 0,572576%. Logo desligar
  apenas o cache não elimina o problema.
- **Cache desligado e DDGI sem responder aos hits**, build `0137b2c`,
  `2026-11-11T00-16-35-144Z-cpu-no-ddgi/`: usa o controle existente
  `SetGIMeasureTerminatorOff`, sem desligar o volume inteiro nem trocar o primário/fallback.
  NRD/GI/reflexos continuam ativos. Blocos 0/D e 1/B reprovaram (0,480295% contra 0,454821%;
  0,443098% contra 0,380005%); bloco 2 passou. A resposta do DDGI aos hits também não basta
  para explicar a variação. Isso não exclui cada consumidor possível do volume: por exemplo,
  o forward translúcido pode lê-lo diretamente.
- **Sem cache, sem terminador DDGI e sem NRD**, build `dd3e9e3`,
  `2026-11-11T00-22-45-710Z-cpu-no-nrd/`: os três blocos passaram. ReSTIR GI e reflexos
  executaram, com `denoiser: None`; o caminho local segue disponível. Os pares de teste
  tiveram 0,190095–0,416860% acima de 5; os pisos entre referências, 0,341728–0,445943%.
  Não ficou bit a bit repetível. A imagem foi inspecionada e tem ruído forte, com geometria,
  sombra e céu presentes: **esse verde não é solução de qualidade nem motivo para remover NRD**.

Os últimos três experimentos foram propostos antes de executar seus respectivos três
blocos. São controles de diagnóstico, não reexecuções escolhidas até o gate normal passar.
O comparador confere política declarada contra settings/manifesto efetivos. Seis negativos
derivados foram recusados: declarar cache/terminador/NRD diferentes do capturado, e mudar
um agendamento em cada um desses três regimes. Os modos válidos foram aceitos antes da
mutação. Dados originais não foram modificados.

No combinado com GI, CPU→GPU CSM: **1,378304→1,786368 ms** Bistro e
**1,323520→1,777152 ms** Emerald. A mediana do frame GPU caiu 0,617984/0,267776 ms,
mas o drift OFF da Bistro foi 1,585664 ms e os drifts Emerald 0,534528/0,550400 ms:
**nenhum ganho global demonstrado**. ShadowLists CPU cai de 0,1272/0,1050 para 0,0001 ms.
Não somar essas economias CPU a durações GPU. CSM CPU permanece padrão.

### Interpretação e próximo teste

O NRD local foi conferido no fonte: rotadores derivam de `CommonSettings.frameIndex` e
o passo de tempo já é explícito na captura. Não foi encontrado um novo RNG absoluto
indevido. Tampouco surgiram duas famílias de pixels idênticos por paridade: as 12 imagens
de cada regime tinham hashes de pixels distintos. Uma análise por paridade não demonstrou
que ela explique a cauda. Não se deve atribuir a falha a esse mecanismo sem outra prova.

O controle sem NRD muda **mais do que um filtro**. `SetDenoiser(None)` altera também o
clamp de firefly que entra no reservoir de ReSTIR GI (`UseNrd ? FireflyMax : FireflyMaxRaw`),
e os reflexos passam pelo caminho local. A coluna `reflectionsMs` desse controle mede o
escopo trace+composite local, enquanto com NRD mede o trace separado; esses tempos não
são uma comparação isolada de custo do NRD. Três verdes nesse regime são uma pista de
interação com o caminho externo, não prova de defeito no denoiser nem de culpa exclusiva.

**Próxima fronteira:** comparar inputs empacotados e outputs do NRD no mesmo frame de
amostra, com cópias feitas no ponto exato da captura. Primeiro determinar se a entrada já
difere antes de culpar a saída; manter os limites atuais e o controle CPU. Não capturar
esses recursos depois da restauração/frames extras, pois já seriam outra amostra. Isso
requer instrumentação específica; não foi implementado nesta rodada. A Fase 7 continua
não promovida. Todos os processos de benchmark terminaram, e os arquivos DI paralelos
permaneceram intocados. Os checks de engine continuam os 74/74 Release e 2/2 Debug do
reset; depois disso só o executável manual e os scripts de diagnóstico mudaram.

Comandos dos controles (na fonte isolada, binário do mesmo commit):
`node Tools/SmileMCP/scripts/gpu-driven-phase7-production.mjs --cpu-control --scene emerald --out-root D:/Engines/SmileEngine/build/p7-ddgi`;
acrescentar `--cache-off`, depois `--ddgi-terminator-off`, depois `--nrd-off` para os
respectivos isolamentos cumulativos. Cada chamada executa seus três blocos. O comparador é
`py -X utf8 Tools/SmileMCP/scripts/compare-gpu-driven-phase7-production.py <run.json>`.
As combinações inválidas são recusadas; os manifestos confirmam os flags efetivos, e não
apenas o nome do experimento. O CLI dos controles vermelhos continua retornando 1.


### Sinais NRD do mesmo frame — 2026-11-10

Implementado em `1a5d5ee`, com análise RGB/alpha separada em `889c58d`. A opção de captura
`NrdIndirectDiagnostics` grava sete recursos do perfil indireto: movimento, normal/roughness,
viewZ, diffuse/specular empacotados antes do denoise e diffuse/specular imediatamente depois.
Todos pertencem ao frame e à amostra temporal do PNG. Os parâmetros registrados são os
realmente enviados ao SDK naquele frame, não uma reconstituição após restaurar settings.
Não são uma cópia de todo o estado interno/histórico do SDK.

A preparação aloca READBACK antes do BeginFrame; as cópias restauram os estados rastreados.
A escrita usa o flush já existente da captura offline e remove padding de linha. Não há
readback decidindo draw, espera nova no frame normal ou cópia quando a opção está desligada.
Em 1300×730 são 41.756.000 bytes de conteúdo por captura; os readbacks são temporários.
O protocolo dos binários e a ordem dos parâmetros estão em `CAPTURE-PROTOCOL.md`.

**Prova:** Release completo **74/74**; renderer e fixture Debug **2/2**. O teste usa 641×361
para exigir padding e compara cada um dos sete arquivos byte a byte com o recurso GPU
correspondente, antes de qualquer frame de restauração. Quatro negativos da engine foram
reintroduzidos e desfeitos: saída ausente, frame deslocado, padding tratado como pixels e
saída copiada antes do denoise. Todos reprovaram. Seis negativos derivados do leitor
(frame, timestep, papel ausente, formato, rowBytes e arquivo truncado) também foram recusados;
os artefatos originais não foram alterados. Diagnóstico solicitado sem NRD é recusado,
sem publicar PNG como se tivesse os sinais.

**Coleta única predeclarada:** `build/p7-nrd/2026-11-11T01-10-28-820Z-cpu-nrd-probe/`,
realizada em 10/11, 22:10–22:12, São Paulo (nome UTC), build limpo `1a5d5ee`, Emerald,
3060 Ti, sem editor/build/teste concorrente. Três blocos CPU, **1.440 pares de frames,
12 PNGs e 84 binários** (501.072.000 bytes). GI, reflexos, cache e NRD normais ativos;
CSM CPU em todos os braços. O comparador de cor passou nos três blocos. Os vermelhos
anteriores continuam válidos e preservados: as cópias adicionais no frame Shoot podem
alterar o escalonamento, e a neutralidade da observação não foi demonstrada. Este verde
não substitui o gate normal nem fecha robustez ou promoção.

Nos **18 pares** (seis por bloco), os parâmetros registrados concordam e movimento,
normal/roughness e viewZ são bit a bit idênticos. Já o RGB de `diffuse_in` muda em
**26,5964–28,0913%** dos pixels, e `specular_in` em **14,7395–15,0893%**. Não são percentuais
de erro visível do PNG: contam qualquer diferença de bits no HDR float16, por menor que seja.
O erro absoluto médio RGB de entrada fica em 0,0001906–0,0002652 (diffuse) e
0,00009535–0,0001600 (specular). Alpha do diffuse muda em 0,09494–0,15806%; alpha do
specular não muda. Separar RGB de alpha evita chamar diferença de hit distance de brilho.
Não houve valores não finitos.

O RGB de saída muda em 74,2662–77,1517% (diffuse) e 19,2087–19,7960% (specular), mas
isso não mede sozinho amplificação perceptual nem prova defeito no NRD: **a entrada já
varia antes dele**. O relatório é explicitamente diagnóstico e registra o SHA256 do script.
Nenhuma tolerância foi relaxada e a sonda não decide promoção.

**Próxima fronteira:** localizar a primeira diferença no produtor dos sinais indiretos
(ReSTIR GI, reflexos e empacotamento), mantendo os settings normais e a captura no mesmo
frame. A estabilidade da geometria limita a busca, mas ainda não identifica a causa.
CSM CPU permanece padrão; custo global e Fase 7 seguem abertos.

Comandos na fonte isolada, usando executável/shaders do mesmo build:
`node Tools/SmileMCP/scripts/gpu-driven-phase7-production.mjs --cpu-control --nrd-probe --scene emerald --out-root D:/Engines/SmileEngine/build/p7-nrd`;
`py -X utf8 Tools/SmileMCP/scripts/compare-gpu-driven-phase7-nrd-signals.py <run.json>`.
A sonda recusa combinação com cache-off, terminator-off ou nrd-off. O diagnóstico não
altera bake OMM, arquivos de cena ou as alterações DI paralelas de Fable.


### Fronteira dos produtores — 2026-11-10

`6a83bc8` amplia a sonda para schema 2: reservoirs 0/1 e saída crua do ReSTIR GI;
radiância e direção/PDF half-res dos reflexos; saída full-res após resolve/mirror.
Nenhuma shader, qualidade ou algoritmo de iluminação mudou. A preparação agora ocorre
antes do BeginFrame do Shoot, selecionando a paridade que o trace vai escrever. Guardar
a fonte no início do warmup copiaria o reservoir errado em aquecimentos ímpares.
As cópias voltam aos estados rastreados e seguem opt-in apenas na captura offline.

**Validação:** build Release completo e **74/74**, build do teste de integração Debug e
**2/2** (fixture + renderer). A leitura de volta compara os 13 arquivos com as fontes GPU
conferidas por acesso independente dos helpers de captura. Cobre aquecimentos 8, 0 e 9,
641×361 e GI full/half-res, incluindo padding e ceil das dimensões ímpares. Três regressões
injetadas e restauradas reprovaram: paridade anterior, papéis dos reservoirs invertidos,
e ausência dos produtores. A implementação restaurada passou. Os testes CPU do leitor
cobrem schema 1/2 válidos, full/half-res, sete entradas inválidas e componentes do reservoir
separados (3 testes, com subcasos); um artefato real schema 1 histórico também foi aceito.

**Coleta predeclarada única**, build limpo `6a83bc8`, sem build/teste/editor concorrente:
`build/p7-upstream/2026-11-11T01-48-00-779Z-cpu-nrd-probe/`. O nome é UTC; a sessão ocorreu
em 10/11, 22:48–22:49, São Paulo. Foram três blocos CPU Emerald, 1.440 pares de frames,
12 PNGs e **156 binários / 1.093.248.000 bytes**. Todos os settings normais de GI/cache/
reflexos/NRD ficaram ativos, CSM CPU em todos os braços, warmup 128 e 120 amostras por braço.
O PNG passou nos três blocos; isso não substitui os controles normais vermelhos anteriores
nem demonstra neutralidade da instrumentação. Não usar esta rodada para promover custo.

Nos 18 pares, os parâmetros registrados do NRD e seus guides de movimento,
normal/roughness e viewZ concordam. Isso não prova igualdade de cada entrada geométrica
não observada: normal empacotada e direção float16 têm precisão limitada.

- `reflection_raydata` (direção/PDF) é bit a bit idêntico em todos os pares. O hit distance
  em alpha de `reflection_trace` e `reflection_raw` também é idêntico. Porém RGB já muda
  no trace half-res: 13,3155–13,6190% dos pixels têm algum bit diferente. O erro absoluto
  médio RGB é 0,0001149–0,0001782. A diferença antecede resolve/mirror e denoiser.
- `gi_reservoir0` já difere em 25,5475–27,1669% dos pixels. A maior parte é o peso W;
  cada componente da posição secundária muda em cerca de 0,0855–0,1292%.
  Em `gi_reservoir1`, a radiância empacotada muda em 15,1231–15,9242%, M/idade em
  0,1009–0,1629%, e a normal primária empacotada permanece igual. Esses reservoirs
  foram escritos no trace/temporal e são somente lidos pelo spatial.
- `gi_raw` já difere em 26,5669–28,3191%; `reflection_raw`, 14,7757–15,1977%.
  **Em cada uma das 12 capturas**, RGB e alpha dessas duas saídas são numericamente
  iguais aos seus inputs empacotados NRD. O relatório observa essa igualdade sem
  transcrever o sanitize/clamp do SDK. Não apareceu diferença nova no pack desta coleta.
- Não houve valores não finitos. Percentual de bits HDR alterados não é percentual de
  erro visível no PNG; não comparar esses números ao limiar `pixelsAbove5Percent`.

A análise por componente está versionada em `cbd56e5`; o JSON registra o SHA256 do script.
A hipótese ficou mais específica: **radiância atribuída aos hits e reuso do GI**, e não
uma direção/PDF diferente no buffer de reflexos nem o pack introduzindo a variação.
Ainda não identifica qual termo de iluminação a produz, não exclui diferenças abaixo da
precisão observada e não inocenta amplificação temporal. Próximo teste: separar direta,
cache e fallback na iluminação do mesmo hit antes de alterar qualquer algoritmo.

O comando continua `--cpu-control --nrd-probe --scene emerald`, agora com
`--out-root D:/Engines/SmileEngine/build/p7-upstream`, seguido dos comparadores de cor e
de sinais. A Fase 7 segue não promovida e CSM CPU continua padrão. Alterações DI paralelas
permanecem fora do build e do commit; nenhum processo de benchmark ficou aberto.


### Termos do mesmo hit: fallback DDGI domina a variação — 2026-11-10

`638e87c` acrescenta uma variante exclusivamente diagnóstica do trace half-res de reflexos.
O shader observa direta, fallback composto com a BRDF e terminal (resposta inteira do cache,
emissivo ou céu), além da fonte RC_SRC_* no alpha da direta. As atribuições estão dentro dos
ramos que realmente executaram; não há segunda consulta ao cache ou segundo shading.
O caminho normal não define `SMILE_CAPTURE_HIT_TERMS` e não ganha UAVs nem registradores
para essa observação. O schema 3 mantém os 13 sinais anteriores e soma três RGBA32F half-res.

**Validação:** build completo Release e **74/74**; build do renderer Debug e **2/2**
(fixture + integração), além de quatro testes CPU do leitor, com subcasos de schema 1/2/3,
extensões inválidas, reconstrução e comparação condicional por fonte. As três novas
texturas são comparadas byte a byte com a GPU no teste de captura. Sua soma RGB reconstrói
o trace real, admitindo o arredondamento final em float16. São conferidos fonte válida,
liberação dos alvos/descriptors no frame de restauração, dimensões ímpares e paridade do GI.

Três negativos foram injetados, compilados, executados e desfeitos: zerar a direta gravada
reprova na reconstrução; fonte 99 reprova na identificação; omitir o release reprova na
residência após restauração. A implementação restaurada passa. A preparação é anterior ao
BeginFrame; os alvos DEFAULT só são usados no Shoot e a restauração os libera depois do
flush offline já existente. Em 1300×730, são **11.388.000 bytes de conteúdo DEFAULT** extras,
mais os readbacks; não se trata de memória permanente ou gratuita. A PSO é reutilizável.

**Coleta única de três blocos, predeclarada**, build limpo `638e87c`, sem outro editor,
benchmark, teste ou build: `build/p7-hit/2026-11-11T02-13-30-424Z-cpu-nrd-probe/`.
O nome usa UTC; foi executada em **10/11, 23:13–23:15, São Paulo**, 3060 Ti, Emerald.
GI/cache/reflexos/NRD normais ativos, CSM CPU nos quatro braços; N=128 e 120 amostras por
braço. Foram **1.440 pares de frames, 12 PNGs e 192 binários / 1.229.904.000 bytes**.
O comparador diagnóstico usa o mesmo frame e registra o hash do analisador.

**O vermelho foi preservado.** Blocos 0/1 passam no PNG; bloco 2/B reprova em
`pixelsOver5Percent`: **0,442255%**, limite **0,388040%**, piso A↔C **0,310432%**.
O runtime completou; o comparador de cor retorna 1 e não promove o gate. O diagnóstico
retorna 0 porque os dados e a reconstrução são válidos, não porque a qualidade passou.
Nenhuma tolerância foi relaxada, nenhum braço removido e não houve repetição até verde.

Nos 18 pares, os guides empacotados do NRD e a direção/PDF capturada dos reflexos permanecem
idênticos. A **direta inteira RGBA32F é bit a bit idêntica**, inclusive o tag de fonte:
nenhum pixel troca de cache para DDGI, céu etc. A distribuição é a mesma nas 12 capturas:
8.376 pixels cache, 32.440 DDGI, 5.495 céu e 190.939 sem raio ativo, no domínio half-res.
Ambiente integrado, zero explícito e segmento morto não aparecem neste enquadramento.

Separando somente pixels cuja fonte coincide nos dois braços:

- **DDGI:** a direta e o emissivo permanecem iguais. O fallback RGB muda em
  **97,7404–99,9815% dos 32.440 pixels DDGI**. O erro absoluto médio RGB desse termo é
  **0,0007142–0,0012007**. No domínio half-res inteiro isso corresponde a
  13,3644–13,6708% de pixels com algum bit diferente no fallback.
- **Cache:** direta/fallback explícitos ficam zero como o retorno antecipado exige.
  A resposta inteira do cache varia em 0,4179–1,1939% dos 8.376 pixels cache, com erro
  médio RGB **1,47e-8–1,41e-7** dentro desse grupo. Portanto o cache também não é
  perfeitamente repetível, mas a magnitude observada aqui é muito menor.
- **Céu e pixels inativos:** termos idênticos. Não há fonte instável usada como explicação
  de uma mudança numérica: a comparação condicional e o contador de troca de fonte
  concordam (zero trocas).

Os termos reconstroem o trace nas 12 capturas. A diferença RGB já está na iluminação antes
do resolve, pack e NRD; esta coleta localiza sua maior contribuição no **fallback DDGI**,
sem atribuir toda a variação ao cache ou ao denoiser. Percentuais de bits HDR alterados não
são percentuais de erro visível do PNG. Isso também não demonstra ainda qual dado da consulta
DDGI mudou, nem exclui diferenças geométricas menores que a precisão observada.

**Próxima prova:** comparar o estado consultado do volume (atlas, probe data e constantes)
e a seleção efetiva das sondas ao longo do aquecimento. A inspeção de
`DDGICompactBuild.cs.hlsl::DDGI_ReserveSelection` mostra reserva por CAS sob teto de raios:
quando há candidatos competindo pelo restante, a ordem de chegada pode escolher um conjunto
diferente. É uma hipótese verificável, não um defeito comprovado nesta rodada. O manifesto
continua mostrando 2.048 ativos e orçamento 131.072 em todos os braços; igualdade de contagem
não prova igualdade do conjunto. Inverter apenas a ordem da lista também não prova mudança
de seleção: o trace usa o probeIdx físico para RNG e destino. O teste futuro precisa
comparar conjuntos e histórico, sem readback roteando draws ou alterar a política normal
antes dessa evidência.

A Fase 7 continua não promovida; CSM CPU permanece padrão. O custo de produção não foi
remedido nem aprovado por esta sonda. A árvore DI paralela segue preservada e fora do build.
Comandos: os mesmos `--cpu-control --nrd-probe --scene emerald`, com
`--out-root D:/Engines/SmileEngine/build/p7-hit`, seguidos dos comparadores de cor e sinais.


### Histórico DDGI observado e correção do desempate — 2026-11-11

A sonda `e742cbd` foi testada com leitura GPU independente para todos os frames do warmup:
IDs válidos, sete counters e os 640 bytes realmente ligados em b0. Os quatro snapshots do
volume também batem byte a byte com a GPU no frame do PNG. Aquecimentos 0,8,9, dimensões
ímpares, cancelamento com fence e recusa de alocação sem limite estão cobertos. Release
74/74 e renderer Debug 2/2. Quatro negativos restaurados reprovaram: CB do outro slot,
lista deslocada, atlas não copiado e fence ignorada. Os testes CPU cobrem conjuntos com
mesma contagem e IDs diferentes, permutação/cauda não usada, janela linear e corrupção.

A coleta pré-correção está em
`build/p7-volume/2026-11-11T02-57-13-860Z-cpu-nrd-probe/`, build limpo `e742cbd`.
Apesar do nome UTC de 11/11, foi coletada em **10/11, 23:57–23:58, São Paulo**. Três blocos
CPU Emerald, N=128, 120 amostras por braço, 1.440 pares / 12 PNGs / 204 binários,
1.789.503.744 bytes. Nenhum build/teste/editor concorrente; configurações normais de GI,
reflexos, cache e NRD, CSM CPU. Os três blocos passaram no PNG, mas isso NÃO prova que os
inputs do volume concordam. Todos os resultados anteriores, inclusive vermelhos, permanecem.

Nos **18 pares**, os 640 bytes de b0 concordam em todas as 129 amostras. A amostra 0 usa a
janela linear e tem conjunto igual; **todas as amostras 1..128 têm conjuntos diferentes**.
Na amostra 1 a diferença simétrica tem **264–340 IDs**, com counters iguais nos 18 pares:
2.048 ativos, 131.072 raios, 256 de quota e 1.792 de round-robin. Isso não é apenas uma
permutação da lista nem uma comparação da capacidade não usada. A amostra 128 ainda difere
em 344–486 IDs; alguns motivos de seleção também já divergem nessa altura.

No volume final, irradiância muda em 51,9282–53,2551% dos texels, distância em
39,0159–40,3819%, probe data em 46,0782–47,8187% e ray counts em 5,4309–5,9295% dos elementos.
Esses percentuais são de bits, não limiares visuais de PNG. A observação de conjuntos e
constantes é exata no domínio descrito; não grava todos os root constants b1 de cada fase
nem prova que todo outro input da engine é igual. A liberdade de desempate do CAS está no
fonte e explica por que contagem + seed nunca garantiram a seleção repetível.

O conserto usa seleção por ordinal na GPU somente durante captura com reset, preservando
fases e orçamento. O caminho normal continua paralelo; não é uma otimização de gameplay.
O contrato passa a 3 e o arquivo de volume a schema 2, com identificação do modo efetivo.
Uma nova coleta é necessária para avaliar o efeito; o verde pré-correção não é evidência
do conserto. O protocolo e os limites estão em `CAPTURE-PROTOCOL.md`.


### Resultado do desempate ordenado — 2026-11-11

**Implementação:** `47fb18f7`; modo funcional declarado pelo runner em `f557839c`.
A PSO ordenada é preparada antes do BeginFrame, usa uma invocação e percorre ordinais
crescentes dentro das mesmas fases, predicados, quotas, custos e cursores. O modo normal
continua paralelo, inclusive nas amostras de desempenho fora da sessão de captura. A captura
sem reset também conserva o caminho paralelo. Não há enumeração CPU, readback roteando
trabalho ou mudança de orçamento. A variante ordenada é custo offline, não ganho de gameplay.

**Cobertura:** Release 74/74; fixture + renderer Debug 2/2. O fixture GPU exige exatamente
IDs 64,65,66 em 128 sondas, com as primeiras 64 inelegíveis e orçamento de 192 raios.
Duas capturas reais após reset comparam todos os conjuntos do histórico; frames normais
exigem modo ordenado desligado. Os três negativos restaurados ficaram vermelhos: ligar a
PSO paralela, percorrer ordinais ao contrário e deixar o modo vazar para gameplay. Somam-se
aos quatro negativos da cópia/lifetime descritos acima. Os leitores CPU passam 5 testes
DDGI e 4 NRD, com subcasos; o novo caso de exclusão de tempos também tem mutação vermelha.
Logs em `build/phase7-order-*-tests.log`, `phase7-order-negatives.log`,
`phase7-volume-negatives.log` e `phase7-host-exclusion-negative.log`.

**Controle instrumentado, predeclarado como somente funcional:**
`build/p7-ordered/2026-11-11T03-49-51-201Z-cpu-nrd-functional/`.
Build limpo `f557839c`, Emerald, 3060 Ti, **11/11 00:49:51–00:52:18 São Paulo**.
Três blocos, 1.440 pares de frames, 12 PNGs, 204 binários / 1.789.503.744 bytes.
GI/reflexos/cache/NRD normais, CSM CPU, N=128. Um build externo PS2 estava ativo no início;
`functionalOnly:true` e `timingsEligible:false` foram declarados antes da coleta. Não é
medição de custo e não foi reclassificada depois de olhar as imagens.

- Os **18 pares** têm conjuntos idênticos nas **129 amostras**. A primeira é linear;
  as 128 seguintes são compactadas ordenadas. Nenhum frame usa compacto paralelo.
- Probe data e ray counts finais são bit a bit iguais nos 18 pares. Irradiância ainda
  difere em **0,00556–3,27037%** dos texels (erro absoluto médio **1,48e-9–8,19e-7**).
  Distância é exata em 7 pares e varia até **0,11539%** dos texels nos demais
  (erro médio máximo **1,85e-5**). São diferenças de bits, não erro visível do PNG.
- No primeiro bloco, b0 difere em algumas amostras nos offsets **608,612,624,628,632**,
  campos RGB de `EnvironmentSky`/`EnvironmentGround`. Nos dois outros blocos os 640 bytes
  são idênticos em todo o histórico. Logo não se pode declarar todos os inputs iguais.
  O ambiente vem de `Atmosphere.GetSkyAmbient` via `FFrameAmbient`; observar sua integração
  e o readback é uma próxima fronteira, não uma causa já demonstrada para todo residual.
- Guides empacotados, direção/PDF armazenados do raio e direta continuam idênticos nos 18
  pares, com zero trocas de fonte. O fallback DDGI ainda muda em **0,27435–5,52713%** dos
  seus pixels, com erro médio RGB **5,24e-10–1,44e-7**. A resposta do cache também conserva
  diferenças pequenas. Inputs e outputs NRD não são bit a bit iguais; os três gates PNG
  passam. Nenhum limiar mudou. O efeito observado é estabilização da seleção, com forte
  redução do residual observado neste controle, não eliminação de toda variação.

A tentativa anterior em `build/p7-ordered/2026-11-11T03-45-40-484Z-cpu-nrd-functional/`
foi recusada pelo runner: executável `47fb18f7` frente a fonte `f557839c`. O link havia
falhado por arquivo em uso. Ela permanece inválida e preservada; não contribui para os
resultados. O link foi refeito e terminou antes de iniciar a coleta válida acima.

**Controle sem sondas extras, seis blocos predeclarados:**
`build/p7-ordered-normal/2026-11-11T03-54-48-439Z-cpu-control/`.
Mesmo build, **11/11 00:54:48–00:58:22 São Paulo**, 2.880 pares / 24 PNGs, nenhum binário
NRD/DDGI. Três blocos Bistro e três Emerald, iluminação normal e CSM CPU. Todos passaram
nas tolerâncias originais. Entre os braços B/D, o máximo de `pixelsOver5Percent` foi
**0,000316%** na Bistro e **0,008957%** na Emerald, abaixo do piso de 0,05%; máximos de
`meanAbs` foram **0,002101** e **0,003635**, abaixo do piso de 0,75. Os controles A↔C e
cada braço permanecem completos no `compared.json`; não houve seleção de um bloco verde.

Um novo build externo foi observado durante Emerald, antes do resultado das imagens.
`host-observations.json` registra a exclusão de tempos, e o comparador publica
`timingsEligible:false`, mantendo o regime de imagem original. O sidecar só pode revogar
eligibilidade, nunca aprová-la; os três analisadores compartilham essa regra. Campo com
string/número no lugar de false, razão vazia ou tentativa de aprovar é recusado. A versão
bruta do runner permanece preservada; o relatório analisado agrega a observação de host.
Os snapshots de processos ficam em `build/phase7-order-normal-concurrency-*.log` e os
resultados em `build/phase7-order-normal-color.log`.

**Limite e próximo passo:** o controle CPU sem sondas sustenta a régua de repetição nas duas
cenas desta rodada. Não substitui o A/B CSM CPU↔GPU completo, nem aprova custo. Esse A/B e
uma janela sem concorrência ainda faltam. Os dados instrumentados não provam neutralidade
bit a bit das cópias, e não atribuem o residual ao SDK. CSM CPU permanece padrão e a
Fase 7 continua não promovida. As mudanças DI paralelas seguem fora do build isolado.


### A/B visual completo após estabilizar a seleção — 2026-11-11

**Resultado: aprovado visualmente nas duas cenas; tempos inelegíveis.** A matriz completa
está em `build/p7-ordered-ab/2026-11-11T12-34-39-780Z/`, build limpo isolado `100c3429`,
RTX 3060 Ti. Coleta de **11/11 09:34:39–09:39:24, São Paulo** (o diretório usa UTC).
Bistro tem 1.592 renderáveis e Emerald 2.479. São **7.680 pares CPU/GPU do mesmo frame**,
120 amostras por braço/caso, e **34 PNGs**. Nenhuma sonda de sinais NRD ou volume DDGI
foi ligada. O reset da captura continua no contrato 3, como nos controles anteriores.

Os oito casos por cena são isolados de GI: cache em repouso, câmera, objetos dinâmicos,
sol, combinado e cache desligado; com GI/reflexos/cache/NRD normais: repouso e combinado.
Cada caso preserva OFF_A → ON_A → OFF_B → ON_B no mesmo executável. OFF/ON trocam a
submissão CSM CPU/GPU, não o main view, resolução, trajetória, classes ou política de GI.
Não houve mudança de tolerância, descarte de braço ou repetição até um verde.

`compare-gpu-driven-phase7-production.py` aprovou a proveniência, trajetórias iguais,
resolução nativa 1300×730, TAA desligado, pares de timestamps por source frame e os
caminhos efetivamente executados. Nos **1.920 frames GPU de cada cena**, `lastReason`,
`gpuReason` e `fullListBuilds` permanecem zero: não houve recusa nem reconstrução da lista
CPU completa para mascarar a migração. A coleta de telemetria não roteia draws.

O repouso do cache preserva zero refresh, zero indiretos e zero draws em todos os braços.
O controle sem cache atualiza as quatro cascatas em todas as amostras. Câmera/sol e os
props móveis ativam os caminhos exigidos pelo teste; no combinado com GI, refresh aparece
em 119/120 amostras por braço. O controle CSM desligado altera a imagem de verdade:
`meanAbs` **29,5051** na Bistro e **28,2109** na Emerald, contra piso OFF↔OFF zero na
pose isolada em repouso. Isso prova participação da sombra; draws zero em repouso sozinho
não provaria que o CSM estava ligado.

Os quatro grupos de imagem por cena passam. No combinado com GI, os braços GPU contra a
média dos CPU têm:

- Bistro: `meanAbs` **0,0001015 / 0,0002406**, `pixelsOver5Percent` **0 / 0%**;
- Emerald: `meanAbs` **0,0016739 / 0,0016770**, `pixelsOver5Percent` **0,001686 / 0,001686%**.

Os valores ficam abaixo dos pisos originais de **0,75 / 0,05%**, sem alegar que toda a
iluminação é bit a bit igual. Os pisos OFF↔OFF, demais grupos, controle sem sombra e os
valores completos permanecem no `compared.json`. Esse A/B sustenta a equivalência visual
na matriz medida; não apaga as falhas históricas nem prova determinismo universal.

**Concorrência e custo:** um preflight anterior recusou a medição ao encontrar o build
externo PS2. Antes de iniciar esta coleta, foi declarado em
`build/phase7-ordered-ab-regime.json` que ela serviria somente ao A/B visual. Na primeira
observação desse lançamento o build já havia acabado; depois reapareceu em duas amostras
do monitor, às **09:35:40 e 09:36:01**, PID 16204, `ps2EntryRunner --parallel 6`.
As 15 observações, espaçadas aproximadamente 20 s, estão em
`build/phase7-ordered-ab-host.jsonl`; são snapshots, não prova de exclusividade entre eles.
Nenhum processo do usuário foi encerrado. Nenhum build/teste nosso rodou durante a matriz.

`host-observations.json` preserva a exclusão declarada, e o comparador publica
`timingsEligible:false` e `IMAGE PASS: timings ineligible`. Os tempos brutos ficam guardados,
mas não são usados para aprovar custo, escolher um default nem alegar melhora de FPS.
Não há reclassificação posterior para recuperar uma medição favorável. Log nativo:
`build/phase7-ordered-ab-runtime.log`; comparação: `build/phase7-ordered-ab-compare.log`.

**Próximo gate:** repetir a medição representativa em janela sem build/editor concorrente
e avaliar CSM + critical path, separando economia CPU de duração GPU e do drift OFF↔OFF.
O gate visual desta rodada está aprovado. O custo adicional das medições antigas não foi
corrigido por uma mudança exclusiva de captura. CSM CPU permanece padrão, GPU opt-in;
a Fase 7 continua não promovida por custo. Não entra nova arquitetura de fonte compartilhada
com main view sem medição própria; essa avaliação continua ligada ao produtor da Fase 8.
As oito modificações DI paralelas não entraram no build isolado e continuam preservadas.


### A/B de custo do CSM — 2026-11-13

A matriz completa rodou no build isolado limpo `73689b8e`, com RTX 3060 Ti e resolução
1300×730, em **13/11 22:51:56–22:56:15, São Paulo**. O diretório
`build/p7-cost/2026-11-14T01-51-56-623Z/` usa UTC. Foram 7.680 pares de frames em oito
cenários por cena, 120 amostras por braço, e 34 PNGs. O comparador aprovou os oito
grupos de imagem e os dois controles com o CSM desligado. Os braços GPU tiveram
zero recusas, canários e reconstruções da lista CPU completa. No repouso, o cache
conservou zero refresh e zero draws nos quatro braços.

O relatório `compared.json` registra `timingsEligible:true`. Em 14 snapshots de
`host-samples.jsonl`, o monitor observou apenas o benchmark dentre os processos
checados durante a coleta. Sem erro de amostragem ou frame interrompido. O maior
tempo de parede foi 17,431 ms na Bistro e 22,905 ms na Emerald.

No movimento combinado com GI, as medianas CPU → GPU foram as seguintes.

- Bistro. CSM **1,366 → 1,807 ms** (+0,441). Frame GPU **14,644 → 14,588 ms**
  (−0,056), com variação de 0,402 ms entre repetições CPU. Tempo de parede
  **14,753 → 14,573 ms**, com variação CPU de 0,335 ms.
- Emerald. CSM **1,360 → 1,913 ms** (+0,552). Frame GPU **15,818 → 15,914 ms**
  (+0,096), com variação de 0,786 ms entre repetições CPU. Tempo de parede
  **15,870 → 15,963 ms**, com variação CPU de 0,667 ms.

A preparação CPU das listas caiu de 0,104/0,112 ms para 0,0002/0,0001 ms. A etapa
CPU de submissão teve mediana maior nos dois braços GPU de cada cena. A mediana
GPU do CSM clássico variou 0,016 ms entre repetições na Bistro e 0,015 ms na
Emerald, bem abaixo do acréscimo do passe. O delta do frame inteiro e o delta do
tempo de parede no combinado ficaram dentro da variação entre braços CPU.

Apliquei ao p95 do frame GPU a referência usada no progresso da fase, isto é,
o maior p95 entre os braços CPU somado à diferença entre suas medianas. No
combinado com GI, o pior p95 GPU ficou dentro do teto nas duas cenas. Com apenas
objetos dinâmicos, a mediana do frame GPU subiu **0,154 ms na Bistro** e
**0,244 ms na Emerald**, com diferença zero entre medianas CPU. O pior p95 GPU
passou de **3,309 para 3,503 ms** na Bistro e de **4,184 para 4,446 ms** na Emerald,
comparando o teto CPU com o pior braço GPU. A mediana de parede também subiu
0,159/0,221 ms nesse cenário.

O controle de repouso com GI na Emerald aponta variação do frame inteiro com
mediana zero no CSM. O p95 desse controle merece leitura junto do tempo do passe
antes de atribuí-lo à submissão de sombras. No cenário dinâmico isolado, o
acréscimo do CSM acompanha a piora do frame nas duas cenas.

**Decisão de promoção.** O custo reprova a adoção do CSM indireto como padrão
na matriz medida. O caminho CPU permanece o padrão e o GPU fica disponível
para perfis que demonstrem ganho. O resultado fecha a medição pendente da
Fase 7 e identifica a próxima questão de custo, que é reduzir o trabalho
extra quando só a metade dinâmica precisa ser atualizada. Os números medem
a RTX 3060 Ti com o benchmark sem Qt e com os oito arquivos DI de trabalho
fora do build isolado.
