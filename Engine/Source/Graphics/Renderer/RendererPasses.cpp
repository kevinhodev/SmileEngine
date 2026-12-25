#include "Smile/Graphics/Renderer/Renderer.h"
#include "Smile/Graphics/Renderer/RendererCaptureState.h"
#include "Smile/Graphics/Renderer/RendererFrameState.h"
#include "Smile/Graphics/Renderer/RendererSceneState.h"
#include "Smile/Graphics/Backend/RenderBackend.h"
#include "Smile/Graphics/Backend/D3D12/GpuResources.h"
#include "Smile/Graphics/Renderer/RenderSettings.h"
#include "Smile/Graphics/Water/OceanSpectrum.h"
#include "Smile/Graphics/RayTracing/RTMasks.h" // kRTMaskShadowFull: mascara dos shadow rays de direta local
#include "Smile/Graphics/Backend/D3D12/Barriers.h"
#include "Smile/Graphics/Resources/Mesh.h"
#include "Smile/Graphics/Renderer/DepthConfig.h"
#include "Smile/Graphics/RayTracing/RayEpsilons.h"
#include "Smile/Core/HResultCheck.h"
#include "Smile/Core/Logger.h"
#include <cstring>
#include <vector>
#include <algorithm>
#include <exception>
#include <functional>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <type_traits>

namespace Smile {
    // Abre a gravacao da cena: limpa cor/mascaras/profundidade e amarra viewport, scissor e o
    // heap de descriptors que valem pelo frame inteiro.
    void Renderer::BeginSceneRecording(FPassContext& _Ctx) {
        auto* CommandList = _Ctx.Cmd;
        const auto& DSV   = _Ctx.DSV;

        const FLOAT ClearColor[] = { 0.094f, 0.094f, 0.117f, 1.0f };
        {
            FBarrierBatch Batch;
            Batch.Transition(Targets.HDRColorBuffer.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_RENDER_TARGET);
            Batch.TransitionTracked(Targets.UpscaleReactiveMask.Get(), Targets.UpscaleReactiveState,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET);
            Batch.TransitionTracked(Targets.UpscaleCompositionMask.Get(), Targets.UpscaleCompositionState,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET);
            Batch.Flush(CommandList);

            auto HDR_RTV = Targets.HDRRTVHeap.CpuHandle(0);
            const FLOAT MaskClear[] = { 0.0f, 0.0f, 0.0f, 0.0f };
            CommandList->OMSetRenderTargets(1, &HDR_RTV, FALSE, &DSV);
            CommandList->ClearRenderTargetView(HDR_RTV, ClearColor, 0, nullptr);
            CommandList->ClearRenderTargetView(
                Targets.UpscaleMaskRTVHeap.CpuHandle(0), MaskClear, 0, nullptr);
            CommandList->ClearRenderTargetView(
                Targets.UpscaleMaskRTVHeap.CpuHandle(1), MaskClear, 0, nullptr);
            CommandList->ClearDepthStencilView(DSV, D3D12_CLEAR_FLAG_DEPTH, kClearDepth, 0, 0, nullptr);
        }

        CommandList->RSSetViewports(1, &_Ctx.Viewport);
        CommandList->RSSetScissorRects(1, &_Ctx.Scissor);

        // Primeiro amarra do frame. Todo SetGraphicsRootSignature do raster cai depois deste
        // ponto ou depois de um dos dois recomeços de segmento, que reamarram o heap logo em
        // seguida — ordem exigida pela spec de HLSL Dynamic Resources (ver
        // FPipelineState::BindGraphicsRoot).
        ID3D12DescriptorHeap* DescriptorHeaps[] = { Backend->SRVHeap.Native() };
        CommandList->SetDescriptorHeaps(_countof(DescriptorHeaps), DescriptorHeaps);
    }

    // Simulacao da agua na GPU, ceu/atmosfera e o shadow map das nuvens. Tudo isto escreve em
    // alvos PROPRIOS dos subsistemas (LUTs, cascatas de FFT, mapa de sombra) e no HDR ainda
    // vazio — nao depende de geometria nenhuma, por isso abre o frame.
    void Renderer::RecordSkyAndClouds(FPassContext& _Ctx) {
        auto* CommandList        = _Ctx.Cmd;
        const FFrameView& Vw     = *_Ctx.View;
        const FFrameLighting& Lt = *_Ctx.Light;
        const u32 FrameSlot      = _Ctx.FrameSlot;

        if (UseWater && Ocean[0].IsInitialized()) {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "Água — FFT");
            for (u32 c = 0; c < kOceanCascades; ++c)
                Ocean[c].RecordCompute(FrameSlot, CommandList, Backend->SRVHeap);
        }

        Backend->DirectProfiler.Begin(CommandList, "Céu e atmosfera");
        // Antes do sky-view: se algum parametro fisico mudou (MarkDirty), transmitancia e
        // multiscatter sao re-bakeadas na command list deste frame. No-op no caso comum.
        if (Atmosphere.IsInitialized()) Atmosphere.RecordBakeIfDirty(CommandList);
        if (UseAtmosphereSky && Atmosphere.IsInitialized()) {
            Atmosphere.RecordSkyViewBake(CommandList);
            Atmosphere.RecordSkyAmbientIntegration(CommandList);
            if (UseWater && Water.IsInitialized())
                Atmosphere.RecordSkyReflectionBake(CommandList);
            Atmosphere.RenderSky(CommandList, Backend->SRVHeap);
            if (Lt.NightFactor > 0.001f && TimeOfDay.StarIntensity > 0.0f)
                Atmosphere.RenderStars(CommandList, Backend->SRVHeap);
        } else if (ShowSkybox && HDREnv.HasHDRLoaded()) {
            Skybox.Render(FrameSlot, CommandList, Backend->SRVHeap, HDREnv.EnvCubeSRV(),
                          Vw.InvVPNoTrans, IBLIntensity, IBLRotation);
        }

        if (Atmosphere.IsInitialized()) {
            Atmosphere.RecordAerialPerspectiveBake(CommandList);
        }
        Backend->DirectProfiler.End(CommandList); // Céu e atmosfera

        if (UseClouds && VolumetricClouds.IsInitialized()) {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "Sombra das nuvens");
            VolumetricClouds.RecordShadowMap(CommandList, Backend->SRVHeap);
        }
    }

    // Empacota as luzes puntuais para o MUNDO INDIRETO e grava os caches que os raios leem:
    // extracao de mesh lights, build do ReGIR e o passe do DDGI (fila assincrona quando da).
    // Termina empurrando o estado por-frame para reflexoes e ReSTIR GI, que e onde a contagem
    // de luzes empacotada acima e consumida — por isso os tres andam juntos.
    void Renderer::PrepareIndirectLighting(FPassContext& _Ctx) {
        auto* CommandList             = _Ctx.Cmd;
        const FFrameModes& Modes      = *_Ctx.Modes;
        const FEffectiveIndirectPolicy& Policy = *_Ctx.Policy;
        const FFrameView& Vw          = *_Ctx.View;
        const FFrameLighting& Lt      = *_Ctx.Light;
        const u32 FrameSlot           = _Ctx.FrameSlot;
        const auto& DSV               = _Ctx.DSV;
        const D3D12_VIEWPORT& Viewport = _Ctx.Viewport;
        const D3D12_RECT& ScissorRect  = _Ctx.Scissor;
        u64& GIComputeFence           = _Ctx.AsyncGIFence; // sai daqui e e esperado la na frente

        u32 GILightCount = 0;
        u64 GILightSetSignature = 1469598103934665603ull; // FNV-1a dos IDs na ordem compacta
        {
            FGPULightGI* Dst = reinterpret_cast<FGPULightGI*>(
                MappedGILightBase + static_cast<size_t>(FrameSlot) * kMaxLights * sizeof(FGPULightGI));
            for (FLight& L : SceneState->Scene.Lights()) {
                // O caminho direto atribui a identidade mais adiante, mas o ReGIR e construido
                // antes dele. Atribuir aqui garante que o historico nunca use indice como ID.
                if (L.Id == 0) L.Id = SceneState->Scene.AllocObjectId();
                if (!L.Enabled || L.Intensity <= 0.0f || L.AttenuationRadius <= 0.0f) continue;
                // Peso de RT: com 0 a luz sai da lista do indireto por completo (nao so escurece —
                // some do hit, economizando o shadow ray dela). E o caso da luz que so existia p/
                // representar uma malha emissiva que agora ilumina sozinha. O raster nao ve isto.
                if (L.RTWeight <= 0.0f) continue;
                if (GILightCount >= kMaxLights) break;

                const f32 RTW = L.RTWeight;
                FGPULightGI G;
                G.PosInvRadius      = { L.Position.X, L.Position.Y, L.Position.Z,
                                        1.0f / L.AttenuationRadius };
                G.ColorSourceRadius = { L.Color.X * L.Intensity * RTW, L.Color.Y * L.Intensity * RTW,
                                        L.Color.Z * L.Intensity * RTW,
                                        std::max(L.SourceRadius, 0.01f) };
                if (L.Type == ELightType::Spot) {
                    const Vec3 D = L.Direction.NormalizedSafe(Vec3{ 0.0f, -1.0f, 0.0f });
                    const f32 OuterDeg = std::clamp(L.OuterConeDeg, 1.0f, 89.0f);
                    const f32 InnerDeg = std::clamp(L.InnerConeDeg, 0.0f, OuterDeg);
                    const f32 CosOuter = std::cos(OuterDeg * ToRad);
                    const f32 CosInner = std::cos(InnerDeg * ToRad);
                    G.DirCosOuter = { D.X, D.Y, D.Z, CosOuter };
                    G.SpotParams  = { 1.0f / std::max(CosInner - CosOuter, 1e-4f),
                                      0.0f, 0.0f, 0.0f };
                } else {
                    G.DirCosOuter = { 0.0f, -1.0f, 0.0f, -2.0f };
                    G.SpotParams  = { 0.0f, 0.0f, 0.0f, 0.0f };
                }
                Dst[GILightCount++] = G;
                GILightSetSignature ^= L.Id;
                GILightSetSignature *= 1099511628211ull;
            }
        }
        GILightSetSignature ^= static_cast<u64>(GILightCount);

        // Camera-relative coordinates retain precision. Streaming scenes use a
        // snapped origin so motion within a cell can keep the published TLAS.
        // TlasFlagsDirty cobre ainda mask/two-sided de material (opacidade e do OMM, nao flag da TLAS).
        const Vec3 DesiredOrigin = RaytracingScene.DesiredTlasOrigin(Vw.CameraPosition);
        const bool OriginChanged = !RaytracingScene.IsTlasOriginCurrent(DesiredOrigin);
        if (RaytracingScene.IsBuilt() &&
            (SceneState->Scene.TransformsVersion() != SceneState->TlasTransformsVersion ||
             RaytracingScene.HasDirtyInstanceGeo() || SceneState->TlasFlagsDirty ||
             RaytracingScene.NeedsStreamedTlasReplacement() ||
             OriginChanged)) {
            FCpuScopeTimer TlasTimer(CpuStatsBuilding.TlasRecordMs);
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> TlasCL;
            if (SUCCEEDED(CommandList->QueryInterface(IID_PPV_ARGS(&TlasCL))) &&
                RaytracingScene.RecordTlasRebuild(TlasCL.Get(), Backend->DirectProfiler, SceneState->Scene,
                                                  MaterialTable, MeshTable,
                                                  DesiredOrigin, FrameSlot, SceneState->TlasFlagsDirty)) {
                CpuStatsBuilding.TlasBuildInstances = RaytracingScene.InstanceCount();
                CpuStatsBuilding.TlasOriginChanged = OriginChanged;
                CpuStatsBuilding.TlasSceneRowsScanned = RaytracingScene.LastTlasSceneRowsScanned();
                CpuStatsBuilding.TlasUploadRowsWritten = RaytracingScene.LastTlasUploadRowsWritten();
                SceneState->TlasTransformsVersion = SceneState->Scene.TransformsVersion();
                SceneState->TlasFlagsDirty        = false;
                _Ctx.RebuiltTlas                   = true;
            }
        }

        // Consumers must use the origin of the build that actually succeeded.
        const Vec3& TlasOrigin = RaytracingScene.TlasOrigin();

        // ReGIR e produzido antes da bifurcacao async. Construa-o apenas quando algum trace,
        // inclusive o update dedicado do cache, consumir iluminacao local secundaria.
        const bool HasReGIRConsumer = Policy.VolumeLive ||
                                      Modes.ReflectionsActive || Modes.ReSTIRGIActive ||
                                      Modes.RadianceCacheUpdateActive;
        // Extracao dos triangulos emissivos. Sai de graca no caso comum: a geometria emissiva e
        // estatica, entao o Record so faz trabalho no primeiro frame apos carregar a cena.
        if (MeshLights.IsReady()) {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "MeshLights (extract)");
            MeshLights.Record(CommandList, Backend->SRVHeap);
        }

        const bool ReGIROn = Settings().ReGIRActive() && HasReGIRConsumer && GILightCount > 0;
        // O gate real do ReGIR e este, e nao o toggle: sem consumidor ou sem luz na cena a grade
        // nem chega a ser construida. O manifesto da captura le daqui — reconstituir a condicao
        // por fora e o comeco de uma divergencia.
        CaptureState->ReGIRRanThisFrame     = ReGIROn;
        CaptureState->GILightCountThisFrame = GILightCount;
        if (ReGIROn) {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "ReGIR (build)");
            ReGIR.UpdatePerFrame(FrameSlot, FrameState->TemporalSampleIndex, GILightCount, GILightSetSignature);
            ReGIR.RecordBuild(CommandList, Backend->SRVHeap);
        }
        const FReGIRShaderParams ReGIRCB = ReGIR.ShaderParams(ReGIROn);
        DDGI.SetReGIRParams(ReGIRCB);
        Reflections.SetReGIRParams(ReGIRCB);
        ReSTIRGI.SetReGIRParams(ReGIRCB);

        // World radiance cache — mesmo padrao do ReGIR acima. A camera entra porque o nivel do
        // hash sai da distancia ate ela.
        RadianceCache.UpdatePerFrame(FrameSlot, Vw.CameraPosition);
        RadianceCache.SetReGIRParams(ReGIRCB);
        // A politica escolhe um unico produtor; nunca caia silenciosamente no legado.
        const bool LegacyProducer = !RadianceCache.GetDedicatedUpdate();
        // O segundo argumento e "este consumidor vai tracar neste frame". Os params sao montados
        // para os tres de qualquer jeito (custa nada, e o passe pode nem rodar), mas so quem roda
        // entra no registro que o manifesto le — senao a captura afirmaria cache ativo num frame
        // em que nenhum trace o consultou.
        const bool DDGIWillTrace = Policy.VolumeLive;
        DDGI.SetRadianceCacheParams(RadianceCache.ShaderParams(LegacyProducer, DDGIWillTrace));
        ReSTIRGI.SetRadianceCacheParams(
            RadianceCache.ShaderParams(LegacyProducer, Modes.ReSTIRGIActive));
        Reflections.SetRadianceCacheParams(
            RadianceCache.ShaderParams(false, Modes.ReflectionsActive));
        // Os tres buffers precisam estar em UAV antes de QUALQUER trace: a escrita e a leitura
        // acontecem dentro do ShadeSurfaceHit, que os cinco shaders de trace compartilham.
        RadianceCache.TransitionForTrace(CommandList);

        // Raster e traces compartilham a parametrizacao da sky-view; a altura segue a camera.
        const f32 SkyViewHeightKm = Atmosphere.ViewHeightKm();
        const f32 SkyBottomRKm    = Atmosphere.BottomRadiusKm();
        DDGI.SetSkyParams(SkyViewHeightKm, SkyBottomRKm);
        Reflections.SetSkyParams(SkyViewHeightKm, SkyBottomRKm);
        ReSTIRGI.SetSkyParams(SkyViewHeightKm, SkyBottomRKm);
        RadianceCache.SetSkyParams(SkyViewHeightKm, SkyBottomRKm);
        DDGI.SetSkyIntensity(Lt.RainSkyDim); // reflexoes e ReSTIR recebem no proprio UpdatePerFrame

        if (Modes.ReliableMotionActive) {
            TemporalMotion.UpdatePerFrame(FrameSlot, SceneState->Scene, InstanceTable.Capacity(),
                                          Vw.InvViewProjFull,
                                          Vw.ViewProjUnjittered, FrameState->PrevViewProj,
                                          Vw.CameraPosition, TlasOrigin);
        } else {
            // O historico de superficie nao e atualizado enquanto nenhum consumidor existe;
            // ao religar, o primeiro frame deve cair no velocity raster em vez de ler pose velha.
            TemporalMotion.InvalidateHistory();
        }

        GIComputeFence = 0;
        if (Policy.VolumeLive) {
            // Clear on the direct queue before its fence releases the async DDGI update.
            DDGI.SetCaptureOrderedSelection(CaptureState->Session.SessionActive()&&CaptureState->Session.Active().ResetHistory);
            DDGI.RecordCaptureReset(CommandList, Backend->SRVHeap);
            DDGI.SetPunctualLightsSRV(Backend->Device.Native(), Backend->SRVHeap, GILightSRVSlot[FrameSlot], FrameSlot);
            DDGI.UpdatePerFrame(FrameSlot, TlasOrigin, Lt.KeyDir, Lt.KeyInt, Lt.KeyColor,
                                FrameState->TemporalSampleIndex, GILightCount);
            if (UseAsyncCompute && DDGI.CanRunAsync()) {
                DDGI.TransitionForUpdate(CommandList);
                const u64 S1 = Backend->DirectQueue.SubmitSegmentAndContinue();

                ID3D12GraphicsCommandList* CCL = Backend->ComputeQueue.Begin();
                Backend->ComputeProfiler.BeginFrame(Backend->ComputeQueue.CurrentSlot(),
                                                    FrameState->FrameIndex);
                ID3D12DescriptorHeap* CHeaps[] = { Backend->SRVHeap.Native() };
                CCL->SetDescriptorHeaps(_countof(CHeaps), CHeaps);
                {
                    FGpuScope TotalScope(Backend->ComputeProfiler, CCL, "DDGI");
                    const char* Phase = DDGI.ScheduledCascadeCount() < DDGI.CascadeCount()
                                      ? "DDGI (fine)" : "DDGI (fine+coarse)";
                    FGpuScope PhaseScope(Backend->ComputeProfiler, CCL, Phase);
                    DDGI.RecordUpdate(CCL, Backend->SRVHeap);
                }
                Backend->ComputeProfiler.Resolve(CCL);
                GIComputeFence = Backend->ComputeQueue.SubmitAfter(Backend->DirectQueue.NativeFence(), S1);

                ID3D12DescriptorHeap* Heaps[] = { Backend->SRVHeap.Native() };
                CommandList->SetDescriptorHeaps(_countof(Heaps), Heaps);
                auto SceneRTV = Targets.HDRRTVHeap.CpuHandle(0);
                CommandList->OMSetRenderTargets(1, &SceneRTV, FALSE, &DSV);
                CommandList->RSSetViewports(1, &Viewport);
                CommandList->RSSetScissorRects(1, &ScissorRect);
            } else {
                FGpuScope TotalScope(Backend->DirectProfiler, CommandList, "DDGI");
                const char* Phase = DDGI.ScheduledCascadeCount() < DDGI.CascadeCount()
                                  ? "DDGI (fine)" : "DDGI (fine+coarse)";
                FGpuScope PhaseScope(Backend->DirectProfiler, CommandList, Phase);
                DDGI.TransitionForUpdate(CommandList);
                DDGI.RecordUpdate(CommandList, Backend->SRVHeap);
                DDGI.TransitionForRead(CommandList);
            }
        }

        if (Modes.ReflectionsActive) {
            Reflections.SetPunctualLightsSRV(Backend->Device.Native(), Backend->SRVHeap, GILightSRVSlot[FrameSlot], FrameSlot);
            const f32 ReflSkyIntensity = Lt.RainSkyDim;
            const bool WaterUsesAtmosphere = UseAtmosphereSky && Atmosphere.IsInitialized();
            const f32 WaterEnvironmentIntensity =
                WaterUsesAtmosphere ? ReflSkyIntensity : IBLIntensity;
            Reflections.UpdatePerFrame(FrameSlot, Vw.InvViewProjFull, Vw.ViewProjection,
                                       FrameState->PrevViewProj, Vw.CameraPosition, TlasOrigin,
                                       FrameState->PrevCameraPosition,
                                       RenderWidth(), RenderHeight(), Lt.KeyDir, Lt.KeyInt,
                                       Lt.KeyColor, FrameState->TemporalSampleIndex, ReflSkyIntensity, Vw.View,
                                       WaterUsesAtmosphere, WaterEnvironmentIntensity, GILightCount,
                                       TemporalMotion.InstanceCount(), Modes.MotionHistoryValidThisFrame, TemporalMotion.IdentityParams());
        }

        if (Modes.ReSTIRGIActive) {
            const bool DIMeshActive = Modes.ReSTIRDIActiveFrame &&
                ReSTIRDI.GetMeshLightsInPool() && ReSTIRDI.GetMeshCandidates() > 0u;
            if (ReSTIRGI.SetMeshLightCoverage(MeshLights.CoverageTaskSRV(),
                    MeshLights.CoverageLightSRV(),
                    DIMeshActive ? MeshLights.CoverageTaskCount() : 0u))
                Settings().NotifyGIMeshCoverageChanged();
            ReSTIRGI.SetPunctualLightsSRV(Backend->Device.Native(), Backend->SRVHeap, GILightSRVSlot[FrameSlot]);
            // O x1 do reuso temporal vem do historico de superficie do frame ANTERIOR (o reservoir
            // deixou de guardar o ponto visivel). Mesma convencao do ReSTIR DI e das reflexoes:
            // FrameSlot e o corrente, 1 - FrameSlot e o anterior. Sem motion confiavel neste frame
            // o slot vai invalido e o FReSTIRGI derruba so o reuso temporal.
            const u32 PrevSurfaceSlot = (Modes.ReliableMotionActive && Modes.MotionHistoryValidThisFrame)
                                      ? TemporalMotion.SurfaceSRV(1u - FrameSlot) : 0xFFFFFFFFu;
            ReSTIRGI.UpdatePerFrame(FrameSlot, Vw.InvViewProjFull, Vw.CameraPosition, TlasOrigin,
                                    RenderWidth(), RenderHeight(), Lt.KeyDir, Lt.KeyInt, Lt.KeyColor,
                                    FrameState->TemporalSampleIndex, Lt.RainSkyDim, Vw.View,
                                    FrameState->PrevJitterUv - Vw.JitterUv, PrevSurfaceSlot, GILightCount);
        }
        // Cache e ReSTIR GI compartilham a mascara de sombra para produzir a mesma radiancia.
        if (Modes.RadianceCacheUpdateActive) {
            RadianceCache.SetUpdatePunctualLightsSRV(Backend->Device.Native(), Backend->SRVHeap,
                                                     GILightSRVSlot[FrameSlot], FrameSlot);
            RadianceCache.UpdatePassPerFrame(
                FrameSlot, Vw.InvViewProjFull, Vw.CameraPosition, TlasOrigin,
                Lt.KeyDir, Lt.KeyInt, Lt.KeyColor,
                ReSTIRGI.GetFoliageShadows() ? kRTMaskShadowFull : kRTMaskShadowFast,
                FrameState->TemporalSampleIndex, Lt.RainSkyDim, DDGI.MaxRayDistance(), GILightCount,
                ReSTIRGI.GetBackfacePolicy(), ReSTIRGI.GetOmm2State());
        }
    }

    // TAA e upscaler sao exclusivos. Retorna a imagem HDR em render-res ou display-res.
    // A fase de debug informa quando o HDR nao pode alimentar o RR.
    FPostInput Renderer::RecordResolve(FPassContext& _Ctx, IUpscaler* _ActiveUp, bool _RRPoisoned) {
        auto* CommandList        = _Ctx.Cmd;
        const FFrameModes& Modes = *_Ctx.Modes;
        const FFrameView& Vw     = *_Ctx.View;
        const u32 FrameSlot      = _Ctx.FrameSlot;
        IUpscaler* ActiveUp      = _ActiveUp;
        const bool RRPoisoned    = _RRPoisoned;

        // Zerado no topo e marcado SO no caminho que chega ao Dispatch. Esta funcao roda uma vez
        // por frame e sem retorno antecipado antes daqui, entao o zero vale para o frame inteiro.
        CaptureState->RRRanThisFrame = false;

        ID3D12Resource* PostInput    = Targets.HDRColorBuffer.Get();
        u32             PostInputSRV = Targets.HDRSRVSlot;
        if (Modes.TAAActive) {
            FBarrierBatch Batch;
            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Batch.Flush(CommandList);

            {
                FGpuScope Scope(Backend->DirectProfiler, CommandList, "TAA");
                TemporalAA.Execute(CommandList, Backend->SRVHeap, FrameSlot, Vw.InvViewProjUnjit,
                                   FrameState->PrevViewProj, TAAHistoryBlend,
                                   FrameState->TAARanLastFrame, TAAVarianceGamma, TAASharpness,
                                   TAAMotionBlend, TAAAntiFlicker, TAAStationaryMargin, Vw.CameraPosition,
                                   Vw.NearZ, Vw.FarZ, TAADebugMode);
            }

            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_DEPTH_WRITE);
            Batch.Flush(CommandList);

            PostInput    = TemporalAA.DisplayOutputResource();
            PostInputSRV = TemporalAA.DisplayOutputSRVSlot();
            FrameState->TAARanLastFrame = true;
        } else if (Modes.UpscaleActive && !RRPoisoned) {
            // Modes.RRMode: o passe ativo e o proprio RR (ActiveUp == &DlssRR); ele recebe a cor
            // ruidosa, denoise e upscale no mesmo evaluate.
            // MESMO predicado do bloco de sinal (Modes.RRMode, ja em escopo): recalcular so pelo Denoiser
            // divergia dele — os guides podiam nao estar prontos e este bloco tentava o eval do RR
            // enquanto o GI/reflexao ja tinham sido configurados como crus.
            const bool IsRR = Modes.RRMode;

            FBarrierBatch Batch;
            Batch.Transition(Targets.HDRColorBuffer.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Batch.Transition(Targets.VelocityBuffer.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Batch.TransitionTracked(Targets.UpscaleReactiveMask.Get(), Targets.UpscaleReactiveState,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Batch.TransitionTracked(Targets.UpscaleCompositionMask.Get(), Targets.UpscaleCompositionState,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            if (IsRR) GBuffer.AppendTransitions(Batch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Batch.Flush(CommandList);

            if (IsRR) {
                // Guides de material do RR (albedo difuso/especular, normal-roughness) do G-buffer
                // [A,B,C,Depth] (mesma tabela contigua do deferred) + FrameCB. O specHitDist ja foi
                // extraido no bloco da reflexao (ou fica zerado sem reflexoes). Deixa tudo em NON_PIXEL.
                FGpuScope Scope(Backend->DirectProfiler, CommandList, "DLSS-RR guides");
                RRGuides.RecordGuides(CommandList, Backend->SRVHeap, Backend->SRVHeap.GpuHandle(GBuffer.SRVTableStart()),
                                      _Ctx.FrameCB);
                if (!Modes.ReflectionsActive) RRGuides.ClearSpecHitDist(CommandList, Backend->SRVHeap);
                RRGuides.TransitionForRR(CommandList);
            }

            FUpscaleParams UpParams{};
            UpParams.Color        = Targets.HDRColorBuffer.Get();
            UpParams.Depth        = Targets.DepthBuffer.Get();
            UpParams.Velocity     = Targets.VelocityBuffer.Get();
            UpParams.Reactive     = Targets.UpscaleReactiveMask.Get();
            UpParams.TransparencyAndComposition = Targets.UpscaleCompositionMask.Get();
            UpParams.JitterX      = Vw.JitterPxX;
            UpParams.JitterY      = Vw.JitterPxY;
            UpParams.NearZ        = Vw.NearZ;
            UpParams.FarZ         = Vw.FarZ;
            UpParams.FovYRadians  = Vw.FovY;
            UpParams.AspectRatio  = Vw.Aspect;
            UpParams.DeltaTimeSec = FrameState->LastDeltaTime;
            UpParams.Quality      = UpscalerQuality;
            // Reset one-shot: descarta o historico temporal em troca de modo/denoiser/scene/resize (senao o
            // RR/DLSS reusa acumulacao velha => ghosting). Limpo logo apos o Dispatch.
            UpParams.Reset        = RRResetPending;
            // Matrizes p/ o DLSS (o FSR ignora): projecao unjittered + reprojecao (clip atual -> anterior).
            // O VP anterior ainda nao foi atualizado neste ponto do frame.
            UpParams.ViewToClip     = Vw.ProjUnjittered;
            UpParams.ClipToPrevClip =
                Vw.ViewProjUnjittered.Inverse() * FrameState->PrevViewProj;
            {
                const Mat44 InvView = Vw.View.Inverse();   // view->world: linhas = base da camera em mundo
                UpParams.CamRight = { InvView.M[0][0], InvView.M[0][1], InvView.M[0][2] };
                UpParams.CamUp    = { InvView.M[1][0], InvView.M[1][1], InvView.M[1][2] };
                UpParams.CamFwd   = { InvView.M[2][0], InvView.M[2][1], InvView.M[2][2] };
                UpParams.CamPos   = { InvView.M[3][0], InvView.M[3][1], InvView.M[3][2] };
            }
            if (IsRR) {
                // Guides que so o RR consome (o FSR/DLSS-SR ignoram). WorldToView (row-major, sem jitter)
                // = Vw.View: o RR deriva os specular motion vectors do specHitDist + matrizes world<->view.
                UpParams.DiffuseAlbedo   = RRGuides.DiffuseAlbedo();
                UpParams.SpecularAlbedo  = RRGuides.SpecularAlbedo();
                UpParams.NormalRoughness = RRGuides.NormalRoughness();
                UpParams.SpecHitDist     = RRGuides.SpecHitDist();
                UpParams.WorldToView     = Vw.View;
            }

            bool UpscaleSucceeded = false;
            {
                FGpuScope Scope(Backend->DirectProfiler, CommandList,
                                IsRR ? "DLSS-RR" : (Upscaler == EUpscaler::DLSS ? "DLSS-SR" : "FSR"));
                UpscaleSucceeded = ActiveUp->Dispatch(CommandList, UpParams);
            }
            // O reset e o output so sao consumidos depois de um evaluate completo. Em falha, o
            // post recebe o HDR render-res deste frame e a proxima tentativa continua resetada.
            CaptureState->RRRanThisFrame = IsRR && UpscaleSucceeded;
            if (UpscaleSucceeded) RRResetPending = false;

            // Streamline com state tracking manual pode trocar heaps. Passes seguintes definem
            // root signature e PSO proprios, mas dependem deste rebind dos descriptor heaps.
            {
                ID3D12DescriptorHeap* Heaps[] = { Backend->SRVHeap.Native() };
                CommandList->SetDescriptorHeaps(_countof(Heaps), Heaps);
            }

            Batch.Transition(Targets.HDRColorBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_DEPTH_WRITE);
            Batch.Transition(Targets.VelocityBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            if (IsRR) GBuffer.AppendTransitions(Batch, D3D12_RESOURCE_STATE_RENDER_TARGET);
            Batch.Flush(CommandList);

            if (UpscaleSucceeded) {
                PostInput    = ActiveUp->OutputResource();
                PostInputSRV = ActiveUp->OutputSRVSlot();
            }
            FrameState->TAARanLastFrame = false;
            if (UpscaleSucceeded)
                RRSkipLogged = false; // voltou a avaliar: rearma o aviso p/ a proxima vez
        } else {
            // Eval pulado por debug na cena: arma o reset p/ o proximo eval real nao reprojetar de
            // um historico interrompido (o RR ficou N frames sem ver a cena).
            if (RRPoisoned) {
                RRResetPending = true;
                if (!RRSkipLogged) {
                    LogWarning("Ray Reconstruction pausado: ha debug desenhado na cena "
                               "(visualizador de alvo ou sondas do DDGI). A imagem sai em resolucao "
                               "de render ate o debug sair — desligue-o p/ voltar a avaliar o RR");
                    RRSkipLogged = true;
                }
            }
            FrameState->TAARanLastFrame = false;
        }
        return { PostInput, PostInputSRV };
    }

    // Heatmap de flicker (opcional, troca a imagem), tonemap para o backbuffer, contorno da
    // selecao e a geometria de ferramenta do editor. Fecha o frame no backbuffer.
    void Renderer::RecordPost(FPassContext& _Ctx, FPostInput _In) {
        auto* CommandList     = _Ctx.Cmd;
        const FFrameView& Vw  = *_Ctx.View;
        const u32 FrameSlot   = _Ctx.FrameSlot;
        ID3D12Resource* PostInput = _In.Texture;
        u32 PostInputSRV          = _In.SRVSlot;
        const FSelectionDraw& Sel = _Ctx.Selection;

        if (FlickerMode > 0 && Flicker.IsInitialized()) {
            Flicker.Execute(CommandList, Backend->SRVHeap, PostInputSRV, static_cast<f32>(FlickerMode),
                            FlickerScale, FlickerAlpha, FlickerResetPending,
                            RenderWidth(), RenderHeight());
            FlickerResetPending = false;
            PostInput    = Flicker.OutputResource();
            PostInputSRV = Flicker.OutputSRVSlot();
        }

        FBarrierBatch BackBatch;
        BackBatch.Transition(Backend->SwapChain.CurrentBackBuffer(), D3D12_RESOURCE_STATE_PRESENT,
                             D3D12_RESOURCE_STATE_RENDER_TARGET);
        BackBatch.Flush(CommandList);

        {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "Pós (bloom+tonemap)");
            PostProcessor.Execute(CommandList, Backend->SRVHeap, PostInput, Backend->SwapChain.CurrentRTV(),
                                  PostInputSRV, FrameSlot, Backend->SwapChain.GetWidth(), Backend->SwapChain.GetHeight());
        }

        // Captura: DEPOIS do tonemap e ANTES dos overlays. O contorno de selecao e os gizmos que
        // vem abaixo sao a ferramenta, nao a imagem — um PNG de regressao com a seta do gizmo
        // atravessada muda pixels que nao tem nada a ver com o estimador.
        if (CaptureState->Session.ShouldShoot()) {
            CaptureState->Session.RecordCopy(
                Backend->Device.Native(), CommandList, Backend->SwapChain.CurrentBackBuffer(),
                Backend->SwapChain.GetWidth(), Backend->SwapChain.GetHeight());
            // Aqui tambem estamos depois do RecordResolve do cache, entao esta copia pega a
            // ocupacao que a varredura DESTE frame escreveu — a do anel, feita antes do dispatch,
            // ainda e do frame anterior.
            RadianceCache.RecordStatsCopy(CommandList);
        }

        if (Sel.Renderable >= 0 && Sel.Slot != FSelectionDraw::kNoSlot && Sel.Mesh
            && SelectionOutline.IsInitialized()) {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "Contorno da seleção");
            FSelectionOutline::FDrawItem Item{
                Sel.Mesh, Sel.Mat, Sel.Model * Vw.ViewProjUnjittered
            };
            SelectionOutline.RecordMask(CommandList, Backend->SRVHeap, &Item, 1, FrameSlot);
            auto BackRTV = Backend->SwapChain.CurrentRTV();
            SelectionOutline.RecordOutline(CommandList, Backend->SRVHeap, BackRTV,
                                           Backend->SwapChain.GetWidth(), Backend->SwapChain.GetHeight(), FrameSlot);
        }

        if (DebugDraw.IsInitialized() && !DebugDraw.Empty()) {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "Debug draw (gizmo/ícones)");
            const bool WantDepth = DebugDraw.NeedsSceneDepth() && Targets.DepthSRVSlot != kInvalidSlot;
            FBarrierBatch Batch;
            if (WantDepth) {
                Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                 D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                Batch.Flush(CommandList);
            }
            // Eixos da camera em mundo (colunas da view row-vector) p/ os billboards de icone.
            const Vec3 CamRight{ Vw.View.M[0][0], Vw.View.M[1][0], Vw.View.M[2][0] };
            const Vec3 CamUp   { Vw.View.M[0][1], Vw.View.M[1][1], Vw.View.M[2][1] };
            DebugDraw.Render(CommandList, FrameSlot, Vw.ViewProjUnjittered, Backend->SwapChain.CurrentRTV(),
                             Backend->SwapChain.GetWidth(), Backend->SwapChain.GetHeight(), CamRight, CamUp,
                             WantDepth ? Backend->SRVHeap.GpuHandle(Targets.DepthSRVSlot)
                                       : D3D12_GPU_DESCRIPTOR_HANDLE{});
            if (WantDepth) {
                Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                 D3D12_RESOURCE_STATE_DEPTH_WRITE);
                Batch.Flush(CommandList);
            }
        }
        // (o Clear e da FDebugDrawClearGuard no topo do metodo)

        BackBatch.Transition(Backend->SwapChain.CurrentBackBuffer(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                             D3D12_RESOURCE_STATE_PRESENT);
        BackBatch.Flush(CommandList);
    }

    // Fog de altura + perspectiva aerea, sun shafts e a cortina/gotas de chuva. Tudo isto
    // compoe SOBRE o HDR ja iluminado, lendo o depth da cena — por isso vem depois do forward
    // e antes de qualquer resolve temporal.
    void Renderer::RecordVolumetricsAndRain(FPassContext& _Ctx) {
        auto* CommandList              = _Ctx.Cmd;
        const FEffectiveIndirectPolicy& Policy = *_Ctx.Policy;
        const u32 FrameSlot            = _Ctx.FrameSlot;
        const D3D12_VIEWPORT& Viewport = _Ctx.Viewport;
        const D3D12_RECT& ScissorRect  = _Ctx.Scissor;

        if ((UseHeightFog || UseAerialPerspective) && Fog.IsInitialized()) {
            const D3D12_RESOURCE_STATES FogDepthRead =
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            FBarrierBatch Batch;
            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, FogDepthRead);
            Batch.Flush(CommandList);

            const bool VolFogOn = UseVolumetricFog && UseHeightFog && VolumetricFog.IsInitialized();
            if (VolFogOn) {
                FGpuScope Scope(Backend->DirectProfiler, CommandList, "Volumetric fog");
                SunShadows.EnsureReadableCompute(CommandList);
                LocalShadows.EnsureReadableCompute(CommandList);
                VolumetricFog.Execute(CommandList, Backend->SRVHeap, SunShadows.ConstantsAddress(),
                                      SunShadows.ShadowSRVSlot(),
                                      Policy.DDGIVolumetric ? DDGI.IrradianceAtlasSRV()
                                                            : Targets.DepthSRVSlot,
                                      LightBuffer->GetGPUVirtualAddress() +
                                          static_cast<u64>(FrameSlot) * kMaxLights * sizeof(FGPULight),
                                      LocalShadows.ShadowSRVSlot(),
                                      VolumetricClouds.IsInitialized()
                                          ? VolumetricClouds.ShadowSRV() : Targets.DepthSRVSlot,
                                      Targets.DepthSRVSlot);
            }

            const bool VolShaftsOn = UseSunShafts && SunShafts.IsInitialized() && UseHeightFog;
            if (VolShaftsOn) {
                FGpuScope Scope(Backend->DirectProfiler, CommandList, "Sun shafts");
                SunShadows.EnsureReadable(CommandList);
                SunShafts.RecordVolumetric(CommandList, Backend->SRVHeap, Targets.DepthSRVSlot,
                                           SunShadows.ConstantsAddress(),
                                           SunShadows.ShadowSRVSlot(),
                                           VolumetricClouds.IsInitialized()
                                               ? VolumetricClouds.ShadowSRV()
                                               : Targets.DepthSRVSlot);
                CommandList->RSSetViewports(1, &Viewport);
                CommandList->RSSetScissorRects(1, &ScissorRect);
            }

            Backend->DirectProfiler.Begin(CommandList, "Fog");
            auto Fog_RTV = Targets.HDRRTVHeap.CpuHandle(0);
            CommandList->OMSetRenderTargets(1, &Fog_RTV, FALSE, nullptr);
            Fog.Execute(CommandList, Backend->SRVHeap, Targets.DepthSRVSlot, Atmosphere.AerialVolumeSRV(),
                        SunShafts.IsInitialized() ? SunShafts.VolumetricSRVSlot()
                                                  : Targets.DepthSRVSlot,
                        VolFogOn ? VolumetricFog.IntegratedSRVSlot() : Targets.DepthSRVSlot,
                        Atmosphere.IsInitialized() ? Atmosphere.SkyViewSRV() : Targets.DepthSRVSlot);
            Backend->DirectProfiler.End(CommandList); // Fog

            Batch.Transition(Targets.DepthBuffer.Get(), FogDepthRead,
                             D3D12_RESOURCE_STATE_DEPTH_WRITE);
            Batch.Flush(CommandList);
        }

        if (Weather.Raining() && RainWetness.IsInitialized()) {
            FBarrierBatch Batch;
            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Batch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET);
            Batch.Flush(CommandList);

            Backend->DirectProfiler.Begin(CommandList, "Chuva — cortina/gotas");
            const D3D12_CPU_DESCRIPTOR_HANDLE RainRTVs[] = {
                Targets.HDRRTVHeap.CpuHandle(0), Targets.VelocityRTVHeap.CpuHandle(0)
            };
            CommandList->OMSetRenderTargets(2, RainRTVs, FALSE, nullptr);
            if (Weather.GetCurtainAmount() > 0.001f)
                RainWetness.ExecuteCurtain(CommandList, Backend->SRVHeap, Targets.DepthSRVSlot,
                                           RenderWidth(), RenderHeight());
            RainWetness.ExecuteParticles(CommandList, Backend->SRVHeap, Targets.DepthSRVSlot,
                                         RenderWidth(), RenderHeight());
            Backend->DirectProfiler.End(CommandList); // Chuva — cortina/gotas

            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_DEPTH_WRITE);
            Batch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Batch.Flush(CommandList);
        }

    }

    // Iluminacao da cena: ReSTIR GI e o trace de reflexao, o denoise do indireto, ReSTIR DI com
    // o denoiser dedicado da direta, e o deferred lighting fullscreen que soma tudo sobre o
    // emissivo que o G-buffer ja deixou no HDR.
    void Renderer::RecordSceneLighting(FPassContext& _Ctx) {
        // NRD treats zero as "measure wall-clock time internally". That would make
        // capture history depend on throughput despite a fixed sample index and clock.
        const f32 NrdTimeDeltaMs = CaptureState->Session.SessionActive()
            ? FRendererCaptureState::kDeltaSeconds * 1000.0f : 0.0f;
        auto* CommandList              = _Ctx.Cmd;
        const FFrameModes& Modes       = *_Ctx.Modes;
        const FEffectiveIndirectPolicy& Policy = *_Ctx.Policy;
        const FFrameView& Vw           = *_Ctx.View;
        const u32 FrameSlot            = _Ctx.FrameSlot;
        const auto& DSV                = _Ctx.DSV;
        const D3D12_VIEWPORT& Viewport = _Ctx.Viewport;
        const D3D12_RECT& ScissorRect  = _Ctx.Scissor;
        const auto& Ctx                = _Ctx; // sites que ja liam Ctx.FrameCB
        const auto& VisibleScratch     = _Ctx.Visible;
        const auto ObjectCBBase        = _Ctx.ObjectCBBase;

        if (Modes.ReSTIRGIActive) {
            FBarrierBatch Batch;
            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            GBuffer.AppendTransitions(Batch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Batch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Batch.Flush(CommandList);

            {
                FGpuScope Scope(Backend->DirectProfiler, CommandList, "ReSTIR GI");
                ReSTIRGI.RecordTrace(CommandList, Backend->SRVHeap, &Backend->DirectProfiler);
                if (CaptureState->Session.WantsNrdDiagnostics()) {
                    const auto Sources = ReSTIRGI.CaptureSources();
                    for (u32 I=0;I<Sources.size();++I)
                        CaptureState->Session.RecordNrdSignal(CommandList,7+I,Sources[I].first,Sources[I].second,
                            FrameState->FrameIndex,FrameState->TemporalSampleIndex);
                }
            }

            if (Modes.NrdIndirectMode) {
                if (Modes.ReflectionsActive) {
                    FGpuScope Scope(Backend->DirectProfiler, CommandList, "Reflexos (trace)");
                    Reflections.RecordTrace(CommandList, Backend->SRVHeap, &Backend->DirectProfiler,
                        CaptureState->Session.WantsNrdDiagnostics());
                    if (CaptureState->Session.WantsNrdDiagnostics()) {
                        const auto Terms=Reflections.CaptureHitTermSources();
                        for(u32 I=0;I<Terms.size();++I)
                            CaptureState->Session.RecordNrdSignal(CommandList,13+I,Terms[I].first,Terms[I].second,
                                FrameState->FrameIndex,FrameState->TemporalSampleIndex);
                        const auto Sources = Reflections.CaptureSources();
                        for (u32 I=0;I<Sources.size();++I)
                            CaptureState->Session.RecordNrdSignal(CommandList,10+I,Sources[I].first,Sources[I].second,
                                FrameState->FrameIndex,FrameState->TemporalSampleIndex);
                    }
                }
                Backend->DirectProfiler.Begin(CommandList, "NRD denoise");
                {
                    FGpuScope Scope(Backend->DirectProfiler, CommandList, "Pack GI + reflexos");
                    Nrd.TransitionInputsToWrite(CommandList);
                    ReSTIRGI.RecordNrdPack(CommandList, Backend->SRVHeap);
                    if (Modes.ReflectionsActive) Reflections.RecordNrdPack(CommandList, Backend->SRVHeap);
                    else                   Reflections.RecordNrdSpecZero(CommandList, Backend->SRVHeap);
                }
                {
                    FGpuScope Scope(Backend->DirectProfiler, CommandList, "RELAX indireto");
                    Nrd.SetFrame(Vw.ProjUnjittered, FrameState->NrdPrevProj, Vw.View,
                                 FrameState->NrdPrevView, Vw.JitterPx,
                                 FrameState->PrevJitterPx, FrameState->TemporalSampleIndex,
                                 NrdTimeDeltaMs, &CaptureState->Session);
                    Nrd.RecordCaptureDiagnostics(CaptureState->Session, CommandList, false,
                        FrameState->FrameIndex, FrameState->TemporalSampleIndex);
                    Nrd.Denoise(CommandList);
                    Nrd.RecordCaptureDiagnostics(CaptureState->Session, CommandList, true,
                        FrameState->FrameIndex, FrameState->TemporalSampleIndex);
                }
                {
                    FGpuScope Scope(Backend->DirectProfiler, CommandList, "Saida NRD indireta");
                    Nrd.TransitionOutputToRead(CommandList);
                }
                Backend->DirectProfiler.End(CommandList); // NRD denoise
                ID3D12DescriptorHeap* ReHeaps[] = { Backend->SRVHeap.Native() };
                CommandList->SetDescriptorHeaps(_countof(ReHeaps), ReHeaps);
            }

            // Velocity volta p/ PIXEL porque o TAA a le num passe grafico. Depth e G-buffer NAO
            // voltam p/ DEPTH_WRITE / RENDER_TARGET: ninguem escreve neles daqui ate o deferred
            // logo abaixo, que os quer em leitura combinada. O round-trip custava 2 barreiras por
            // MRT + 2 no depth por frame sem nenhum escritor no meio, e o DEPTH_WRITE ainda podia
            // disparar decompress/resummarize em alguns drivers.
            Batch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Batch.Flush(CommandList);
        }

        {
            constexpr D3D12_RESOURCE_STATES DeferredReadState =
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            const bool ReSTIRDIOn = Modes.ReSTIRDIActiveFrame;
            // O G-buffer rastreia o proprio estado (AppendTransitions so recebe o alvo); o depth
            // nao, entao o estado de origem depende de o bloco do ReSTIR ter rodado — ele deixa o
            // depth em NON_PIXEL de proposito, em vez de devolver p/ DEPTH_WRITE.
            const D3D12_RESOURCE_STATES DepthBefore =
                Modes.ReSTIRGIActive ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                               : D3D12_RESOURCE_STATE_DEPTH_WRITE;
            FBarrierBatch Batch;
            GBuffer.AppendTransitions(Batch, DeferredReadState);
            Batch.Transition(Targets.DepthBuffer.Get(), DepthBefore, DeferredReadState);
            // O PS deferred nao usa velocity, mas o Pass A do ReSTIR DI usa em compute. So amplie
            // o estado quando esse consumidor existir, evitando uma barreira no caminho legado.
            if (ReSTIRDIOn)
                Batch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState, DeferredReadState);
            Batch.Flush(CommandList);

            // ReSTIR DI roda ANTES do deferred. DeferredReadState inclui NON_PIXEL, exigido para
            // G-buffer/depth, e o alvo precisa estar pronto quando o PS o somar. Um unico modo
            // manda no dispatch e no gate do shader: divergir dobra ou apaga a luz.
            if (ReSTIRDIOn) {
                {
                    FGpuScope Scope(Backend->DirectProfiler, CommandList, "ReSTIR DI");
                    ReSTIRDI.SetRayEpsilons(RayEps);
                    ReSTIRDI.UpdatePerFrame(FrameSlot, Vw.InvViewProjFull, Vw.View,
                                            FrameState->PrevViewProj,
                                            Vw.CameraPosition, RaytracingScene.TlasOrigin(),
                                            RenderWidth(), RenderHeight(), FrameState->TemporalSampleIndex,
                                            FrameLightCount, kRTMaskShadowFull,
                                            /*EnableTemporalPermutation=*/Modes.RRMode,
                                            TemporalMotion.InstanceCount(),
                                            Modes.MotionHistoryValidThisFrame,
                                            MeshLights.LightCount(), TemporalMotion.IdentityParams());
                    ReSTIRDI.Record(CommandList, Backend->SRVHeap, &Backend->DirectProfiler);
                }

                if (Modes.NrdDirectMode) {
                    FGpuScope Scope(Backend->DirectProfiler, CommandList, "NRD direta");
                    {
                        FGpuScope ChildScope(Backend->DirectProfiler, CommandList, "Pack direto");
                        NrdDirect.TransitionInputsToWrite(CommandList);
                        ReSTIRDI.RecordNrdPack(CommandList, Backend->SRVHeap);
                    }
                    {
                        FGpuScope ChildScope(Backend->DirectProfiler, CommandList, "RELAX direto");
                        NrdDirect.SetFrame(Vw.ProjUnjittered, FrameState->NrdPrevProj, Vw.View,
                                           FrameState->NrdPrevView, Vw.JitterPx,
                                           FrameState->PrevJitterPx,
                                           FrameState->TemporalSampleIndex, NrdTimeDeltaMs, nullptr);
                        NrdDirect.Denoise(CommandList);
                    }
                    {
                        FGpuScope ChildScope(Backend->DirectProfiler, CommandList, "Composite direto");
                        NrdDirect.TransitionOutputToRead(CommandList);
                        // O NRD liga seu heap privado; o composite pertence ao heap da engine.
                        ID3D12DescriptorHeap* ReHeaps[] = { Backend->SRVHeap.Native() };
                        CommandList->SetDescriptorHeaps(_countof(ReHeaps), ReHeaps);
                        ReSTIRDI.RecordNrdComposite(CommandList, Backend->SRVHeap);
                    }
                }

                // Os consumidores posteriores historicamente partem de PIXEL (inclusive o bloco
                // de upscale, que usa barreira explicita). Nao deixe o estado combinado vazar.
                FBarrierBatch RestoreVelocity;
                RestoreVelocity.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                                   D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                RestoreVelocity.Flush(CommandList);
            }
            auto SceneRTV = Targets.HDRRTVHeap.CpuHandle(0);
            CommandList->OMSetRenderTargets(1, &SceneRTV, FALSE, nullptr);
            CommandList->RSSetViewports(1, &Viewport);
            CommandList->RSSetScissorRects(1, &ScissorRect);
            PipelineState.BindGraphicsRoot(CommandList, Backend->SRVHeap);
            CommandList->SetGraphicsRootConstantBufferView(
                0, Ctx.FrameCB);
            CommandList->SetGraphicsRootDescriptorTable(2, Backend->SRVHeap.GpuHandle(GBuffer.SRVTableStart()));
            CommandList->SetGraphicsRootDescriptorTable(3, Backend->SRVHeap.GpuHandle(IBLTableStart));
            CommandList->SetGraphicsRootConstantBufferView(5, SunShadows.ConstantsAddress());
            CommandList->SetGraphicsRootDescriptorTable(6, Backend->SRVHeap.GpuHandle(SunShadows.ShadowSRVSlot()));
            {
                const u32 GITable = Policy.DDGISurface ? DDGI.SceneGITableStart()
                                                       : IBLTableStart;
                CommandList->SetGraphicsRootDescriptorTable(7, Backend->SRVHeap.GpuHandle(GITable));
            }
            {
                const u32 AOTable = AO.IsReady() ? AO.AOSRVSlot() : IBLTableStart;
                CommandList->SetGraphicsRootDescriptorTable(8, Backend->SRVHeap.GpuHandle(AOTable));
            }
            {
                const u32 ReSTIRTable = Modes.ReSTIRGIActive ? ReSTIRGI.GITexSRVSlot() : IBLTableStart;
                CommandList->SetGraphicsRootDescriptorTable(9, Backend->SRVHeap.GpuHandle(ReSTIRTable));
            }
            {
                // t20. Fallback no IBLTableStart quando inativo — descritor VALIDO, exatamente como
                // o t16 do ReSTIR e o t14 do AO fazem: a root sig exige a tabela ligada mesmo que o
                // shader nao a leia (LightParams.w = 0 fecha a leitura).
                const u32 DirectLocalTable = ReSTIRDIOn ? ReSTIRDI.OutputSRVSlot()
                                                        : IBLTableStart;
                CommandList->SetGraphicsRootDescriptorTable(12, Backend->SRVHeap.GpuHandle(DirectLocalTable));
            }
            {
                // t21. Mesmo padrao: descritor VALIDO sempre; AtmoLightParams.w fecha a leitura
                // quando a atmosfera esta off ou o caminho por pixel esta desligado.
                const u32 AtmoTable = Atmosphere.IsInitialized()
                    ? Atmosphere.TransmittanceSRV() : IBLTableStart;
                CommandList->SetGraphicsRootDescriptorTable(13, Backend->SRVHeap.GpuHandle(AtmoTable));
            }
            CommandList->SetGraphicsRootShaderResourceView(
                10, LightBuffer->GetGPUVirtualAddress() +
                    static_cast<u64>(FrameSlot) * kMaxLights * sizeof(FGPULight));
            {
                const u32 LocalShadowTable = LocalShadows.IsInitialized()
                    ? LocalShadows.ShadowSRVSlot() : IBLTableStart;
                CommandList->SetGraphicsRootDescriptorTable(11, Backend->SRVHeap.GpuHandle(LocalShadowTable));
            }
            Backend->DirectProfiler.Begin(CommandList, "Deferred lighting");
            // Aditivo (soma sobre o emissivo do geometry pass); nas views de debug SSAO/GI o
            // shader retorna a visualizacao inteira -> PSO opaco p/ substituir a tela.
            const bool DeferredDebugView = AODebug || (Policy.DDGISurface && GIDebug);
            CommandList->SetPipelineState(DeferredDebugView
                ? PipelineState.PSODeferredLightingDebug()
                : PipelineState.PSODeferredLighting());
            CommandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            CommandList->IASetVertexBuffers(0, 0, nullptr);
            CommandList->IASetIndexBuffer(nullptr);
            CommandList->DrawInstanced(3, 1, 0, 0);
            Backend->DirectProfiler.End(CommandList);

            const u32 PointGIFlags =
                (GIChebyshev ? 1u : 0u) |
                (GISkipInactiveProbes ? 2u : 0u) |
                (GISkipInactiveFallback ? 4u : 0u);
            DDGIDebugPass.RecordPointDiagnostic(
                FrameSlot, CommandList, Backend->SRVHeap, DDGI,
                Vw.InvViewProjFull, Vw.CameraPosition,
                RenderWidth(), RenderHeight(), PointGIFlags);

            Batch.Transition(Targets.DepthBuffer.Get(), DeferredReadState,
                             D3D12_RESOURCE_STATE_DEPTH_WRITE);
            GBuffer.AppendTransitions(Batch, D3D12_RESOURCE_STATE_RENDER_TARGET);
            Batch.Flush(CommandList);
        }

        if (ObjectPicker.HasPendingRequest()) {
            {
                // A tabela de identidades e do FRAME: o readback chega depois, e a resposta tem de
                // vir de quem o objeto ERA aqui, nao de quem ocupa aquela posicao la na frente.
                std::vector<FObjectPicker::FDrawItem> PickItems;
                auto& PickIds = ObjectPicker.Identities();
                PickItems.reserve(VisibleScratch.size());
                PickIds.clear();
                PickIds.reserve(VisibleScratch.size());
                for (const FVisibleItem& V : VisibleScratch) {
                    PickIds.push_back({ V.R->GpuHandle, V.R->Id });
                    PickItems.push_back({ V.R->Mesh, V.Mat,
                                          ObjectCBBase + static_cast<u64>(V.Slot) * sizeof(ObjectConstants),
                                          V.R->GpuHandle.Slot,
                                          EncodeCapturedIdentity(PickIds.size() - 1) });
                }
                // O picking COMPOE a MVP, entao precisa das matrizes de view — ao contrario das
                // sombras e da chuva, que recebem a projecao pronta. Sem o CBV ele cai no
                // classico inteiro, que e o que o proprio RecordIDPass confere.
                const bool PickVsBindless = UseBindlessTransforms && InstanceTable.IsBuilt() &&
                                            ViewMatricesCB != nullptr;
                ObjectPicker.RecordIDPass(CommandList, Backend->SRVHeap,
                                          PickItems.data(), PickItems.size(),
                                          PickVsBindless,
                                          PickVsBindless ? InstanceTable.TransformSrv()
                                                         : FTextureSRVHeap::kInvalidSlot,
                                          PickVsBindless
                                              ? ViewMatricesCB->GetGPUVirtualAddress() +
                                                    static_cast<u64>(FrameSlot %
                                                        FCommandQueue::kFramesInFlight) *
                                                        sizeof(FGpuViewMatricesSlice)
                                              : 0);

                auto SceneRTV = Targets.HDRRTVHeap.CpuHandle(0);
                CommandList->OMSetRenderTargets(1, &SceneRTV, FALSE, &DSV);
                CommandList->RSSetViewports(1, &Viewport);
                CommandList->RSSetScissorRects(1, &ScissorRect);
                PipelineState.BindGraphicsRoot(CommandList, Backend->SRVHeap);
                CommandList->SetGraphicsRootConstantBufferView(
                    0, Ctx.FrameCB);
                CommandList->SetGraphicsRootConstantBufferView(5, SunShadows.ConstantsAddress());
                CommandList->SetGraphicsRootDescriptorTable(6, Backend->SRVHeap.GpuHandle(SunShadows.ShadowSRVSlot()));
            }
        }

        // Visualizador ANTES do resolve: ele le a tabela como os traces a deixaram neste frame.
        // Depois do resolve mostraria o estado ja envelhecido/despejado, que nao e o que as
        // consultas do frame enxergaram.
        if (Modes.RadianceCacheDebugActive) {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "Radiance cache (debug)");

            // O deferred devolve depth para DEPTH_WRITE e a normal pode estar em RENDER_TARGET
            // quando GTAO esta off. O compute precisa dos dois em NON_PIXEL; restaure exatamente
            // os estados de entrada porque os passes seguintes partem desse contrato.
            const D3D12_RESOURCE_STATES NormalBefore = Targets.NormalBufferState;
            FBarrierBatch Inputs;
            Inputs.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Inputs.TransitionTracked(Targets.NormalBuffer.Get(), Targets.NormalBufferState,
                                     D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Inputs.Flush(CommandList);

            RadianceCache.RecordDebug(CommandList, Backend->SRVHeap, Vw.InvViewProjFull,
                                      Vw.CameraPosition, FrameSlot);

            FBarrierBatch Restore;
            Restore.Transition(Targets.DepthBuffer.Get(),
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                               D3D12_RESOURCE_STATE_DEPTH_WRITE);
            Restore.TransitionTracked(Targets.NormalBuffer.Get(), Targets.NormalBufferState,
                                      NormalBefore);
            Restore.Flush(CommandList);
        }

        // Resolve do world radiance cache: DEPOIS de todos os traces do frame, porque e aqui que
        // a acumulacao vira o valor que o proximo frame vai consultar. Rodar antes leria um
        // acumulador vazio e, pior, zeraria o que os traces acabaram de escrever.
        if (RadianceCache.IsActive(Modes)) {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "Radiance cache (resolve)");
            RadianceCache.RecordResolve(CommandList, Backend->SRVHeap);
        }
    }

    // Tudo que compoe SOBRE a cena ja iluminada e ainda le/escreve o HDR em resolucao de render:
    // composite das reflexoes, superficie da agua (com as copias de cor/depth e a cadeia de mips
    // antes), translucidos em forward blend e as nuvens volumetricas.
    void Renderer::RecordForwardAndClouds(FPassContext& _Ctx) {
        auto* CommandList              = _Ctx.Cmd;
        const FFrameModes& Modes       = *_Ctx.Modes;
        const FEffectiveIndirectPolicy& Policy = *_Ctx.Policy;
        const auto& DSV                = _Ctx.DSV;
        const D3D12_VIEWPORT& Viewport = _Ctx.Viewport;
        const D3D12_RECT& ScissorRect  = _Ctx.Scissor;
        const auto& Ctx                = _Ctx;
        const auto& VisibleScratch     = _Ctx.Visible;
        const auto ObjectCBBase        = _Ctx.ObjectCBBase;

        if (Modes.ReflectionsActive) {
            CommandList->OMSetRenderTargets(0, nullptr, FALSE, nullptr);

            const D3D12_RESOURCE_STATES ReadState =
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE | D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            FBarrierBatch Batch;
            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, ReadState);
            GBuffer.AppendTransitions(Batch, ReadState);
            Batch.Flush(CommandList);

            {
                FGpuScope Scope(Backend->DirectProfiler, CommandList, "Reflexos (composite)");
                if (!Modes.NrdIndirectMode) Reflections.RecordTrace(CommandList, Backend->SRVHeap);
                // RR: extrai o hitDist especular do Resolved ENQUANTO ele esta NON_PIXEL (o composite
                // cru abaixo o transiciona p/ PIXEL). O RecordTrace acima parou no Resolved (RawSpec).
                if (Modes.RRMode)
                    RRGuides.RecordSpecHitDist(CommandList, Backend->SRVHeap,
                                               Backend->SRVHeap.GpuHandle(Reflections.GetResolvedSRVSlot()),
                                               Ctx.FrameCB);
                Reflections.RecordComposite(CommandList, Backend->SRVHeap, Targets.HDRRTVHeap.CpuHandle(0),
                                            RenderWidth(), RenderHeight());
            }

            Batch.Transition(Targets.DepthBuffer.Get(), ReadState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            GBuffer.AppendTransitions(Batch, D3D12_RESOURCE_STATE_RENDER_TARGET);
            Batch.Flush(CommandList);

            auto SceneRTV = Targets.HDRRTVHeap.CpuHandle(0);
            CommandList->OMSetRenderTargets(1, &SceneRTV, FALSE, &DSV);
            CommandList->RSSetViewports(1, &Viewport);
            CommandList->RSSetScissorRects(1, &ScissorRect);
            PipelineState.BindGraphicsRoot(CommandList, Backend->SRVHeap);
            CommandList->SetGraphicsRootConstantBufferView(
                0, Ctx.FrameCB);
            CommandList->SetGraphicsRootConstantBufferView(5, SunShadows.ConstantsAddress());
            CommandList->SetGraphicsRootDescriptorTable(6, Backend->SRVHeap.GpuHandle(SunShadows.ShadowSRVSlot()));
        }

        if (UseWater && Water.IsInitialized() && Modes.WaterSceneCopiesReady) {
            CommandList->OMSetRenderTargets(0, nullptr, FALSE, nullptr);

            FBarrierBatch Batch;
            Batch.Transition(Targets.HDRColorBuffer.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET,
                             D3D12_RESOURCE_STATE_COPY_SOURCE);
            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                             D3D12_RESOURCE_STATE_COPY_SOURCE);
            Batch.TransitionTracked(Targets.SceneColorCopy.Get(), Targets.SceneColorMipStates[0],
                                    D3D12_RESOURCE_STATE_COPY_DEST, 0);
            Batch.TransitionTracked(Targets.SceneDepthCopy.Get(), Targets.SceneDepthCopyState,
                                    D3D12_RESOURCE_STATE_COPY_DEST);
            Batch.Flush(CommandList);

            D3D12_TEXTURE_COPY_LOCATION ColorDst{};
            ColorDst.pResource        = Targets.SceneColorCopy.Get();
            ColorDst.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            ColorDst.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION ColorSrc{};
            ColorSrc.pResource        = Targets.HDRColorBuffer.Get();
            ColorSrc.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            ColorSrc.SubresourceIndex = 0;
            CommandList->CopyTextureRegion(&ColorDst, 0, 0, 0, &ColorSrc, nullptr);
            CommandList->CopyResource(Targets.SceneDepthCopy.Get(), Targets.DepthBuffer.Get());

            Batch.Transition(Targets.HDRColorBuffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                             D3D12_RESOURCE_STATE_RENDER_TARGET);
            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                             D3D12_RESOURCE_STATE_DEPTH_WRITE);
            constexpr D3D12_RESOURCE_STATES SceneCopyRead =
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            Batch.TransitionTracked(Targets.SceneColorCopy.Get(), Targets.SceneColorMipStates[0],
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, 0);
            Batch.TransitionTracked(Targets.SceneDepthCopy.Get(), Targets.SceneDepthCopyState, SceneCopyRead);
            Batch.Flush(CommandList);

            if (Targets.SceneColorMipCount > 1) {
                Targets.SceneColorMipPSO.Bind(CommandList);
                const u32 Constants[8] = {
                    RenderWidth(), RenderHeight(), 0u, 0u, 0u, 0u, 0u, 0u };
                CommandList->SetComputeRoot32BitConstants(0, _countof(Constants), Constants, 0);

                for (u32 Mip = 1; Mip < Targets.SceneColorMipCount; ++Mip) {
                    Batch.TransitionTracked(Targets.SceneColorCopy.Get(), Targets.SceneColorMipStates[Mip],
                                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, Mip);
                    Batch.Flush(CommandList);

                    CommandList->SetComputeRootDescriptorTable(
                        1, Backend->SRVHeap.GpuHandle(Targets.SceneColorMipSRVStart + Mip - 1));
                    CommandList->SetComputeRootDescriptorTable(
                        2, Backend->SRVHeap.GpuHandle(Targets.SceneColorMipUAVStart + Mip));
                    const u32 MipWidth  = std::max(1u, RenderWidth() >> Mip);
                    const u32 MipHeight = std::max(1u, RenderHeight() >> Mip);
                    CommandList->Dispatch((MipWidth + 7u) / 8u, (MipHeight + 7u) / 8u, 1);

                    Batch.TransitionTracked(Targets.SceneColorCopy.Get(), Targets.SceneColorMipStates[Mip],
                                            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, Mip);
                    Batch.Flush(CommandList);
                }
            }

            // O water base usa a mesma copia para refracao no PS, enquanto o trace de reflexo
            // usa a piramide no compute. Encerrar todos os subrecursos no estado combinado evita
            // uma transicao do recurso inteiro sobre estados divergentes.
            for (u32 Mip = 0; Mip < Targets.SceneColorMipCount; ++Mip)
                Batch.TransitionTracked(Targets.SceneColorCopy.Get(), Targets.SceneColorMipStates[Mip],
                                        SceneCopyRead, Mip);
            Batch.Flush(CommandList);

            auto HDR_RTV_Rebind = Targets.HDRRTVHeap.CpuHandle(0);
            CommandList->OMSetRenderTargets(1, &HDR_RTV_Rebind, FALSE, &DSV);
        }
        if (UseWater && Water.IsInitialized()) {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "Água — superfície");

            FBarrierBatch WaterBatch;
            WaterBatch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                         D3D12_RESOURCE_STATE_RENDER_TARGET);
            WaterBatch.Flush(CommandList);
            const bool WaterReflectionsActive = Modes.DedicatedWaterReflections;
            const bool ForceFullWaterOutputs = Modes.RRMode || Water.GetGuideInvisible() ||
                Water.GetDebugMode() == FWaterRenderer::EDebugMode::Wireframe;
            FWaterRenderer::EOutputMode WaterOutputMode;
            if (Modes.RRMode) {
                WaterOutputMode = FWaterRenderer::EOutputMode::RayReconstruction;
            } else if (WaterReflectionsActive) {
                WaterOutputMode = FWaterRenderer::EOutputMode::ReflectionGuides;
            } else {
                WaterOutputMode = ForceFullWaterOutputs
                    ? FWaterRenderer::EOutputMode::RayReconstruction
                    : (Modes.UpscaleActive ? FWaterRenderer::EOutputMode::TemporalMasks
                                     : FWaterRenderer::EOutputMode::Base);
            }
            D3D12_CPU_DESCRIPTOR_HANDLE WaterRTVs[8] = {
                Targets.HDRRTVHeap.CpuHandle(0), Targets.VelocityRTVHeap.CpuHandle(0) };
            u32 WaterRTVCount = 2;
            if (WaterOutputMode == FWaterRenderer::EOutputMode::TemporalMasks) {
                WaterRTVs[2] = Targets.UpscaleMaskRTVHeap.CpuHandle(0);
                WaterRTVs[3] = Targets.UpscaleMaskRTVHeap.CpuHandle(1);
                WaterRTVCount = 4;
            } else if (WaterOutputMode == FWaterRenderer::EOutputMode::RayReconstruction) {
                RRGuides.PrepareSpecHitForWater(CommandList);
                WaterRTVs[2] = GBuffer.RTVHandle(0);
                WaterRTVs[3] = GBuffer.RTVHandle(1);
                WaterRTVs[4] = GBuffer.RTVHandle(2);
                WaterRTVs[5] = Targets.UpscaleMaskRTVHeap.CpuHandle(0);
                WaterRTVs[6] = Targets.UpscaleMaskRTVHeap.CpuHandle(1);
                WaterRTVs[7] = RRGuides.SpecHitRTV();
                WaterRTVCount = 8;
            } else if (WaterOutputMode == FWaterRenderer::EOutputMode::ReflectionGuides) {
                WaterRTVs[2] = GBuffer.RTVHandle(0);
                WaterRTVs[3] = GBuffer.RTVHandle(1);
                WaterRTVs[4] = GBuffer.RTVHandle(2);
                WaterRTVs[5] = Targets.UpscaleMaskRTVHeap.CpuHandle(0);
                WaterRTVs[6] = Targets.UpscaleMaskRTVHeap.CpuHandle(1);
                WaterRTVCount = 7;
            }
            CommandList->OMSetRenderTargets(WaterRTVCount, WaterRTVs, FALSE, &DSV);

            const u32 WaterReflCube =
                (UseAtmosphereSky && Atmosphere.IsInitialized())
                    ? Atmosphere.SkyReflectionSRV()
                    : HDREnv.SpecularSRV();
            const u32 OceanDispSlots[kOceanCascades] = {
                Ocean[0].SRVSlot(), Ocean[1].SRVSlot(), Ocean[2].SRVSlot() };
            const u32 OceanPreviousDispSlots[kOceanCascades] = {
                Ocean[0].PreviousSRVSlot(), Ocean[1].PreviousSRVSlot(),
                Ocean[2].PreviousSRVSlot() };
            const u32 OceanNormalSlots[kOceanCascades] = {
                Ocean[0].NormalSRVSlot(), Ocean[1].NormalSRVSlot(), Ocean[2].NormalSRVSlot() };
            Water.RenderSurface(CommandList, Backend->SRVHeap, WaterReflCube, OceanDispSlots,
                                OceanPreviousDispSlots, OceanNormalSlots, Targets.SceneCopyTableStart,
                                SunShadows.ConstantsAddress(),
                                SunShadows.ShadowSRVSlot(), WaterOutputMode);

            if (WaterReflectionsActive) {
                WaterBatch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                WaterBatch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                GBuffer.AppendTransitions(WaterBatch, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                WaterBatch.Flush(CommandList);

                Reflections.RecordWaterTrace(CommandList, Backend->SRVHeap, &Backend->DirectProfiler);
                if (Modes.RRMode) {
                    RRGuides.RecordWaterSpecHitDist(
                        CommandList, Backend->SRVHeap,
                        Backend->SRVHeap.GpuHandle(Reflections.GetWaterSpecHitTable()),
                        Ctx.FrameCB);
                }
                Reflections.RecordWaterComposite(CommandList, Backend->SRVHeap, Targets.HDRRTVHeap.CpuHandle(0),
                                                 RenderWidth(), RenderHeight());

                WaterBatch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                      D3D12_RESOURCE_STATE_DEPTH_WRITE);
                GBuffer.AppendTransitions(WaterBatch, D3D12_RESOURCE_STATE_RENDER_TARGET);
                WaterBatch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                WaterBatch.Flush(CommandList);
            } else {
                WaterBatch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                WaterBatch.Flush(CommandList);
            }
            auto PostWaterRTV = Targets.HDRRTVHeap.CpuHandle(0);
            CommandList->OMSetRenderTargets(1, &PostWaterRTV, FALSE, &DSV);
        }

        // Transparencias foreground sao compostas depois da agua: nao contaminam a copia usada
        // pela refracao e passam a testar contra a profundidade real da superficie.
        {
            bool AnyBlend = false;
            for (const FVisibleItem& V : VisibleScratch)
                if (V.Mat->Blend) { AnyBlend = true; break; }
            if (AnyBlend) {
                FGpuScope Scope(Backend->DirectProfiler, CommandList, "Translúcidos");
                FBarrierBatch BlendBatch;
                BlendBatch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                             D3D12_RESOURCE_STATE_RENDER_TARGET);
                BlendBatch.Flush(CommandList);
                D3D12_CPU_DESCRIPTOR_HANDLE BlendRTVs[4] = {
                    Targets.HDRRTVHeap.CpuHandle(0), Targets.UpscaleMaskRTVHeap.CpuHandle(0),
                    Targets.UpscaleMaskRTVHeap.CpuHandle(1), Targets.VelocityRTVHeap.CpuHandle(0) };
                CommandList->OMSetRenderTargets(_countof(BlendRTVs), BlendRTVs, FALSE, &DSV);
                CommandList->RSSetViewports(1, &Viewport);
                CommandList->RSSetScissorRects(1, &ScissorRect);
                PipelineState.BindGraphicsRoot(CommandList, Backend->SRVHeap);
                CommandList->SetGraphicsRootConstantBufferView(
                    0, Ctx.FrameCB);
                CommandList->SetGraphicsRootDescriptorTable(3, Backend->SRVHeap.GpuHandle(IBLTableStart));
                CommandList->SetGraphicsRootConstantBufferView(5, SunShadows.ConstantsAddress());
                CommandList->SetGraphicsRootDescriptorTable(
                    6, Backend->SRVHeap.GpuHandle(SunShadows.ShadowSRVSlot()));
                {
                    // Translucidos: ambiente difuso do ForwardBlend, que nao recebe a textura do
                    // ReSTIR GI — por isso superficie, e nao volumetrico.
                    const u32 GITable = Policy.DDGISurface
                        ? DDGI.SceneGITableStart() : IBLTableStart;
                    CommandList->SetGraphicsRootDescriptorTable(7, Backend->SRVHeap.GpuHandle(GITable));
                }
                {
                    const u32 AtmoTable = Atmosphere.IsInitialized()
                        ? Atmosphere.TransmittanceSRV() : IBLTableStart;
                    CommandList->SetGraphicsRootDescriptorTable(13, Backend->SRVHeap.GpuHandle(AtmoTable));
                }
                // O D9 deixa translucidos no fallback da SUBMISSAO — eles nao entram no caminho
                // indirect/GPU-driven. Ler o transform da tabela e outro eixo: nao torna o passe
                // GPU-driven, e sem ele o `objectConstantBytes` nunca chega a zero, porque quem
                // escreve o CB e o laco de montagem, que nao sabe qual passe vai consumir.
                const bool BlendVsBindless = BeginBindlessTransforms(CommandList, _Ctx.FrameSlot);
                CommandList->SetPipelineState(BlendVsBindless
                                                  ? PipelineState.PSOForwardBlendVsBindless()
                                                  : PipelineState.PSOForwardBlend());
                CommandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                FDrawSubmitCache Submit;
                Submit.Stats = &CpuStatsBuilding.Pass(ESubmitPass::Translucent);
                Submit.TransformBindless      = BlendVsBindless;
                Submit.TransformRootIndex     = FPipelineState::kObjectCBRootIndex;
                Submit.DrawConstantsRootIndex = FPipelineState::kMaterialRootIndex;
                Submit.ObjectCBBase           = ObjectCBBase;
                Submit.ObjectCBStride         = sizeof(ObjectConstants);
                FCpuScopeTimer SubmitTimer(CpuStatsBuilding.SubmitMs);
                for (auto It = VisibleScratch.rbegin(); It != VisibleScratch.rend(); ++It) {
                    ++Submit.Stats->Considered;
                    if (!It->Mat->Blend) continue;
                    Submit.BindTransform(CommandList, It->Slot, It->R->GpuHandle.Slot);
                    Submit.BindMaterial(CommandList, Backend->SRVHeap, It->Mat);
                    Submit.DrawMesh(CommandList, It->R->Mesh);
                }
                BlendBatch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                             D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
                BlendBatch.Flush(CommandList);
            }
        }

        if (UseClouds && VolumetricClouds.IsInitialized()) {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "Nuvens");

            const D3D12_RESOURCE_STATES CloudReadState =
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
                D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
            FBarrierBatch Batch;
            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, CloudReadState);
            Batch.Flush(CommandList);

            VolumetricClouds.RecordRaymarch(CommandList, Backend->SRVHeap, Targets.DepthSRVSlot);

            auto CloudRTV = Targets.HDRRTVHeap.CpuHandle(0);
            CommandList->OMSetRenderTargets(1, &CloudRTV, FALSE, nullptr); // sem DSV: depth e SRV
            VolumetricClouds.Composite(CommandList, Backend->SRVHeap, Targets.DepthSRVSlot);

            Batch.Transition(Targets.DepthBuffer.Get(), CloudReadState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            Batch.Flush(CommandList);
        }
    }

    // CSM do sol (com o cache de casters estaticos) e as sombras locais de spot/point.
    void Renderer::RecordShadows(FPassContext& _Ctx, const FLocalShadowJobs& _Jobs) {
        auto* CommandList              = _Ctx.Cmd;
        const FFrameModes& Modes       = *_Ctx.Modes;
        const FFrameView& Vw           = *_Ctx.View;
        const FFrameLighting& Lt       = *_Ctx.Light;
        const u32 FrameSlot            = _Ctx.FrameSlot;
        const auto& DSV                = _Ctx.DSV;
        const D3D12_VIEWPORT& Viewport = _Ctx.Viewport;
        const D3D12_RECT& ScissorRect  = _Ctx.Scissor;
        const auto& Ctx                = _Ctx;
        const auto& AllItems           = _Ctx.All;
        const auto ObjectCBBase        = _Ctx.ObjectCBBase;
        const auto& LocalShadowJobs    = _Jobs.Spot;
        const auto& LocalCubeJobs      = _Jobs.Cube;
        const bool ShadowBindless      = UseBindlessMaterials && MaterialTable.IsBuilt() &&
                                         BindlessMaterialsReady();
        const u32 MaterialTableSrv     = ShadowBindless
            ? MaterialTable.Srv() : FTextureSRVHeap::kInvalidSlot;
        // O caster le UMA coluna: sem motion vector e com a LightViewProj por cascata, nem
        // PrevTransform nem o CBV de view entram no caminho de sombra.
        const bool ShadowVsBindless    = ShadowBindless && UseBindlessTransforms &&
                                         InstanceTable.IsBuilt();
        const u32 TransformTableSrv    = ShadowVsBindless
            ? InstanceTable.TransformSrv() : FTextureSRVHeap::kInvalidSlot;

        // As duas listas chegam agrupadas por material. Resolver uma vez por grupo evita
        // reintroduzir uma busca no unordered_map por caster no caminho que existe para baixar
        // o custo de submissao. Opacos ficam em zero: eles nao pedem material no shader.
        auto AssignMaterialRows = [&](auto& _Casters) {
            if (!ShadowBindless) return;
            const FMaterial* LastMat = nullptr;
            u32 LastRow = FGpuMaterialTable::kDefaultRow;
            for (auto& Caster : _Casters) {
                if (!Caster.Mat || Caster.Mat->Constants.AlphaTest == 0) continue;
                if (Caster.Mat != LastMat) {
                    LastMat = Caster.Mat;
                    LastRow = MaterialTable.RowOf(LastMat);
                }
                Caster.MaterialRow = LastRow;
            }
        };

        {
            const f32 ShadowNoiseFrame = (Modes.TAAActive || Modes.UpscaleActive)
                ? static_cast<f32>(FrameState->TemporalSampleIndex % 64u) : 0.0f;
            SunShadows.UpdatePerFrame(FrameSlot, UseSunShadows, Vw.View, Vw.CameraPosition,
                                      Vw.FovY, Vw.Aspect, Lt.KeyDir, Vw.NearZ, ShadowNoiseFrame,
                                      SceneState->Scene.StaticCastersVersion());
            if (UseSunShadows) {
                // Normal indirect path: construct/sort ONLY the complement already partitioned
                // by BuildDrawLists. The full list is materialized once only on CPU refusal.
                std::vector<FSunShadows::FShadowDrawItem> Casters;
                std::vector<FSunShadows::FShadowDrawItem> FullCasters;
                bool FullReady = false;
                FSunShadows::FIndirectCasters Indirect;
                auto BuildCasters = [&](std::span<const FDrawItem> Source,
                                        std::vector<FSunShadows::FShadowDrawItem>& Out) {
                // Assembly/sort only. Normal preparation happens before SubmitMs. On the rare
                // CPU refusal this scope is nested in submit; FullListBuilds identifies that frame.
                FCpuScopeTimer ShadowListTimer(CpuStatsBuilding.ShadowListsMs);
                Out.reserve(Source.size());
                for (const FDrawItem& A : Source) {
                    // Translucido nao projeta sombra opaca (vidro deixa o sol entrar).
                    if (A.Mat && A.Mat->Blend) continue;
                    // Durante o arraste, trate o objeto como dinamico para preservar o cache CSM.
                    const bool Dyn = A.R->Mobility == EMobility::Dynamic ||
                                     (SceneState->DraggingRenderableId != 0 &&
                                      A.R->Id == SceneState->DraggingRenderableId);
                    Out.push_back({ A.R->Mesh, A.Mat,
                                        ObjectCBBase + static_cast<u64>(A.Slot) * sizeof(ObjectConstants),
                                        A.R->GpuHandle.Slot,
                                        A.R->AABBMin, A.R->AABBMax, Dyn });
                }
                // Mobilidade separa as metades cacheada/dinamica; material reduz trocas de PSO.
                std::sort(Out.begin(), Out.end(),
                          [](const FSunShadows::FShadowDrawItem& a,
                             const FSunShadows::FShadowDrawItem& b) {
                              if (a.Dynamic != b.Dynamic) return !a.Dynamic;
                              const bool am = a.Mat && a.Mat->Constants.AlphaTest != 0;
                              const bool bm = b.Mat && b.Mat->Constants.AlphaTest != 0;
                              if (am != bm) return !am;
                              if (a.Mat != b.Mat) return a.Mat < b.Mat;
                              return a.Mesh < b.Mesh;
                          });
                AssignMaterialRows(Out);
                }; // fim do escopo cronometrado da lista
                BuildCasters(_Ctx.GpuIndirectSun ? std::span<const FDrawItem>(_Ctx.ShadowCpuFallback)
                                                 : std::span<const FDrawItem>(AllItems), Casters);
                CpuStatsBuilding.GpuSunCpuListItems = static_cast<u32>(Casters.size());
                if (!_Ctx.GpuIndirectSun) {
                    CpuStatsBuilding.GpuSunFullListBuilds = 1;
                    CpuStatsBuilding.GpuSunFullListItems = static_cast<u32>(Casters.size());
                }
                if (_Ctx.GpuIndirectSun) {
                    Indirect.Stream = &IndirectSun;
                    Indirect.HasStatic = _Ctx.SunIndirectStatic != 0;
                    Indirect.HasDynamic = _Ctx.SunIndirectDynamic != 0;
                    Indirect.Candidates = static_cast<u32>(Casters.size()) +
                        _Ctx.SunIndirectStatic + _Ctx.SunIndirectDynamic;
                    Indirect.FullFallback = [&]() -> std::span<const FSunShadows::FShadowDrawItem> {
                        if (!FullReady) {
                            BuildCasters(AllItems, FullCasters);
                            FullReady = true;
                            ++CpuStatsBuilding.GpuSunFullListBuilds;
                            CpuStatsBuilding.GpuSunFullListItems = static_cast<u32>(FullCasters.size());
                        }
                        return FullCasters;
                    };
                    if (const auto* Drag = SceneState->Scene.FindRenderable(SceneState->DraggingRenderableId))
                        Indirect.ForcedDynamicSlot = Drag->GpuHandle.Slot;
                    Indirect.ConsumerRefused = [this](u32 Reason) { IndirectSun.ReportConsumerRefusal(Reason); };
                    Indirect.Build = [this, FrameSlot, CommandList](u32 Cascade, bool Dynamic,
                        const FGpuSunPassMaskPlan& Plan) -> const FGpuIndirectMainView* {
                        FGpuMainViewCull Cull{};
                        Cull.PlaneCount = 5;
                        Cull.CompactSunView = true;
                        Cull.SunPassMasks = &Plan;
                        std::copy_n(Plan.Cascades[Cascade].Planes.begin(), 5, Cull.Planes.begin());
                        Cull.Mobility = Dynamic ? 2u : 1u;
                        Cull.MinCasterExtent = Plan.Cascades[Cascade].MinExtent;
                        Cull.ForcedDynamicSlot = Plan.ForcedDynamicSlot;
                        const FGpuIndirectPassSignature Passes[]{
                            {SunShadows.IndirectSignature(), GpuPipelineClassOpaqueOneSided},
                            {SunShadows.IndirectSignature(), GpuPipelineClassOpaqueTwoSided},
                            {SunShadows.IndirectSignature(), GpuPipelineClassMasked}};
                        const u32 Result = IndirectSun.RecordView(CommandList, FrameSlot,
                            Cascade * 2u + (Dynamic ? 1u : 0u), Backend->SRVHeap,
                            MaterialTable, MeshTable, InstanceTable, Passes, Cull);
                        return Result == GpuMainViewOk ? &IndirectSun : nullptr;
                    };
                }
                {
                    FGpuScope Scope(Backend->DirectProfiler, CommandList, "Sombras — sol (CSM)");
                    FSunShadows::FExtraCascadeDraw TerrainCasters;
                    if (UseTerrain && Terrain.IsLoaded())
                        TerrainCasters = [this](ID3D12GraphicsCommandList* Cmd, u32,
                                                D3D12_GPU_VIRTUAL_ADDRESS CascadeCB,
                                                const Mat44& CascadeVP) {
                            Terrain.RenderShadowCascade(Cmd, Backend->SRVHeap, CascadeCB, CascadeVP);
                        };
                    FCpuScopeTimer SubmitTimer(CpuStatsBuilding.SubmitMs);
                    SunShadows.RecordDepthPass(CommandList, Backend->SRVHeap, Casters.data(), Casters.size(),
                                               ShadowBindless, MaterialTableSrv,
                                               ShadowVsBindless, TransformTableSrv,
                                               TerrainCasters, &Backend->DirectProfiler,
                                               &CpuStatsBuilding.Pass(ESubmitPass::SunShadows),
                                               _Ctx.GpuIndirectSun ? &Indirect : nullptr);
                }

                auto SceneRTV = Targets.HDRRTVHeap.CpuHandle(0);
                CommandList->OMSetRenderTargets(1, &SceneRTV, FALSE, &DSV);
                CommandList->RSSetViewports(1, &Viewport);
                CommandList->RSSetScissorRects(1, &ScissorRect);
                PipelineState.BindGraphicsRoot(CommandList, Backend->SRVHeap);
                CommandList->SetGraphicsRootConstantBufferView(
                    0, Ctx.FrameCB);
            } else {
                SunShadows.EnsureReadable(CommandList);
            }

            CommandList->SetGraphicsRootConstantBufferView(5, SunShadows.ConstantsAddress());
            CommandList->SetGraphicsRootDescriptorTable(6, Backend->SRVHeap.GpuHandle(SunShadows.ShadowSRVSlot()));
        }

        if (!LocalShadowJobs.empty() || !LocalCubeJobs.empty()) {
            std::vector<FLocalShadows::FShadowDrawItem> LocalCasters;
            std::vector<FLocalShadows::FShadowDrawItem> FullCasters;
            bool FullReady = false;
            FLocalShadows::FIndirectCasters Indirect;
            CpuStatsBuilding.LocalSpotJobs = static_cast<u32>(LocalShadowJobs.size());
            CpuStatsBuilding.LocalCubeJobs = static_cast<u32>(LocalCubeJobs.size());
            auto BuildCasters = [&](std::span<const FDrawItem> Source,
                                    std::vector<FLocalShadows::FShadowDrawItem>& Out) {
            FCpuScopeTimer LocalListTimer(CpuStatsBuilding.ShadowListsMs);
            Out.reserve(Source.size());
            for (const FDrawItem& A : Source) {
                if (A.Mat && A.Mat->Blend) continue; // vidro nao projeta sombra opaca
                Out.push_back({ A.R->Mesh, A.Mat,
                                         ObjectCBBase + static_cast<u64>(A.Slot) * sizeof(ObjectConstants),
                                         A.R->GpuHandle.Slot,
                                         A.R->AABBMin, A.R->AABBMax });
            }
            // Mesma chave do CSM (sem mobilidade): alpha-test agrupado e Bind/IA
            // adjacentes. A broad-phase por luz nao depende da ordem.
            std::sort(Out.begin(), Out.end(),
                      [](const FLocalShadows::FShadowDrawItem& a,
                         const FLocalShadows::FShadowDrawItem& b) {
                          const bool am = a.Mat && a.Mat->Constants.AlphaTest != 0;
                          const bool bm = b.Mat && b.Mat->Constants.AlphaTest != 0;
                          if (am != bm) return !am;
                          if (a.Mat != b.Mat) return a.Mat < b.Mat;
                          return a.Mesh < b.Mesh;
                      });
            AssignMaterialRows(Out);
            };
            BuildCasters(_Ctx.GpuIndirectLocal ? std::span<const FDrawItem>(_Ctx.ShadowCpuFallback)
                                               : std::span<const FDrawItem>(AllItems), LocalCasters);
            CpuStatsBuilding.GpuLocalCpuListItems = static_cast<u32>(LocalCasters.size());
            if (!_Ctx.GpuIndirectLocal) {
                CpuStatsBuilding.GpuLocalFullListBuilds = 1;
                CpuStatsBuilding.GpuLocalFullListItems = static_cast<u32>(LocalCasters.size());
            } else {
                Indirect.HasCandidates = _Ctx.LocalIndirectCandidates != 0;
                Indirect.FullFallback = [&]() -> std::span<const FLocalShadows::FShadowDrawItem> {
                    if (!FullReady) {
                        BuildCasters(AllItems, FullCasters);
                        FullReady = true;
                        ++CpuStatsBuilding.GpuLocalFullListBuilds;
                        CpuStatsBuilding.GpuLocalFullListItems = static_cast<u32>(FullCasters.size());
                    }
                    return FullCasters;
                };
                Indirect.ConsumerRefused = [this](u32 Reason) { IndirectLocal.ReportConsumerRefusal(Reason); };
                Indirect.Build = [this, FrameSlot, CommandList](u32 View, const Vec4* Planes,
                    const Vec3& LightPos, f32 Radius, const FGpuLocalPassMaskPlan* Plan) -> const FGpuIndirectMainView* {
                    FGpuMainViewCull Cull{};
                    Cull.PlaneCount = 6;
                    std::copy_n(Planes, 6, Cull.Planes.begin());
                    Cull.SphereEnabled = true;
                    Cull.LightSphere = {LightPos.X, LightPos.Y, LightPos.Z, Radius};
                    Cull.ShadowSource = UseGpuShadowSourceSharing ? &IndirectSun : nullptr;
                    Cull.LocalPassMasks = Plan;
                    if (View >= FLocalShadows::kMaxShadows)
                        Cull.SharedSphereGroup = (View - FLocalShadows::kMaxShadows) / 6u;
                    else {
                        // Disjoint keys: cubes [0,kMaxCubeShadows), spots thereafter.
                        Cull.SharedSphereGroup = FLocalShadows::kMaxCubeShadows + View;
                        Cull.CompactSingleView = true;
                    }
                    const FGpuIndirectPassSignature Passes[]{
                        {LocalShadows.IndirectSignature(), GpuPipelineClassOpaqueOneSided},
                        {LocalShadows.IndirectSignature(), GpuPipelineClassOpaqueTwoSided},
                        {LocalShadows.IndirectSignature(), GpuPipelineClassMasked}};
                    const u32 Result = IndirectLocal.RecordView(CommandList, FrameSlot, View, Backend->SRVHeap,
                        MaterialTable, MeshTable, InstanceTable, Passes, Cull);
                    return Result == GpuMainViewOk ? &IndirectLocal : nullptr;
                };
            }
            {
                FGpuScope Scope(Backend->DirectProfiler, CommandList, "Sombras — locais");
                // Terreno tambem projeta nas luzes locais. Sem isto o terreno era iluminado
                // por point/spot (escreve G-buffer) mas nao aparecia nos shadow maps delas:
                // poste atravessava a colina, e a volumetrica — que le os MESMOS t18/t19 —
                // mostrava o god ray passando pelo terreno.
                FLocalShadows::FExtraLocalDraw TerrainCasters;
                if (UseTerrain && Terrain.IsLoaded())
                    TerrainCasters = [this](ID3D12GraphicsCommandList* Cmd,
                                            D3D12_GPU_VIRTUAL_ADDRESS SliceCB,
                                            const Mat44& SliceVP,
                                            const Vec3& LightPos, f32 Radius) {
                        // Perspectiva com depth clip (o near corta de verdade, ao contrario da
                        // cascata ortho do sol) + a esfera da luz, o mesmo filtro que os meshes
                        // recebem na broad phase.
                        Terrain.RenderShadowCascade(Cmd, Backend->SRVHeap, SliceCB, SliceVP, true,
                                                    LightPos, Radius);
                    };
                FCpuScopeTimer SubmitTimer(CpuStatsBuilding.SubmitMs);
                const u64 ChainsBefore = IndirectLocal.Stats().ChainsRecorded;
                LocalShadows.RecordDepthPass(CommandList, Backend->SRVHeap, FrameSlot,
                                             LocalCasters.data(), LocalCasters.size(),
                                             LocalShadowJobs.data(),
                                             static_cast<u32>(LocalShadowJobs.size()),
                                             LocalCubeJobs.data(),
                                             static_cast<u32>(LocalCubeJobs.size()),
                                             ShadowBindless, MaterialTableSrv,
                                             ShadowVsBindless, TransformTableSrv,
                                             TerrainCasters,
                                             &CpuStatsBuilding.Pass(ESubmitPass::LocalShadows),
                                             _Ctx.GpuIndirectLocal ? &Indirect : nullptr);
                CpuStatsBuilding.GpuLocalViews = static_cast<u32>(IndirectLocal.Stats().ChainsRecorded - ChainsBefore);
            }

            auto SceneRTV = Targets.HDRRTVHeap.CpuHandle(0);
            CommandList->OMSetRenderTargets(1, &SceneRTV, FALSE, &DSV);
            CommandList->RSSetViewports(1, &Viewport);
            CommandList->RSSetScissorRects(1, &ScissorRect);
            PipelineState.BindGraphicsRoot(CommandList, Backend->SRVHeap);
            CommandList->SetGraphicsRootConstantBufferView(
                0, Ctx.FrameCB);
            CommandList->SetGraphicsRootConstantBufferView(5, SunShadows.ConstantsAddress());
            CommandList->SetGraphicsRootDescriptorTable(6, Backend->SRVHeap.GpuHandle(SunShadows.ShadowSRVSlot()));
        } else if (LocalShadows.IsInitialized()) {
            LocalShadows.EnsureReadable(CommandList);
        }
    }

    // Z-prepass (opacos, mascarados, terreno), build+teste do HZB e o GTAO. Tudo consome so
    // profundidade e a normal geometrica — o G-buffer ainda nem foi escrito.
    void Renderer::RecordDepthPrepass(FPassContext& _Ctx) {
        auto* CommandList              = _Ctx.Cmd;
        const FFrameModes& Modes       = *_Ctx.Modes;
        const FFrameView& Vw           = *_Ctx.View;
        const u32 FrameSlot            = _Ctx.FrameSlot;
        const auto& DSV                = _Ctx.DSV;
        const auto& Ctx                = _Ctx;
        const auto& VisibleScratch     = _Ctx.Visible;
        const auto ObjectCBBase        = _Ctx.ObjectCBBase;
        const auto DepthBatches = PipelineState.IndirectBatches(Modes.GeometricNormalWillRun ?
            EMainViewIndirectPass::DepthNormal : EMainViewIndirectPass::DepthOnly);

        const bool DoPrepass = true;
        if (DoPrepass) {
            Backend->DirectProfiler.Begin(CommandList, "Z-prepass");
            // Publica descritores das colunas e o CBV de view do passe. Falso = caminho classico
            // inteiro, e nenhuma constante foi escrita.
            const bool PrepassVsBindless = BeginBindlessTransforms(CommandList, FrameSlot);
            if (Modes.GeometricNormalWillRun) {
                FBarrierBatch Batch;
                Batch.TransitionTracked(Targets.NormalBuffer.Get(), Targets.NormalBufferState,
                                        D3D12_RESOURCE_STATE_RENDER_TARGET);
                Batch.Flush(CommandList);
                auto NormalRTV = Targets.NormalRTVHeap.CpuHandle(0);
                CommandList->OMSetRenderTargets(1, &NormalRTV, FALSE, &DSV);
                const FLOAT NeutralN[4] = { 0.5f, 0.5f, 0.5f, 0.0f };
                CommandList->ClearRenderTargetView(NormalRTV, NeutralN, 0, nullptr);
                CommandList->SetPipelineState(PrepassVsBindless
                                                  ? PipelineState.PSODepthNormalVsBindless()
                                                  : PipelineState.PSODepthNormal());
            } else {
                CommandList->SetPipelineState(PrepassVsBindless
                                                  ? PipelineState.PSODepthOnlyVsBindless()
                                                  : PipelineState.PSODepthOnly());
            }
            CommandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            {
                FGpuScope Scope(Backend->DirectProfiler, CommandList, "Z - opacos");
                bool IndirectRecorded = false;
                if (_Ctx.GpuIndirectMainView && PrepassVsBindless) {
                    FCpuScopeTimer IndirectSubmit(CpuStatsBuilding.SubmitMs);
                    const FGpuIndirectDrawTargets IndirectTargets{
                        PipelineState.IndirectDrawSignature(), IndirectMainView.IndirectArgs(),
                        IndirectMainView.DrawCounts()
                    };
                    u32 Calls = 0;
                    const u32 Result = GpuRecordIndirectBatches(
                        CommandList, IndirectMainView.Layout(), IndirectMainView.PoolViews(), IndirectTargets,
                        std::span(DepthBatches).first(1), kGpuIndirectOpaqueClasses, Calls);
                    if (Result == GpuIndirectRecordOk) {
                        CpuStatsBuilding.Pass(ESubmitPass::ZPrepassOpaque).IndirectCalls += Calls;
                        IndirectRecorded = true;
                    } else IndirectMainView.ReportConsumerRefusal(Result);
                }
                FDrawSubmitCache Submit;
                Submit.Stats = &CpuStatsBuilding.Pass(ESubmitPass::ZPrepassOpaque);
                SetupTransformBinding(Submit, PrepassVsBindless, ObjectCBBase);
                FCpuScopeTimer SubmitTimer(CpuStatsBuilding.SubmitMs);
                const auto& CpuVisible =
                    IndirectRecorded ? _Ctx.CpuFallback : VisibleScratch;
                for (const FVisibleItem& V : CpuVisible) {
                    ++Submit.Stats->Considered;
                    if (V.Mat->TwoSided || V.Mat->Constants.AlphaTest || V.Mat->Blend) continue;
                    Submit.BindTransform(CommandList, V.Slot, V.R->GpuHandle.Slot);
                    Submit.DrawMesh(CommandList, V.R->Mesh);
                }
            }

            // Unico passe do prepass que le material (alpha-clip); o opaco acima nao amarra
            // material nenhum e por isso nao tem caminho bindless.
            const bool MaskedBindless = BeginBindlessMaterials(CommandList);
            // A gemea VS-bindless so existe sobre a de material bindless (ver a nota do
            // FPipelineState::BindlessTransformsReady). `PrepassVsBindless` ja implica as duas.
            const bool MaskedVsBindless = MaskedBindless && PrepassVsBindless;
            CommandList->SetPipelineState(
                MaskedVsBindless
                    ? (Modes.GeometricNormalWillRun
                           ? PipelineState.PSODepthNormalMaskedVsBindless()
                           : PipelineState.PSODepthOnlyMaskedVsBindless())
                : MaskedBindless
                    ? (Modes.GeometricNormalWillRun ? PipelineState.PSODepthNormalMaskedBindless()
                                                    : PipelineState.PSODepthOnlyMaskedBindless())
                    : (Modes.GeometricNormalWillRun ? PipelineState.PSODepthNormalMasked()
                                                    : PipelineState.PSODepthOnlyMasked()));
            {
                FGpuScope Scope(Backend->DirectProfiler, CommandList, "Z - mascarados");
                bool IndirectRecorded = false;
                if (_Ctx.GpuIndirectMainView && MaskedVsBindless) {
                    FCpuScopeTimer IndirectSubmit(CpuStatsBuilding.SubmitMs);
                    const FGpuIndirectDrawTargets IndirectTargets{PipelineState.IndirectDrawSignature(),
                        IndirectMainView.IndirectArgs(), IndirectMainView.DrawCounts()};
                    u32 Calls = 0;
                    const u32 Result = GpuRecordIndirectBatches(CommandList, IndirectMainView.Layout(),
                        IndirectMainView.PoolViews(), IndirectTargets, std::span(DepthBatches).subspan(1),
                        kGpuIndirectRasterClasses & ~kGpuIndirectOpaqueClasses, Calls);
                    IndirectRecorded = Result == GpuIndirectRecordOk;
                    if (!IndirectRecorded) IndirectMainView.ReportConsumerRefusal(Result);
                    if (IndirectRecorded) CpuStatsBuilding.Pass(ESubmitPass::ZPrepassMasked).IndirectCalls += Calls;
                }
                FDrawSubmitCache Submit;
                Submit.Stats             = &CpuStatsBuilding.Pass(ESubmitPass::ZPrepassMasked);
                Submit.Bindless          = MaskedBindless;
                Submit.MaterialRootIndex = FPipelineState::kMaterialRootIndex;
                SetupTransformBinding(Submit, MaskedVsBindless, ObjectCBBase);
                FCpuScopeTimer SubmitTimer(CpuStatsBuilding.SubmitMs);
                const auto& CpuVisible =
                    IndirectRecorded ? _Ctx.CpuFallback : VisibleScratch;
                for (const FVisibleItem& V : CpuVisible) {
                    ++Submit.Stats->Considered;
                    if (V.Mat->Blend) continue;
                    if (!V.Mat->TwoSided && !V.Mat->Constants.AlphaTest) continue;
                    Submit.BindTransform(CommandList, V.Slot, V.R->GpuHandle.Slot);
                    if (MaskedBindless) {
                        // A consulta da linha e memoizada: RowOf e um unordered_map e a lista
                        // ja vem agrupada por material.
                        if (V.Mat != Submit.LastRowMat) {
                            Submit.LastRowMat = V.Mat;
                            Submit.LastRowLookup = MaterialTable.RowOf(V.Mat);
                        }
                        Submit.BindMaterialRow(CommandList, V.Mat, Submit.LastRowLookup);
                    } else {
                        Submit.BindMaterial(CommandList, Backend->SRVHeap, V.Mat);
                    }
                    Submit.DrawMesh(CommandList, V.R->Mesh);
                }
            }

            if (UseTerrain && Terrain.IsLoaded()) {
                FGpuScope Scope(Backend->DirectProfiler, CommandList, "Z - terreno");
                // Sem isto, os draws de terreno contavam em TerrainFallback mas o TEMPO ficava
                // fora de SubmitMs — nas sombras ele ja entrava, por estar dentro do timer do
                // CSM. Contagem e tempo passariam a cobrir conjuntos diferentes.
                FCpuScopeTimer SubmitTimer(CpuStatsBuilding.SubmitMs);
                Terrain.RenderDepthPrepass(CommandList, Backend->SRVHeap, Modes.GeometricNormalWillRun);
            }
            Backend->DirectProfiler.End(CommandList); // Z-prepass
        }

        // HZB do depth do prepass (min-reduce reverse-Z) + teste dos AABBs com a VP
        // sem jitter DESTE frame; o resultado volta pela readback ring e e consumido
        // kFramesInFlight frames depois no filtro do VisibleScratch (acima).
        if (HiZ.IsReady() && UseOcclusionCulling) {
            FBarrierBatch Batch;
            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Batch.Flush(CommandList);
            {
                FGpuScope Scope(Backend->DirectProfiler, CommandList, "HZB");
                HiZ.RecordBuild(CommandList, Backend->SRVHeap, Targets.DepthSRVSlot);
                if (!_Ctx.GpuCulling)
                    HiZ.RecordTest(CommandList, Backend->SRVHeap, FrameSlot, Vw.ViewProjUnjittered);
            }
            Batch.Transition(Targets.DepthBuffer.Get(),
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_DEPTH_WRITE);
            Batch.Flush(CommandList);
        }

        if (_Ctx.GpuCulling && HiZ.IsReady() && UseOcclusionCulling) {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "GPU culling - late");
            const FGpuIndirectPassSignature Passes[]{
                {PipelineState.IndirectDrawSignature(), GpuPipelineClassOpaqueOneSided},
                {PipelineState.IndirectDrawSignature(), GpuPipelineClassOpaqueTwoSided},
                {PipelineState.IndirectDrawSignature(), GpuPipelineClassMasked}};
            FGpuMainViewCull Cull{ Vw.ViewProjection, UseFrustumCulling, true,
                RenderWidth(), RenderHeight(), HiZ.MipCount(), HiZ.ChainSRVSlot() };
            const auto Record = [&] {
                return IndirectMainView.Record(CommandList, FrameSlot, Backend->SRVHeap,
                    MaterialTable, MeshTable, InstanceTable, Passes, &Cull, true);
            };
            bool HasCompleteStream = false;
            if (_Ctx.GpuTemporalDepth) {
                u32 Result;
                {
                    FGpuScope Recovery(Backend->DirectProfiler, CommandList, "GPU depth recovery stream");
                    Cull.TemporalDepth = ETemporalDepthPhase::Recover;
                    Result = Record();
                    if (Result != GpuMainViewOk) {
                        // Never use the early, partial stream as the G-buffer fallback.
                        // Recover by redrawing all frustum survivors using a full stream.
                        Cull.TemporalDepth = ETemporalDepthPhase::GBuffer;
                        Cull.Occlusion = false;
                        Result = Record();
                        HasCompleteStream = Result == GpuMainViewOk;
                    }
                }
                if (Result == GpuMainViewOk) {
                    FGpuScope Recovery(Backend->DirectProfiler, CommandList, "Z-prepass recovery");
                    FCpuScopeTimer Submit(CpuStatsBuilding.SubmitMs);
                    PipelineState.BindGraphicsRoot(CommandList, Backend->SRVHeap);
                    CommandList->SetGraphicsRootConstantBufferView(0, _Ctx.FrameCB);
                    const bool Transforms = BeginBindlessTransforms(CommandList, FrameSlot);
                    const bool Materials = BeginBindlessMaterials(CommandList);
                    if (Modes.GeometricNormalWillRun) {
                        const auto Normal = Targets.NormalRTVHeap.CpuHandle(0);
                        CommandList->OMSetRenderTargets(1, &Normal, FALSE, &DSV);
                    } else {
                        CommandList->OMSetRenderTargets(0, nullptr, FALSE, &DSV);
                    }
                    CommandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                    const FGpuIndirectDrawTargets DrawTargets{
                        PipelineState.IndirectDrawSignature(), IndirectMainView.IndirectArgs(),
                        IndirectMainView.DrawCounts()};
                    u32 Calls = 0;
                    if (!Transforms || !Materials ||
                        GpuRecordIndirectBatches(CommandList, IndirectMainView.Layout(),
                            IndirectMainView.PoolViews(), DrawTargets, DepthBatches,
                            IndirectMainView.PipelineClasses(), Calls) != GpuIndirectRecordOk)
                        LogError("GPU temporal depth recovery draws refused after preflight");
                } else {
                    LogError("GPU temporal depth recovery and conservative restore refused");
                }
                Cull.TemporalDepth = ETemporalDepthPhase::GBuffer;
                Cull.Occlusion = true;
            }
            if (!HasCompleteStream) {
                u32 Result = Record();
                if (Result != GpuMainViewOk && _Ctx.GpuTemporalDepth) {
                    Cull.Occlusion = false;
                    Result = Record();
                }
                if (Result != GpuMainViewOk)
                    LogError("GPU late culling refused");
            }
            if (UseGpuTemporalDepth) {
                // Only first-pass depth feeds this HZB. Any missing nearer occluder makes
                // the next temporal guess more conservative. Recovered geometry has
                // already filled its depth/normal before AO and G-buffer.
                HiZ.RememberDepthBuild(Vw.ViewProjection, FrameState->FrameIndex,
                    SceneState->Scene.StructureVersion(), InstanceTable.RasterInputsVersion());
            }
        }

        if (AO.IsReady()) {
            if (Modes.AOWillRun) {
                CommandList->OMSetRenderTargets(0, nullptr, FALSE, nullptr);

                AO.UpdatePerFrame(FrameSlot, Vw.Projection, Vw.View,
                                  RenderWidth(), RenderHeight(), FrameState->TemporalSampleIndex,
                                  Modes.TAAActive || Modes.UpscaleActive);

                FBarrierBatch Batch;
                Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Batch.TransitionTracked(Targets.NormalBuffer.Get(), Targets.NormalBufferState,
                                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                Batch.Flush(CommandList);
                {
                    FGpuScope Scope(Backend->DirectProfiler, CommandList, "GTAO");
                    AO.Execute(CommandList, Backend->SRVHeap);
                }

                Batch.Transition(Targets.DepthBuffer.Get(),
                                 D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                                 D3D12_RESOURCE_STATE_DEPTH_WRITE);
                Batch.Flush(CommandList);

                auto SceneRTV = Targets.HDRRTVHeap.CpuHandle(0);
                CommandList->OMSetRenderTargets(1, &SceneRTV, FALSE, &DSV);
                PipelineState.BindGraphicsRoot(CommandList, Backend->SRVHeap);
                CommandList->SetGraphicsRootConstantBufferView(
                    0, Ctx.FrameCB);
                CommandList->SetGraphicsRootConstantBufferView(5, SunShadows.ConstantsAddress());
                CommandList->SetGraphicsRootDescriptorTable(6, Backend->SRVHeap.GpuHandle(SunShadows.ShadowSRVSlot()));
            } else {
                AO.ClearToWhite(CommandList, Backend->SRVHeap);
            }
        }
    }

    // Geometry pass (G-buffer + velocity + emissivo no HDR), velocity do background,
    // wetness da chuva sobre o G-buffer e o vetor de movimento temporal confiavel.
    void Renderer::RecordGBuffer(FPassContext& _Ctx) {
        auto* CommandList              = _Ctx.Cmd;
        const FFrameModes& Modes       = *_Ctx.Modes;
        const FFrameView& Vw           = *_Ctx.View;
        const FFrameLighting& Lt       = *_Ctx.Light;
        const FFrameAmbient& Amb       = *_Ctx.Ambient; // wetness da chuva integra o ambiente
        const u32 FrameSlot            = _Ctx.FrameSlot;
        const auto& DSV                = _Ctx.DSV;
        const D3D12_VIEWPORT& Viewport = _Ctx.Viewport;
        const D3D12_RECT& ScissorRect  = _Ctx.Scissor;
        const auto& Ctx                = _Ctx;
        const auto& AllItems           = _Ctx.All;
        const auto& VisibleScratch     = _Ctx.Visible;
        const auto ObjectCBBase        = _Ctx.ObjectCBBase;

        {
            Backend->DirectProfiler.Begin(CommandList, "G-buffer (geometria)");
            FBarrierBatch Batch;
            GBuffer.AppendTransitions(Batch, D3D12_RESOURCE_STATE_RENDER_TARGET);
            Batch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                    D3D12_RESOURCE_STATE_RENDER_TARGET);
            Batch.Flush(CommandList);
            // 5o MRT = SceneColor HDR: o emissivo e escrito direto nele (dieta do G-buffer).
            // O ceu ja esta la (desenhado antes do prepass); a geometria opaca sobrescreve so
            // os proprios pixels e o deferred lighting depois SOMA a luz (blend aditivo).
            D3D12_CPU_DESCRIPTOR_HANDLE GBufRTVs[FGBuffer::kTargetCount + 2] = {
                GBuffer.RTVHandle(0), GBuffer.RTVHandle(1), GBuffer.RTVHandle(2),
                Targets.VelocityRTVHeap.CpuHandle(0), Targets.HDRRTVHeap.CpuHandle(0) };
            CommandList->OMSetRenderTargets(FGBuffer::kTargetCount + 2, GBufRTVs, FALSE, &DSV);
            GBuffer.Clear(CommandList);
            const FLOAT VelClear[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            CommandList->ClearRenderTargetView(Targets.VelocityRTVHeap.CpuHandle(0), VelClear, 0, nullptr);
            CommandList->RSSetViewports(1, &Viewport);
            CommandList->RSSetScissorRects(1, &ScissorRect);
            PipelineState.BindGraphicsRoot(CommandList, Backend->SRVHeap);
            CommandList->SetGraphicsRootConstantBufferView(
                0, Ctx.FrameCB);

            {
                FGpuScope Scope(Backend->DirectProfiler, CommandList, "G-buffer - meshes");
                CommandList->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
                const bool GBufferBindless = BeginBindlessMaterials(CommandList);
                const bool GBufferVsBindless =
                    GBufferBindless && BeginBindlessTransforms(CommandList, FrameSlot);

                bool IndirectRecorded = false;
                if (_Ctx.GpuIndirectMainView && GBufferVsBindless) {
                    FCpuScopeTimer IndirectSubmit(CpuStatsBuilding.SubmitMs);
                    const FGpuIndirectDrawTargets IndirectTargets{
                        PipelineState.IndirectDrawSignature(), IndirectMainView.IndirectArgs(),
                        IndirectMainView.DrawCounts()
                    };
                    u32 Calls = 0;
                    const auto Batches = PipelineState.IndirectBatches(EMainViewIndirectPass::GBuffer);
                    const u32 Result = GpuRecordIndirectBatches(
                        CommandList, IndirectMainView.Layout(), IndirectMainView.PoolViews(), IndirectTargets,
                        Batches, IndirectMainView.PipelineClasses(), Calls);
                    if (Result == GpuIndirectRecordOk) {
                        CpuStatsBuilding.Pass(ESubmitPass::GBuffer).IndirectCalls += Calls;
                        IndirectRecorded = true;
                    } else IndirectMainView.ReportConsumerRefusal(Result);
                }

                // Front-to-back serve o Z-prepass (Hi-Z). Depois do EQUAL, ordem de
                // profundidade nao reduz overdraw — so espalha PSO/material/IA. Agrupar
                // como o CSM ja faz: PSO (two-sided) -> material -> mesh.
                std::vector<const FVisibleItem*> GBufferOrder;
                {
                // Escopo FECHA antes da submissao: e o O(N log N) que a Fase 5 remove, e
                // diluido em SubmitMs o ganho ficaria invisivel na metrica que deveria prova-lo.
                FCpuScopeTimer BatchSort(CpuStatsBuilding.BatchSortMs);
                const auto& CpuVisible =
                    IndirectRecorded ? _Ctx.CpuFallback : VisibleScratch;
                GBufferOrder.reserve(CpuVisible.size());
                for (const FVisibleItem& V : CpuVisible) {
                    if (!V.Mat->Blend)
                        GBufferOrder.push_back(&V);
                }
                std::sort(GBufferOrder.begin(), GBufferOrder.end(),
                          [](const FVisibleItem* a, const FVisibleItem* b) {
                              const bool at = a->Mat->IsTwoSidedForRT();
                              const bool bt = b->Mat->IsTwoSidedForRT();
                              if (at != bt) return !at;
                              if (a->Mat != b->Mat) return a->Mat < b->Mat;
                              return a->R->Mesh < b->R->Mesh;
                          });
                } // fim do escopo do sort de lote

                ID3D12PipelineState* CurGeomPSO = nullptr;
                FDrawSubmitCache Submit;
                Submit.Stats             = &CpuStatsBuilding.Pass(ESubmitPass::GBuffer);
                Submit.Bindless          = GBufferBindless;
                Submit.MaterialRootIndex = FPipelineState::kMaterialRootIndex;
                SetupTransformBinding(Submit, GBufferVsBindless, ObjectCBBase);
                FCpuScopeTimer SubmitTimer(CpuStatsBuilding.SubmitMs);
                for (const FVisibleItem* V : GBufferOrder) {
                    ++Submit.Stats->Considered;
                    FMaterial* Mat = V->Mat;
                    const bool TwoSided = Mat->IsTwoSidedForRT();
                    // A classe de PSO nao muda com o caminho: two-sided continua sendo estado de
                    // pipeline (D6 do plano). O que muda e so de qual familia a PSO sai.
                    ID3D12PipelineState* Want =
                        GBufferVsBindless
                            ? (TwoSided ? PipelineState.PSOGBufferTwoSidedVsBindless()
                                        : PipelineState.PSOGBufferVsBindless())
                        : GBufferBindless
                            ? (TwoSided ? PipelineState.PSOGBufferTwoSidedBindless()
                                        : PipelineState.PSOGBufferBindless())
                            : (TwoSided ? PipelineState.PSOGBufferTwoSided()
                                        : PipelineState.PSOGBuffer());
                    if (Want != CurGeomPSO) { CommandList->SetPipelineState(Want); CurGeomPSO = Want; }
                    Submit.BindTransform(CommandList, V->Slot, V->R->GpuHandle.Slot);
                    if (GBufferBindless) {
                        if (Mat != Submit.LastRowMat) {
                            Submit.LastRowMat = Mat;
                            Submit.LastRowLookup = MaterialTable.RowOf(Mat);
                        }
                        Submit.BindMaterialRow(CommandList, Mat, Submit.LastRowLookup);
                    } else {
                        Submit.BindMaterial(CommandList, Backend->SRVHeap, Mat);
                    }
                    Submit.DrawMesh(CommandList, V->R->Mesh);
                }
            }

            if (UseTerrain && Terrain.IsLoaded()) {
                FGpuScope Scope(Backend->DirectProfiler, CommandList, "G-buffer - terreno");
                FCpuScopeTimer SubmitTimer(CpuStatsBuilding.SubmitMs);
                Terrain.RenderGBuffer(CommandList, Backend->SRVHeap);
            }
            Batch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Batch.Flush(CommandList);
            Backend->DirectProfiler.End(CommandList); // G-buffer (geometria)
        }

        // Motion vector do BACKGROUND: o G-buffer so escreveu velocity p/ geometria+terreno; ceu/nuvens/fog
        // ficaram ZERO (clear acima). Preenche o velocity do ceu (reproj rotacao-only, sem parallax) p/ o
        // DLSS/RR/TAA nao arrastar o historico do ceu ao girar a camera. So roda com consumidor temporal.
        if ((Modes.UpscaleActive || Modes.TAAActive) && BgVelocity.IsReady()) {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "Velocity do background");
            FBarrierBatch Batch;
            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Batch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            Batch.Flush(CommandList);

            BgVelocity.Record(CommandList, FrameSlot, Backend->SRVHeap.GpuHandle(Targets.DepthSRVSlot),
                              Backend->SRVHeap.GpuHandle(Targets.VelocityUavSlot), Vw.SkyClipToPrevClip,
                              RenderWidth(), RenderHeight());

            FBarrierBatch Restore;
            Restore.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                               D3D12_RESOURCE_STATE_DEPTH_WRITE);
            Restore.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                      D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Restore.Flush(CommandList);
        }

        if (Weather.Active() && RainWetness.IsInitialized()) {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "Chuva — wetness");
            // As particulas sempre usam este mapa para colisao. O knob de oclusao decide
            // apenas se ele tambem mantem interiores secos no passe de wetness.
            if (Weather.Raining() || Weather.GetRainOcclusion()) {
                std::vector<FRainWetness::FOccluderItem> RainOccluders;
                RainOccluders.reserve(AllItems.size());
                for (const FDrawItem& A : AllItems)
                    RainOccluders.push_back({ A.R->Mesh, A.Mat,
                                              ObjectCBBase + static_cast<u64>(A.Slot) * sizeof(ObjectConstants),
                                              A.R->GpuHandle.Slot,
                                              A.R->AABBMin, A.R->AABBMax });
                FCpuScopeTimer SubmitTimer(CpuStatsBuilding.SubmitMs);
                // A chuva nao depende do eixo de material: a gemea masked leva o VS novo com o PS
                // classico. O gate aqui e so o toggle mais a tabela existir.
                const bool RainVsBindless = UseBindlessTransforms && InstanceTable.IsBuilt();
                RainWetness.RecordOcclusionMap(CommandList, Backend->SRVHeap, FrameSlot, Vw.CameraPosition,
                                               RainOccluders.data(), RainOccluders.size(),
                                               RainVsBindless,
                                               RainVsBindless ? InstanceTable.TransformSrv()
                                                              : FTextureSRVHeap::kInvalidSlot,
                                               &CpuStatsBuilding.Pass(ESubmitPass::RainOcclusion));
            }
            const Vec3 KeyColorInt = { Lt.KeyColor.X * Lt.KeyInt, Lt.KeyColor.Y * Lt.KeyInt,
                                       Lt.KeyColor.Z * Lt.KeyInt };
            RainWetness.UpdatePerFrame(FrameSlot, Vw.InvViewProjFull, Vw.ViewProjection,
                                       Vw.ViewProjUnjittered, FrameState->PrevViewProj,
                                       Vw.CameraPosition, FrameState->PrevCameraPosition,
                                       FrameState->ElapsedTime,
                                       FrameState->ElapsedTime - FrameState->LastDeltaTime,
                                       Weather, Lt.KeyDir, KeyColorInt, Amb.Sky);
            RainWetness.Execute(CommandList, Backend->SRVHeap, GBuffer, Targets.DepthBuffer.Get(), Targets.DepthSRVSlot,
                                RenderWidth(), RenderHeight());
        }

        if (Modes.ReliableMotionActive) {
            FGpuScope Scope(Backend->DirectProfiler, CommandList, "Motion temporal confiavel");
            FBarrierBatch Batch;
            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE,
                             D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Batch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                    D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Batch.Flush(CommandList);
            // A tabela de identidades sobe ANTES do passe que a consome, na mesma fila: e o
            // que ordena a sobrescrita da tabela de F por F+2 depois das leituras de F+1.
            TemporalMotion.RecordIdentityUpload(CommandList, FrameSlot);
            TemporalMotion.Record(CommandList, Backend->SRVHeap, &Backend->DirectProfiler);
            Batch.Transition(Targets.DepthBuffer.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                             D3D12_RESOURCE_STATE_DEPTH_WRITE);
            Batch.TransitionTracked(Targets.VelocityBuffer.Get(), Targets.VelocityState,
                                    D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Batch.Flush(CommandList);
        }
    }

    // Empacota as luzes puntuais da DIRETA (FGPULight, root SRV t17 do deferred): cull pelo
    // frustum, prioriza quem ganha slot de sombra e monta as matrizes. Devolve os jobs de sombra
    // local para o passe de sombras — eles saem daqui porque e aqui que o cull ja aconteceu.
    FLocalShadowJobs Renderer::PackDirectLights(FPassContext& _Ctx, FrameConstants* MappedCB) {
        const FFrameModes& Modes       = *_Ctx.Modes;
        const FFrameView& Vw           = *_Ctx.View;
        const u32 FrameSlot            = _Ctx.FrameSlot;

        const Vec4* Planes = Vw.FrustumPlanes; // resolvido no ResolveFrameView

        FLocalShadowJobs ShadowJobs;
        auto& LocalShadowJobs = ShadowJobs.Spot;
        auto& LocalCubeJobs   = ShadowJobs.Cube;
        {
            Vec4 NPlanes[6];
            for (int i = 0; i < 6; ++i) {
                const Vec4& p   = Planes[i];
                const f32   len = std::sqrt(p.X*p.X + p.Y*p.Y + p.Z*p.Z);
                const f32   inv = len > 1e-6f ? 1.0f / len : 0.0f;
                NPlanes[i] = { p.X*inv, p.Y*inv, p.Z*inv, p.W*inv };
            }

            FGPULight* DstLights = reinterpret_cast<FGPULight*>(
                MappedLightBase + static_cast<size_t>(FrameSlot) * kMaxLights * sizeof(FGPULight));
            u32 NumLights = 0;
            // Ids na ordem do buffer DESTE frame: o ReSTIR DI monta com eles o mapa que traduz o
            // indice de luz do reservoir anterior (FReSTIRDI::SetFrameLightIds).
            static_assert(kMaxLights <= FReSTIRDI::kMaxRemapLights,
                          "o mapa de indices do ReSTIR DI nao cobre o buffer de luzes inteiro");
            u64 LightIds[kMaxLights];
            // FNV-1a sobre os Ids das luzes ATIVAS na ordem da cena, ANTES do cull de frustum.
            // Era calculada depois do cull e na ordem do buffer, porque tambem invalidava os
            // indices do reservoir; com o mapa de indices isso deixou de ser papel dela, e o que
            // sobra e a pergunta "a iluminacao da cena mudou de conjunto?" — que uma luz cruzando
            // a borda da vista nao muda (fora do frustum pelo raio de atenuacao, ela nao ilumina
            // nenhum pixel visivel).
            u64 LightSetSignature = 1469598103934665603ull;
            u32 ActiveLights = 0;

            struct ShadowCand { u32 Gpu; u32 LightIdx; u64 Id; f32 Key; };
            std::vector<ShadowCand> ShadowCands;
            std::vector<ShadowCand> CubeCands;

            // Prioridade combina luminancia e fracao angular, sem singularidade dentro do raio.
            auto ShadowScore = [&](const FLight& L) -> f32 {
                const f32 Energy = L.Intensity * (L.Color.X * 0.2126f + L.Color.Y * 0.7152f +
                                                  L.Color.Z * 0.0722f);
                const Vec3 ToCam = L.Position - Vw.CameraPosition;
                const f32 R2 = L.AttenuationRadius * L.AttenuationRadius;
                return Energy * R2 / (ToCam.LengthSq() + R2);
            };

            auto& SceneLights = SceneState->Scene.Lights();
            for (u32 li = 0; li < static_cast<u32>(SceneLights.size()); ++li) {
                FLight& L = SceneLights[li];
                // Identidade estavel na primeira vez que vemos a luz. O editor faz push_back
                // direto em Lights(), entao a atribuicao mora aqui e nao no AddLight.
                if (L.Id == 0) L.Id = SceneState->Scene.AllocObjectId();
                Vec3 PreviousLightPos = L.Position;
                if (const auto It = FrameState->PreviousDirectLightPositions.find(L.Id);
                    It != FrameState->PreviousDirectLightPositions.end())
                    PreviousLightPos = It->second;
                FrameState->PreviousDirectLightPositions[L.Id] = L.Position;
                if (!L.Enabled || L.Intensity <= 0.0f || L.AttenuationRadius <= 0.0f) continue;
                if (NumLights >= kMaxLights) break;
                LightSetSignature ^= L.Id;
                LightSetSignature *= 1099511628211ull;
                ++ActiveLights;

                bool Outside = false;
                for (int i = 0; i < 6 && !Outside; ++i) {
                    const Vec4& p = NPlanes[i];
                    Outside = (p.X*L.Position.X + p.Y*L.Position.Y + p.Z*L.Position.Z + p.W)
                              < -L.AttenuationRadius;
                }
                if (Outside) continue;

                FGPULight G;
                G.PosInvRadius      = { L.Position.X, L.Position.Y, L.Position.Z,
                                        1.0f / L.AttenuationRadius };
                G.ColorSourceRadius = { L.Color.X * L.Intensity, L.Color.Y * L.Intensity,
                                        L.Color.Z * L.Intensity,
                                        std::max(L.SourceRadius, 0.01f) };
                G.ShadowMatrix      = Mat44::Identity();
                G.PrevPosInvRadius  = { PreviousLightPos.X, PreviousLightPos.Y,
                                        PreviousLightPos.Z, 1.0f / L.AttenuationRadius };
                if (L.Type == ELightType::Spot) {
                    const Vec3 D = L.Direction.NormalizedSafe(Vec3{ 0.0f, -1.0f, 0.0f });
                    const f32 OuterDeg  = std::clamp(L.OuterConeDeg, 1.0f, 89.0f);
                    const f32 InnerDeg  = std::clamp(L.InnerConeDeg, 0.0f, OuterDeg);
                    const f32 CosOuter  = std::cos(OuterDeg * ToRad);
                    const f32 CosInner  = std::cos(InnerDeg * ToRad);
                    G.DirCosOuter = { D.X, D.Y, D.Z, CosOuter };
                    // w preserva a intencao do artista independentemente do orcamento de slices.
                    // O raster usa y/z; o ReSTIR DI usa w para decidir se traca shadow ray.
                    G.SpotParams  = { 1.0f / std::max(CosInner - CosOuter, 1e-4f),
                                      -1.0f, 0.0f, L.CastShadows ? 1.0f : 0.0f };
                    if (L.CastShadows && LocalShadows.IsInitialized()) {
                        // Histerese: quem ja tem o slot vale mais no ranking, entao o novato
                        // precisa ser sensivelmente melhor pra tomar. Sem isso duas luzes de
                        // importancia parecida trocam de slice todo frame.
                        const f32 Bias = LocalShadows.SpotOwns(L.Id)
                                       ? FLocalShadows::kHysteresis : 1.0f;
                        ShadowCands.push_back({ NumLights, li, L.Id, ShadowScore(L) * Bias });
                    }
                } else {
                    G.DirCosOuter = { 0.0f, -1.0f, 0.0f, -2.0f }; // -2 = sem mascara de cone
                    G.SpotParams  = { 0.0f, -1.0f, 0.0f, L.CastShadows ? 1.0f : 0.0f };
                    if (L.CastShadows && LocalShadows.IsInitialized()) {
                        const f32 Bias = LocalShadows.CubeOwns(L.Id)
                                       ? FLocalShadows::kHysteresis : 1.0f;
                        CubeCands.push_back({ NumLights, li, L.Id, ShadowScore(L) * Bias });
                    }
                }
                LightIds[NumLights] = L.Id;
                DstLights[NumLights++] = G;
            }

            // Matrizes do slice de spot. Usadas por todo mundo que emite job — inclusive quem
            // esta em fade-out, que segue sendo redesenhado da pose atual.
            auto SpotShadowVP = [&](const FLight& L, Mat44& OutLVP, f32& OutFar) {
                const Vec3 D  = L.Direction.NormalizedSafe(Vec3{ 0.0f, -1.0f, 0.0f });
                const Vec3 Up = std::fabs(D.Y) > 0.99f ? Vec3{ 0.0f, 0.0f, 1.0f }
                                                       : Vec3{ 0.0f, 1.0f, 0.0f };
                const f32 OuterRad = std::clamp(L.OuterConeDeg, 1.0f, 89.0f) * ToRad;
                const f32 NearP    = FLocalShadows::kPointNear;
                OutFar = std::max(L.AttenuationRadius, NearP * 2.0f);
                OutLVP = Mat44::LookAtLH(L.Position, L.Position + D, Up) *
                         Mat44::PerspectiveFovLH(2.0f * OuterRad, 1.0f, NearP, OutFar);
            };
            auto ToShadowUV = [](const Mat44& LVP) {
                Mat44 BiasUV = Mat44::Identity();
                BiasUV.M[0][0] = 0.5f;  BiasUV.M[1][1] = -0.5f;
                BiasUV.M[3][0] = 0.5f;  BiasUV.M[3][1] = 0.5f;
                return LVP * BiasUV;
            };

            // Id como desempate (mesma ideia do hash do ID no SortLights do Flax): std::sort nao
            // e estavel, entao scores empatados poderiam trocar de ordem entre frames e mudar
            // quem fica com o slot livre.
            auto ByScore = [](const ShadowCand& a, const ShadowCand& b) {
                return a.Key != b.Key ? a.Key > b.Key : a.Id < b.Id;
            };
            std::sort(ShadowCands.begin(), ShadowCands.end(), ByScore);
            const u32 NumShadowed = std::min<u32>(static_cast<u32>(ShadowCands.size()),
                                                  FLocalShadows::kActiveShadows);
            // Slots seguem a identidade da luz e sao adquiridos em lote para evitar remapeamento.
            u64 SpotIds[FLocalShadows::kActiveShadows];
            u32 SpotSlot[FLocalShadows::kActiveShadows];
            for (u32 s = 0; s < NumShadowed; ++s)
                SpotIds[s] = SceneLights[ShadowCands[s].LightIdx].Id;
            LocalShadows.AcquireSpotSlots(SpotIds, NumShadowed, SpotSlot);
            LocalShadows.UpdateSpotFades(SpotIds, NumShadowed, FrameState->LastDeltaTime);

            for (u32 s = 0; s < NumShadowed; ++s) {
                const u32 Slice = SpotSlot[s];
                if (Slice == FLocalShadows::kNoSlot) continue;

                const FLight& L = SceneLights[ShadowCands[s].LightIdx];
                Mat44 LVP; f32 FarP;
                SpotShadowVP(L, LVP, FarP);

                FGPULight& G   = DstLights[ShadowCands[s].Gpu];
                G.ShadowMatrix = ToShadowUV(LVP);
                G.SpotParams.Y = static_cast<f32>(Slice);
                G.SpotParams.Z = LocalShadows.SpotFadeAt(Slice);
                LocalShadowJobs.push_back({ LVP, L.Position, FarP, Slice });
            }

            // Slices em fade-out continuam sendo redesenhados enquanto o slot existir.
            for (u32 i = 0; i < FLocalShadows::kMaxShadows; ++i) {
                const u64 Owner = LocalShadows.SpotOwnerAt(i);
                if (Owner == 0 || LocalShadows.SpotFadeAt(i) <= 0.0f) continue;
                bool Active = false;
                for (u32 s = 0; s < NumShadowed && !Active; ++s) Active = (SpotIds[s] == Owner);
                if (Active) continue;
                // Precisa seguir visivel (ter entrada em DstLights) p/ valer o redesenho.
                for (const ShadowCand& C : ShadowCands) {
                    if (C.Id != Owner) continue;
                    const FLight& Lr = SceneLights[C.LightIdx];
                    Mat44 LVP; f32 FarP;
                    SpotShadowVP(Lr, LVP, FarP);
                    FGPULight& G   = DstLights[C.Gpu];
                    G.ShadowMatrix = ToShadowUV(LVP);
                    G.SpotParams.Y = static_cast<f32>(i);
                    G.SpotParams.Z = LocalShadows.SpotFadeAt(i);
                    LocalShadowJobs.push_back({ LVP, Lr.Position, FarP, i });
                    break;
                }
            }

            std::sort(CubeCands.begin(), CubeCands.end(), ByScore);
            const u32 NumCubes = std::min<u32>(static_cast<u32>(CubeCands.size()),
                                               FLocalShadows::kActiveCubes);
            u64 CubeIds[FLocalShadows::kActiveCubes];
            u32 CubeSlot[FLocalShadows::kActiveCubes];
            for (u32 c = 0; c < NumCubes; ++c)
                CubeIds[c] = SceneLights[CubeCands[c].LightIdx].Id;
            LocalShadows.AcquireCubeSlots(CubeIds, NumCubes, CubeSlot);
            LocalShadows.UpdateCubeFades(CubeIds, NumCubes, FrameState->LastDeltaTime);

            for (u32 c = 0; c < NumCubes; ++c) {
                const u32 Cube = CubeSlot[c];
                if (Cube == FLocalShadows::kNoSlot) continue;

                const FLight& L = SceneLights[CubeCands[c].LightIdx];
                FGPULight& G   = DstLights[CubeCands[c].Gpu];
                G.SpotParams.Y = static_cast<f32>(Cube);
                G.SpotParams.Z = LocalShadows.CubeFadeAt(Cube);
                LocalCubeJobs.push_back({ L.Position, L.AttenuationRadius, Cube });
            }

            // Cubos em fade-out (mesma logica dos spots; o point nem matriz precisa).
            for (u32 i = 0; i < FLocalShadows::kMaxCubeShadows; ++i) {
                const u64 Owner = LocalShadows.CubeOwnerAt(i);
                if (Owner == 0 || LocalShadows.CubeFadeAt(i) <= 0.0f) continue;
                bool Active = false;
                for (u32 c = 0; c < NumCubes && !Active; ++c) Active = (CubeIds[c] == Owner);
                if (Active) continue;
                for (const ShadowCand& C : CubeCands) {
                    if (C.Id != Owner) continue;
                    const FLight& Lr = SceneLights[C.LightIdx];
                    FGPULight& G   = DstLights[C.Gpu];
                    G.SpotParams.Y = static_cast<f32>(i);
                    G.SpotParams.Z = LocalShadows.CubeFadeAt(i);
                    LocalCubeJobs.push_back({ Lr.Position, Lr.AttenuationRadius, i });
                    break;
                }
            }

            FrameLightCount = NumLights; // consumido pelos dispatches de direta local, mais adiante
            // O denoiser da direta so cai quando o CONJUNTO de luzes ativas muda (luz criada,
            // removida, ligada ou desligada) — nao quando uma luz cruza a borda da vista. Os
            // reservoirs nao caem em nenhum dos dois casos: o mapa de indices cuida deles.
            const u64 NewLightSetSignature = LightSetSignature ^ static_cast<u64>(ActiveLights);
            if (NewLightSetSignature != FrameLightSetSignature)
                NrdDirect.InvalidateHistory();
            FrameLightSetSignature = NewLightSetSignature;
            ReSTIRDI.SetFrameLightIds(FrameSlot, LightIds, NumLights);
            // Um bit escolhe o produtor da direta local: raster ou ReSTIR DI. O mesmo predicado
            // manda no dispatch e no deferred; divergir aqui apagaria ou dobraria luz.
            const f32 DirectLocalMode = Modes.ReSTIRDIActiveFrame ? 1.0f : 0.0f;
            MappedCB->LightParams  = { static_cast<f32>(NumLights),
                                       1.0f / static_cast<f32>(FLocalShadows::kResolution),
                                       LocalShadows.GetDepthBias(),
                                       DirectLocalMode };
            MappedCB->LightParams2 = { 1.0f / static_cast<f32>(FLocalShadows::kCubeResolution),
                                       FLocalShadows::kPointNear, 0.0f, 0.0f };

            if (Modes.VolFogActive)
                VolumetricFog.PatchLights(NumLights,
                                          1.0f / static_cast<f32>(FLocalShadows::kResolution),
                                          LocalShadows.GetDepthBias(),
                                          FLocalShadows::kPointNear);
        }
        return ShadowJobs;
    }

    // Monta as listas de draw do frame: escreve o ObjectConstants de cada renderavel, resolve a
    // selecao, aplica frustum + oclusao HZB e ordena front-to-back. E a 2a etapa de preenchimento
    // do FPassContext — daqui em diante Ctx.All / Ctx.Visible / Ctx.Selection sao validos.
    void Renderer::BuildDrawLists(FPassContext& _Ctx) {
        // Preparacao e culling/sort medidos SEPARADOS: o GPU-driven move os dois para a GPU em
        // fases diferentes (tabelas na Fase 4, culling na Fase 6), e um numero so nao diria qual
        // delas pagou. Ver CpuFrameStats.h.
        const auto TimerStart = std::chrono::steady_clock::now();

        const FFrameView& Vw     = *_Ctx.View;
        const u32 FrameSlot      = _Ctx.FrameSlot;
        // Antes havia uma leitura propria da camera; e a MESMA que produziu o
        // Vw.CameraPosition no ResolveFrameView, e nada move a camera dentro do frame.
        const Vec3& CamPos       = _Ctx.View->CameraPosition;

        const u32 FrameObjectBase = FrameSlot * MaxObjects;

        // As tres matrizes que NAO dependem do objeto. No caminho classico elas entram na conta de
        // cada instancia; no bindless viram um CBV amarrado uma vez por passe.
        const FGpuViewMatrices ViewMatrices{ Vw.ViewProjection, Vw.ViewProjUnjittered,
                                             FrameState->PrevViewProj };
        // Uma escrita por FRAME, no slice do frame em voo. O caminho classico nao a le; escrever
        // sempre custa 192 B e evita um ramo que so seria exercitado com o toggle ligado.
        if (MappedViewMatricesCB) {
            const FGpuViewMatricesSlice Slice{ ViewMatrices };
            std::memcpy(MappedViewMatricesCB +
                            static_cast<size_t>(FrameSlot % FCommandQueue::kFramesInFlight) *
                                sizeof(FGpuViewMatricesSlice),
                        &Slice, sizeof(Slice));
        }

        auto& Scene = SceneState->Scene;
        const auto& RList = Scene.Renderables();
        auto& Cache = SceneState->DrawLists;
        const bool UseCache = UseGpuDrawListCache && _Ctx.GpuCulling && !MappedObjectCB;
        CpuStatsBuilding.DrawListCacheActive = UseCache;
        const bool ShadowIndirect = _Ctx.GpuIndirectSun || _Ctx.GpuIndirectLocal;
        const bool PartitionIndirect = _Ctx.GpuIndirectMainView || ShadowIndirect;
        auto& MainFallback = CpuStatsBuilding.RasterFallbackMain;
        auto& ShadowFallback = CpuStatsBuilding.RasterFallbackShadows;
        MainFallback = {};
        ShadowFallback = {};
        const u32 MainClasses = IndirectMainView.PipelineClasses();
        // The camera streamer registers reserved mesh rows before admitting
        // their objects and retires the rows after detaching all page users.
        // That leaves cached routing for surviving objects intact. Other mesh
        // clients keep the conservative publication version in their cache key.
        const auto* Streaming = SceneState->GeometryStreaming.get();
        const FDrawListCache::FKey Key{ RList.data(), ActiveMaterial, MaterialTable.LayoutInputsVersion(),
            MeshTable.SetupVersion(), Streaming ? 0 : MeshTable.LayoutInputsVersion(),
            MainClasses, MaxObjects };

        auto ReadTransforms = [&](const FRenderable& R, Mat44& Model, Mat44& Previous) {
            if (!InstanceTable.TransformsFor(R.GpuHandle, Model, Previous)) {
                Model = R.Transform.Matrix();
                Previous = Model;
            }
        };

        auto& Items = UseCache ? Cache.All : _Ctx.AllScratch;
        auto& ShadowItems = UseCache ? Cache.ShadowFallback : _Ctx.ShadowFallbackScratch;
        auto& MainCounts = UseCache ? Cache.MainMaterialCounts : RasterMainMaterialCounts;
        auto& ShadowCounts = UseCache ? Cache.ShadowMaterialCounts : RasterShadowMaterialCounts;
        const u64 RasterInputs = InstanceTable.RasterInputsVersion();
        const bool SameInputs = UseCache && Cache.Valid && Cache.Key == Key;
        const bool SameStructure = Cache.StructureVersion == Scene.StructureVersion();
        const bool HintsComplete = Cache.PendingComplete && Cache.EditsCapturedThrough(Scene);
        const bool HasPageSuffix = HintsComplete && Cache.PendingPageFirst != FScene::kNoChangedPageIndex;
        const bool HasEdits = HintsComplete && (Cache.PendingCount != 0 || HasPageSuffix);
        // If the list can hit the draw cap, inserting an item can displace another whose
        // index was never hinted. Rebuild to preserve the same truncation as the classic path.
        const bool Patch = SameInputs && (SameStructure || HasPageSuffix) && HasEdits &&
            Cache.SceneRows <= MaxObjects && RList.size() <= MaxObjects;
        // Without complete hints, the publication and static caster revision still tell us
        // whether the old partition can be reused. Bulk dynamic transforms leave both intact.
        const bool RasterChanged = Cache.RasterInputs != RasterInputs ||
            Cache.StaticCastersVersion != Scene.StaticCastersVersion();
        const bool Rebuild = !SameInputs || (!Patch && (!SameStructure || HasEdits || RasterChanged));
        u32 StaticCasters = 0, DynamicCasters = 0;

        const auto BySceneIndex = [](const FDrawItem& Item, u32 Index) { return Item.SceneIndex < Index; };
        if (Rebuild || Patch) {
            Cache.Valid = false;
            const auto PublishedMaterials = MaterialTable.PublishedRows();
            const auto PublishedMeshes = MeshTable.PublishedRows();
            const auto MakeItem = [&](u32 Index, u32 Slot) {
                const auto& R = RList[Index];
                FMaterial* Mat = R.Material && R.Material->IsFinalized() ? R.Material : ActiveMaterial;
                FDrawItem Item{ &R, Mat, Slot, Index };
                Item.ShadowCaster = !Mat || !Mat->Blend;
                Item.DynamicCaster = R.Mobility == EMobility::Dynamic;
                if (PartitionIndirect) {
                    FGpuSceneInstanceMeta Meta{};
                    const bool HasInstance = InstanceTable.MetaFor(R.GpuHandle, Meta);
                    const u32 MainReason = GpuRasterFallbackFor(HasInstance, Meta.MaterialId, Meta.MeshId,
                        PublishedMaterials, PublishedMeshes, MainClasses);
                    const u32 ShadowReason = MainClasses == kGpuIndirectRasterClasses ? MainReason :
                        GpuRasterFallbackFor(HasInstance, Meta.MaterialId, Meta.MeshId,
                            PublishedMaterials, PublishedMeshes, kGpuIndirectRasterClasses);
                    Item.MainReason = static_cast<u8>(MainReason);
                    Item.ShadowReason = static_cast<u8>(ShadowReason);
                    if (HasInstance) Item.MaterialRow = Meta.MaterialId;
                }
                return Item;
            };
            const auto IsRasterItem = [](const FRenderable& R) {
                return R.Visible && !R.RaytracingOnly && R.Mesh && R.Mesh->IsValid();
            };
            const auto AddCounts = [&](const FDrawItem& Item) {
                MainFallback.Count(Item.MainReason, Item.MaterialRow, MainCounts);
                if (!Item.ShadowCaster) return;
                ShadowFallback.Count(Item.ShadowReason, Item.MaterialRow, ShadowCounts);
                if (Item.ShadowReason == GpuRasterEligible)
                    ++(Item.DynamicCaster ? DynamicCasters : StaticCasters);
            };
            const auto RemoveCounts = [&](const FDrawItem& Item) {
                MainFallback.Remove(Item.MainReason, Item.MaterialRow, MainCounts);
                if (!Item.ShadowCaster) return;
                ShadowFallback.Remove(Item.ShadowReason, Item.MaterialRow, ShadowCounts);
                if (Item.ShadowReason == GpuRasterEligible)
                    --(Item.DynamicCaster ? DynamicCasters : StaticCasters);
            };
            const auto IsShadowFallback = [](const FDrawItem& Item) {
                return Item.ShadowCaster && Item.ShadowReason != GpuRasterEligible;
            };

            const auto AppendItems = [&](u32 First, bool WriteOcclusionBounds) {
                for (u32 Index = First; Index < RList.size(); ++Index) {
                    ++CpuStatsBuilding.DrawListSceneScanned;
                    const FRenderable& R = RList[Index];
                    if (!IsRasterItem(R)) continue;
                    if (WriteOcclusionBounds) HiZ.WriteCandidate(FrameSlot, R.GpuHandle);
                    if (Items.size() >= MaxObjects) break;

                    const u32 Slot = FrameObjectBase + static_cast<u32>(Items.size());
                    if (MappedObjectCB) {
                        Mat44 Model, Previous;
                        ReadTransforms(R, Model, Previous);
                        const ObjectConstants OC = ComposeObjectTransforms(ViewMatrices, Model, Previous);
                        std::memcpy(MappedObjectCB + static_cast<size_t>(Slot) * sizeof(ObjectConstants),
                                    &OC, sizeof(ObjectConstants));
                    }

                    const auto Item = MakeItem(Index, Slot);
                    AddCounts(Item);
                    if (UseCache && Item.MainReason != GpuRasterEligible)
                        Cache.MainFallbackSceneIndices.push_back(Item.SceneIndex);
                    Items.push_back(Item);
                    if ((UseCache || ShadowIndirect) && IsShadowFallback(Item))
                        ShadowItems.push_back(Item);
                }
            };

            if (Rebuild) {
                Items.clear();
                ShadowItems.clear();
                // Leave room for the authored streaming budget before the first
                // page can grow a cache containing the entire base scene.
                const u32 PageReserve = UseCache && Streaming ? Streaming->ImportedInstanceReserve : 0;
                Items.reserve(static_cast<size_t>(std::min<u64>(RList.size() + static_cast<u64>(PageReserve),
                                                                MaxObjects)));
                if (UseCache) {
                    Cache.MainFallbackSceneIndices.clear();
                    MainCounts.assign(MaterialTable.RowCount(), 0u);
                    ShadowCounts.assign(MaterialTable.RowCount(), 0u);
                }

                MainFallback.Enabled = UseCache || _Ctx.GpuIndirectMainView;
                ShadowFallback.Enabled = UseCache || ShadowIndirect;
                const bool WriteOcclusionBounds = !_Ctx.GpuCulling && UseOcclusionCulling && HiZ.ObjectsReady();
                if (WriteOcclusionBounds) HiZ.BeginFrame(FrameSlot, Scene.GpuSlots());
                AppendItems(0, WriteOcclusionBounds);
            } else {
                MainFallback = Cache.MainStats;
                ShadowFallback = Cache.ShadowStats;
                StaticCasters = Cache.StaticCasters;
                DynamicCasters = Cache.DynamicCasters;
                auto& MainIndices = Cache.MainFallbackSceneIndices;
                if (HasPageSuffix) {
                    const u32 First = Cache.PendingPageFirst;
                    const auto OldTail = std::lower_bound(Items.begin(), Items.end(), First, BySceneIndex);
                    // These pointers may now name different objects after scene
                    // compaction. Subtract only the cached routing and counts.
                    for (auto It = OldTail; It != Items.end(); ++It) RemoveCounts(*It);
                    Items.erase(OldTail, Items.end());
                    MainIndices.erase(std::lower_bound(MainIndices.begin(), MainIndices.end(), First), MainIndices.end());
                    ShadowItems.erase(std::lower_bound(ShadowItems.begin(), ShadowItems.end(), First, BySceneIndex),
                                      ShadowItems.end());
                }
                const auto ReplaceItem = [](auto& List, auto At, bool Had, bool Has, const auto& Item) {
                    if (Had && Has) *At = Item;
                    else if (Had) List.erase(At);
                    else if (Has) List.insert(At, Item);
                };
                for (u32 Index : std::span(Cache.PendingIndices).first(Cache.PendingCount)) {
                    ++CpuStatsBuilding.DrawListRowsPatched;
                    auto At = std::lower_bound(Items.begin(), Items.end(), Index, BySceneIndex);
                    const bool HadItem = At != Items.end() && At->SceneIndex == Index;
                    const bool HasItem = IsRasterItem(RList[Index]);
                    if (HadItem) RemoveCounts(*At);
                    // The cached list is only used while the ObjectCB is absent.
                    const auto Item = HasItem ? MakeItem(Index, 0u) : FDrawItem{};
                    if (HasItem) AddCounts(Item);
                    ReplaceItem(Items, At, HadItem, HasItem, Item);

                    auto MainAt = std::lower_bound(MainIndices.begin(), MainIndices.end(), Index);
                    ReplaceItem(MainIndices, MainAt, MainAt != MainIndices.end() && *MainAt == Index,
                        HasItem && Item.MainReason != GpuRasterEligible, Index);
                    auto ShadowAt = std::lower_bound(ShadowItems.begin(), ShadowItems.end(), Index, BySceneIndex);
                    ReplaceItem(ShadowItems, ShadowAt, ShadowAt != ShadowItems.end() && ShadowAt->SceneIndex == Index,
                        HasItem && IsShadowFallback(Item), Item);
                }
                if (HasPageSuffix) AppendItems(Cache.PendingPageFirst, false);
            }

            MainFallback.Finish(MainCounts);
            ShadowFallback.Finish(ShadowCounts);
            if (UseCache) {
                Cache.MainStats = MainFallback;
                Cache.ShadowStats = ShadowFallback;
                Cache.StaticCasters = StaticCasters;
                Cache.DynamicCasters = DynamicCasters;
                Cache.Key = Key;
                Cache.StructureVersion = Scene.StructureVersion();
                Cache.SceneRows = RList.size();
                Cache.RasterInputs = RasterInputs;
                Cache.StaticCastersVersion = Scene.StaticCastersVersion();
                Cache.Valid = true;
            }
        }

        Cache.PendingCount = 0;
        Cache.PendingPageFirst = FScene::kNoChangedPageIndex;
        Cache.PendingComplete = true;
        Cache.CapturedStructure = Scene.StructureVersion();
        Cache.CapturedTransforms = Scene.TransformsVersion();
        Cache.CapturedStaticCasters = Scene.StaticCastersVersion();
        _Ctx.All = Items;
        _Ctx.ShadowCpuFallback = ShadowItems;
        if (UseCache) {
            MainFallback = Cache.MainStats;
            ShadowFallback = ShadowIndirect ? Cache.ShadowStats : FGpuRasterFallbackStats{};
            StaticCasters = Cache.StaticCasters;
            DynamicCasters = Cache.DynamicCasters;
        }
        CpuStatsBuilding.DrawListCacheReservedBytes =
            (static_cast<u64>(Cache.All.capacity()) + Cache.ShadowFallback.capacity()) * sizeof(FDrawItem) +
            (static_cast<u64>(Cache.MainFallbackSceneIndices.capacity()) + Cache.MainMaterialCounts.capacity() +
                Cache.ShadowMaterialCounts.capacity()) * sizeof(u32);
        const auto AllItems = _Ctx.All;
        const auto ItemAtSceneIndex = [&](int Index) -> const FDrawItem* {
            if (Index < 0 || AllItems.empty()) return nullptr;
            const auto It = std::lower_bound(AllItems.begin(), AllItems.end(), static_cast<u32>(Index), BySceneIndex);
            return It != AllItems.end() && It->SceneIndex == static_cast<u32>(Index) ? &*It : nullptr;
        };
        if (_Ctx.GpuIndirectLocal) _Ctx.LocalIndirectCandidates = StaticCasters + DynamicCasters;
        if (_Ctx.GpuIndirectSun) {
            // Dragging changes CSM mobility independently of the cached partition.
            const u64 DragId = SceneState->DraggingRenderableId;
            const auto* Dragged = DragId ? ItemAtSceneIndex(Scene.IndexOfRenderable(DragId)) : nullptr;
            if (Dragged && Dragged->ShadowReason == GpuRasterEligible && Dragged->R->Mobility != EMobility::Dynamic &&
                (!Dragged->Mat || !Dragged->Mat->Blend)) {
                --StaticCasters;
                ++DynamicCasters;
            }
            _Ctx.SunIndirectStatic = StaticCasters;
            _Ctx.SunIndirectDynamic = DynamicCasters;
        }

        const int SelectedRenderable = GetSelectedObject();
        if (const auto* Selected = ItemAtSceneIndex(SelectedRenderable)) {
            Mat44 Model, Previous;
            ReadTransforms(*Selected->R, Model, Previous);
            _Ctx.Selection = { Selected->Slot, Selected->R->Mesh, Selected->Mat, Model, SelectedRenderable };
        }

        const auto TimerAfterBuild = std::chrono::steady_clock::now();

        // O readback foi publicado por handle antes de reutilizar o remap deste frame slot.
        u32 OccludedCount = 0;

        auto& VisibleScratch = _Ctx.Visible;
        auto& CpuFallback    = _Ctx.CpuFallback;
        const bool PickingNeedsCpuList = ObjectPicker.HasPendingRequest();
        const bool CullOnlyFallback = UseCache && !PickingNeedsCpuList;
        VisibleScratch.reserve(CullOnlyFallback ? Cache.MainFallbackSceneIndices.size() : AllItems.size());
        if (_Ctx.GpuIndirectMainView)
            CpuFallback.reserve(UseCache ? Cache.MainFallbackSceneIndices.size() : AllItems.size());
        const auto Cull = [&](const FDrawItem& A) {
            ++CpuStatsBuilding.DrawListCullVisited;
            // The GPU owns supported main-view visibility. Only an actual picking request
            // needs those objects in the CPU list; shadows use AllItems independently.
            const bool Eligible = A.MainReason == GpuRasterEligible;
            const bool GpuObject = _Ctx.GpuCulling && Eligible;
            if (GpuObject && !PickingNeedsCpuList) return;
            if (UseFrustumCulling && Vw.AABBOutsideFrustum(A.R->AABBMin, A.R->AABBMax)) return;
            // Objeto selecionado nunca e cullado (gizmo/drag move mais rapido que a
            // latencia do readback e o pop incomodaria bem aqui). Handles sem resultado
            // na captura consumida ficam visiveis, inclusive residencias novas.
            if (!_Ctx.GpuCulling && UseOcclusionCulling && !HiZ.IsVisible(A.R->GpuHandle) &&
                static_cast<int>(A.SceneIndex) != SelectedRenderable) {
                ++OccludedCount;
                return;
            }
            const f32 cx = (A.R->AABBMin.X + A.R->AABBMax.X) * 0.5f - CamPos.X;
            const f32 cy = (A.R->AABBMin.Y + A.R->AABBMax.Y) * 0.5f - CamPos.Y;
            const f32 cz = (A.R->AABBMin.Z + A.R->AABBMax.Z) * 0.5f - CamPos.Z;
            const FVisibleItem Visible{
                A.R, A.Mat, cx*cx + cy*cy + cz*cz, A.Slot, A.SceneIndex
            };
            VisibleScratch.push_back(Visible);
            if (_Ctx.GpuIndirectMainView &&
                !Eligible)
                CpuFallback.push_back(Visible);
        };
        if (CullOnlyFallback) {
            auto Next = AllItems.begin();
            for (u32 Index : Cache.MainFallbackSceneIndices) {
                if (Next->SceneIndex != Index)
                    Next = std::lower_bound(Next, AllItems.end(), Index, BySceneIndex);
                Cull(*Next++);
            }
        } else {
            for (const auto& Item : AllItems) Cull(Item);
        }
        std::sort(VisibleScratch.begin(), VisibleScratch.end(),
                  [](const FVisibleItem& a, const FVisibleItem& b) { return a.Dist < b.Dist; });
        // O fallback preserva a mesma ordem front-to-back do caminho inteiro. Nao afeta o
        // G-buffer (que reordena por lote), mas mantem o contrato do z-prepass para as excecoes.
        if (_Ctx.GpuCulling && !PickingNeedsCpuList) {
            // These are exactly the same items. Sort once and copy into already reserved storage.
            std::copy(VisibleScratch.begin(), VisibleScratch.end(), CpuFallback.begin());
        } else {
            std::sort(CpuFallback.begin(), CpuFallback.end(),
                      [](const FVisibleItem& a, const FVisibleItem& b) { return a.Dist < b.Dist; });
        }
        LastVisibleCount  = static_cast<u32>(VisibleScratch.size());
        LastOccludedCount = OccludedCount;

        const auto TimerEnd = std::chrono::steady_clock::now();
        using FMs = std::chrono::duration<f64, std::milli>;
        CpuStatsBuilding.BuildDrawListsMs = FMs(TimerAfterBuild - TimerStart).count();
        CpuStatsBuilding.CullSortMs       = FMs(TimerEnd - TimerAfterBuild).count();
        CpuStatsBuilding.Renderables      = static_cast<u32>(SceneState->Scene.Renderables().size());
        CpuStatsBuilding.DrawItems        = static_cast<u32>(AllItems.size());
        CpuStatsBuilding.VisibleItems     = LastVisibleCount;
        CpuStatsBuilding.OccludedItems    = OccludedCount;
        CpuStatsBuilding.Materials        = static_cast<u32>(ImportedMaterials.size());
        CpuStatsBuilding.Meshes           = SceneState->Scene.MeshCount();
        // Bytes REALMENTE escritos no CB do frame: um ObjectConstants por item aceito. E o
        // trafego que as tabelas paginadas da Fase 4 devem substituir por paginas sujas.
        CpuStatsBuilding.ObjectConstantBytes = MappedObjectCB
            ? static_cast<u64>(AllItems.size()) * sizeof(ObjectConstants) : 0;

        if (UseTerrain && Terrain.IsLoaded())
            Terrain.UpdatePerFrame(FrameSlot, Vw.ViewProjection, Vw.ViewProjUnjittered,
                                   FrameState->PrevViewProj,
                                   Vw.CameraPosition, Vw.FovY, Vw.MipBias);
    }
}
