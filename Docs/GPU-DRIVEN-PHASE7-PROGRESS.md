# Fase 7 — streams de sombras e classes restantes

Estado em 2026-11-01: **em implementação; não promovível**. A primeira fatia migra somente
os casters `OpaqueOneSided` do CSM para `ExecuteIndirect`. O toggle `gpuIndirectSun` nasce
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
  A montagem CPU antiga da lista continua alocando e está explicitamente pendente abaixo.

## Observabilidade e cobertura

Protocolo MCP **16**: `settings.gpuIndirectSun`, override correspondente e bloco obrigatório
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

Esta fatia **ainda constrói, ordena e percorre a lista CPU completa de casters**. Não satisfaz o
gate de retirar `AllItems` do conjunto migrado e não promete ganho de CPU. Também falta:

- geração de pass masks compartilhada e retirada da montagem/varredura CPU dos opacos migrados;
- streams das sombras locais e validação com luzes locais ativas;
- masked/two-sided com PSOs e política de culling corretas, preservando blend ordenado na CPU;
- fallback por motivo/top offenders e revisão dos consumidores picking/selection;
- A/B de escala e critical path com a fase integrada, incluindo memória e cache estático.

Reprojeção de receivers não foi introduzida. Qualquer adoção continua dependendo de A/B próprio.
