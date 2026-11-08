#include "SmileEditor/Rendering/RenderSettingsController.h"
#include "SmileEditor/Viewport/ViewportWidget.h"
#include "Smile/Graphics/Debug/GpuProfiler.h"
#include "Smile/Graphics/Renderer/RenderSettings.h"
#include "Smile/Graphics/Renderer/Renderer.h"
#include "Smile/Scene/Scene.h"

#include <cmath>

namespace SmileEditor {
    namespace {
        QVector<FProfileTimingSnapshot> CopyTimings(
            const std::vector<Smile::FGpuProfiler::FScopeResult>& _Results,
            const QString& _Queue) {
            QVector<FProfileTimingSnapshot> Out;
            Out.reserve(static_cast<qsizetype>(_Results.size()));
            for (const auto& R : _Results) {
                Out.append(FProfileTimingSnapshot{
                    QString::fromUtf8(R.Name ? R.Name : ""),
                    _Queue,
                    static_cast<int>(R.Depth),
                    R.Milliseconds,
                    R.RawMilliseconds,
                });
            }
            return Out;
        }
    }

    RenderSettingsController::RenderSettingsController(QObject* _Parent) : QObject(_Parent) {}

    void RenderSettingsController::SetViewport(ViewportWidget* _Value) {
        Viewport = _Value;
        Renderer = Viewport ? Viewport->GetRenderer() : RendererHandle{};
    }

    bool RenderSettingsController::Ready() const {
        if (!Renderer) return false;
        auto Access = Renderer.Lock();
        // Inicializacao de device/scene nao basta para captura: se o timer single-shot perdeu
        // o wake-up, aceitar no frame zero deixa a captura aguardando para sempre.
        return Access && Access->IsInitialized() && Access->GetFrameIndex() > 0;
    }

    FRenderSettingsSnapshot RenderSettingsController::CollectSettings(
        const Smile::Renderer& _Renderer) {
        const auto& Settings = _Renderer.Settings();
        const auto& Tod = _Renderer.GetTimeOfDay();
        FRenderSettingsSnapshot Out;
        Out.DDGI                      = Settings.GetUseGI();
        Out.ReSTIRGI                  = Settings.GetUseReSTIRGI();
        Out.ReSTIRDI                  = Settings.GetUseReSTIRDI();
        Out.RadianceCache             = Settings.GetRadianceCacheEnabled();
        Out.CacheQuery                = Settings.GetRadianceCacheQuery();
        Out.CacheStats                = Settings.GetRadianceCacheStatsEnabled();
        Out.CacheStatsDetail          = Settings.GetRadianceCacheStatsDetailEnabled();
        Out.CacheStatsSource          = Settings.GetRadianceCacheStatsSourceEnabled();
        Out.Reflections               = Settings.GetUseReflections();
        Out.GTAO                      = Settings.GetUseAO();
        Out.IndirectPrimaryRequested  = static_cast<int>(Settings.GetIndirectPrimary());
        Out.IndirectPrimaryEffective  = static_cast<int>(Settings.EffectiveIndirectPrimary());
        Out.IndirectFallbackRequested = static_cast<int>(Settings.GetIndirectFallback());
        Out.IndirectFallbackEffective = static_cast<int>(Settings.EffectiveIndirectFallback());
        Out.Denoiser                  = static_cast<int>(Settings.GetDenoiser());
        Out.Upscaler                  = static_cast<int>(Settings.GetUpscaler());
        Out.UpscalerQuality           = Settings.GetUpscalerQuality();
        Out.RenderScale               = Settings.GetRenderScale();
        Out.TimeOfDayHours            = Tod.TimeHours;
        Out.TimeOfDayRunning          = Tod.Running;
        Out.BindlessMaterials          = Settings.GetBindlessMaterials();
        Out.BindlessMaterialsAvailable = Settings.BindlessMaterialsAvailable();
        Out.BindlessTransforms          = Settings.GetBindlessTransforms();
        Out.BindlessTransformsAvailable = Settings.BindlessTransformsAvailable();
        Out.GpuIndirectMainView          = Settings.GetGpuIndirectMainView();
        Out.GpuCulling                   = Settings.GetGpuCulling();
        Out.GpuIndirectSun               = Settings.GetGpuIndirectSun();
        Out.GpuIndirectLocal             = Settings.GetGpuIndirectLocal();
        Out.GpuShadowSourceSharing       = Settings.GetGpuShadowSourceSharing();
        Out.FrustumCulling               = Settings.GetFrustumCulling();
        Out.OcclusionCulling             = Settings.GetOcclusionCulling();
        Out.GpuIndirectMainViewAvailable = Settings.GpuIndirectMainViewAvailable();
        Out.DerivedTemporalTransforms = Settings.GetDerivedTemporalTransforms();
        Out.DerivedTemporalTransformsAvailable =
            Settings.DerivedTemporalTransformsAvailable();
        Out.SunShadows         = Settings.GetUseSunShadows();
        Out.ShadowCascadeCache = Settings.GetShadowCascadeCache();
        Out.DIAnalyticCandidates      = static_cast<int>(Settings.GetDIInitialCandidates());
        Out.DIMeshCandidates          = static_cast<int>(Settings.GetDIMeshCandidates());
        Out.DIMeshLightsInPool        = Settings.GetDIMeshLightsInPool();
        Out.DIInitialVisibility       = Settings.GetDIInitialVisibility();
        Out.DIBrdfRatio               = Settings.GetDIBrdfRatioDemodulation();
        Out.DIMeshCompactSupport      = Settings.GetDIMeshCompactSupport();
        return Out;
    }

    FCameraPoseSnapshot RenderSettingsController::CollectCamera(
        const Smile::Renderer& _Renderer) {
        const auto Position = _Renderer.GetCameraPos();
        return FCameraPoseSnapshot{
            Position.X,
            Position.Y,
            Position.Z,
            _Renderer.GetPitch(),
            _Renderer.GetYaw(),
        };
    }

    FVolFogStatusSnapshot RenderSettingsController::CollectVolFogStatus(
        const Smile::Renderer& _Renderer) {
        const auto& Settings = _Renderer.Settings();
        return FVolFogStatusSnapshot{
            Settings.GetUseVolumetricFog(),
            Settings.GetVolFogTemporal(),
            Settings.GetVolFogMaxDistance(),
            Settings.GetVolFogPhaseG(),
            Settings.GetVolFogLightsIntensity(),
        };
    }

    FSceneObjectSnapshot RenderSettingsController::CollectSceneObject(
        const Smile::FRenderable& _Renderable, int _Index) {
        return FSceneObjectSnapshot{
            _Index,
            static_cast<quint64>(_Renderable.Id),
            QString::fromStdString(_Renderable.Name),
            _Renderable.Visible,
            _Renderable.Mobility == Smile::EMobility::Dynamic,
            _Renderable.Transform.Position.X,
            _Renderable.Transform.Position.Y,
            _Renderable.Transform.Position.Z,
            _Renderable.AABBMin.X,
            _Renderable.AABBMin.Y,
            _Renderable.AABBMin.Z,
            _Renderable.AABBMax.X,
            _Renderable.AABBMax.Y,
            _Renderable.AABBMax.Z,
        };
    }

    FGIStatusSnapshot RenderSettingsController::CollectGIStatus(
        const Smile::Renderer& _Renderer) {
        const auto& Settings = _Renderer.Settings();
        const auto& DDGI = _Renderer.GetDDGI();
        const auto& ReSTIRGI = _Renderer.GetReSTIRGI();
        const auto GridCount = DDGI.GridCount();

        FGIStatusSnapshot Out;
        Out.FrameIndex             = _Renderer.GetFrameIndex();
        Out.Settings               = CollectSettings(_Renderer);
        Out.Omm2StateRequested     = Settings.GetGIOmm2State();
        Out.Omm2StateActive        = Settings.IsGIOmm2StateActive();
        Out.OmmUnknownTriangles    = Settings.GetOmmUnknownTriangles();
        Out.ReSTIRGIHalfRes        = ReSTIRGI.GetHalfRes();
        Out.ReSTIRGIHalfResEffective = ReSTIRGI.HalfResEffective();
        Out.ReSTIRGIRenderWidth    = static_cast<int>(ReSTIRGI.TraceWidth());
        Out.ReSTIRGIRenderHeight   = static_cast<int>(ReSTIRGI.TraceHeight());
        Out.DDGIInitialized        = DDGI.IsInitialized();
        Out.DesiredCascadeCount    = static_cast<int>(Settings.GetGICascadeCount());
        Out.ActualCascadeCount     = static_cast<int>(DDGI.CascadeCount());
        Out.GridCountX             = static_cast<int>(GridCount.X);
        Out.GridCountY             = static_cast<int>(GridCount.Y);
        Out.GridCountZ             = static_cast<int>(GridCount.Z);
        Out.ProbesPerCascade       = static_cast<int>(DDGI.ProbesPerCascade());
        Out.TotalProbes            = static_cast<int>(DDGI.NumProbesCount());
        Out.RaysPerProbe           = static_cast<int>(DDGI.RaysPerProbe());
        Out.AdaptiveMinRays        = DDGI.GetMinRays();
        Out.AdaptiveMaxRays        = DDGI.GetMaxRays();
        Out.InterleavedUpdates     = DDGI.GetInterleavedUpdates();
        Out.UpdateRayBudget        = static_cast<int>(DDGI.GetUpdateRayBudget());
        Out.UpdateBudgetEffective  = DDGI.UpdateBudgetEffective();
        Out.EffectiveProbeBudget   = static_cast<int>(DDGI.EffectiveProbeBudget());
        Out.ScheduledProbeCount    = static_cast<int>(DDGI.ScheduledProbeCount());
        Out.ScheduledProbeStart    = static_cast<int>(DDGI.ScheduledProbeStart());
        Out.ScheduledCascadeMask   = static_cast<int>(DDGI.ScheduledCascadeMask());
        Out.ProbeCompaction        = DDGI.GetProbeCompaction();
        Out.ProbeCompactionEffective = DDGI.LastUpdateUsedProbeCompaction();
        Out.ActiveProbeCount       = static_cast<int>(DDGI.LastActiveProbeCount());
        Out.CompactedProbeCapacity = static_cast<int>(DDGI.LastCompactedProbeCapacity());
        Out.SelectedRayCount       = static_cast<int>(DDGI.LastSelectedRayCount());
        Out.NewProbeCount          = static_cast<int>(DDGI.LastNewProbeCount());
        Out.RegionalProbeCount     = static_cast<int>(DDGI.LastRegionalProbeCount());
        Out.FollowUpProbeCount     = static_cast<int>(DDGI.LastFollowUpProbeCount());
        Out.QuotaProbeCount        = static_cast<int>(DDGI.LastQuotaProbeCount());
        Out.RoundRobinProbeCount   = static_cast<int>(DDGI.LastRoundRobinProbeCount());
        Out.ProbeWakeInterval      = static_cast<int>(DDGI.ProbeWakeInterval());
        Out.LastProbeWakeSerial    = DDGI.LastProbeWakeSerial();
        Out.ScheduledCascadeCount  = static_cast<int>(DDGI.ScheduledCascadeCount());
        Out.LastUpdatedCascadeCount = static_cast<int>(DDGI.LastUpdatedCascadeCount());
        Out.UpdateSerial           = DDGI.UpdateSerial();
        Out.LastForcedUpdateSerial = DDGI.LastForcedUpdateSerial();
        Out.ScheduledFullForced    = DDGI.ScheduledFullWasForced();
        Out.AdaptiveRays           = DDGI.GetAdaptiveRays();
        Out.AdaptiveHysteresis     = DDGI.GetAdaptiveHysteresis();
        Out.Cascades.reserve(Out.ActualCascadeCount);
        for (int Index = 0; Index < Out.ActualCascadeCount; ++Index) {
            const auto GridMin = DDGI.CascadeGridMin(static_cast<Smile::u32>(Index));
            Out.Cascades.append(FDDGICascadeSnapshot{
                Index,
                GridMin.X,
                GridMin.Y,
                GridMin.Z,
                DDGI.CascadeSpacing(static_cast<Smile::u32>(Index)),
                DDGI.CascadeScroll(static_cast<Smile::u32>(Index), 0),
                DDGI.CascadeScroll(static_cast<Smile::u32>(Index), 1),
                DDGI.CascadeScroll(static_cast<Smile::u32>(Index), 2),
                static_cast<int>(DDGI.CascadeUpdateAge(static_cast<Smile::u32>(Index))),
            });
        }
        return Out;
    }

    std::optional<FProfileConfiguration> RenderSettingsController::ApplyProfilePreset(
        EProfilePreset _Preset, QString& _Error, const FProfileOverrides& _Overrides) {
        _Error.clear();
        if (!Renderer) {
            _Error = QStringLiteral("renderer ainda nao esta pronto");
            return std::nullopt;
        }

        FProfileConfiguration Result;
        {
            auto Access = Renderer.Lock();
            if (!Access || !Access->IsInitialized()) {
                _Error = QStringLiteral("renderer ainda nao esta inicializado");
                return std::nullopt;
            }

            // Regime fixo para o A/B: cache ativo de imediato, sol congelado e todos os
            // consumidores do hit path ligados. A ordem preserva o comportamento anterior do
            // McpBridge; os setters continuam sendo os donos de invalidacao e realocacao.
            auto& Settings = Access->Settings();
            Settings.SetRadianceCacheAutoWarmup(false);
            // Instrumentacao altera custo e, no modo detalhado, o trabalho executado. Um preset
            // de benchmark precisa desligar os tres eixos explicitamente, nao depender do estado
            // deixado pela UI ou por uma rodada anterior.
            Settings.SetRadianceCacheStatsEnabled(false);
            Settings.SetRadianceCacheStatsDetailEnabled(false);
            Settings.SetRadianceCacheStatsSourceEnabled(false);
            Settings.SetUseGI(true);
            Settings.SetRadianceCacheEnabled(true);
            Settings.SetRadianceCacheQuery(true);
            Settings.SetUseReSTIRGI(true);
            Settings.SetUseReSTIRDI(true);
            Settings.SetUseReflections(true);
            Settings.SetUseAO(true);
            Settings.SetIndirectPrimary(Smile::EIndirectPrimary::ReSTIR_SHaRC);

            if (_Preset == EProfilePreset::GameplayRR) {
                Result.Preset = QStringLiteral("gameplay_rr");
                Settings.SetUpscalerQuality(_Overrides.UpscalerQuality.value_or(0));
                Settings.SetDenoiser(Smile::EDenoiser::DLSS_RR);
            } else {
                const bool UseNrd = _Preset == EProfilePreset::ControlledNrd;
                Result.Preset = UseNrd ? QStringLiteral("controlled_nrd")
                                       : QStringLiteral("controlled_native");
                Settings.SetDenoiser(UseNrd ? Smile::EDenoiser::NRD
                                            : Smile::EDenoiser::None);
                Settings.SetUpscaler(Smile::EUpscaler::None);
                Settings.SetRenderScale(1.0f);
            }

            // Sobrescritas da matriz da Fase 0, DEPOIS do preset: o preset e o regime base
            // declarado, o override e o unico eixo em teste. Ausente = preserva o valor corrente,
            // entao um sweep so precisa repetir o campo que esta variando.
            if (_Overrides.DIAnalyticCandidates)
                Settings.SetDIInitialCandidates(
                    static_cast<Smile::u32>(*_Overrides.DIAnalyticCandidates));
            if (_Overrides.DIMeshCandidates)
                Settings.SetDIMeshCandidates(
                    static_cast<Smile::u32>(*_Overrides.DIMeshCandidates));
            if (_Overrides.DIMeshLightsInPool)
                Settings.SetDIMeshLightsInPool(*_Overrides.DIMeshLightsInPool);
            if (_Overrides.DIInitialVisibility)
                Settings.SetDIInitialVisibility(*_Overrides.DIInitialVisibility);
            if (_Overrides.DIBrdfRatio)
                Settings.SetDIBrdfRatioDemodulation(*_Overrides.DIBrdfRatio);
            // Muda o DOMINIO amostrado: o setter forca rebuild da tabela e limpa historico.
            if (_Overrides.DIMeshCompactSupport)
                Settings.SetDIMeshCompactSupport(*_Overrides.DIMeshCompactSupport);
            if (_Overrides.BindlessMaterials)
                Settings.SetBindlessMaterials(*_Overrides.BindlessMaterials);
            // DEPOIS do de material, e nao antes: o setter de transform recusa quando o de
            // material esta desligado, entao ligar os dois na mesma chamada so funciona nesta
            // ordem. Inverter passaria no teste com os dois ja ligados e falharia do frio.
            if (_Overrides.BindlessTransforms)
                Settings.SetBindlessTransforms(*_Overrides.BindlessTransforms);
            // Depois dos dois eixos de shader: a submissao indireta recusa quando qualquer um
            // deles nao ficou efetivamente ligado.
            if (_Overrides.GpuIndirectMainView)
                Settings.SetGpuIndirectMainView(*_Overrides.GpuIndirectMainView);
            if (_Overrides.GpuCulling)
                Settings.SetGpuCulling(*_Overrides.GpuCulling);
            if (_Overrides.GpuIndirectSun) Settings.SetGpuIndirectSun(*_Overrides.GpuIndirectSun);
            if (_Overrides.GpuIndirectLocal) Settings.SetGpuIndirectLocal(*_Overrides.GpuIndirectLocal);
            if (_Overrides.GpuShadowSourceSharing) Settings.SetGpuShadowSourceSharing(*_Overrides.GpuShadowSourceSharing);
            if (_Overrides.ReSTIRDI) Settings.SetUseReSTIRDI(*_Overrides.ReSTIRDI);
            if (_Overrides.FrustumCulling) Settings.SetFrustumCulling(*_Overrides.FrustumCulling);
            if (_Overrides.OcclusionCulling) Settings.SetOcclusionCulling(*_Overrides.OcclusionCulling);
            if (_Overrides.DerivedTemporalTransforms)
                Settings.SetDerivedTemporalTransforms(*_Overrides.DerivedTemporalTransforms);
            if (_Overrides.SunShadows)
                Settings.SetUseSunShadows(*_Overrides.SunShadows);
            // `SetCascadeCache` INVALIDA o cache ao ser chamado, inclusive para ligar. Desligar
            // antes da captura e o que faz cada sample re-rasterizar as cascatas, e e assim que
            // `sunShadows.draws` deixa de ser ambiguo.
            if (_Overrides.ShadowCascadeCache)
                Settings.SetShadowCascadeCache(*_Overrides.ShadowCascadeCache);
            if (_Overrides.RainAmount)
                Settings.SetRainAmount(static_cast<float>(*_Overrides.RainAmount));

            auto& Tod = Access->GetTimeOfDay();
            Tod.Enabled   = true;
            Tod.Running   = false;
            Tod.TimeHours = static_cast<float>(_Overrides.TimeOfDayHours.value_or(10.0));

            Result.TimeOfDayHours = Tod.TimeHours;
            Result.BackgroundThrottleEnabled =
                _Overrides.BackgroundThrottleEnabled.value_or(false);
            // Readback no mesmo lock: a resposta descreve exatamente o estado deixado pelo
            // preset, inclusive degradacoes por capacidade.
            Result.Settings = CollectSettings(*Access);
        }

        // SetDenoiser/SetUpscaler podem reconstruir a lista de alvos. A lista do viewport e
        // cacheada e deve ser relida depois que o lock foi solto.
        if (Viewport) {
            Viewport->SetBackgroundThrottleEnabled(Result.BackgroundThrottleEnabled);
            Viewport->NotifyRendererResourcesChanged();
        }
        emit GISettingsChanged();
        emit RenderSettingsChanged();
        emit StatsChanged();
        emit TimeOfDayChanged();
        return Result;
    }

    // Copia CRUA do FCpuFrameStats do ultimo frame fechado. Nenhuma formatacao aqui: o MCP
    // publica numeros e o QML e que traduz — se o agente lesse texto da UI, renomear um rotulo
    // do painel quebraria benchmark.
    FCpuProfileSnapshot RenderSettingsController::CollectCpuStats(const Smile::Renderer& _Renderer) {
        const Smile::FCpuFrameStats& S = _Renderer.CpuStats();
        FCpuProfileSnapshot Out;
        Out.SourceFrameIndex = S.SourceFrameIndex;
        Out.BuildDrawListsMs = S.BuildDrawListsMs;
        Out.CullSortMs       = S.CullSortMs;
        Out.BatchSortMs      = S.BatchSortMs;
        Out.ShadowListsMs    = S.ShadowListsMs;
        Out.SubmitMs         = S.SubmitMs;
        Out.Renderables      = S.Renderables;
        Out.DrawItems        = S.DrawItems;
        Out.VisibleItems     = S.VisibleItems;
        Out.OccludedItems    = S.OccludedItems;
        Out.Materials        = S.Materials;
        Out.Meshes           = S.Meshes;
        Out.ObjectConstantBytes = S.ObjectConstantBytes;
        Out.ObjectConstantBytesReserved = S.ObjectConstantBytesReserved;
        Out.SrvHeapUsed      = S.SrvHeapUsed;
        Out.SrvHeapHighWater = S.SrvHeapHighWater;
        Out.SrvHeapCapacity  = S.SrvHeapCapacity;
        Out.SrvHeapRetired   = S.SrvHeapRetired;
        Out.SrvHeapOverflows = S.SrvHeapOverflows;
        Out.GpuSlotsCapacity  = S.GpuSlotsCapacity;
        Out.GpuSlotsLive      = S.GpuSlotsLive;
        Out.GpuSlotsRetired   = S.GpuSlotsRetired;
        Out.GpuSlotsExhausted = S.GpuSlotsExhausted;
        Out.MaterialTableBytes        = S.MaterialTableBytes;
        Out.MaterialTableRows         = S.MaterialTableRows;
        Out.MaterialRowsDirty         = S.MaterialRowsDirty;
        Out.MaterialCopyRegions       = S.MaterialCopyRegions;
        Out.MaterialRowsUploadedTotal = S.MaterialRowsUploadedTotal;
        Out.MaterialStagingBytes      = S.MaterialStagingBytes;
        Out.MeshTableBytes            = S.MeshTableBytes;
        Out.MeshStagingBytes          = S.MeshStagingBytes;
        Out.MeshTableRows             = S.MeshTableRows;
        Out.InstanceTableBytes         = S.InstanceTableBytes;
        Out.InstanceStagingBytes       = S.InstanceStagingBytes;
        Out.InstanceTableRows          = S.InstanceTableRows;
        Out.InstanceRowsDirty          = S.InstanceRowsDirty;
        Out.InstanceBytesDirty         = S.InstanceBytesDirty;
        Out.InstanceCopyRegions        = S.InstanceCopyRegions;
        Out.InstanceRowsScanned        = S.InstanceRowsScanned;
        Out.InstanceBytesUploadedTotal = S.InstanceBytesUploadedTotal;
        Out.GpuIndirectMainViewActive = S.GpuIndirectMainViewActive;
        Out.GpuIndirectChainsRecorded = S.GpuIndirectChainsRecorded;
        Out.GpuIndirectLastReason     = S.GpuIndirectLastReason;
        Out.GpuIndirectLastDetail     = S.GpuIndirectLastDetail;
        Out.GpuIndirectOutputs        = S.GpuIndirectOutputs;
        Out.GpuIndirectCommands       = S.GpuIndirectCommands;
        Out.GpuIndirectCountersValid  = S.GpuIndirectCountersValid;
        Out.GpuIndirectStatus         = S.GpuIndirectStatus;
        Out.GpuIndirectGpuReason      = S.GpuIndirectGpuReason;
        Out.GpuIndirectGpuCommands    = S.GpuIndirectGpuCommands;
        Out.GpuFrustumRejected        = S.GpuFrustumRejected;
        Out.GpuOcclusionRejected      = S.GpuOcclusionRejected;
        Out.GpuIndirectResidentBytes  = S.GpuIndirectResidentBytes;
        Out.GpuIndirectStagingBytes   = S.GpuIndirectStagingBytes;
        Out.GpuIndirectUploadBytes    = S.GpuIndirectUploadBytes;
        Out.GpuIndirectReadbackBytes  = S.GpuIndirectReadbackBytes;
        Out.RasterFallbackMain = S.RasterFallbackMain; Out.RasterFallbackShadows = S.RasterFallbackShadows;
        Out.IndirectChainRefusals = S.IndirectChainRefusals;
        Out.RasterFallbackScratchReservedBytes = S.RasterFallbackScratchReservedBytes;
        Out.GpuSunActive = S.GpuSunActive; Out.GpuSunChains = S.GpuSunChains;
        Out.GpuSunLastReason = S.GpuSunLastReason; Out.GpuSunValidViews = S.GpuSunValidViews;
        Out.GpuSunReason = S.GpuSunReason; Out.SunRefreshMask = S.SunRefreshMask;
        Out.GpuSunResident = S.GpuSunResident; Out.GpuSunStaging = S.GpuSunStaging;
        Out.GpuSunUpload = S.GpuSunUpload; Out.GpuSunReadback = S.GpuSunReadback;
        Out.GpuSunCpuListItems = S.GpuSunCpuListItems;
        Out.GpuSunFullListBuilds = S.GpuSunFullListBuilds; Out.GpuSunFullListItems = S.GpuSunFullListItems;
        Out.GpuSunStaticCandidates = S.GpuSunStaticCandidates;
        Out.GpuSunDynamicCandidates = S.GpuSunDynamicCandidates;
        Out.GpuLocalActive = S.GpuLocalActive; Out.GpuLocalChains = S.GpuLocalChains;
        Out.GpuLocalSourceExpansions = S.GpuLocalSourceExpansions;
        Out.GpuLocalSourceImports = S.GpuLocalSourceImports;
        Out.GpuLocalLastReason = S.GpuLocalLastReason; Out.GpuLocalValidViews = S.GpuLocalValidViews;
        Out.GpuLocalReason = S.GpuLocalReason; Out.GpuLocalViews = S.GpuLocalViews;
        Out.LocalSpotJobs = S.LocalSpotJobs; Out.LocalCubeJobs = S.LocalCubeJobs;
        Out.GpuLocalCpuListItems = S.GpuLocalCpuListItems; Out.GpuLocalFullListBuilds = S.GpuLocalFullListBuilds;
        Out.GpuLocalFullListItems = S.GpuLocalFullListItems; Out.GpuLocalCandidates = S.GpuLocalCandidates;
        Out.GpuLocalResident = S.GpuLocalResident; Out.GpuLocalStaging = S.GpuLocalStaging;
        Out.GpuLocalUpload = S.GpuLocalUpload; Out.GpuLocalReadback = S.GpuLocalReadback;
        // TODOS os passes, inclusive os zerados: uma serie temporal com conjunto de chaves
        // variavel obrigaria o agente a tratar ausencia como zero, e ausencia tambem poderia
        // significar "passe removido". Zero explicito nao tem essa ambiguidade.
        Out.Passes.reserve(static_cast<int>(Smile::FCpuFrameStats::kPassCount));
        for (Smile::u32 P = 0; P < Smile::FCpuFrameStats::kPassCount; ++P) {
            const Smile::FDrawSubmitStats& B = S.Passes[P];
            FCpuSubmitPassSnapshot Row;
            Row.Key = QString::fromLatin1(
                Smile::SubmitPassKey(static_cast<Smile::ESubmitPass>(P)));
            Row.Considered     = B.Considered;
            Row.Draws          = B.Draws;
            Row.MaterialBinds  = B.MaterialBinds;
            Row.MeshBinds      = B.MeshBinds;
            Row.SkippedInvalid = B.SkippedInvalid;
            Row.BindlessDraws         = B.BindlessDraws;
            Row.MaterialFallbackDraws = B.MaterialFallbackDraws;
            Row.MaterialRowSets   = B.MaterialRowSets;
            Row.MaterialRowMisses = B.MaterialRowMisses;
            Row.TransformBinds    = B.TransformBinds;
            Row.TransformSlotSets = B.TransformSlotSets;
            Row.IndirectCalls     = B.IndirectCalls;
            Out.Passes.push_back(Row);
        }
        return Out;
    }

    std::optional<FProfileSnapshot> RenderSettingsController::ProfileSnapshot(
        QString& _Error) const {
        _Error.clear();
        if (!Renderer || !Viewport) {
            _Error = QStringLiteral("renderer ainda nao esta pronto");
            return std::nullopt;
        }

        auto Access = Renderer.Lock();
        if (!Access || !Access->IsInitialized()) {
            _Error = QStringLiteral("renderer ainda nao esta inicializado");
            return std::nullopt;
        }

        const auto VM = Access->GetGpuMemoryInfo();
        FProfileSnapshot Result;
        Result.FrameIndex   = Access->GetFrameIndex();
        Result.CpuFps       = Viewport->GetFPS();
        Result.OutputWidth  = static_cast<int>(Access->OutputWidth());
        Result.OutputHeight = static_cast<int>(Access->OutputHeight());
        Result.RenderWidth  = static_cast<int>(Access->RenderWidth());
        Result.RenderHeight = static_cast<int>(Access->RenderHeight());
        Result.Gpu          = QString::fromStdWString(Access->GetGpuDescription());
        Result.Direct       = CopyTimings(Access->GetGpuProfiler().Results(),
                                          QStringLiteral("direct"));
        Result.AsyncCompute = CopyTimings(Access->GetAsyncComputeTimings(),
                                          QStringLiteral("asyncCompute"));
        Result.Vram.Valid              = VM.Valid;
        Result.Vram.LocalUsageBytes    = VM.LocalUsage;
        Result.Vram.LocalBudgetBytes   = VM.LocalBudget;
        Result.Vram.NonLocalUsageBytes = VM.NonLocalUsage;
        Result.Settings = CollectSettings(*Access);
        Result.Cpu      = CollectCpuStats(*Access);
        Result.DirectGpuSourceFrameIndex = Access->GetGpuProfiler().ResultsFrameIndex();
        if (const auto Async = Access->GetAsyncComputeFrameIndex())
            Result.AsyncComputeSourceFrameIndex = static_cast<quint64>(*Async);
        return Result;
    }

    std::optional<FCameraPoseSnapshot> RenderSettingsController::CameraSnapshot(
        QString& _Error) const {
        _Error.clear();
        if (!Renderer) {
            _Error = QStringLiteral("renderer ainda nao esta pronto");
            return std::nullopt;
        }
        auto Access = Renderer.Lock();
        if (!Access || !Access->IsInitialized()) {
            _Error = QStringLiteral("renderer ainda nao esta inicializado");
            return std::nullopt;
        }
        return CollectCamera(*Access);
    }

    std::optional<FCameraPoseSnapshot> RenderSettingsController::SetCameraPose(
        const FCameraPoseSnapshot& _Pose, bool _CameraCut, QString& _Error) {
        _Error.clear();
        const bool Finite = std::isfinite(_Pose.X) && std::isfinite(_Pose.Y) &&
                            std::isfinite(_Pose.Z) && std::isfinite(_Pose.PitchDeg) &&
                            std::isfinite(_Pose.YawDeg);
        if (!Finite || std::abs(_Pose.X) > 1'000'000.0 ||
            std::abs(_Pose.Y) > 1'000'000.0 || std::abs(_Pose.Z) > 1'000'000.0 ||
            _Pose.PitchDeg < -89.9 || _Pose.PitchDeg > 89.9 ||
            std::abs(_Pose.YawDeg) > 36'000.0) {
            _Error = QStringLiteral("pose de camera fora dos limites do protocolo");
            return std::nullopt;
        }
        if (!Renderer) {
            _Error = QStringLiteral("renderer ainda nao esta pronto");
            return std::nullopt;
        }

        auto Access = Renderer.Lock();
        if (!Access || !Access->IsInitialized()) {
            _Error = QStringLiteral("renderer ainda nao esta inicializado");
            return std::nullopt;
        }
        // SetCameraPose tambem protege esta invariavel, mas checar aqui permite devolver erro ao
        // cliente em vez de aceitar um comando que o renderer ignorou silenciosamente.
        if (Access->CaptureBusy()) {
            _Error = QStringLiteral("camera travada durante captura deterministica");
            return std::nullopt;
        }
        Access->SetCameraPose(
            Smile::Vec3{ static_cast<float>(_Pose.X), static_cast<float>(_Pose.Y),
                         static_cast<float>(_Pose.Z) },
            static_cast<float>(_Pose.PitchDeg), static_cast<float>(_Pose.YawDeg),
            _CameraCut);
        return CollectCamera(*Access);
    }

    QVector<FSceneObjectSnapshot> RenderSettingsController::SceneObjects(
        const QString& _NameContains, int _Limit, QString& _Error) const {
        _Error.clear();
        QVector<FSceneObjectSnapshot> Out;
        if (!Renderer) {
            _Error = QStringLiteral("renderer ainda nao esta pronto");
            return Out;
        }
        auto Access = Renderer.Lock();
        if (!Access || !Access->IsInitialized()) {
            _Error = QStringLiteral("renderer ainda nao esta inicializado");
            return Out;
        }
        const auto& Objects = Access->GetScene().Renderables();
        Out.reserve(std::min(_Limit, static_cast<int>(Objects.size())));
        for (int Index = 0; Index < static_cast<int>(Objects.size()) && Out.size() < _Limit;
             ++Index) {
            const auto& Object = Objects[static_cast<size_t>(Index)];
            if (Object.RaytracingOnly) continue;
            const QString Name = QString::fromStdString(Object.Name);
            if (!_NameContains.isEmpty() &&
                !Name.contains(_NameContains, Qt::CaseInsensitive)) continue;
            Out.append(CollectSceneObject(Object, Index));
        }
        return Out;
    }

    std::optional<FSceneObjectSnapshot> RenderSettingsController::SetSceneObjectPosition(
        int _Index, double _X, double _Y, double _Z, QString& _Error) {
        _Error.clear();
        if (!std::isfinite(_X) || !std::isfinite(_Y) || !std::isfinite(_Z) ||
            std::abs(_X) > 1'000'000.0 || std::abs(_Y) > 1'000'000.0 ||
            std::abs(_Z) > 1'000'000.0) {
            _Error = QStringLiteral("posicao do objeto fora dos limites do protocolo");
            return std::nullopt;
        }
        if (!Renderer) {
            _Error = QStringLiteral("renderer ainda nao esta pronto");
            return std::nullopt;
        }
        auto Access = Renderer.Lock();
        if (!Access || !Access->IsInitialized()) {
            _Error = QStringLiteral("renderer ainda nao esta inicializado");
            return std::nullopt;
        }
        auto& Objects = Access->GetScene().Renderables();
        if (_Index < 0 || _Index >= static_cast<int>(Objects.size()) ||
            Objects[static_cast<size_t>(_Index)].RaytracingOnly) {
            _Error = QStringLiteral("indice de objeto invalido");
            return std::nullopt;
        }

        auto& Object = Objects[static_cast<size_t>(_Index)];
        const Smile::Vec3 OldMin = Object.AABBMin;
        const Smile::Vec3 OldMax = Object.AABBMax;
        Object.Transform.Position = {
            static_cast<float>(_X), static_cast<float>(_Y), static_cast<float>(_Z) };
        Object.RefreshWorldBounds();
        Access->GetScene().BumpTransformsVersion(static_cast<Smile::u32>(_Index));
        if (Object.Mobility == Smile::EMobility::Static)
            Access->GetScene().BumpStaticCastersVersion(static_cast<Smile::u32>(_Index));
        Access->NotifyGIRegionChanged(OldMin, OldMax, Smile::EGIRegionChange::Geometry);
        Access->NotifyGIRegionChanged(Object.AABBMin, Object.AABBMax,
                                      Smile::EGIRegionChange::Geometry);
        return CollectSceneObject(Object, _Index);
    }

    std::optional<FGIStatusSnapshot> RenderSettingsController::GIStatus(QString& _Error) const {
        _Error.clear();
        if (!Renderer) {
            _Error = QStringLiteral("renderer ainda nao esta pronto");
            return std::nullopt;
        }
        auto Access = Renderer.Lock();
        if (!Access || !Access->IsInitialized()) {
            _Error = QStringLiteral("renderer ainda nao esta inicializado");
            return std::nullopt;
        }
        return CollectGIStatus(*Access);
    }

    std::optional<FGIStatusSnapshot> RenderSettingsController::ApplyGIOverrides(
        const FGIOverrides& _Overrides, QString& _Error) {
        _Error.clear();
        if (!Renderer) {
            _Error = QStringLiteral("renderer ainda nao esta pronto");
            return std::nullopt;
        }

        FGIStatusSnapshot Result;
        {
            auto Access = Renderer.Lock();
            if (!Access || !Access->IsInitialized()) {
                _Error = QStringLiteral("renderer ainda nao esta inicializado");
                return std::nullopt;
            }

            auto& Settings = Access->Settings();
            if (_Overrides.DDGIEnabled)
                Settings.SetUseGI(*_Overrides.DDGIEnabled);
            if (_Overrides.CascadeCount)
                Settings.SetGICascadeCount(
                    static_cast<Smile::u32>(*_Overrides.CascadeCount));
            if (_Overrides.InterleavedUpdates)
                Settings.SetGIInterleavedUpdates(*_Overrides.InterleavedUpdates);
            if (_Overrides.UpdateRayBudget)
                Settings.SetGIUpdateRayBudget(
                    static_cast<Smile::u32>(*_Overrides.UpdateRayBudget));
            if (_Overrides.ProbeCompaction)
                Settings.SetGIProbeCompaction(*_Overrides.ProbeCompaction);
            if (_Overrides.HalfRes)
                Settings.SetGIHalfRes(*_Overrides.HalfRes);
            if (_Overrides.AdaptiveRays)
                Settings.SetGIAdaptiveRays(*_Overrides.AdaptiveRays);
            if (_Overrides.AdaptiveHysteresis)
                Settings.SetGIAdaptiveHysteresis(*_Overrides.AdaptiveHysteresis);
            if (_Overrides.IndirectPrimary)
                Settings.SetIndirectPrimary(*_Overrides.IndirectPrimary);
            if (_Overrides.IndirectFallback)
                Settings.SetIndirectFallback(*_Overrides.IndirectFallback);
            if (_Overrides.Omm2State)
                Settings.SetGIOmm2State(*_Overrides.Omm2State);

            // Readback no mesmo lock. Desired/actual separados denunciam uma realocacao que nao
            // materializou, e requested/effective denunciam degradacao da politica.
            Result = CollectGIStatus(*Access);
        }

        emit GISettingsChanged();
        emit RenderSettingsChanged();
        emit StatsChanged();
        return Result;
    }

    std::optional<FVolFogStatusSnapshot> RenderSettingsController::VolFogStatus(
        QString& _Error) const {
        _Error.clear();
        if (!Renderer) {
            _Error = QStringLiteral("renderer ainda nao esta pronto");
            return std::nullopt;
        }
        auto Access = Renderer.Lock();
        if (!Access || !Access->IsInitialized()) {
            _Error = QStringLiteral("renderer ainda nao esta inicializado");
            return std::nullopt;
        }
        return CollectVolFogStatus(*Access);
    }

    std::optional<FVolFogStatusSnapshot> RenderSettingsController::ApplyVolFogOverrides(
        const FVolFogOverrides& _Overrides, QString& _Error) {
        _Error.clear();
        if (!Renderer) {
            _Error = QStringLiteral("renderer ainda nao esta pronto");
            return std::nullopt;
        }

        FVolFogStatusSnapshot Result;
        {
            auto Access = Renderer.Lock();
            if (!Access || !Access->IsInitialized()) {
                _Error = QStringLiteral("renderer ainda nao esta inicializado");
                return std::nullopt;
            }
            auto& Settings = Access->Settings();
            if (_Overrides.Temporal)
                Settings.SetVolFogTemporal(*_Overrides.Temporal);
            Result = CollectVolFogStatus(*Access);
        }

        emit VolFogSettingsChanged();
        emit RenderSettingsChanged();
        return Result;
    }
}
