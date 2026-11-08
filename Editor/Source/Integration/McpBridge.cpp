#include "SmileEditor/Integration/McpBridge.h"
#include "SmileEditor/Scene/CameraBookmarksBridge.h"
#include "SmileEditor/Rendering/CaptureBridge.h"
#include "SmileEditor/Rendering/RenderSettingsController.h"
#include "Smile/Core/Logger.h"
#include "Smile/Core/VersionInfo.h"
#include "Smile/Graphics/GI/DDGI.h"
#include "Smile/Graphics/Scene/GpuIndirectMainView.h"

#include <QCoreApplication>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QTimer>

#include <cmath>
#include <optional>

namespace SmileEditor {
    namespace {
        // v3: gpuSourceFrameIndex virou directGpuSourceFrameIndex +
        // asyncComputeSourceFrameIndex (uma identidade por FILA). v2 passou a incluir o "cpu", e o
        // cliente os EXIGE. Sem o bump, editor antigo e cliente novo fechavam handshake e so
        // falhavam la na frente, dentro do profile_snapshot — erro tardio e sem causa obvia.
        //
        // O NOME DO PIPE fica em v1 de proposito: ele e ponto de encontro, nao declaracao de
        // protocolo. Mantendo-o, um par incompativel ainda CONECTA e recebe rejeicao explicita
        // de versao; renomeando, viraria "editor nao encontrado", que e um diagnostico pior.
        // 4: o bloco cpu.gpuSlots (pool de residencia GPU). Sobe porque o cliente passa a exigir
        // o campo na agregacao; um editor antigo devolveria um snapshot sem ele e o MCP so
        // reportaria "undefined" no lugar de recusar.
        // 5: cpu.materialTable e cpu.meshTable (tabelas canonicas da Fase 2). Entraram no RESUMO
        // do cliente, que e o que a regua le por padrao — e a regra de bump e essa: a versao sobe
        // quando o cliente passa a EXIGIR o campo, nao quando o editor passa a publica-lo.
        // 6: cpu.instanceTable. A tabela canônica de instâncias entrou no resumo que a régua
        // consome; sem bump, um editor v5 pareceria compatível e só falharia na agregação.
        // 14: A/B do main view indireto, chamadas ExecuteIndirect por passe e o bloco de
        // telemetria da cadeia. Um cliente 13 nao consegue distinguir fallback CPU de cadeia
        // ativa e portanto nao pode validar o gate da Fase 5.
        // 18: local shadow streams, per-frame jobs/views/fallback and raster-direct validation.
        // 19: pre-cull CPU complement by reason/material and owner-lifetime chain refusals.
        // 20: cumulative local raw expansions and cross-owner source imports.
        // 21: same-executable A/B policy for pristine shadow source sharing.
        constexpr int kProtocolVersion = 21;
        constexpr qsizetype kMaxRequestBytes = 64 * 1024;

        bool ReadInteger(const QJsonObject& _Object, const char* _Name,
                         int _Default, int _Min, int _Max, int& _Out) {
            const QJsonValue Value = _Object.value(QLatin1String(_Name));
            if (Value.isUndefined()) {
                _Out = _Default;
                return true;
            }
            if (!Value.isDouble()) return false;
            const double Number = Value.toDouble();
            if (!std::isfinite(Number) || std::floor(Number) != Number ||
                Number < static_cast<double>(_Min) || Number > static_cast<double>(_Max))
                return false;
            _Out = static_cast<int>(Number);
            return true;
        }

        // Ausente ou null preserva o valor atual; não aplica um default silencioso.
        bool ReadOptionalInteger(const QJsonObject& _Object, const char* _Name,
                                 int _Min, int _Max, std::optional<int>& _Out) {
            const QJsonValue Value = _Object.value(QLatin1String(_Name));
            if (Value.isUndefined() || Value.isNull()) { _Out.reset(); return true; }
            if (!Value.isDouble()) return false;
            const double Number = Value.toDouble();
            if (!std::isfinite(Number) || std::floor(Number) != Number ||
                Number < static_cast<double>(_Min) || Number > static_cast<double>(_Max))
                return false;
            _Out = static_cast<int>(Number);
            return true;
        }

        bool ReadOptionalNumberHalfOpen(const QJsonObject& _Object, const char* _Name,
                                        double _MinInclusive, double _MaxExclusive,
                                        std::optional<double>& _Out) {
            const QJsonValue Value = _Object.value(QLatin1String(_Name));
            if (Value.isUndefined() || Value.isNull()) { _Out.reset(); return true; }
            if (!Value.isDouble()) return false;
            const double Number = Value.toDouble();
            if (!std::isfinite(Number) || Number < _MinInclusive || Number >= _MaxExclusive)
                return false;
            _Out = Number;
            return true;
        }

        bool ReadOptionalNumberClosed(const QJsonObject& _Object, const char* _Name,
                                      double _Min, double _Max,
                                      std::optional<double>& _Out) {
            const QJsonValue Value = _Object.value(QLatin1String(_Name));
            if (Value.isUndefined() || Value.isNull()) { _Out.reset(); return true; }
            if (!Value.isDouble()) return false;
            const double Number = Value.toDouble();
            if (!std::isfinite(Number) || Number < _Min || Number > _Max) return false;
            _Out = Number;
            return true;
        }

        bool ReadOptionalBool(const QJsonObject& _Object, const char* _Name,
                              std::optional<bool>& _Out) {
            const QJsonValue Value = _Object.value(QLatin1String(_Name));
            if (Value.isUndefined() || Value.isNull()) { _Out.reset(); return true; }
            if (!Value.isBool()) return false;
            _Out = Value.toBool();
            return true;
        }

        bool ReadNumberClosed(const QJsonObject& _Object, const char* _Name,
                              double _Min, double _Max, double& _Out) {
            const QJsonValue Value = _Object.value(QLatin1String(_Name));
            if (!Value.isDouble()) return false;
            const double Number = Value.toDouble();
            if (!std::isfinite(Number) || Number < _Min || Number > _Max) return false;
            _Out = Number;
            return true;
        }

        bool ReadOptionalIndirectPrimary(
            const QJsonObject& _Object, const char* _Name,
            std::optional<Smile::EIndirectPrimary>& _Out) {
            const QJsonValue Value = _Object.value(QLatin1String(_Name));
            if (Value.isUndefined() || Value.isNull()) { _Out.reset(); return true; }
            if (!Value.isString()) return false;
            const QString Name = Value.toString();
            if (Name == QStringLiteral("restir_sharc"))
                _Out = Smile::EIndirectPrimary::ReSTIR_SHaRC;
            else if (Name == QStringLiteral("ddgi"))
                _Out = Smile::EIndirectPrimary::DDGI;
            else if (Name == QStringLiteral("off"))
                _Out = Smile::EIndirectPrimary::Off;
            else
                return false;
            return true;
        }

        bool ReadOptionalIndirectFallback(
            const QJsonObject& _Object, const char* _Name,
            std::optional<Smile::EIndirectFallback>& _Out) {
            const QJsonValue Value = _Object.value(QLatin1String(_Name));
            if (Value.isUndefined() || Value.isNull()) { _Out.reset(); return true; }
            if (!Value.isString()) return false;
            const QString Name = Value.toString();
            if (Name == QStringLiteral("ddgi"))
                _Out = Smile::EIndirectFallback::DDGI;
            else if (Name == QStringLiteral("environment"))
                _Out = Smile::EIndirectFallback::Environment;
            else if (Name == QStringLiteral("black"))
                _Out = Smile::EIndirectFallback::Black;
            else
                return false;
            return true;
        }

        QString IndirectPrimaryName(int _Value) {
            switch (static_cast<Smile::EIndirectPrimary>(_Value)) {
            case Smile::EIndirectPrimary::ReSTIR_SHaRC: return QStringLiteral("restir_sharc");
            case Smile::EIndirectPrimary::DDGI:         return QStringLiteral("ddgi");
            case Smile::EIndirectPrimary::Off:          return QStringLiteral("off");
            }
            return QStringLiteral("unknown");
        }

        QString IndirectFallbackName(int _Value) {
            switch (static_cast<Smile::EIndirectFallback>(_Value)) {
            case Smile::EIndirectFallback::DDGI:        return QStringLiteral("ddgi");
            case Smile::EIndirectFallback::Environment: return QStringLiteral("environment");
            case Smile::EIndirectFallback::Black:       return QStringLiteral("black");
            }
            return QStringLiteral("unknown");
        }

        QJsonArray SerializeTimings(const QVector<FProfileTimingSnapshot>& _Results) {
            QJsonArray Out;
            for (const auto& R : _Results) {
                Out.append(QJsonObject{
                    { QStringLiteral("name"), R.Name },
                    { QStringLiteral("queue"), R.Queue },
                    { QStringLiteral("depth"), R.Depth },
                    { QStringLiteral("milliseconds"), R.Milliseconds },
                    { QStringLiteral("rawMilliseconds"), R.RawMilliseconds },
                });
            }
            return Out;
        }

        QJsonObject SerializeSettings(const FRenderSettingsSnapshot& _Settings) {
            return QJsonObject{
                { QStringLiteral("ddgi"), _Settings.DDGI },
                { QStringLiteral("restirGI"), _Settings.ReSTIRGI },
                { QStringLiteral("restirDI"), _Settings.ReSTIRDI },
                { QStringLiteral("radianceCache"), _Settings.RadianceCache },
                { QStringLiteral("cacheQuery"), _Settings.CacheQuery },
                { QStringLiteral("cacheStats"), _Settings.CacheStats },
                { QStringLiteral("cacheStatsDetail"), _Settings.CacheStatsDetail },
                { QStringLiteral("cacheStatsSource"), _Settings.CacheStatsSource },
                { QStringLiteral("reflections"), _Settings.Reflections },
                { QStringLiteral("gtao"), _Settings.GTAO },
                { QStringLiteral("indirectPrimaryRequested"),
                  _Settings.IndirectPrimaryRequested },
                { QStringLiteral("indirectPrimaryEffective"),
                  _Settings.IndirectPrimaryEffective },
                { QStringLiteral("indirectFallbackRequested"),
                  _Settings.IndirectFallbackRequested },
                { QStringLiteral("indirectFallbackEffective"),
                  _Settings.IndirectFallbackEffective },
                { QStringLiteral("denoiser"), _Settings.Denoiser },
                { QStringLiteral("upscaler"), _Settings.Upscaler },
                { QStringLiteral("upscalerQuality"), _Settings.UpscalerQuality },
                { QStringLiteral("renderScale"), _Settings.RenderScale },
                { QStringLiteral("timeOfDayHours"), _Settings.TimeOfDayHours },
                { QStringLiteral("timeOfDayRunning"), _Settings.TimeOfDayRunning },
                { QStringLiteral("bindlessMaterials"), _Settings.BindlessMaterials },
                { QStringLiteral("bindlessTransforms"), _Settings.BindlessTransforms },
                { QStringLiteral("gpuIndirectMainView"), _Settings.GpuIndirectMainView },
                { QStringLiteral("gpuCulling"), _Settings.GpuCulling },
                { QStringLiteral("gpuIndirectSun"), _Settings.GpuIndirectSun },
                { QStringLiteral("gpuIndirectLocal"), _Settings.GpuIndirectLocal },
                { QStringLiteral("gpuShadowSourceSharing"), _Settings.GpuShadowSourceSharing },
                { QStringLiteral("frustumCulling"), _Settings.FrustumCulling },
                { QStringLiteral("occlusionCulling"), _Settings.OcclusionCulling },
                { QStringLiteral("derivedTemporalTransforms"),
                  _Settings.DerivedTemporalTransforms },
                { QStringLiteral("sunShadows"), _Settings.SunShadows },
                { QStringLiteral("shadowCascadeCache"), _Settings.ShadowCascadeCache },
                { QStringLiteral("bindlessTransformsAvailable"),
                  _Settings.BindlessTransformsAvailable },
                { QStringLiteral("gpuIndirectMainViewAvailable"),
                  _Settings.GpuIndirectMainViewAvailable },
                { QStringLiteral("derivedTemporalTransformsAvailable"),
                  _Settings.DerivedTemporalTransformsAvailable },
                { QStringLiteral("bindlessMaterialsAvailable"),
                  _Settings.BindlessMaterialsAvailable },
                // Knobs da matriz da Fase 0 do MESH-LIGHTS-PLAN.md. Vao no readback para o sweep
                // confirmar o degrau aplicado em vez de assumir que o pedido pegou.
                { QStringLiteral("diAnalyticCandidates"), _Settings.DIAnalyticCandidates },
                { QStringLiteral("diMeshCandidates"), _Settings.DIMeshCandidates },
                { QStringLiteral("meshLightsInPool"), _Settings.DIMeshLightsInPool },
                { QStringLiteral("diInitialVisibility"), _Settings.DIInitialVisibility },
                { QStringLiteral("diBrdfRatio"), _Settings.DIBrdfRatio },
                { QStringLiteral("meshCompactSupport"), _Settings.DIMeshCompactSupport },
            };
        }

        // Telemetria de CPU: numeros crus, chaves de passe estaveis em ingles. Nada e lido da
        // StatsBridge — o painel e apenas OUTRO consumidor do mesmo Renderer::CpuStats(), e ler
        // texto formatado da UI aqui perderia precisao e criaria duas fontes de verdade.
        //
        // Uma amostra e uma AMOSTRA: para benchmark, o agente coleta varios frames distintos
        // depois do aquecimento e calcula mediana/p95/min/max. Um snapshot unico nao e resultado
        // de performance.
        QJsonObject SerializeRasterGroup(const Smile::FGpuRasterFallbackStats& S) {
            QJsonObject Reasons;
            for (Smile::u32 R = 0; R < Smile::GpuRasterReasonCount; ++R)
                Reasons.insert(QString::fromUtf8(Smile::GpuRasterFallbackKey(R)), static_cast<double>(S.Reasons[R]));
            QJsonArray Top;
            for (Smile::u32 I = 0; I < S.TopCount; ++I) Top.append(QJsonObject{
                {QStringLiteral("materialRow"), static_cast<double>(S.TopMaterials[I].MaterialRow)},
                {QStringLiteral("items"), static_cast<double>(S.TopMaterials[I].Items)}});
            return {{QStringLiteral("enabled"), S.Enabled}, {QStringLiteral("considered"), static_cast<double>(S.Considered)},
                {QStringLiteral("reasons"), Reasons}, {QStringLiteral("topMaterials"), Top}};
        }
        QJsonObject SerializeRasterFallback(const FCpuProfileSnapshot& S) {
            QJsonObject Owners;
            constexpr const char* Names[]{"main", "sun", "local"};
            for (Smile::u32 O = 0; O < 3; ++O) {
                QJsonObject Counts;
                for (Smile::u32 R = 1; R < Smile::GpuMainViewReasonCount; ++R)
                    Counts.insert(QString::fromUtf8(Smile::GpuMainViewReasonKey(R)), static_cast<double>(S.IndirectChainRefusals[O][R]));
                Owners.insert(QString::fromUtf8(Names[O]), Counts);
            }
            return {{QStringLiteral("scope"), QStringLiteral("preCullPartition")},
                {QStringLiteral("scratchBytesReserved"), static_cast<double>(S.RasterFallbackScratchReservedBytes)},
                {QStringLiteral("main"), SerializeRasterGroup(S.RasterFallbackMain)},
                {QStringLiteral("shadows"), SerializeRasterGroup(S.RasterFallbackShadows)},
                {QStringLiteral("chainRefusals"), Owners}};
        }
        QJsonObject SerializeCpuStats(const FCpuProfileSnapshot& _Cpu) {
            QJsonArray Passes;
            for (const FCpuSubmitPassSnapshot& P : _Cpu.Passes) {
                Passes.append(QJsonObject{
                    { QStringLiteral("key"), P.Key },
                    { QStringLiteral("considered"), static_cast<double>(P.Considered) },
                    { QStringLiteral("draws"), static_cast<double>(P.Draws) },
                    { QStringLiteral("materialBinds"), static_cast<double>(P.MaterialBinds) },
                    { QStringLiteral("meshBinds"), static_cast<double>(P.MeshBinds) },
                    { QStringLiteral("skippedInvalid"), static_cast<double>(P.SkippedInvalid) },
                    // Fase 3. Bindless e fallback sao contados diretamente por item. `draws`
                    // tambem inclui itens que nao consomem material, portanto subtrair um do
                    // outro nao produz nenhum destes contadores. Misses tem de ser zero.
                    { QStringLiteral("bindlessDraws"), static_cast<double>(P.BindlessDraws) },
                    { QStringLiteral("materialFallbackDraws"),
                      static_cast<double>(P.MaterialFallbackDraws) },
                    { QStringLiteral("materialRowSets"), static_cast<double>(P.MaterialRowSets) },
                    { QStringLiteral("materialRowMisses"), static_cast<double>(P.MaterialRowMisses) },
                    // Fase 4. `transformBinds` e a prova de que o passe deixou de amarrar o CBV
                    // por item; ela NAO substitui `objectConstantBytes`, que prova que o buffer
                    // deixou de ser escrito. As duas so coincidem quando todos os passes migram.
                    { QStringLiteral("transformBinds"), static_cast<double>(P.TransformBinds) },
                    { QStringLiteral("transformSlotSets"),
                      static_cast<double>(P.TransformSlotSets) },
                    { QStringLiteral("indirectCalls"), static_cast<double>(P.IndirectCalls) },
                });
            }
            return QJsonObject{
                {QStringLiteral("rasterFallback"), SerializeRasterFallback(_Cpu)},
                // ⚠️ Identidade da serie de CPU. A serie de GPU tem a sua propria
                // (directGpuSourceFrameIndex/asyncComputeSourceFrameIndex, no nivel de cima) e
                // estao ATRASADAS: sao series
                // independentes e devem ser agregadas separadamente, nunca pareadas por posicao.
                { QStringLiteral("sourceFrameIndex"),
                  static_cast<double>(_Cpu.SourceFrameIndex) },
                { QStringLiteral("timingsMs"), QJsonObject{
                    { QStringLiteral("buildDrawLists"), _Cpu.BuildDrawListsMs },
                    { QStringLiteral("cullSort"),       _Cpu.CullSortMs },
                    { QStringLiteral("batchSort"),      _Cpu.BatchSortMs },
                    { QStringLiteral("shadowLists"),    _Cpu.ShadowListsMs },
                    { QStringLiteral("submit"),         _Cpu.SubmitMs },
                } },
                { QStringLiteral("scene"), QJsonObject{
                    { QStringLiteral("renderables"),   static_cast<double>(_Cpu.Renderables) },
                    { QStringLiteral("drawItems"),     static_cast<double>(_Cpu.DrawItems) },
                    { QStringLiteral("visibleItems"),  static_cast<double>(_Cpu.VisibleItems) },
                    { QStringLiteral("occludedItems"), static_cast<double>(_Cpu.OccludedItems) },
                    { QStringLiteral("materials"),     static_cast<double>(_Cpu.Materials) },
                    { QStringLiteral("meshes"),        static_cast<double>(_Cpu.Meshes) },
                } },
                { QStringLiteral("objectConstantBytes"),
                  static_cast<double>(_Cpu.ObjectConstantBytes) },
                // Prova de MEMORIA, separada da de escrita: uma cai quando ninguem mais escreve,
                // a outra quando o buffer deixa de existir.
                { QStringLiteral("objectConstantBytesReserved"),
                  static_cast<double>(_Cpu.ObjectConstantBytesReserved) },
                { QStringLiteral("srvHeap"), QJsonObject{
                    { QStringLiteral("used"),      static_cast<double>(_Cpu.SrvHeapUsed) },
                    { QStringLiteral("highWater"), static_cast<double>(_Cpu.SrvHeapHighWater) },
                    { QStringLiteral("capacity"),  static_cast<double>(_Cpu.SrvHeapCapacity) },
                    { QStringLiteral("retired"),   static_cast<double>(_Cpu.SrvHeapRetired) },
                    { QStringLiteral("overflows"), static_cast<double>(_Cpu.SrvHeapOverflows) },
                } },
                // Pool de residencia GPU. Serializado porque o modo de falha e crescimento
                // silencioso: sem chegar a um consumidor, "esta visivel" seria mentira.
                { QStringLiteral("gpuSlots"), QJsonObject{
                    { QStringLiteral("capacity"),  static_cast<double>(_Cpu.GpuSlotsCapacity) },
                    { QStringLiteral("live"),      static_cast<double>(_Cpu.GpuSlotsLive) },
                    { QStringLiteral("retired"),   static_cast<double>(_Cpu.GpuSlotsRetired) },
                    { QStringLiteral("exhausted"), static_cast<double>(_Cpu.GpuSlotsExhausted) },
                } },
                // Tabela canonica de materiais (Fase 2). EXIGIDO pelo cliente desde o protocolo 5,
                // e foi por isso que a versao subiu — a regra e a da v4: sobe quando o cliente
                // passa a EXIGIR o campo, e nao quando o editor passa a publicar um. Enquanto era
                // aditivo, o bloco existia so na amostra crua e nao entrava no resumo, que e o que
                // a regua le com o includeSamples default.
                //
                // `rowsDirty` e o numero do gate: zero em todo frame sem edicao de material. Uma
                // automacao que o veja diferente de zero em regime constante achou um caminho
                // sujando a tabela por frame.
                // `residentBytes` e VRAM (o buffer DEFAULT); `stagingBytes` e memoria do HOST (os
                // slices de upload, um por frame em voo). Os dois separados porque nao saem do
                // mesmo orcamento — e publicar so o primeiro reportava um terco do footprint da
                // tabela, que foi como este campo nasceu.
                { QStringLiteral("materialTable"), QJsonObject{
                    { QStringLiteral("rows"),            static_cast<double>(_Cpu.MaterialTableRows) },
                    { QStringLiteral("residentBytes"),   static_cast<double>(_Cpu.MaterialTableBytes) },
                    { QStringLiteral("stagingBytes"),    static_cast<double>(_Cpu.MaterialStagingBytes) },
                    { QStringLiteral("rowsDirty"),       static_cast<double>(_Cpu.MaterialRowsDirty) },
                    { QStringLiteral("copyRegions"),     static_cast<double>(_Cpu.MaterialCopyRegions) },
                    { QStringLiteral("rowsUploadedTotal"),
                      static_cast<double>(_Cpu.MaterialRowsUploadedTotal) },
                } },
                // Tabela canonica de meshes. Sem sujas por frame: geometria nao e editavel em
                // runtime, entao as linhas dela so mudam num Setup.
                { QStringLiteral("meshTable"), QJsonObject{
                    { QStringLiteral("rows"),          static_cast<double>(_Cpu.MeshTableRows) },
                    { QStringLiteral("residentBytes"), static_cast<double>(_Cpu.MeshTableBytes) },
                    { QStringLiteral("stagingBytes"),  static_cast<double>(_Cpu.MeshStagingBytes) },
                } },
                { QStringLiteral("instanceTable"), QJsonObject{
                    { QStringLiteral("rows"),              static_cast<double>(_Cpu.InstanceTableRows) },
                    { QStringLiteral("residentBytes"),     static_cast<double>(_Cpu.InstanceTableBytes) },
                    { QStringLiteral("stagingBytes"),      static_cast<double>(_Cpu.InstanceStagingBytes) },
                    { QStringLiteral("rowsDirty"),         static_cast<double>(_Cpu.InstanceRowsDirty) },
                    { QStringLiteral("bytesDirty"),        static_cast<double>(_Cpu.InstanceBytesDirty) },
                    { QStringLiteral("copyRegions"),       static_cast<double>(_Cpu.InstanceCopyRegions) },
                    { QStringLiteral("rowsScanned"),      static_cast<double>(_Cpu.InstanceRowsScanned) },
                    { QStringLiteral("bytesUploadedTotal"),
                      static_cast<double>(_Cpu.InstanceBytesUploadedTotal) },
                } },
                { QStringLiteral("indirectMainView"), QJsonObject{
                    { QStringLiteral("active"), _Cpu.GpuIndirectMainViewActive },
                    { QStringLiteral("chainsRecorded"),
                      static_cast<double>(_Cpu.GpuIndirectChainsRecorded) },
                    { QStringLiteral("lastReason"),
                      static_cast<double>(_Cpu.GpuIndirectLastReason) },
                    { QStringLiteral("lastDetail"),
                      static_cast<double>(_Cpu.GpuIndirectLastDetail) },
                    { QStringLiteral("outputs"),
                      static_cast<double>(_Cpu.GpuIndirectOutputs) },
                    { QStringLiteral("commands"),
                      static_cast<double>(_Cpu.GpuIndirectCommands) },
                    { QStringLiteral("countersValid"), _Cpu.GpuIndirectCountersValid },
                    { QStringLiteral("gpuStatus"),
                      static_cast<double>(_Cpu.GpuIndirectStatus) },
                    { QStringLiteral("gpuReason"),
                      static_cast<double>(_Cpu.GpuIndirectGpuReason) },
                    { QStringLiteral("gpuCommands"),
                      static_cast<double>(_Cpu.GpuIndirectGpuCommands) },
                    { QStringLiteral("frustumRejected"), static_cast<double>(_Cpu.GpuFrustumRejected) },
                    { QStringLiteral("occlusionRejected"), static_cast<double>(_Cpu.GpuOcclusionRejected) },
                    { QStringLiteral("residentBytes"),
                      static_cast<double>(_Cpu.GpuIndirectResidentBytes) },
                    { QStringLiteral("stagingBytes"),
                      static_cast<double>(_Cpu.GpuIndirectStagingBytes) },
                    { QStringLiteral("uploadBytes"),
                      static_cast<double>(_Cpu.GpuIndirectUploadBytes) },
                    { QStringLiteral("readbackBytes"),
                      static_cast<double>(_Cpu.GpuIndirectReadbackBytes) },
                } },
                { QStringLiteral("sunIndirect"), QJsonObject{
                    { QStringLiteral("active"), _Cpu.GpuSunActive },
                    { QStringLiteral("chainsRecorded"), static_cast<double>(_Cpu.GpuSunChains) },
                    { QStringLiteral("lastReason"), static_cast<double>(_Cpu.GpuSunLastReason) },
                    { QStringLiteral("validViews"), static_cast<double>(_Cpu.GpuSunValidViews) },
                    { QStringLiteral("gpuReason"), static_cast<double>(_Cpu.GpuSunReason) },
                    { QStringLiteral("staticRefreshMask"), static_cast<double>(_Cpu.SunRefreshMask) },
                    { QStringLiteral("cpuListItems"), static_cast<double>(_Cpu.GpuSunCpuListItems) },
                    { QStringLiteral("fullListBuilds"), static_cast<double>(_Cpu.GpuSunFullListBuilds) },
                    { QStringLiteral("fullListItems"), static_cast<double>(_Cpu.GpuSunFullListItems) },
                    { QStringLiteral("staticCandidates"), static_cast<double>(_Cpu.GpuSunStaticCandidates) },
                    { QStringLiteral("dynamicCandidates"), static_cast<double>(_Cpu.GpuSunDynamicCandidates) },
                    { QStringLiteral("residentBytes"), static_cast<double>(_Cpu.GpuSunResident) },
                    { QStringLiteral("stagingBytes"), static_cast<double>(_Cpu.GpuSunStaging) },
                    { QStringLiteral("uploadBytes"), static_cast<double>(_Cpu.GpuSunUpload) },
                    { QStringLiteral("readbackBytes"), static_cast<double>(_Cpu.GpuSunReadback) },
                } },
                { QStringLiteral("localIndirect"), QJsonObject{
                    { QStringLiteral("active"), _Cpu.GpuLocalActive },
                    { QStringLiteral("chainsRecorded"), static_cast<double>(_Cpu.GpuLocalChains) },
                    { QStringLiteral("sourceExpansions"), static_cast<double>(_Cpu.GpuLocalSourceExpansions) },
                    { QStringLiteral("sourceImports"), static_cast<double>(_Cpu.GpuLocalSourceImports) },
                    { QStringLiteral("lastReason"), static_cast<double>(_Cpu.GpuLocalLastReason) },
                    { QStringLiteral("validViews"), static_cast<double>(_Cpu.GpuLocalValidViews) },
                    { QStringLiteral("gpuReason"), static_cast<double>(_Cpu.GpuLocalReason) },
                    { QStringLiteral("viewsRecorded"), static_cast<double>(_Cpu.GpuLocalViews) },
                    { QStringLiteral("spotJobs"), static_cast<double>(_Cpu.LocalSpotJobs) },
                    { QStringLiteral("cubeJobs"), static_cast<double>(_Cpu.LocalCubeJobs) },
                    { QStringLiteral("cpuListItems"), static_cast<double>(_Cpu.GpuLocalCpuListItems) },
                    { QStringLiteral("fullListBuilds"), static_cast<double>(_Cpu.GpuLocalFullListBuilds) },
                    { QStringLiteral("fullListItems"), static_cast<double>(_Cpu.GpuLocalFullListItems) },
                    { QStringLiteral("candidates"), static_cast<double>(_Cpu.GpuLocalCandidates) },
                    { QStringLiteral("residentBytes"), static_cast<double>(_Cpu.GpuLocalResident) },
                    { QStringLiteral("stagingBytes"), static_cast<double>(_Cpu.GpuLocalStaging) },
                    { QStringLiteral("uploadBytes"), static_cast<double>(_Cpu.GpuLocalUpload) },
                    { QStringLiteral("readbackBytes"), static_cast<double>(_Cpu.GpuLocalReadback) },
                } },
                { QStringLiteral("passes"), Passes },
            };
        }

        QJsonObject SerializeProfileSnapshot(const FProfileSnapshot& _Snapshot) {
            return QJsonObject{
                { QStringLiteral("frameIndex"), static_cast<double>(_Snapshot.FrameIndex) },
                // TRES series independentes, cada uma com identidade propria: CPU (em cpu.*),
                // fila direct e async compute. As de GPU vem do slot lido kFramesInFlight
                // frames atras, e a async ainda pode estar suspensa e trazer OUTRO frame. Um
                // indice unico atribuiria a medida de uma fila ao frame da outra.
                { QStringLiteral("directGpuSourceFrameIndex"),
                  static_cast<double>(_Snapshot.DirectGpuSourceFrameIndex) },
                { QStringLiteral("asyncComputeSourceFrameIndex"),
                  _Snapshot.AsyncComputeSourceFrameIndex
                      ? QJsonValue(static_cast<double>(*_Snapshot.AsyncComputeSourceFrameIndex))
                      : QJsonValue() }, // null = a fila nao produziu resultado
                { QStringLiteral("cpuFps"), _Snapshot.CpuFps },
                { QStringLiteral("outputWidth"), _Snapshot.OutputWidth },
                { QStringLiteral("outputHeight"), _Snapshot.OutputHeight },
                { QStringLiteral("renderWidth"), _Snapshot.RenderWidth },
                { QStringLiteral("renderHeight"), _Snapshot.RenderHeight },
                { QStringLiteral("gpu"), _Snapshot.Gpu },
                { QStringLiteral("direct"), SerializeTimings(_Snapshot.Direct) },
                { QStringLiteral("asyncCompute"), SerializeTimings(_Snapshot.AsyncCompute) },
                { QStringLiteral("vram"), QJsonObject{
                    { QStringLiteral("valid"), _Snapshot.Vram.Valid },
                    { QStringLiteral("localUsageBytes"),
                      static_cast<double>(_Snapshot.Vram.LocalUsageBytes) },
                    { QStringLiteral("localBudgetBytes"),
                      static_cast<double>(_Snapshot.Vram.LocalBudgetBytes) },
                    { QStringLiteral("nonLocalUsageBytes"),
                      static_cast<double>(_Snapshot.Vram.NonLocalUsageBytes) },
                } },
                { QStringLiteral("settings"), SerializeSettings(_Snapshot.Settings) },
                { QStringLiteral("cpu"), SerializeCpuStats(_Snapshot.Cpu) },
            };
        }

        QJsonObject SerializeCamera(const FCameraPoseSnapshot& _Pose) {
            return QJsonObject{
                { QStringLiteral("position"), QJsonObject{
                    { QStringLiteral("x"), _Pose.X },
                    { QStringLiteral("y"), _Pose.Y },
                    { QStringLiteral("z"), _Pose.Z },
                } },
                { QStringLiteral("pitchDegrees"), _Pose.PitchDeg },
                { QStringLiteral("yawDegrees"), _Pose.YawDeg },
            };
        }

        QJsonObject SerializeVolFogStatus(const FVolFogStatusSnapshot& _Status) {
            return QJsonObject{
                { QStringLiteral("enabled"), _Status.Enabled },
                { QStringLiteral("temporal"), _Status.Temporal },
                { QStringLiteral("maxDistance"), _Status.MaxDistance },
                { QStringLiteral("phaseG"), _Status.PhaseG },
                { QStringLiteral("lightsIntensity"), _Status.LightsIntensity },
            };
        }

        QJsonObject SerializeSceneObject(const FSceneObjectSnapshot& _Object) {
            return QJsonObject{
                { QStringLiteral("index"), _Object.Index },
                { QStringLiteral("id"), static_cast<double>(_Object.Id) },
                { QStringLiteral("name"), _Object.Name },
                { QStringLiteral("visible"), _Object.Visible },
                { QStringLiteral("dynamic"), _Object.Dynamic },
                { QStringLiteral("position"), QJsonObject{
                    { QStringLiteral("x"), _Object.X },
                    { QStringLiteral("y"), _Object.Y },
                    { QStringLiteral("z"), _Object.Z },
                } },
                { QStringLiteral("boundsMin"), QJsonObject{
                    { QStringLiteral("x"), _Object.BoundsMinX },
                    { QStringLiteral("y"), _Object.BoundsMinY },
                    { QStringLiteral("z"), _Object.BoundsMinZ },
                } },
                { QStringLiteral("boundsMax"), QJsonObject{
                    { QStringLiteral("x"), _Object.BoundsMaxX },
                    { QStringLiteral("y"), _Object.BoundsMaxY },
                    { QStringLiteral("z"), _Object.BoundsMaxZ },
                } },
            };
        }

        QJsonObject SerializeGIStatus(const FGIStatusSnapshot& _Status) {
            QJsonArray Cascades;
            for (const auto& Cascade : _Status.Cascades) {
                Cascades.append(QJsonObject{
                    { QStringLiteral("index"), Cascade.Index },
                    { QStringLiteral("gridMin"), QJsonObject{
                        { QStringLiteral("x"), Cascade.GridMinX },
                        { QStringLiteral("y"), Cascade.GridMinY },
                        { QStringLiteral("z"), Cascade.GridMinZ },
                    } },
                    { QStringLiteral("spacing"), Cascade.Spacing },
                    { QStringLiteral("scrollCells"), QJsonObject{
                        { QStringLiteral("x"), Cascade.ScrollX },
                        { QStringLiteral("y"), Cascade.ScrollY },
                        { QStringLiteral("z"), Cascade.ScrollZ },
                    } },
                    { QStringLiteral("updateAge"), Cascade.UpdateAge },
                });
            }

            return QJsonObject{
                { QStringLiteral("frameIndex"), static_cast<double>(_Status.FrameIndex) },
                { QStringLiteral("omm2State"), QJsonObject{
                    { QStringLiteral("requested"), _Status.Omm2StateRequested },
                    { QStringLiteral("active"), _Status.Omm2StateActive },
                    { QStringLiteral("unknownTriangles"),
                      static_cast<double>(_Status.OmmUnknownTriangles) },
                } },
                { QStringLiteral("policy"), QJsonObject{
                    { QStringLiteral("primary"), QJsonObject{
                        { QStringLiteral("requested"), IndirectPrimaryName(
                            _Status.Settings.IndirectPrimaryRequested) },
                        { QStringLiteral("effective"), IndirectPrimaryName(
                            _Status.Settings.IndirectPrimaryEffective) },
                    } },
                    { QStringLiteral("fallback"), QJsonObject{
                        { QStringLiteral("requested"), IndirectFallbackName(
                            _Status.Settings.IndirectFallbackRequested) },
                        { QStringLiteral("effective"), IndirectFallbackName(
                            _Status.Settings.IndirectFallbackEffective) },
                    } },
                } },
                { QStringLiteral("ddgi"), QJsonObject{
                    { QStringLiteral("enabled"), _Status.Settings.DDGI },
                    { QStringLiteral("initialized"), _Status.DDGIInitialized },
                    { QStringLiteral("desiredCascadeCount"), _Status.DesiredCascadeCount },
                    { QStringLiteral("actualCascadeCount"), _Status.ActualCascadeCount },
                    { QStringLiteral("gridCount"), QJsonObject{
                        { QStringLiteral("x"), _Status.GridCountX },
                        { QStringLiteral("y"), _Status.GridCountY },
                        { QStringLiteral("z"), _Status.GridCountZ },
                    } },
                    { QStringLiteral("probesPerCascade"), _Status.ProbesPerCascade },
                    { QStringLiteral("totalProbes"), _Status.TotalProbes },
                    { QStringLiteral("raysPerProbe"), _Status.RaysPerProbe },
                    { QStringLiteral("adaptiveMinRays"), _Status.AdaptiveMinRays },
                    { QStringLiteral("adaptiveMaxRays"), _Status.AdaptiveMaxRays },
                    { QStringLiteral("interleavedUpdates"), _Status.InterleavedUpdates },
                    { QStringLiteral("updateRayBudget"), _Status.UpdateRayBudget },
                    { QStringLiteral("updateBudgetEffective"),
                      _Status.UpdateBudgetEffective },
                    { QStringLiteral("effectiveProbeBudget"),
                      _Status.EffectiveProbeBudget },
                    { QStringLiteral("scheduledProbeCount"),
                      _Status.ScheduledProbeCount },
                    { QStringLiteral("scheduledProbeStart"),
                      _Status.ScheduledProbeStart },
                    { QStringLiteral("scheduledCascadeMask"),
                      _Status.ScheduledCascadeMask },
                    { QStringLiteral("probeCompaction"), _Status.ProbeCompaction },
                    { QStringLiteral("probeCompactionEffective"),
                      _Status.ProbeCompactionEffective },
                    { QStringLiteral("activeProbeCount"), _Status.ActiveProbeCount },
                    { QStringLiteral("compactedProbeCapacity"),
                      _Status.CompactedProbeCapacity },
                    { QStringLiteral("selectedRayCount"), _Status.SelectedRayCount },
                    { QStringLiteral("newProbeCount"), _Status.NewProbeCount },
                    { QStringLiteral("regionalProbeCount"), _Status.RegionalProbeCount },
                    { QStringLiteral("followUpProbeCount"), _Status.FollowUpProbeCount },
                    { QStringLiteral("quotaProbeCount"), _Status.QuotaProbeCount },
                    { QStringLiteral("roundRobinProbeCount"),
                      _Status.RoundRobinProbeCount },
                    { QStringLiteral("probeWakeInterval"), _Status.ProbeWakeInterval },
                    { QStringLiteral("lastProbeWakeSerial"),
                      static_cast<double>(_Status.LastProbeWakeSerial) },
                    { QStringLiteral("scheduledCascadeCount"), _Status.ScheduledCascadeCount },
                    { QStringLiteral("lastUpdatedCascadeCount"), _Status.LastUpdatedCascadeCount },
                    { QStringLiteral("updateSerial"), static_cast<double>(_Status.UpdateSerial) },
                    { QStringLiteral("lastForcedUpdateSerial"),
                      static_cast<double>(_Status.LastForcedUpdateSerial) },
                    { QStringLiteral("scheduledFullForced"), _Status.ScheduledFullForced },
                    { QStringLiteral("adaptiveRays"), _Status.AdaptiveRays },
                    { QStringLiteral("adaptiveHysteresis"), _Status.AdaptiveHysteresis },
                    { QStringLiteral("cascades"), Cascades },
                } },
                { QStringLiteral("restirGI"), QJsonObject{
                    { QStringLiteral("halfRes"), _Status.ReSTIRGIHalfRes },
                    { QStringLiteral("halfResEffective"), _Status.ReSTIRGIHalfResEffective },
                    { QStringLiteral("renderWidth"), _Status.ReSTIRGIRenderWidth },
                    { QStringLiteral("renderHeight"), _Status.ReSTIRGIRenderHeight },
                } },
                { QStringLiteral("settings"), SerializeSettings(_Status.Settings) },
            };
        }
    }

    McpBridge::McpBridge(CaptureBridge* _Capture, CameraBookmarksBridge* _Bookmarks,
                         RenderSettingsController* _RenderSettings,
                         QObject* _Parent)
        : QObject(_Parent), Capture(_Capture), Bookmarks(_Bookmarks),
          RenderSettings(_RenderSettings),
          Server(new QLocalServer(this)),
          PipeName(qEnvironmentVariable("SMILE_MCP_PIPE", "SmileEngine-MCP-v1"))
    {
        Server->setSocketOptions(QLocalServer::UserAccessOption);
        connect(Server, &QLocalServer::newConnection, this, &McpBridge::OnNewConnection);
        connect(Capture, &CaptureBridge::Finished, this, &McpBridge::OnCaptureFinished);

        if (!Server->listen(PipeName)) {
            Smile::LogWarning("SmileMCP bridge indisponivel em '" + PipeName.toStdString() +
                              "': " + Server->errorString().toStdString());
            return;
        }
        IsListening = true;
        emit ConnectionsChanged();
        Smile::LogInfo("SmileMCP bridge ativo: " + PipeName.toStdString());
    }

    McpBridge::~McpBridge() {
        if (Server) Server->close();
    }

    void McpBridge::OnSceneLoaded(const QString& _ScenePath, bool _Additive) {
        if (!_Additive) ScenePath = QFileInfo(_ScenePath).absoluteFilePath();
    }

    void McpBridge::OnNewConnection() {
        while (QLocalSocket* Socket = Server->nextPendingConnection()) {
            Buffers.insert(Socket, {});
            connect(Socket, &QLocalSocket::readyRead, this, &McpBridge::OnSocketReadyRead);
            connect(Socket, &QLocalSocket::disconnected, this, &McpBridge::OnSocketDisconnected);
        }
        emit ConnectionsChanged();
    }

    void McpBridge::OnSocketReadyRead() {
        auto* Socket = qobject_cast<QLocalSocket*>(sender());
        if (!Socket) return;

        QByteArray& Buffer = Buffers[Socket];
        Buffer += Socket->readAll();
        if (Buffer.size() > kMaxRequestBytes) {
            Reply(Socket, {}, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("request excede 64 KiB") } });
            return;
        }

        qsizetype Newline = -1;
        while ((Newline = Buffer.indexOf('\n')) >= 0) {
            const QByteArray Line = Buffer.left(Newline).trimmed();
            Buffer.remove(0, Newline + 1);
            if (!Line.isEmpty()) HandleRequest(Socket, Line);
            if (Socket == ActiveCaptureSocket) break;
        }
    }

    void McpBridge::OnSocketDisconnected() {
        auto* Socket = qobject_cast<QLocalSocket*>(sender());
        if (!Socket) return;
        Buffers.remove(Socket);
        if (Socket == ActiveCaptureSocket) ActiveCaptureSocket.clear();
        Socket->deleteLater();
        emit ConnectionsChanged();
    }

    void McpBridge::HandleRequest(QLocalSocket* _Socket, const QByteArray& _Line) {
        QJsonParseError ParseError{};
        const QJsonDocument Document = QJsonDocument::fromJson(_Line, &ParseError);
        if (ParseError.error != QJsonParseError::NoError || !Document.isObject()) {
            Reply(_Socket, {}, false,
                  QJsonObject{ { QStringLiteral("error"), QStringLiteral("JSON invalido") } });
            return;
        }

        const QJsonObject Request = Document.object();
        const QString Id = Request.value(QStringLiteral("id")).toString();
        if (Id.isEmpty() || Id.size() > 80) {
            Reply(_Socket, {}, false,
                  QJsonObject{ { QStringLiteral("error"), QStringLiteral("id invalido") } });
            return;
        }
        if (Request.value(QStringLiteral("version")).toInt(0) != kProtocolVersion) {
            Reply(_Socket, Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("versao de protocolo incompativel") } });
            return;
        }

        const QString Command = Request.value(QStringLiteral("command")).toString();
        if (Command == QStringLiteral("status")) {
            // O status MCP pode aguardar o lock; prontidão não deve refletir contenção momentânea.
            const bool Ready = RenderSettings ? RenderSettings->Ready()
                                              : Capture && Capture->Available();
            QJsonObject Result{
                { QStringLiteral("protocolVersion"), kProtocolVersion },
                { QStringLiteral("pid"), static_cast<qint64>(QCoreApplication::applicationPid()) },
                { QStringLiteral("executablePath"), QCoreApplication::applicationFilePath() },
                { QStringLiteral("buildCommit"), QString::fromUtf8(SMILE_BUILD_COMMIT) },
                { QStringLiteral("engineVersion"), QString::fromUtf8(SMILE_VERSION_STRING) },
                { QStringLiteral("ready"), Ready },
                { QStringLiteral("captureBusy"), Capture && Capture->Busy() },
                { QStringLiteral("scenePath"), ScenePath },
            };
            Reply(_Socket, Id, true, QJsonObject{ { QStringLiteral("result"), Result } });
            return;
        }
        if (Command == QStringLiteral("capture_frame")) {
            const QJsonValue Arguments = Request.value(QStringLiteral("arguments"));
            if (!Arguments.isObject()) {
                Reply(_Socket, Id, false,
                      QJsonObject{ { QStringLiteral("error"),
                                    QStringLiteral("arguments precisa ser objeto") } });
                return;
            }
            HandleCapture(_Socket, Id, Arguments.toObject());
            return;
        }
        if (Command == QStringLiteral("profile_configure")) {
            const QJsonValue Arguments = Request.value(QStringLiteral("arguments"));
            if (!Arguments.isObject()) {
                Reply(_Socket, Id, false,
                      QJsonObject{ { QStringLiteral("error"),
                                    QStringLiteral("arguments precisa ser objeto") } });
                return;
            }
            HandleProfileConfigure(_Socket, Id, Arguments.toObject());
            return;
        }
        if (Command == QStringLiteral("profile_snapshot")) {
            HandleProfileSnapshot(_Socket, Id);
            return;
        }
        if (Command == QStringLiteral("camera_get")) {
            HandleCameraGet(_Socket, Id);
            return;
        }
        if (Command == QStringLiteral("camera_set")) {
            const QJsonValue Arguments = Request.value(QStringLiteral("arguments"));
            if (!Arguments.isObject()) {
                Reply(_Socket, Id, false,
                      QJsonObject{ { QStringLiteral("error"),
                                    QStringLiteral("arguments precisa ser objeto") } });
                return;
            }
            HandleCameraSet(_Socket, Id, Arguments.toObject());
            return;
        }
        if (Command == QStringLiteral("scene_objects")) {
            const QJsonValue Arguments = Request.value(QStringLiteral("arguments"));
            HandleSceneObjects(_Socket, Id, Arguments.isObject()
                ? Arguments.toObject() : QJsonObject{});
            return;
        }
        if (Command == QStringLiteral("scene_object_set_position")) {
            const QJsonValue Arguments = Request.value(QStringLiteral("arguments"));
            if (!Arguments.isObject()) {
                Reply(_Socket, Id, false,
                      QJsonObject{ { QStringLiteral("error"),
                                    QStringLiteral("arguments precisa ser objeto") } });
                return;
            }
            HandleSceneObjectSetPosition(_Socket, Id, Arguments.toObject());
            return;
        }
        if (Command == QStringLiteral("gi_status")) {
            HandleGIStatus(_Socket, Id);
            return;
        }
        if (Command == QStringLiteral("gi_configure")) {
            const QJsonValue Arguments = Request.value(QStringLiteral("arguments"));
            if (!Arguments.isObject()) {
                Reply(_Socket, Id, false,
                      QJsonObject{ { QStringLiteral("error"),
                                    QStringLiteral("arguments precisa ser objeto") } });
                return;
            }
            HandleGIConfigure(_Socket, Id, Arguments.toObject());
            return;
        }
        if (Command == QStringLiteral("volfog_status")) {
            HandleVolFogStatus(_Socket, Id);
            return;
        }
        if (Command == QStringLiteral("volfog_configure")) {
            const QJsonValue Arguments = Request.value(QStringLiteral("arguments"));
            if (!Arguments.isObject()) {
                Reply(_Socket, Id, false,
                      QJsonObject{ { QStringLiteral("error"),
                                    QStringLiteral("arguments precisa ser objeto") } });
                return;
            }
            HandleVolFogConfigure(_Socket, Id, Arguments.toObject());
            return;
        }
        if (Command == QStringLiteral("shutdown")) {
            if (Capture && Capture->Busy()) {
                Reply(_Socket, Id, false,
                      QJsonObject{ { QStringLiteral("error"),
                                    QStringLiteral("captura em andamento") } });
                return;
            }
            Reply(_Socket, Id, true,
                  QJsonObject{ { QStringLiteral("result"),
                                QJsonObject{ { QStringLiteral("accepted"), true } } } });
            QTimer::singleShot(0, this, [this]() { emit ShutdownRequested(); });
            return;
        }

        Reply(_Socket, Id, false,
              QJsonObject{ { QStringLiteral("error"),
                            QStringLiteral("comando desconhecido: %1").arg(Command) } });
    }

    void McpBridge::HandleProfileConfigure(QLocalSocket* _Socket, const QString& _Id,
                                           const QJsonObject& _Arguments) {
        if (!RenderSettings) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("controlador de render indisponivel") } });
            return;
        }

        const QString Preset = _Arguments.value(QStringLiteral("preset"))
                                   .toString(QStringLiteral("gameplay_rr"));
        if (Preset != QStringLiteral("gameplay_rr") &&
            Preset != QStringLiteral("controlled_native") &&
            Preset != QStringLiteral("controlled_nrd")) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("preset de perfil invalido") } });
            return;
        }

        int Slot = -1;
        if (!ReadInteger(_Arguments, "bookmarkSlot", -1, -1, 3, Slot)) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("bookmarkSlot invalido") } });
            return;
        }
        // Valide tudo antes de Restore: ele move a câmera, e uma falha posterior deixaria efeito
        // parcial. O teto de candidatos também evita dispatches acidentalmente longos.
        FProfileOverrides Overrides;
        if (!ReadOptionalNumberHalfOpen(_Arguments, "timeOfDayHours", 0.0, 24.0,
                                        Overrides.TimeOfDayHours)) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("timeOfDayHours precisa estar em [0, 24)") } });
            return;
        }
        if (!ReadOptionalNumberClosed(_Arguments, "rainAmount", 0.0, 1.0,
                                      Overrides.RainAmount)) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("rainAmount precisa estar em [0, 1]") } });
            return;
        }

        const bool KnobsOk =
            ReadOptionalInteger(_Arguments, "upscalerQuality", 0, 4,
                                Overrides.UpscalerQuality) &&
            ReadOptionalInteger(_Arguments, "diAnalyticCandidates", 1, 64,
                                Overrides.DIAnalyticCandidates) &&
            // Zero e valido no de mesh: e "nenhuma proposta de triangulo", que nao e o mesmo que
            // tirar o pool (para isso existe o meshLightsInPool).
            ReadOptionalInteger(_Arguments, "diMeshCandidates", 0, 64,
                                Overrides.DIMeshCandidates) &&
            ReadOptionalBool(_Arguments, "meshLightsInPool", Overrides.DIMeshLightsInPool) &&
            ReadOptionalBool(_Arguments, "diInitialVisibility", Overrides.DIInitialVisibility) &&
            ReadOptionalBool(_Arguments, "diBrdfRatio", Overrides.DIBrdfRatio) &&
            ReadOptionalBool(_Arguments, "meshCompactSupport", Overrides.DIMeshCompactSupport) &&
            ReadOptionalBool(_Arguments, "bindlessMaterials", Overrides.BindlessMaterials) &&
            ReadOptionalBool(_Arguments, "bindlessTransforms", Overrides.BindlessTransforms) &&
            ReadOptionalBool(_Arguments, "gpuIndirectMainView",
                             Overrides.GpuIndirectMainView) &&
            ReadOptionalBool(_Arguments, "gpuCulling", Overrides.GpuCulling) &&
            ReadOptionalBool(_Arguments, "gpuIndirectSun", Overrides.GpuIndirectSun) &&
            ReadOptionalBool(_Arguments, "gpuIndirectLocal", Overrides.GpuIndirectLocal) &&
            ReadOptionalBool(_Arguments, "gpuShadowSourceSharing", Overrides.GpuShadowSourceSharing) &&
            ReadOptionalBool(_Arguments, "restirDI", Overrides.ReSTIRDI) &&
            ReadOptionalBool(_Arguments, "frustumCulling", Overrides.FrustumCulling) &&
            ReadOptionalBool(_Arguments, "occlusionCulling", Overrides.OcclusionCulling) &&
            ReadOptionalBool(_Arguments, "derivedTemporalTransforms",
                             Overrides.DerivedTemporalTransforms) &&
            ReadOptionalBool(_Arguments, "sunShadows", Overrides.SunShadows) &&
            ReadOptionalBool(_Arguments, "shadowCascadeCache", Overrides.ShadowCascadeCache) &&
            ReadOptionalBool(_Arguments, "backgroundThrottle",
                             Overrides.BackgroundThrottleEnabled);
        if (!KnobsOk) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("override de perfil invalido") } });
            return;
        }

        if (Slot >= 0 && (!Bookmarks || !Bookmarks->Restore(Slot))) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("bookmark solicitado nao existe") } });
            return;
        }

        const EProfilePreset ProfilePreset = Preset == QStringLiteral("gameplay_rr")
            ? EProfilePreset::GameplayRR
            : (Preset == QStringLiteral("controlled_nrd")
                ? EProfilePreset::ControlledNrd : EProfilePreset::ControlledNative);
        QString Error;
        const auto Applied = RenderSettings->ApplyProfilePreset(ProfilePreset, Error, Overrides);
        if (!Applied) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"), Error } });
            return;
        }

        Reply(_Socket, _Id, true,
              QJsonObject{ { QStringLiteral("result"), QJsonObject{
                  { QStringLiteral("preset"), Applied->Preset },
                  { QStringLiteral("bookmarkSlot"), Slot },
                  { QStringLiteral("timeOfDayHours"), Applied->TimeOfDayHours },
                  { QStringLiteral("backgroundThrottle"),
                    Applied->BackgroundThrottleEnabled },
                  { QStringLiteral("settings"), SerializeSettings(Applied->Settings) },
              } } });
    }

    void McpBridge::HandleProfileSnapshot(QLocalSocket* _Socket, const QString& _Id) {
        if (!RenderSettings) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("controlador de render indisponivel") } });
            return;
        }
        QString Error;
        const auto Snapshot = RenderSettings->ProfileSnapshot(Error);
        if (!Snapshot) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"), Error } });
            return;
        }
        Reply(_Socket, _Id, true,
              QJsonObject{ { QStringLiteral("result"),
                            SerializeProfileSnapshot(*Snapshot) } });
    }

    void McpBridge::HandleCameraGet(QLocalSocket* _Socket, const QString& _Id) {
        if (!RenderSettings) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("controlador de render indisponivel") } });
            return;
        }
        QString Error;
        const auto Pose = RenderSettings->CameraSnapshot(Error);
        if (!Pose) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"), Error } });
            return;
        }
        Reply(_Socket, _Id, true,
              QJsonObject{ { QStringLiteral("result"), SerializeCamera(*Pose) } });
    }

    void McpBridge::HandleCameraSet(QLocalSocket* _Socket, const QString& _Id,
                                    const QJsonObject& _Arguments) {
        if (!RenderSettings) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("controlador de render indisponivel") } });
            return;
        }

        FCameraPoseSnapshot Pose;
        const bool Valid =
            ReadNumberClosed(_Arguments, "x", -1'000'000.0, 1'000'000.0, Pose.X) &&
            ReadNumberClosed(_Arguments, "y", -1'000'000.0, 1'000'000.0, Pose.Y) &&
            ReadNumberClosed(_Arguments, "z", -1'000'000.0, 1'000'000.0, Pose.Z) &&
            ReadNumberClosed(_Arguments, "pitchDegrees", -89.9, 89.9, Pose.PitchDeg) &&
            ReadNumberClosed(_Arguments, "yawDegrees", -36'000.0, 36'000.0, Pose.YawDeg);
        const QJsonValue CameraCutValue =
            _Arguments.value(QStringLiteral("cameraCut"));
        const bool CameraCutValid =
            CameraCutValue.isUndefined() || CameraCutValue.isBool();
        if (!Valid || !CameraCutValid) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("pose de camera invalida") } });
            return;
        }
        const bool CameraCut = CameraCutValue.toBool(true);

        QString Error;
        const auto Applied = RenderSettings->SetCameraPose(Pose, CameraCut, Error);
        if (!Applied) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"), Error } });
            return;
        }
        Reply(_Socket, _Id, true,
              QJsonObject{ { QStringLiteral("result"), SerializeCamera(*Applied) } });
    }

    void McpBridge::HandleSceneObjects(QLocalSocket* _Socket, const QString& _Id,
                                       const QJsonObject& _Arguments) {
        if (!RenderSettings) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("controlador de render indisponivel") } });
            return;
        }
        const QJsonValue NameValue = _Arguments.value(QStringLiteral("nameContains"));
        if (!NameValue.isUndefined() && !NameValue.isString()) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("nameContains precisa ser string") } });
            return;
        }
        int Limit = 100;
        if (!ReadInteger(_Arguments, "limit", 100, 1, 500, Limit)) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("limit invalido") } });
            return;
        }
        QString Error;
        const auto Objects = RenderSettings->SceneObjects(NameValue.toString(), Limit, Error);
        if (!Error.isEmpty()) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"), Error } });
            return;
        }
        QJsonArray Serialized;
        for (const auto& Object : Objects) Serialized.append(SerializeSceneObject(Object));
        Reply(_Socket, _Id, true,
              QJsonObject{ { QStringLiteral("result"), QJsonObject{
                  { QStringLiteral("objects"), Serialized },
                  { QStringLiteral("count"), Serialized.size() },
              } } });
    }

    void McpBridge::HandleSceneObjectSetPosition(
        QLocalSocket* _Socket, const QString& _Id, const QJsonObject& _Arguments) {
        if (!RenderSettings) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("controlador de render indisponivel") } });
            return;
        }
        int Index = -1;
        double X = 0.0, Y = 0.0, Z = 0.0;
        const bool Valid =
            ReadInteger(_Arguments, "index", -1, 0, 10'000'000, Index) &&
            ReadNumberClosed(_Arguments, "x", -1'000'000.0, 1'000'000.0, X) &&
            ReadNumberClosed(_Arguments, "y", -1'000'000.0, 1'000'000.0, Y) &&
            ReadNumberClosed(_Arguments, "z", -1'000'000.0, 1'000'000.0, Z);
        if (!Valid) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("indice ou posicao do objeto invalida") } });
            return;
        }
        QString Error;
        const auto Object = RenderSettings->SetSceneObjectPosition(Index, X, Y, Z, Error);
        if (!Object) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"), Error } });
            return;
        }
        Reply(_Socket, _Id, true,
              QJsonObject{ { QStringLiteral("result"), SerializeSceneObject(*Object) } });
    }

    void McpBridge::HandleGIStatus(QLocalSocket* _Socket, const QString& _Id) {
        if (!RenderSettings) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("controlador de render indisponivel") } });
            return;
        }
        QString Error;
        const auto Status = RenderSettings->GIStatus(Error);
        if (!Status) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"), Error } });
            return;
        }
        Reply(_Socket, _Id, true,
              QJsonObject{ { QStringLiteral("result"), SerializeGIStatus(*Status) } });
    }

    void McpBridge::HandleGIConfigure(QLocalSocket* _Socket, const QString& _Id,
                                      const QJsonObject& _Arguments) {
        if (!RenderSettings) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("controlador de render indisponivel") } });
            return;
        }

        FGIOverrides Overrides;
        const bool Valid =
            ReadOptionalBool(_Arguments, "ddgiEnabled", Overrides.DDGIEnabled) &&
            ReadOptionalIndirectPrimary(_Arguments, "indirectPrimary",
                                        Overrides.IndirectPrimary) &&
            ReadOptionalIndirectFallback(_Arguments, "indirectFallback",
                                         Overrides.IndirectFallback) &&
            ReadOptionalInteger(_Arguments, "cascadeCount", 1,
                                static_cast<int>(Smile::FDDGI::kMaxCascades),
                                Overrides.CascadeCount) &&
            ReadOptionalBool(_Arguments, "interleavedUpdates", Overrides.InterleavedUpdates) &&
            ReadOptionalInteger(_Arguments, "updateRayBudget", 0, 100000000,
                                Overrides.UpdateRayBudget) &&
            ReadOptionalBool(_Arguments, "probeCompaction", Overrides.ProbeCompaction) &&
            ReadOptionalBool(_Arguments, "halfRes", Overrides.HalfRes) &&
            ReadOptionalBool(_Arguments, "adaptiveRays", Overrides.AdaptiveRays) &&
            ReadOptionalBool(_Arguments, "adaptiveHysteresis",
                             Overrides.AdaptiveHysteresis) &&
            ReadOptionalBool(_Arguments, "omm2State", Overrides.Omm2State);
        if (!Valid) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("configuracao de GI invalida") } });
            return;
        }

        QString Error;
        const auto Applied = RenderSettings->ApplyGIOverrides(Overrides, Error);
        if (!Applied) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"), Error } });
            return;
        }
        Reply(_Socket, _Id, true,
              QJsonObject{ { QStringLiteral("result"), SerializeGIStatus(*Applied) } });
    }

    void McpBridge::HandleVolFogStatus(QLocalSocket* _Socket, const QString& _Id) {
        if (!RenderSettings) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("controlador de render indisponivel") } });
            return;
        }
        QString Error;
        const auto Status = RenderSettings->VolFogStatus(Error);
        if (!Status) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"), Error } });
            return;
        }
        Reply(_Socket, _Id, true,
              QJsonObject{ { QStringLiteral("result"), SerializeVolFogStatus(*Status) } });
    }

    void McpBridge::HandleVolFogConfigure(QLocalSocket* _Socket, const QString& _Id,
                                          const QJsonObject& _Arguments) {
        if (!RenderSettings) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("controlador de render indisponivel") } });
            return;
        }
        FVolFogOverrides Overrides;
        const bool Valid = ReadOptionalBool(_Arguments, "temporal", Overrides.Temporal);
        if (!Valid) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("configuracao de volumetric fog invalida") } });
            return;
        }
        QString Error;
        const auto Applied = RenderSettings->ApplyVolFogOverrides(Overrides, Error);
        if (!Applied) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"), Error } });
            return;
        }
        Reply(_Socket, _Id, true,
              QJsonObject{ { QStringLiteral("result"), SerializeVolFogStatus(*Applied) } });
    }

    void McpBridge::HandleCapture(QLocalSocket* _Socket, const QString& _Id,
                                  const QJsonObject& _Arguments) {
        const bool Ready = RenderSettings ? RenderSettings->Ready()
                                          : Capture && Capture->Available();
        if (!Capture || !Ready) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("renderer ainda nao esta pronto") } });
            return;
        }
        if (Capture->Busy()) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("ja existe uma captura em andamento") } });
            return;
        }

        int Slot = -1;
        int Warmup = 128;
        if (!ReadInteger(_Arguments, "bookmarkSlot", -1, -1, 3, Slot) ||
            !ReadInteger(_Arguments, "warmupFrames", 128, 0, 512, Warmup)) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("bookmarkSlot ou warmupFrames invalido") } });
            return;
        }

        const QString Preset = _Arguments.value(QStringLiteral("preset"))
                                   .toString(QStringLiteral("scientific"));
        if (Preset != QStringLiteral("scientific") && Preset != QStringLiteral("gameplay")) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"), QStringLiteral("preset invalido") } });
            return;
        }
        const bool ResetHistory = _Arguments.value(QStringLiteral("resetHistory")).toBool(true);
        if (!ResetHistory && (Preset != QStringLiteral("gameplay") || Slot >= 0)) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("captura sem reset exige gameplay e camera livre") } });
            return;
        }

        double PinHours = -1.0;
        const bool PinTime = _Arguments.value(QStringLiteral("pinTimeOfDay")).toBool(true);
        if (PinTime) {
            const QJsonValue TimeValue = _Arguments.value(QStringLiteral("timeOfDayHours"));
            if (TimeValue.isUndefined()) {
                PinHours = Capture->CurrentTimeOfDayHours();
            } else if (!TimeValue.isDouble() || !std::isfinite(TimeValue.toDouble()) ||
                       TimeValue.toDouble() < 0.0 || TimeValue.toDouble() >= 24.0) {
                Reply(_Socket, _Id, false,
                      QJsonObject{ { QStringLiteral("error"),
                                    QStringLiteral("timeOfDayHours precisa estar em [0, 24)") } });
                return;
            } else {
                PinHours = TimeValue.toDouble();
            }
        }

        if (Slot >= 0 && (!Bookmarks || !Bookmarks->Restore(Slot))) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("bookmark solicitado nao existe ou nao pode ser restaurado") } });
            return;
        }

        if (!Capture->ShootAdvanced(Slot, Warmup, Preset == QStringLiteral("scientific"),
                                    PinHours, ResetHistory)) {
            Reply(_Socket, _Id, false,
                  QJsonObject{ { QStringLiteral("error"),
                                QStringLiteral("pedido de captura foi recusado") } });
            return;
        }

        ActiveCaptureSocket = _Socket;
        ActiveCaptureId = _Id;
    }

    void McpBridge::OnCaptureFinished(bool _Success, const QString& _PngPath,
                                      const QString& _ManifestPath, const QString& _Error,
                                      int _WarmupFrames) {
        if (ActiveCaptureId.isEmpty()) return; // captura disparada pela UI, nao pelo MCP

        QJsonObject Payload;
        if (_Success) {
            Payload.insert(QStringLiteral("result"), QJsonObject{
                { QStringLiteral("pngPath"), _PngPath },
                { QStringLiteral("manifestPath"), _ManifestPath },
                { QStringLiteral("warmupFrames"), _WarmupFrames },
            });
        } else {
            Payload.insert(QStringLiteral("error"), _Error.isEmpty()
                ? QStringLiteral("captura falhou sem detalhe") : _Error);
        }

        if (ActiveCaptureSocket)
            Reply(ActiveCaptureSocket, ActiveCaptureId, _Success, Payload);
        ActiveCaptureSocket.clear();
        ActiveCaptureId.clear();
    }

    void McpBridge::Reply(QLocalSocket* _Socket, const QString& _Id, bool _Ok,
                          const QJsonObject& _Payload) {
        if (!_Socket || _Socket->state() != QLocalSocket::ConnectedState) return;
        QJsonObject Response = _Payload;
        Response.insert(QStringLiteral("version"), kProtocolVersion);
        Response.insert(QStringLiteral("id"), _Id);
        Response.insert(QStringLiteral("ok"), _Ok);
        _Socket->write(QJsonDocument(Response).toJson(QJsonDocument::Compact));
        _Socket->write("\n");
        _Socket->flush();
        _Socket->disconnectFromServer();
    }
}
