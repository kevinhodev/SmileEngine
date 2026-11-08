// Validacao de borda do snapshot de perfil (Tools/SmileMCP/src/editor-bridge.ts).
//
// Existe porque o protocolo 4 subiu para EXIGIR o bloco cpu.gpuSlots — o 5, material/mesh — e
// o 6, a tabela canonica de instancias, e o 7/8, os contadores por passe da Fase 3.
// Exigencia que nao e
// validada existe so no numero da versao: um payload sem o bloco, ou com um campo string/undefined,
// atravessava o cast do TypeScript e quebrava la adiante no summarizeProfile com um TypeError.
//
// A diferenca nao e cosmetica. Erro na BORDA diz "o editor mandou snapshot sem cpu.gpuSlots";
// TypeError no agregador diz "cannot read properties of undefined", numa linha que nao tem nada a
// ver com a causa, depois de o benchmark ja ter rodado.
//
// O bridge fala por named pipe com o editor, entao aqui ele e exercitado por um FAKE de pipe: o
// que esta sob teste e a validacao, nao o transporte.

import { execFileSync } from "node:child_process";
import { existsSync, mkdtempSync, rmSync, writeFileSync } from "node:fs";
import net from "node:net";
import os from "node:os";
import path from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const here = path.dirname(fileURLToPath(import.meta.url));
const packageRoot = path.resolve(here, "..", "Tools", "SmileMCP");

// COMPILA o bridge antes de importar, para um diretorio proprio.
//
// Importar de Tools/SmileMCP/dist tornava o teste nao reproduzivel: `dist/` e ignorado pelo git
// e nenhum fixture roda `npm run build`. Num checkout limpo o teste morria com
// ERR_MODULE_NOT_FOUND; com um dist antigo em disco, pior -- ficava VERDE validando codigo que
// nao e o do fonte, que e exatamente o defeito que a regua de baseline ja tinha tido.
//
// Chama o tsc por `node .../tsc` e nao por `npm run build`: npm no Windows e um .cmd, e o Node
// moderno recusa spawna-lo sem shell (EINVAL).
// O tsc vem de node_modules, entao as dependencias precisam estar instaladas. O CMake so
// confere o node, e um checkout limpo sem `npm ci` chegaria aqui com MODULE_NOT_FOUND -- um
// diagnostico que nao diz o que fazer. Falha cedo, dizendo.
const tscPath = path.join(packageRoot, "node_modules", "typescript", "bin", "tsc");
if (!existsSync(tscPath)) {
  console.error(
    "[FALHA] dependencias do SmileMCP nao instaladas: " + tscPath + " nao existe.\n" +
      "        Rode `npm ci` em Tools/SmileMCP antes desta suite.",
  );
  process.exit(1);
}

const outDir = mkdtempSync(path.join(os.tmpdir(), "smile-bridge-"));
try {
  execFileSync(
    process.execPath,
    [
      tscPath,
      "-p",
      path.join(packageRoot, "tsconfig.json"),
      "--outDir",
      outDir,
    ],
    { cwd: packageRoot, stdio: "pipe" },
  );
} catch (error) {
  console.error(
    "[FALHA] nao consegui compilar o bridge:\n" +
      String(error.stdout ?? "") + String(error.stderr ?? error.message),
  );
  process.exit(1);
}
// package.json com type=module no diretorio de saida. O tsc emite import/export, mas o
// temporario fica FORA do package.json do SmileMCP: sem este marcador o Node so acerta por
// deteccao automatica de sintaxe, que e do Node 24 -- com ela desligada, ou no Node 20 que o
// projeto declara suportar (engines: >=20), o import falha antes de qualquer assercao rodar.
writeFileSync(path.join(outDir, "package.json"), JSON.stringify({ type: "module" }), "utf8");

const bridgeUrl = pathToFileURL(path.join(outDir, "editor-bridge.js"));

let failures = 0;
function check(condition, what, detail = "") {
  if (condition) return;
  console.error(`[FALHA] ${what}${detail ? `\n        ${detail}` : ""}`);
  failures += 1;
}

// Snapshot minimo VALIDO, no formato do protocolo 21.
const rasterReasonKeys = ["eligible", "blend", "unsupportedClass", "meshOffsets", "meshIndexCount", "missingInstance", "invalidMaterial", "invalidMesh"];
const refusalKeys = ["notBuilt", "noCommandList", "notPrepared", "candidatesOverflow", "tooManyRanges", "tooManyOutputs", "dispatchTooLarge", "badPoolViews", "uploadRefused", "layoutRefused", "smallBatchBuffers", "regionsRefused", "classifyRefused", "recordRefused", "missingClassConsumer"];
function emptyRasterGroup() { return { enabled:false, considered:0, reasons:Object.fromEntries(rasterReasonKeys.map(k=>[k,0])), topMaterials:[] }; }
function snapshotValido() {
  return {
    direct: [],
    asyncCompute: [],
    directGpuSourceFrameIndex: 10,
    asyncComputeSourceFrameIndex: null,
    frameIndex: 10,
    settings: {gpuShadowSourceSharing:true},
    cpu: {
      rasterFallback: { scope:"preCullPartition", scratchBytesReserved:0, main:emptyRasterGroup(), shadows:emptyRasterGroup(),
        chainRefusals:Object.fromEntries(["main","sun","local"].map(k=>[k,Object.fromEntries(refusalKeys.map(r=>[r,0]))])) },
      sourceFrameIndex: 10,
      timingsMs: { buildDrawLists: 1, cullSort: 1, batchSort: 1, shadowLists: 1, submit: 1 },
      // NAO vazio: com lista vazia o laco de validacao por passe nao roda, e o snapshot valido
      // deixaria de exercitar o contrato que o protocolo 7 introduziu.
      passes: [{ key: "gbuffer", considered: 4, draws: 3, materialBinds: 0, meshBinds: 3,
                 skippedInvalid: 1, bindlessDraws: 3, materialFallbackDraws: 0,
                 materialRowSets: 2, materialRowMisses: 0,
                 // Protocolo 10: os dois entram no resumo, entao valem a mesma exigencia.
                 transformBinds: 0, transformSlotSets: 3, indirectCalls: 2 }],
      scene: { renderables: 1, drawItems: 1, visibleItems: 1, occludedItems: 0 },
      objectConstantBytes: 0,
      objectConstantBytesReserved: 0,
      srvHeap: { used: 1, highWater: 1, capacity: 100, retired: 0, overflows: 0 },
      gpuSlots: { capacity: 8, live: 8, retired: 0, exhausted: 0 },
      materialTable: { rows: 3, residentBytes: 2240, stagingBytes: 4480, rowsDirty: 0,
                       copyRegions: 0, rowsUploadedTotal: 3 },
      meshTable: { rows: 2, residentBytes: 1848, stagingBytes: 3696 },
      instanceTable: { rows: 8, residentBytes: 23040, stagingBytes: 46080,
                       rowsDirty: 0, bytesDirty: 0, copyRegions: 0, rowsScanned: 0,
                       bytesUploadedTotal: 1440 },
      localIndirect: { active: false, chainsRecorded: 0, lastReason: 0, validViews: 0, gpuReason: 0,
        sourceExpansions: 0, sourceImports: 0,
        viewsRecorded: 0, spotJobs: 0, cubeJobs: 0, cpuListItems: 0, fullListBuilds: 0, fullListItems: 0,
        candidates: 0, residentBytes: 0, stagingBytes: 0, uploadBytes: 0, readbackBytes: 0 },
      sunIndirect: { active: false, chainsRecorded: 0, lastReason: 0, validViews: 0, gpuReason: 0,
        staticRefreshMask: 0, residentBytes: 0, stagingBytes: 0, uploadBytes: 0, readbackBytes: 0,
        cpuListItems: 0, fullListBuilds: 0, fullListItems: 0, staticCandidates: 0, dynamicCandidates: 0 },
      indirectMainView: {
        active: true, chainsRecorded: 9, lastReason: 0, lastDetail: 0,
        outputs: 8, commands: 4, countersValid: true, gpuStatus: 1, gpuReason: 0,
        gpuCommands: 3, frustumRejected: 2, occlusionRejected: 1,
        residentBytes: 4096, stagingBytes: 1024,
        uploadBytes: 512, readbackBytes: 256,
      },
    },
  };
}

// Pipe falso: responde a UMA requisicao com o payload dado.
async function comEditorFalso(payload, body) {
  // O bridge monta o caminho a partir de SMILE_MCP_PIPE, que aceita SO o nome (ele recusa barras).
  const nome = `smile-bridge-test-${process.pid}-${Math.random().toString(36).slice(2)}`;
  const pipeName = `\\\\.\\pipe\\${nome}`;
  process.env.SMILE_MCP_PIPE = nome;
  const server = net.createServer((socket) => {
    let buffer = "";
    socket.on("data", (chunk) => {
      buffer += chunk.toString("utf8");
      let index;
      while ((index = buffer.indexOf("\n")) >= 0) {
        const linha = buffer.slice(0, index);
        buffer = buffer.slice(index + 1);
        let pedido;
        try {
          pedido = JSON.parse(linha);
        } catch {
          continue;
        }
        // `payload` como STRING vai crua, sem passar por JSON.stringify. Isso existe porque o
        // stringify converte NaN e Infinity em null, e um caso escrito com Infinity provaria
        // apenas que null e recusado -- uma regressao para `typeof v === "number"` continuaria
        // passando no teste. `1e400` e Infinity na borda JSON, e e escrivel a mao.
        const corpo =
          typeof payload === "string"
            ? // JSON.stringify e nao String: o id do bridge e STRING, e interpola-lo cru
              // produzia JSON invalido -- o teste falhava por payload malformado, e nao pelo
              // que ele queria provar.
              payload.replace("__ID__", JSON.stringify(pedido.id))
            : JSON.stringify({
                version: 21,
                id: pedido.id,
                ok: true,
                result: typeof payload === "function" ? payload(pedido) : payload,
              });
        socket.write(corpo + "\n");
      }
    });
    socket.on("error", () => {});
  });

  await new Promise((resolve, reject) => {
    server.once("error", reject);
    server.listen(pipeName, resolve);
  });
  try {
    await body();
  } finally {
    await new Promise((resolve) => server.close(resolve));
  }
}

const { SmileEditorBridge } = await import(bridgeUrl.href);
const raizDoProjeto = path.resolve(here, "..");

async function esperaErro(payload, trecho, rotulo) {
  await comEditorFalso(payload, async () => {
    const bridge = new SmileEditorBridge(raizDoProjeto);
    let erro = null;
    try {
      await bridge.profileSnapshot(3000);
    } catch (e) {
      erro = e;
    }
    check(erro !== null, `${rotulo}: tem de ser recusado`);
    if (erro) {
      check(
        String(erro.message).includes(trecho),
        `${rotulo}: a mensagem tem de citar '${trecho}'`,
        String(erro.message),
      );
      // O erro tem de vir da BORDA, e nao de um TypeError la adiante.
      check(
        !(erro instanceof TypeError),
        `${rotulo}: tem de ser erro de validacao, e nao TypeError`,
        String(erro),
      );
    }
  });
}

// O par do esperaErro: prova que um valor LEGITIMO atravessa. Sem ele, um contrato apertado
// demais -- exatamente o que deu errado com o rowsUploadedTotal, u64 recebendo teto de u32 --
// ficaria verde, porque toda assercao do teste seria de rejeicao.
async function esperaOk(payload, rotulo) {
  await comEditorFalso(payload, async () => {
    const bridge = new SmileEditorBridge(raizDoProjeto);
    let erro = null;
    try {
      await bridge.profileSnapshot(3000);
    } catch (e) {
      erro = e;
    }
    check(erro === null, `${rotulo}: nao pode ser recusado`, erro ? String(erro.message) : "");
  });
}

// 1. Caminho valido continua passando -- senao uma validacao que recusa tudo ficaria verde.
await comEditorFalso(snapshotValido(), async () => {
  const bridge = new SmileEditorBridge(raizDoProjeto);
  const snapshot = await bridge.profileSnapshot(3000);
  check(snapshot.cpu.gpuSlots.capacity === 8, "payload valido atravessa");
});

// 2. Bloco ausente.
{
  const p = snapshotValido();
  delete p.cpu.gpuSlots;
  await esperaErro(p, "cpu.gpuSlots", "gpuSlots ausente");
}

// 3. Bloco de tipo errado.
for (const valor of [null, "oito", 42, []]) {
  const p = snapshotValido();
  p.cpu.gpuSlots = valor;
  await esperaErro(p, "gpuSlots", `gpuSlots como ${JSON.stringify(valor)}`);
}

// 4. Campo faltando, ou fora do contrato. Os valores vem de u32 no editor, entao negativo,
//    fracionario e acima de UINT32_MAX sao estados que a origem nao produz -- se chegarem, o
//    payload nao veio de onde diz que veio.
for (const campo of ["capacity", "live", "retired", "exhausted"]) {
  for (const valor of [undefined, "8", null, true, -1, 1.5, 4294967296]) {
    const p = snapshotValido();
    if (valor === undefined) delete p.cpu.gpuSlots[campo];
    else p.cpu.gpuSlots[campo] = valor;
    await esperaErro(p, campo, `${campo} = ${String(valor)}`);
  }
}

// 4b. Infinity pela borda JSON de verdade. NaN nao tem representacao JSON, entao nao ha caso
//     para ele aqui -- o que chega no lugar e null, ja coberto acima.
{
  const cru =
    '{"version":21,"id":__ID__,"ok":true,"result":' +
    JSON.stringify(snapshotValido()).replace('"capacity":8', '"capacity":1e400') +
    "}";
  await esperaErro(cru, "capacity", "capacity = 1e400 (Infinity na borda JSON)");
}

// 5. Estados IMPOSSIVEIS: os contadores particionam a capacidade, entao a soma nao pode
//    exceder. `live > capacity` e um snapshot que o allocator nao consegue produzir.
{
  const p = snapshotValido();
  p.cpu.gpuSlots = { capacity: 8, live: 9, retired: 0, exhausted: 0 };
  await esperaErro(p, "capacity", "live acima da capacidade");
}
{
  const p = snapshotValido();
  p.cpu.gpuSlots = { capacity: 8, live: 5, retired: 3, exhausted: 1 };
  await esperaErro(p, "capacity", "live + retired + exhausted acima da capacidade");
}

// 6. Tabelas canonicas da Fase 2. Mesmo contrato do gpuSlots, e pela mesma razao: elas entraram
//    no RESUMO, que e o que a regua le com o includeSamples default. Enquanto a exigencia
//    existisse so no numero da versao, um editor anterior a Fase 2 passaria e o relatorio sairia
//    com null no lugar do numero do gate -- parecendo completo.
//
//    DOIS contratos. Contagem e u32 no produtor; bytes e acumulados sao u64 -- o
//    rowsUploadedTotal soma desde o ultimo setup e nao volta a zero por frame. Exigir a
//    rejeicao de 2^32 nele recusaria um editor que so ficou muito tempo aberto.
const kU32Max = 4294967295;
const kU64Max = Number.MAX_SAFE_INTEGER; // 2^53-1: o editor serializa como double
for (const [bloco, campos] of [
  ["materialTable", [
    ["rows", kU32Max], ["residentBytes", kU64Max], ["stagingBytes", kU64Max],
    ["rowsDirty", kU32Max], ["copyRegions", kU32Max], ["rowsUploadedTotal", kU64Max],
  ]],
  ["meshTable", [
    ["rows", kU32Max], ["residentBytes", kU64Max], ["stagingBytes", kU64Max],
  ]],
  ["instanceTable", [
    ["rows", kU32Max], ["residentBytes", kU64Max], ["stagingBytes", kU64Max],
    ["rowsDirty", kU32Max], ["bytesDirty", kU64Max], ["copyRegions", kU32Max],
    // Protocolo 9 (Fase 4): entra no resumo, entao vale a mesma exigencia dos demais.
    ["rowsScanned", kU32Max],
    ["bytesUploadedTotal", kU64Max],
  ]],
]) {
  {
    const p = snapshotValido();
    delete p.cpu[bloco];
    await esperaErro(p, bloco, `${bloco} ausente`);
  }
  for (const valor of [null, "tabela", 42, []]) {
    const p = snapshotValido();
    p.cpu[bloco] = valor;
    await esperaErro(p, bloco, `${bloco} como ${JSON.stringify(valor)}`);
  }
  for (const [campo, teto] of campos) {
    for (const valor of [undefined, "8", null, true, -1, 1.5]) {
      const p = snapshotValido();
      if (valor === undefined) delete p.cpu[bloco][campo];
      else p.cpu[bloco][campo] = valor;
      await esperaErro(p, campo, `${bloco}.${campo} = ${String(valor)}`);
    }
    // O teto do PROPRIO campo passa; um a mais e recusado. Sem o caso positivo, um contrato que
    // recusasse tudo acima de zero ficaria verde; sem o negativo, um sem teto tambem.
    {
      const p = snapshotValido();
      p.cpu[bloco][campo] = teto;
      await esperaOk(p, `${bloco}.${campo} = ${teto} (teto do contrato) e aceito`);
    }
    {
      const p = snapshotValido();
      p.cpu[bloco][campo] = teto + 1;
      await esperaErro(p, campo, `${bloco}.${campo} = ${teto + 1} (acima do teto)`);
    }
    // E o caso que motivou separar os contratos: 2^32 e invalido numa contagem e VALIDO num
    // acumulado de u64.
    {
      const p = snapshotValido();
      p.cpu[bloco][campo] = 4294967296;
      if (teto === kU32Max) await esperaErro(p, campo, `${bloco}.${campo} = 2^32 numa contagem u32`);
      else await esperaOk(p, `${bloco}.${campo} = 2^32 num acumulado u64 e aceito`);
    }
  }
}

// 7. Contadores POR PASSE (protocolo 7). Os tres da Fase 3 entraram no RESUMO, entao valem a
//    mesma regra do gpuSlots: exigencia nao validada existe so no numero da versao, e um editor
//    anterior a fase produziria agregado de `undefined` num relatorio que parece completo.
for (const campo of ["considered", "draws", "materialBinds", "meshBinds", "skippedInvalid",
                     "bindlessDraws", "materialFallbackDraws", "materialRowSets",
                     "materialRowMisses", "transformBinds", "transformSlotSets",
                     "indirectCalls"]) {
  for (const valor of [undefined, "3", null, true, -1, 1.5, 4294967296]) {
    const p = snapshotValido();
    if (valor === undefined) delete p.cpu.passes[0][campo];
    else p.cpu.passes[0][campo] = valor;
    await esperaErro(p, campo, `passes[0].${campo} = ${String(valor)}`);
  }
}

// 14. A cadeia tem booleanos de estado, contagens u32 e bytes/acumulados u64. Cada classe de
// campo recebe ao menos um negativo; sem isto o bump seria apenas decorativo.
{
  const p = snapshotValido();
  delete p.cpu.indirectMainView;
  await esperaErro(p, "indirectMainView", "bloco indirectMainView ausente");
}
for (const campo of ["active", "countersValid"]) {
  const p = snapshotValido();
  p.cpu.indirectMainView[campo] = 1;
  await esperaErro(p, campo, `indirectMainView.${campo} nao booleano`);
}
for (const campo of ["lastReason", "lastDetail", "outputs", "commands", "gpuStatus",
                     "gpuReason", "gpuCommands", "frustumRejected", "occlusionRejected"]) {
  const p = snapshotValido();
  p.cpu.indirectMainView[campo] = -1;
  await esperaErro(p, campo, `indirectMainView.${campo} negativo`);
}
for (const campo of ["chainsRecorded", "residentBytes", "stagingBytes", "uploadBytes",
                     "readbackBytes"]) {
  const p = snapshotValido();
  p.cpu.indirectMainView[campo] = Number.MAX_SAFE_INTEGER + 1;
  await esperaErro(p, campo, `indirectMainView.${campo} inexato`);
}
{
  const p = snapshotValido();
  delete p.cpu.passes[0].key;
  await esperaErro(p, "passes", "passe sem chave");
}

for (const key of ["active", "chainsRecorded", "lastReason", "validViews", "gpuReason", "viewsRecorded",
                   "sourceExpansions", "sourceImports",
                   "spotJobs", "cubeJobs", "cpuListItems", "fullListBuilds", "fullListItems", "candidates",
                   "residentBytes", "stagingBytes", "uploadBytes", "readbackBytes"]) {
  const p = snapshotValido(); delete p.cpu.localIndirect[key];
  await esperaErro(p, key, `localIndirect.${key} ausente`);
}
for (const key of ["lastReason", "validViews", "gpuReason", "viewsRecorded", "spotJobs", "cubeJobs",
                   "cpuListItems", "fullListBuilds", "fullListItems", "candidates"]) {
  const p = snapshotValido(); p.cpu.localIndirect[key] = 2 ** 32;
  await esperaErro(p, key, `localIndirect.${key} acima de u32`);
}
for (const key of ["sourceExpansions", "sourceImports", "chainsRecorded", "residentBytes", "stagingBytes", "uploadBytes", "readbackBytes"]) {
  const p = snapshotValido(); p.cpu.localIndirect[key] = 2 ** 32;
  await esperaOk(p, `localIndirect.${key} acima de u32 ainda exato`);
  p.cpu.localIndirect[key] = Number.MAX_SAFE_INTEGER + 1;
  await esperaErro(p, key, `localIndirect.${key} inexato`);
}
for (const key of ["sourceExpansions", "sourceImports"]) {
  for (const value of [null,"1",-1,0.5,{},[]]) {
    const p=snapshotValido();p.cpu.localIndirect[key]=value;
    await esperaErro(p,key,`localIndirect.${key} must be a nonnegative exact integer`);
  }
}
for (const key of ["active", "chainsRecorded", "lastReason", "validViews", "gpuReason", "staticRefreshMask",
                   "residentBytes", "stagingBytes", "uploadBytes", "readbackBytes", "cpuListItems",
                   "fullListBuilds", "fullListItems", "staticCandidates", "dynamicCandidates"]) {
  const p = snapshotValido(); delete p.cpu.sunIndirect[key];
  await esperaErro(p, key, `sunIndirect.${key} ausente`);
}
for (const key of ["chainsRecorded", "residentBytes", "stagingBytes", "uploadBytes", "readbackBytes"]) {
  const p = snapshotValido(); p.cpu.sunIndirect[key] = 2 ** 32;
  await esperaOk(p, `sunIndirect.${key} acima de u32 ainda exato`);
  p.cpu.sunIndirect[key] = Number.MAX_SAFE_INTEGER + 1;
  await esperaErro(p, key, `sunIndirect.${key} inexato`);
}
for (const key of ["lastReason", "validViews", "gpuReason", "staticRefreshMask", "cpuListItems",
                   "fullListBuilds", "fullListItems", "staticCandidates", "dynamicCandidates"]) {
  const p = snapshotValido(); p.cpu.sunIndirect[key] = 2 ** 32;
  await esperaErro(p, key, `sunIndirect.${key} acima de u32`);
}

// 7b. Estado IMPOSSIVEL: os draws COM material — pela tabela ou pelo bind por item — nao podem
//     passar do total do passe. Um contrato so campo a campo aceitaria: cada numero isolado
//     continua plausivel.
//
//     A soma NAO precisa fechar com draws, e isso e o ponto do conserto: draw sem material
//     existe e e maioria em passes inteiros (o z-prepass opaco).
{
  const p = snapshotValido();
  p.cpu.passes[0].bindlessDraws = p.cpu.passes[0].draws + 1;
  await esperaErro(p, "bindlessDraws", "bindlessDraws acima de draws");
}
{
  const p = snapshotValido();
  p.cpu.passes[0].bindlessDraws = 2;
  p.cpu.passes[0].materialFallbackDraws = 2; // 2 + 2 > 3
  await esperaErro(p, "materialFallbackDraws", "bindless + fallback acima de draws");
}
{
  const p = snapshotValido();
  p.cpu.passes[0].bindlessDraws = p.cpu.passes[0].draws;
  await esperaOk(p, "bindlessDraws igual a draws (passe inteiro migrado) e aceito");
}
{
  const p = snapshotValido();
  p.cpu.passes[0].bindlessDraws = 0;
  p.cpu.passes[0].materialFallbackDraws = p.cpu.passes[0].draws;
  await esperaOk(p, "passe inteiro no fallback de material e aceito");
}
{
  // O caso que o conserto existe para permitir: passe que desenha sem tocar em material.
  const p = snapshotValido();
  p.cpu.passes[0].bindlessDraws = 0;
  p.cpu.passes[0].materialFallbackDraws = 0;
  await esperaOk(p, "passe sem material nenhum (z-prepass opaco) e aceito");
}

// 7c. Heap de descritores (protocolo 7). Mesmo contrato u32, e a mesma coerencia de particao
//     que o gpuSlots ja tinha: usados e aposentados nao podem passar da capacidade.
for (const campo of ["used", "highWater", "capacity", "retired", "overflows"]) {
  for (const valor of [undefined, "1", null, true, -1, 1.5, 4294967296]) {
    const p = snapshotValido();
    if (valor === undefined) delete p.cpu.srvHeap[campo];
    else p.cpu.srvHeap[campo] = valor;
    await esperaErro(p, campo, `srvHeap.${campo} = ${String(valor)}`);
  }
}
{
  const p = snapshotValido();
  p.cpu.srvHeap = { used: 60, highWater: 60, capacity: 100, retired: 41, overflows: 0 };
  await esperaErro(p, "srvHeap", "used + retired acima da capacidade");
}
{
  const p = snapshotValido();
  p.cpu.srvHeap = { used: 60, highWater: 60, capacity: 100, retired: 40, overflows: 3 };
  await esperaOk(p, "used + retired exatamente na capacidade e aceito");
}

// 7d. Os DOIS numeros do gate do ObjectCB (protocolo 12). Eles entraram no tipo e no resumo sem
//     entrar na validacao: apagar `objectConstantBytesReserved` do payload atravessava a borda e
//     o resumo publicava `undefined` no campo que decide a fase.
//
//     Contrato u64 (isSafeInteger), e nao u32: no 1M o reservado passa de 512 MB.
for (const campo of ["objectConstantBytes", "objectConstantBytesReserved"]) {
  for (const valor of [undefined, "0", null, true, -1, 1.5, Number.MAX_SAFE_INTEGER + 1]) {
    const p = snapshotValido();
    if (valor === undefined) delete p.cpu[campo];
    else p.cpu[campo] = valor;
    await esperaErro(p, campo, `${campo} = ${String(valor)}`);
  }
}
{
  // O caso que o teto de u32 recusaria: 1M objetos x 256 B x 2 frames em voo.
  const p = snapshotValido();
  p.cpu.objectConstantBytesReserved = 536870912;
  p.cpu.objectConstantBytes = 268435456;
  await esperaOk(p, "os bytes do ObjectCB na escala de 1M sao aceitos");
}
{
  // ESCRITA acima do RESERVADO descreve um renderer impossivel. O caso extremo -- escrever com
  // reserva zero -- e o que as duas provas do gate existem para separar; aceitar isso poria a
  // contradicao dentro da agregacao em vez de recusa-la na borda.
  const p = snapshotValido();
  p.cpu.objectConstantBytes = 256;
  p.cpu.objectConstantBytesReserved = 0;
  await esperaErro(p, "objectConstantBytes", "escrita com reserva zero");
}
{
  const p = snapshotValido();
  p.cpu.objectConstantBytes = 512;
  p.cpu.objectConstantBytesReserved = 512;
  await esperaOk(p, "escrita exatamente no reservado e aceita");
}
{
  // O ESTADO-ALVO da fase: bindless ligado, ninguem escreve e nada esta reservado.
  const p = snapshotValido();
  p.cpu.objectConstantBytes = 0;
  p.cpu.objectConstantBytesReserved = 0;
  await esperaOk(p, "zero nos dois (ObjectCB aposentado) e aceito");
}

// Protocol 19: production boundary, with positive cases as well as refusals.
{
  const p=snapshotValido(); delete p.cpu.rasterFallback;
  await esperaErro(p,"rasterFallback","raster diagnostics are mandatory");
}
for (const invalid of [null,[],0,"x"]) {
  const p=snapshotValido();p.cpu.rasterFallback=invalid;
  await esperaErro(p,"rasterFallback","invalid root rejected");
}
{
  const p=snapshotValido();p.cpu.rasterFallback.scope="draws";
  await esperaErro(p,"scope","draw count cannot impersonate pre-cull items");
}
for (const group of ["main","shadows"]) {
  for (const field of ["enabled","considered","reasons","topMaterials"]) {
    const p=snapshotValido();delete p.cpu.rasterFallback[group][field];
    await esperaErro(p,group,`${group}.${field} required`);
  }
  for (const reason of rasterReasonKeys) {
    const p=snapshotValido();delete p.cpu.rasterFallback[group].reasons[reason];
    await esperaErro(p,"reasons",`${group}.${reason} required`);
    for (const invalid of [-1,2**32,"x",null]) {
      const q=snapshotValido();q.cpu.rasterFallback[group].reasons[reason]=invalid;
      await esperaErro(q,reason,`${group}.${reason} invalid count`);
    }
  }
  const good=()=>{const p=snapshotValido();p.cpu.rasterFallback[group].enabled=true;
    p.cpu.rasterFallback[group].considered=3;p.cpu.rasterFallback[group].reasons.blend=3;
    p.cpu.rasterFallback[group].topMaterials=[{materialRow:0,items:3}];return p;};
  await esperaOk(good(),`${group}: real fallback and top material accepted`);
  {
    const p=good();p.cpu.rasterFallback[group].considered=1.5;
    p.cpu.rasterFallback[group].reasons.blend=1.5;p.cpu.rasterFallback[group].topMaterials=[];
    await esperaErro(p,"considered","fractional coherent partition rejected");
  }
  {
    const p=good();p.cpu.rasterFallback[group].considered=4;
    await esperaErro(p,"partition","missing outcome rejected");
  }
  {
    const p=good();p.cpu.rasterFallback[group].enabled=false;
    await esperaErro(p,"partition","disabled owner cannot claim policy fallback");
  }
  for (const top of [[{materialRow:0,items:4}],[{materialRow:0,items:0}],
    [{materialRow:snapshotValido().cpu.materialTable.rows,items:1}],[{materialRow:0,items:1},{materialRow:0,items:1}],
    [{materialRow:0,items:1},{materialRow:0,items:2}],Array(9).fill({materialRow:0,items:1}),
    [{materialRow:0,items:"3"}],[{materialRow:0.5,items:1}],[{materialRow:0,items:0.5}],null]) {
    const p=good();p.cpu.rasterFallback[group].topMaterials=top;
    await esperaErro(p,"rasterFallback",`${group}: malformed top rejected`);
  }
  {
    const p=good();p.cpu.materialTable.rows=4;p.cpu.rasterFallback[group].topMaterials=[{materialRow:2,items:2},{materialRow:1,items:1}];
    await esperaOk(p,"descending top accepted");
    p.cpu.rasterFallback[group].topMaterials=[{materialRow:2,items:1},{materialRow:1,items:1}];
    await esperaErro(p,"ordem","tie must use ascending row");
  }
  {
    const p=good();p.cpu.rasterFallback[group].considered=2**32-1;
    p.cpu.rasterFallback[group].reasons.blend=2**32-1;p.cpu.rasterFallback[group].topMaterials=[];
    await esperaOk(p,"u32 edge accepted");
  }
}
for (const bytes of [undefined,-1,null,"0",0.5,Number.MAX_SAFE_INTEGER+1]) {
  const p=snapshotValido();p.cpu.rasterFallback.scratchBytesReserved=bytes;
  await esperaErro(p,"scratchBytesReserved","reserved CPU bytes must be exact");
}
{
  const p=snapshotValido();p.cpu.rasterFallback.scratchBytesReserved=2**32;
  await esperaOk(p,"reserved CPU bytes may exceed u32");
}
for (const owner of ["main","sun","local"]) {
  for (const key of refusalKeys) {
    const p=snapshotValido();delete p.cpu.rasterFallback.chainRefusals[owner][key];
    await esperaErro(p,owner,`${owner}.${key} total mandatory`);
    const q=snapshotValido();q.cpu.rasterFallback.chainRefusals[owner][key]=2**32;
    await esperaOk(q,`${owner}.${key} cumulative count can exceed u32`);
    q.cpu.rasterFallback.chainRefusals[owner][key]=0.5;
    await esperaErro(q,key,`${owner}.${key} fractional cumulative total rejected`);
    q.cpu.rasterFallback.chainRefusals[owner][key]=Number.MAX_SAFE_INTEGER+1;
    await esperaErro(q,key,`${owner}.${key} inexact cumulative total rejected`);
  }
}

for (const value of [undefined,null,0,1,"true",{},[]]) {
  const p=snapshotValido();p.settings.gpuShadowSourceSharing=value;
  await esperaErro(p,"gpuShadowSourceSharing","source-sharing policy must have boolean provenance");
}
for(const value of [false,true]) {
  const p=snapshotValido();p.settings.gpuShadowSourceSharing=value;
  await esperaOk(p,"both source-sharing policies are valid");
}
rmSync(outDir, { recursive: true, force: true });

if (failures > 0) {
  console.error(`[BRIDGE] ${failures} falha(s)`);
  process.exit(1);
}
console.log("[BRIDGE] ok - cpu.gpuSlots, as tres tabelas canonicas, os contadores por passe e os " +
            "dois numeros do ObjectCB exigidos, validados no contrato e coerentes");
