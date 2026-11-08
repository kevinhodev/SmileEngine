#pragma once
#include "Smile/Graphics/Scene/GpuRasterFallback.h"

#include "SmileEditor/Viewport/RenderThread.h"
#include "Smile/Graphics/GI/IndirectPolicy.h"

#include <QObject>
#include <QString>
#include <QVector>

#include <optional>

namespace Smile { class Renderer; struct FRenderable; }

namespace SmileEditor {
    class ViewportWidget;

    enum class EProfilePreset {
        GameplayRR,
        ControlledNative,
        ControlledNrd,
    };

    struct FProfileTimingSnapshot {
        QString Name;
        QString Queue;
        int     Depth           = 0;
        double  Milliseconds    = 0.0;
        double  RawMilliseconds = 0.0;
    };

    struct FVideoMemorySnapshot {
        bool    Valid              = false;
        quint64 LocalUsageBytes    = 0;
        quint64 LocalBudgetBytes   = 0;
        quint64 NonLocalUsageBytes = 0;
    };

    // Estado relido depois de uma mutacao. Pedido e efetivo ficam juntos para nenhum adaptador
    // publicar "SHaRC" quando o frame degradou para DDGI/Off por capacidade.
    struct FRenderSettingsSnapshot {
        bool   DDGI                  = false;
        bool   ReSTIRGI              = false;
        bool   ReSTIRDI              = false;
        bool   RadianceCache         = false;
        bool   CacheQuery            = false;
        bool   CacheStats            = false;
        bool   CacheStatsDetail      = false;
        bool   CacheStatsSource      = false;
        bool   Reflections           = false;
        bool   GTAO                  = false;
        int    IndirectPrimaryRequested  = 0;
        int    IndirectPrimaryEffective  = 0;
        int    IndirectFallbackRequested = 0;
        int    IndirectFallbackEffective = 0;
        int    Denoiser              = 0;
        int    Upscaler              = 0;
        int    UpscalerQuality       = 0;
        double RenderScale           = 1.0;
        double TimeOfDayHours        = 0.0;
        bool   TimeOfDayRunning      = false;
        // Fase 3: pedido efetivo e capacidade ficam no readback para o A/B nao inferir que o
        // device aceitou bindless apenas porque o comando nao retornou erro.
        bool   BindlessMaterials          = false;
        bool   BindlessMaterialsAvailable = false;
        // Fase 4. `Available` e falso quando falta capability, PSO ou o eixo de material — o
        // acoplamento e deliberado, ver FPipelineState::BindlessTransformsReady.
        bool   BindlessTransforms          = false;
        bool   BindlessTransformsAvailable = false;
        bool   GpuIndirectMainView          = false;
        bool   GpuCulling                   = false;
        bool   GpuIndirectSun               = false;
        bool   GpuIndirectLocal             = false;
        bool   GpuShadowSourceSharing       = true;
        bool   FrustumCulling               = true;
        bool   OcclusionCulling             = true;
        bool   GpuIndirectMainViewAvailable = false;
        bool   DerivedTemporalTransforms          = false;
        bool   DerivedTemporalTransformsAvailable = false;
        // PRE-REQUISITOS da leitura dos contadores de sombra. Com o cache das cascatas ligado,
        // `sunShadows.draws == 0` e ambiguo entre "nao desenhou" e "reusou o mapa" — os dois sao
        // estados legitimos e o contador nao os separa. Sem declarar os dois, um A/B de sombra
        // nao prova nada.
        bool   SunShadows         = false;
        bool   ShadowCascadeCache = false;
        // Knobs da matriz da Fase 0 do MESH-LIGHTS-PLAN.md. Entram no READBACK, e nao so na
        // aplicacao: quem roda o sweep precisa confirmar o degrau que de fato ficou, sem inferir
        // do que pediu. Mesmo contrato do resto deste struct.
        int    DIAnalyticCandidates  = 0;
        int    DIMeshCandidates      = 0;
        bool   DIMeshLightsInPool    = false;
        bool   DIInitialVisibility   = false;
        bool   DIBrdfRatio           = false;
        bool   DIMeshCompactSupport  = false;
    };

    // Sobrescritas OPCIONAIS do profile_configure. Os knobs de amostragem ausentes preservam o
    // valor corrente — um default neles reescreveria o eixo que nao esta em teste. A hora e a
    // excecao deliberada: ausente preserva o baseline historico e deterministico de 10:00;
    // presente permite que a mesma regua rode de noite sem uma mutacao manual posterior.
    //
    // Nao viraram comando MCP proprio de proposito: o regime deterministico ja e responsabilidade
    // do profile_configure, e um segundo comando abriria a possibilidade de configurar knob sem
    // fixar preset/TOD — exatamente a captura sem regime declarado que o protocolo proibe.
    struct FProfileOverrides {
        std::optional<double> TimeOfDayHours;
        std::optional<double> RainAmount;
        // 0=DLAA, 1=Quality, 2=Balanced, 3=Performance, 4=Ultra Performance.
        std::optional<int>  UpscalerQuality;
        std::optional<int>  DIAnalyticCandidates;
        std::optional<int>  DIMeshCandidates;
        std::optional<bool> DIMeshLightsInPool;
        std::optional<bool> DIInitialVisibility;
        std::optional<bool> DIBrdfRatio;
        std::optional<bool> DIMeshCompactSupport;
        std::optional<bool> BindlessMaterials;
        std::optional<bool> BindlessTransforms;
        std::optional<bool> GpuIndirectMainView;
        std::optional<bool> GpuCulling;
        std::optional<bool> GpuIndirectSun;
        std::optional<bool> GpuIndirectLocal;
        std::optional<bool> GpuShadowSourceSharing;
        std::optional<bool> ReSTIRDI;
        std::optional<bool> FrustumCulling;
        std::optional<bool> OcclusionCulling;
        std::optional<bool> DerivedTemporalTransforms;
        std::optional<bool> SunShadows;
        std::optional<bool> ShadowCascadeCache;
        // Ausente tambem desliga: um regime chamado "deterministico" nao pode depender de qual
        // janela recebeu o foco enquanto o agente coleta as amostras.
        std::optional<bool> BackgroundThrottleEnabled;
    };

    // Telemetria de CPU do ultimo frame FECHADO. Espelha Smile::FCpuFrameStats em tipos do Qt,
    // sem formatacao: o MCP serializa numeros crus e quem formata e o QML. Ler texto da UI aqui
    // perderia precisao e criaria duas fontes de verdade.
    struct FCpuSubmitPassSnapshot {
        QString Key;            // chave estavel em ingles (Smile::SubmitPassKey)
        quint32 Considered     = 0;
        quint32 Draws          = 0;
        quint32 MaterialBinds  = 0;
        quint32 MeshBinds      = 0;
        quint32 SkippedInvalid = 0;
        // Fase 3. `BindlessDraws` e `MaterialFallbackDraws` contam apenas draws que consomem
        // material; `Draws` inclui ainda o terceiro estado, sem material. Por isso nenhum dos
        // dois se deriva por subtracao. `MaterialRowMisses` TEM de ser zero: material fora da
        // tabela desenha como o cinza da linha 0 sem erro nenhum.
        quint32 BindlessDraws         = 0;
        quint32 MaterialFallbackDraws = 0;
        quint32 MaterialRowSets   = 0;
        quint32 MaterialRowMisses = 0;
        // Fase 4, e as duas provam coisas DIFERENTES do gate. `TransformBinds` diz que nenhum
        // draw deste passe amarrou o CBV antigo; `objectConstantBytes`, la em cima, diz que o
        // buffer deixou de ser ESCRITO. Um passe migrado com TransformBinds zero convive com
        // objectConstantBytes alto enquanto outro passe nao migrar, e a alocacao so cai quando
        // todos migrarem. Uma nao substitui a outra.
        quint32 TransformBinds    = 0;
        quint32 TransformSlotSets = 0;
        quint32 IndirectCalls     = 0;
    };

    struct FCpuProfileSnapshot {
        Smile::FGpuRasterFallbackStats RasterFallbackMain, RasterFallbackShadows;
        Smile::u64 RasterFallbackScratchReservedBytes = 0;
        std::array<std::array<Smile::u64, 16>, 3> IndirectChainRefusals{};
        // Frame que ESTES numeros descrevem. Difere do FrameIndex geral, que ja avancou quando
        // o snapshot e lido — sem isso uma automacao correlacionaria CPU e GPU de frames
        // diferentes sem perceber.
        quint64 SourceFrameIndex = 0;

        double BuildDrawListsMs = 0.0;
        double CullSortMs       = 0.0;
        double BatchSortMs      = 0.0;
        double ShadowListsMs    = 0.0;
        double SubmitMs         = 0.0;

        quint32 Renderables   = 0;
        quint32 DrawItems     = 0;
        quint32 VisibleItems  = 0;
        quint32 OccludedItems = 0;
        quint32 Materials     = 0;
        quint32 Meshes        = 0;
        quint64 ObjectConstantBytes = 0;
        // Prova de MEMORIA, distinta da de escrita acima. Ver CpuFrameStats.h.
        quint64 ObjectConstantBytesReserved = 0;

        quint32 SrvHeapUsed      = 0;
        quint32 SrvHeapHighWater = 0;
        quint32 SrvHeapCapacity  = 0;
        quint32 SrvHeapRetired   = 0;
        quint32 SrvHeapOverflows = 0;

        // Pool de residencia GPU. Ver o comentario em FCpuFrameStats: o modo de falha e
        // crescimento silencioso, e por isso ele tem de CHEGAR a um consumidor.
        quint32 GpuSlotsCapacity  = 0;
        quint32 GpuSlotsLive      = 0;
        quint32 GpuSlotsRetired   = 0;
        quint32 GpuSlotsExhausted = 0;

        // Tabela canonica de materiais (Fase 2). Ver o comentario em FCpuFrameStats: o numero do
        // gate e o sujo por frame, que tem de ser zero fora de uma edicao de material.
        quint64 MaterialTableBytes        = 0;
        quint32 MaterialTableRows         = 0;
        quint32 MaterialRowsDirty         = 0;
        quint32 MaterialCopyRegions       = 0;
        quint64 MaterialRowsUploadedTotal = 0;
        quint64 MaterialStagingBytes      = 0;
        quint64 MeshTableBytes            = 0;
        quint64 MeshStagingBytes          = 0;
        quint32 MeshTableRows             = 0;
        quint64 InstanceTableBytes         = 0;
        quint64 InstanceStagingBytes       = 0;
        quint32 InstanceTableRows          = 0;
        quint32 InstanceRowsDirty          = 0;
        quint64 InstanceBytesDirty         = 0;
        quint32 InstanceCopyRegions        = 0;
        quint32 InstanceRowsScanned        = 0;
        quint64 InstanceBytesUploadedTotal = 0;

        bool    GpuIndirectMainViewActive = false;
        quint64 GpuIndirectChainsRecorded = 0;
        quint32 GpuIndirectLastReason     = 0;
        quint32 GpuIndirectLastDetail     = 0;
        quint32 GpuIndirectOutputs        = 0;
        quint32 GpuIndirectCommands       = 0;
        bool    GpuIndirectCountersValid  = false;
        quint32 GpuIndirectStatus         = 0;
        quint32 GpuIndirectGpuReason      = 0;
        quint32 GpuIndirectGpuCommands    = 0;
        quint32 GpuFrustumRejected        = 0;
        quint32 GpuOcclusionRejected      = 0;
        quint64 GpuIndirectResidentBytes  = 0;
        quint64 GpuIndirectStagingBytes   = 0;
        quint64 GpuIndirectUploadBytes    = 0;
        quint64 GpuIndirectReadbackBytes  = 0;
        bool GpuSunActive = false;
        quint64 GpuSunChains = 0;
        quint32 GpuSunLastReason = 0, GpuSunValidViews = 0, GpuSunReason = 0, SunRefreshMask = 0;
        quint64 GpuSunResident = 0, GpuSunStaging = 0, GpuSunUpload = 0, GpuSunReadback = 0;
        quint32 GpuSunCpuListItems = 0, GpuSunFullListBuilds = 0, GpuSunFullListItems = 0;
        quint32 GpuSunStaticCandidates = 0, GpuSunDynamicCandidates = 0;
        bool GpuLocalActive = false;
        quint64 GpuLocalChains = 0;
        quint64 GpuLocalSourceExpansions = 0, GpuLocalSourceImports = 0;
        quint32 GpuLocalLastReason = 0, GpuLocalValidViews = 0, GpuLocalReason = 0;
        quint32 GpuLocalViews = 0, LocalSpotJobs = 0, LocalCubeJobs = 0;
        quint32 GpuLocalCpuListItems = 0, GpuLocalFullListBuilds = 0, GpuLocalFullListItems = 0, GpuLocalCandidates = 0;
        quint64 GpuLocalResident = 0, GpuLocalStaging = 0, GpuLocalUpload = 0, GpuLocalReadback = 0;

        QVector<FCpuSubmitPassSnapshot> Passes;
    };

    struct FProfileSnapshot {
        quint64 FrameIndex = 0;
        double  CpuFps     = 0.0;
        int     OutputWidth  = 0;
        int     OutputHeight = 0;
        int     RenderWidth  = 0;
        int     RenderHeight = 0;
        QString Gpu;
        QVector<FProfileTimingSnapshot> Direct;
        QVector<FProfileTimingSnapshot> AsyncCompute;
        FVideoMemorySnapshot            Vram;
        FRenderSettingsSnapshot         Settings;
        FCpuProfileSnapshot             Cpu;
        // Uma identidade POR FILA. Direct e async compute tem rings e ResultsFrameIndex
        // proprios, e a async pode ficar suspensa por frames — um indice unico atribuiria os
        // timings dela ao frame errado. Ambos ficam ATRASADOS em relacao a FrameIndex e a
        // Cpu.SourceFrameIndex, porque o slot so e legivel depois do fence.
        quint64                         DirectGpuSourceFrameIndex = 0;
        // Ausente quando a fila nao produziu resultado neste snapshot.
        std::optional<quint64>          AsyncComputeSourceFrameIndex;
    };

    struct FProfileConfiguration {
        QString Preset;
        double  TimeOfDayHours = 0.0;
        bool    BackgroundThrottleEnabled = false;
        FRenderSettingsSnapshot Settings;
    };

    struct FCameraPoseSnapshot {
        double X        = 0.0;
        double Y        = 0.0;
        double Z        = 0.0;
        double PitchDeg = 0.0;
        double YawDeg   = 0.0;
    };

    struct FSceneObjectSnapshot {
        int     Index = -1;
        quint64 Id = 0;
        QString Name;
        bool    Visible = false;
        bool    Dynamic = false;
        double  X = 0.0, Y = 0.0, Z = 0.0;
        double  BoundsMinX = 0.0, BoundsMinY = 0.0, BoundsMinZ = 0.0;
        double  BoundsMaxX = 0.0, BoundsMaxY = 0.0, BoundsMaxZ = 0.0;
    };

    // Campos opcionais para o comando incremental de GI. Diferente de profile_configure, este
    // comando nao estabelece um regime inteiro: ele muda somente os eixos declarados, o que o
    // torna apropriado para a matriz de politica e para provocar a invalidacao durante captura.
    struct FGIOverrides {
        std::optional<bool> DDGIEnabled;
        std::optional<Smile::EIndirectPrimary>  IndirectPrimary;
        std::optional<Smile::EIndirectFallback> IndirectFallback;
        std::optional<int>  CascadeCount;
        std::optional<bool> InterleavedUpdates;
        std::optional<int>  UpdateRayBudget;
        std::optional<bool> ProbeCompaction;
        std::optional<bool> HalfRes;
        std::optional<bool> AdaptiveRays;
        std::optional<bool> AdaptiveHysteresis;
        // OMM 2-state nos raios de GI. E um PEDIDO: o status devolve se esta valendo.
        std::optional<bool> Omm2State;
    };

    struct FVolFogOverrides {
        std::optional<bool> Temporal;
    };

    struct FVolFogStatusSnapshot {
        bool   Enabled         = false;
        bool   Temporal        = false;
        double MaxDistance     = 0.0;
        double PhaseG          = 0.0;
        double LightsIntensity = 0.0;
    };

    struct FDDGICascadeSnapshot {
        int    Index = 0;
        double GridMinX = 0.0;
        double GridMinY = 0.0;
        double GridMinZ = 0.0;
        double Spacing  = 0.0;
        int    ScrollX  = 0;
        int    ScrollY  = 0;
        int    ScrollZ  = 0;
        int    UpdateAge = 0;
    };

    struct FGIStatusSnapshot {
        quint64 FrameIndex = 0;
        FRenderSettingsSnapshot Settings;
        // Pedido x valendo do OMM 2-state, e o que o bloqueia: triangulos mascarados sem
        // micro-map. Um A/B do 2-state que nao declara os tres nao prova que o braco ligou.
        bool    Omm2StateRequested  = false;
        bool    Omm2StateActive     = false;
        quint64 OmmUnknownTriangles = 0;
        bool ReSTIRGIHalfRes = false;
        bool ReSTIRGIHalfResEffective = false;
        int  ReSTIRGIRenderWidth = 0;
        int  ReSTIRGIRenderHeight = 0;
        bool DDGIInitialized = false;
        int  DesiredCascadeCount = 1;
        int  ActualCascadeCount  = 0;
        int  GridCountX = 0;
        int  GridCountY = 0;
        int  GridCountZ = 0;
        int  ProbesPerCascade = 0;
        int  TotalProbes = 0;
        int  RaysPerProbe = 0;
        int  AdaptiveMinRays = 0;
        int  AdaptiveMaxRays = 0;
        bool InterleavedUpdates = false;
        int  UpdateRayBudget = 0;
        bool UpdateBudgetEffective = false;
        int  EffectiveProbeBudget = 0;
        int  ScheduledProbeCount = 0;
        int  ScheduledProbeStart = 0;
        int  ScheduledCascadeMask = 0;
        bool ProbeCompaction = false;
        bool ProbeCompactionEffective = false;
        int  ActiveProbeCount = 0;
        int  CompactedProbeCapacity = 0;
        int  SelectedRayCount = 0;
        int  NewProbeCount = 0;
        int  RegionalProbeCount = 0;
        int  FollowUpProbeCount = 0;
        int  QuotaProbeCount = 0;
        int  RoundRobinProbeCount = 0;
        int  ProbeWakeInterval = 0;
        quint64 LastProbeWakeSerial = 0;
        int  ScheduledCascadeCount = 0;
        int  LastUpdatedCascadeCount = 0;
        quint64 UpdateSerial = 0;
        quint64 LastForcedUpdateSerial = 0;
        bool ScheduledFullForced = false;
        bool AdaptiveRays = false;
        bool AdaptiveHysteresis = false;
        QVector<FDDGICascadeSnapshot> Cascades;
    };

    // Fachada compartilhada pelos adaptadores do editor. Ela e dona da fronteira com o
    // RendererHandle: McpBridge traduz protocolo, RenderSettingsBridge traduz QML, e nenhum dos
    // dois precisa duplicar a regra de lock/readback/notificacao para configuracoes externas.
    class RenderSettingsController final : public QObject {
        Q_OBJECT

    public:
        explicit RenderSettingsController(QObject* Parent = nullptr);

        void SetViewport(ViewportWidget* Value);
        bool Ready() const;

        // As sobrescritas sao aplicadas DEPOIS do preset, para o preset continuar sendo o regime
        // base declarado e o override ser so o eixo em teste. Invertida, a ordem faria o preset
        // apagar o degrau do sweep silenciosamente.
        std::optional<FProfileConfiguration> ApplyProfilePreset(
            EProfilePreset Preset, QString& Error,
            const FProfileOverrides& Overrides = {});
        std::optional<FProfileSnapshot> ProfileSnapshot(QString& Error) const;
        std::optional<FCameraPoseSnapshot> CameraSnapshot(QString& Error) const;
        std::optional<FCameraPoseSnapshot> SetCameraPose(
            const FCameraPoseSnapshot& Pose, bool CameraCut, QString& Error);
        QVector<FSceneObjectSnapshot> SceneObjects(
            const QString& NameContains, int Limit, QString& Error) const;
        std::optional<FSceneObjectSnapshot> SetSceneObjectPosition(
            int Index, double X, double Y, double Z, QString& Error);
        std::optional<FGIStatusSnapshot> GIStatus(QString& Error) const;
        std::optional<FGIStatusSnapshot> ApplyGIOverrides(
            const FGIOverrides& Overrides, QString& Error);
        std::optional<FVolFogStatusSnapshot> VolFogStatus(QString& Error) const;
        std::optional<FVolFogStatusSnapshot> ApplyVolFogOverrides(
            const FVolFogOverrides& Overrides, QString& Error);

    signals:
        // Emitidos sempre depois de soltar o lock. Os bridges QML os repassam como NOTIFY das
        // propriedades que o controlador alterou por uma porta externa.
        void GISettingsChanged();
        void VolFogSettingsChanged();
        void RenderSettingsChanged();
        void StatsChanged();
        void TimeOfDayChanged();

    private:
        static FRenderSettingsSnapshot CollectSettings(const Smile::Renderer& Renderer);
        static FCpuProfileSnapshot     CollectCpuStats(const Smile::Renderer& Renderer);
        static FCameraPoseSnapshot CollectCamera(const Smile::Renderer& Renderer);
        static FSceneObjectSnapshot CollectSceneObject(
            const Smile::FRenderable& Renderable, int Index);
        static FGIStatusSnapshot CollectGIStatus(const Smile::Renderer& Renderer);
        static FVolFogStatusSnapshot CollectVolFogStatus(const Smile::Renderer& Renderer);

        RendererHandle  Renderer;
        ViewportWidget* Viewport = nullptr;
    };
}
