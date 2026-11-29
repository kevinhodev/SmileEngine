// Manual hardware benchmark, deliberately outside ctest: real authored scenes, per-frame
// inputs and paired CPU/GPU frame provenance. Never saves the scene or editor sidecars.
#include "Smile/Graphics/Renderer/Renderer.h"
#include "Smile/Graphics/Renderer/RenderSettings.h"
#include "Smile/Graphics/Resources/Material.h"
#include "Smile/Scene/Scene.h"
#include "Smile/Core/Logger.h"
#include "Smile/Core/VersionInfo.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace Smile;
namespace {
    void Require(bool B, const char* M) { if (!B) throw std::runtime_error(M); }
    struct FKeepAwake {
        // Only this benchmark thread requests an idle-sleep exemption. No display request,
        // global power-plan edit, or attempt to override a manual suspend.
        EXECUTION_STATE Previous=SetThreadExecutionState(ES_CONTINUOUS|ES_SYSTEM_REQUIRED);
        FKeepAwake() { Require(Previous!=0,"cannot prevent idle sleep during benchmark"); }
        ~FKeepAwake() { SetThreadExecutionState(Previous|ES_CONTINUOUS); }
    };
    struct FWindow {
        HWND Handle = CreateWindowExW(0,L"STATIC",L"Smile shadow workload",WS_OVERLAPPED,
            0,0,1300,730,nullptr,nullptr,GetModuleHandleW(nullptr),nullptr);
        ~FWindow() { if (Handle) DestroyWindow(Handle); }
    };
    void Frame(Renderer& R) {
        const auto Before = R.GetFrameIndex();
        R.RenderFrame(); R.PresentFrame();
        Require(R.GetFrameIndex()==Before+1,"renderer aborted a benchmark frame");
    }
    struct FMover { u32 Index; FTransform Original; EMobility OriginalMobility; };
    struct FWorkload { const char* Name; bool Camera, Objects, Sun, Cache; };
    struct FRow {
        u32 Step=0; FCpuFrameStats Cpu{}; double Wall=0;
        Vec3 Camera{}, Sun{}; float Hours=0; double Motion=0;
        u64 GpuSource=~u64(0);
        u32 CpuDynamicDraws=0, GpuDynamicLast=0;
        bool Matched=false; double GpuFrame=0, Csm=0, Stream=0, Raster=0, Gi=0, Reflections=0;
    };
    void CollectGpu(Renderer& R, std::vector<FRow>& Rows, bool Nrd) {
        const auto& P=R.GetGpuProfiler();
        const auto It=std::find_if(Rows.begin(),Rows.end(),[&](const auto& Row) {
            return Row.Cpu.SourceFrameIndex==P.ResultsFrameIndex(); });
        if(It==Rows.end() || It->Matched) return;
        u32 Parents=0, Frames=0;
        for(const auto& S:P.Results()) {
            const std::string_view Name=S.Name;
            if(Name=="Frame (GPU)") { It->GpuFrame=S.RawMilliseconds; ++Frames; }
            if(Name=="Sombras — sol (CSM)") { It->Csm=S.RawMilliseconds; ++Parents; }
            if(Name.starts_with("CSM stream ")) It->Stream+=S.RawMilliseconds;
            if(Name.starts_with("CSM raster ")) It->Raster+=S.RawMilliseconds;
            if(Name=="ReSTIR GI") It->Gi+=S.RawMilliseconds;
            if(Name==(Nrd?"Reflexos (trace)":"Reflexos (composite)")) It->Reflections+=S.RawMilliseconds;
        }
        Require(Parents==1 && Frames==1,"GPU parent scopes missing or duplicated");
        Require(It->GpuFrame>0 && It->Csm>=0 && It->Stream+It->Raster<=It->Csm+0.001,
            "invalid raw GPU scope durations");
        It->GpuSource=P.ResultsFrameIndex(); It->Matched=true;
    }
    void MeasureSpatialMain(Renderer& R, const std::filesystem::path& Dir,
                            const Vec3& Base, float Pitch, float Yaw, bool CompareCache) {
        auto& Settings = R.Settings();
        Settings.SetUseSunShadows(false);
        Settings.SetGpuIndirectLocal(false);
        Settings.SetUseGI(false);
        Settings.SetUseReflections(false);
        Settings.SetUseAO(false);
        Settings.SetFrustumCulling(true);
        Settings.SetOcclusionCulling(true);
        R.GetTimeOfDay().Running = false;
        struct FSample {
            u64 SourceFrame, CacheBytes;
            u32 Outputs, Ranges, Scanned, Visited;
            double WallMs, BuildMs, CullMs, FrameMs = 0, DepthMs = 0, LateMs = 0;
            bool Matched = false;
        };
        std::ofstream Csv(Dir / (CompareCache ? "draw-list-cache.csv" : "spatial-main.csv"));
        Csv << "arm,step,sourceFrame,outputs,ranges,scanned,visited,cacheBytes,wallMs,buildMs,cullMs,"
               "frameGpuMs,depthStreamMs,lateStreamMs\n";
        Csv << std::setprecision(10);
        constexpr u32 SampleCount = 48;
        for (u32 Arm = 0; Arm < 4; ++Arm) {
            const bool Experimental = (Arm % 2) != 0;
            const bool Spatial = CompareCache || Experimental;
            const bool Cached = !CompareCache || Experimental;
            Settings.SetSpatialMainView(Spatial);
            Settings.SetGpuDrawListCache(Cached);
            R.SetCameraPose(Base, Pitch, Yaw);
            for (u32 I = 0; I < 24; ++I) Frame(R);
            std::vector<FSample> Samples;
            Samples.reserve(SampleCount);
            const auto Collect = [&] {
                const auto& Profiler = R.GetGpuProfiler();
                auto It = std::find_if(Samples.begin(), Samples.end(), [&](const FSample& Sample) {
                    return Sample.SourceFrame == Profiler.ResultsFrameIndex();
                });
                if (It == Samples.end() || It->Matched) return;
                u32 Scopes = 0;
                for (const auto& Scope : Profiler.Results()) {
                    const std::string_view Name = Scope.Name;
                    if (Name == "Frame (GPU)") { It->FrameMs = Scope.RawMilliseconds; ++Scopes; }
                    if (Name == "GPU main-view stream - depth") { It->DepthMs = Scope.RawMilliseconds; ++Scopes; }
                    if (Name == "GPU culling - late") { It->LateMs = Scope.RawMilliseconds; ++Scopes; }
                }
                Require(Scopes == 3 && It->FrameMs > 0, "spatial benchmark missed a GPU scope");
                It->Matched = true;
            };
            for (u32 Step = 0; Step < SampleCount; ++Step) {
                const float T = static_cast<float>(Step) / 60.0f;
                R.SetCameraPose(Base + Vec3{ T, 0, 0 }, Pitch, Yaw + 3 * T, false);
                const auto Start = std::chrono::steady_clock::now();
                Frame(R);
                const double Wall = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - Start).count();
                const auto& Stats = R.CpuStats();
                Require(Stats.GpuIndirectMainViewActive && Stats.SpatialMainViewActive == Spatial &&
                            Stats.GpuIndirectCountersValid && Stats.GpuIndirectStatus == 1 &&
                            Stats.GpuIndirectGpuReason == 0 && Stats.GpuIndirectLastReason == 0,
                        "spatial benchmark recorded the wrong source or hit a canary");
                Require(Stats.DrawListCacheActive == Cached, "draw-list cache arm fell back");
                if (Cached)
                    Require(Stats.DrawListSceneScanned == 0 &&
                                Stats.DrawListCullVisited == Stats.RasterFallbackMain.Considered -
                                    Stats.RasterFallbackMain.Reasons[GpuRasterEligible],
                            "steady cached frame visited the full scene or included GPU-owned items");
                else
                    Require(Stats.DrawListSceneScanned == R.GetScene().Renderables().size(),
                            "uncached arm missed its scene traversal");
                Samples.push_back({ Stats.SourceFrameIndex, Stats.DrawListCacheReservedBytes,
                    Stats.GpuIndirectOutputs,
                    Stats.SpatialMainViewRanges, Stats.DrawListSceneScanned, Stats.DrawListCullVisited,
                    Wall, Stats.BuildDrawListsMs, Stats.CullSortMs });
                Collect();
            }
            for (u32 I = 0; I < 8 && !Samples.back().Matched; ++I) {
                Frame(R);
                Collect();
            }
            for (u32 Step = 0; Step < Samples.size(); ++Step) {
                const auto& Sample = Samples[Step];
                Require(Sample.Matched && Sample.WallMs < 1000 && Sample.FrameMs < 1000,
                        "interrupted spatial benchmark sample or missing timestamp");
                Csv << Arm << ',' << Step << ',' << Sample.SourceFrame << ',' << Sample.Outputs << ','
                    << Sample.Ranges << ',' << Sample.Scanned << ',' << Sample.Visited << ','
                    << Sample.CacheBytes << ','
                    << Sample.WallMs << ',' << Sample.BuildMs << ',' << Sample.CullMs << ',' << Sample.FrameMs << ','
                    << Sample.DepthMs << ',' << Sample.LateMs << '\n';
            }
            Csv.flush();
            std::cout << "Spatial main-view arm " << Arm << " complete\n" << std::flush;
        }
        Require(static_cast<bool>(Csv), "failed to write spatial benchmark CSV");
        std::ofstream Meta(Dir / "spatial-main-build.txt");
        Meta << SMILE_BUILD_COMMIT << '\n';
    }
    FFrameCapture::FResult Capture(Renderer& R,const std::filesystem::path& Dir,
                                   const std::string& Label, bool NrdProbe, u32 Warmup = 128,
                                   const char* SceneLabel = "Phase7 representative shadow workload") {
        FCaptureRequest Q; Q.OutputDir=Dir.wstring(); Q.Label=Label;
        Q.SceneName=SceneLabel; Q.WarmupFrames=Warmup;
        Q.Preset=ECapturePreset::Gameplay; Q.ResetHistory=true;
        Q.NrdIndirectDiagnostics=NrdProbe;
        Q.PinTimeOfDayHours=R.GetTimeOfDay().TimeHours;
        Require(R.RequestCapture(Q),"benchmark capture refused");
        FFrameCapture::FResult Out;
        for(u32 I=0;I<160;++I) {
            Frame(R);
            if(R.ConsumeCaptureResult(Out)) {
                Require(Out.Success,"benchmark capture failed");
                // Result delivery precedes the renderer's deferred settings/clock restore.
                // Consume that frame BEFORE the next arm sets its warmup conditions.
                Frame(R);
                return Out;
            }
        }
        throw std::runtime_error("benchmark capture did not finish");
    }
    void MeasureMainPromotion(Renderer& R, const std::filesystem::path& Dir,
                              const Vec3& Base, float Pitch, float Yaw, bool Lighting, bool Attribution,
                              bool DepthWork, bool TemporalDepth) {
        auto& S = R.Settings();
        S.SetUseSunShadows(Lighting);
        S.SetGpuIndirectSun(false);
        S.SetGpuIndirectLocal(false);
        S.SetUseGI(Lighting);
        S.SetUseReSTIRGI(Lighting);
        S.SetUseReflections(Lighting);
        S.SetUseAO(Lighting);
        S.SetRadianceCacheEnabled(Lighting);
        S.SetRadianceCacheQuery(Lighting);
        S.SetIndirectPrimary(Lighting ? EIndirectPrimary::ReSTIR_SHaRC : EIndirectPrimary::Off);
        S.SetDenoiser(Lighting ? EDenoiser::NRD : EDenoiser::None);
        S.SetFrustumCulling(true);
        S.SetOcclusionCulling(true);
        if (DepthWork) R.EnableDepthPipelineStatistics();
        auto& TOD = R.GetTimeOfDay();
        TOD.Enabled = true;
        TOD.Running = false;
        TOD.TimeHours = 16;
        std::ofstream Csv(Dir / "main-promotion.csv");
        Csv << "arm,step,cpu_frame,gpu_frame,x,y,z,pitch,yaw,wall_ms,frame_gpu_ms,tlas_gpu_ms,build_ms,cull_ms,submit_ms,"
               "scanned,object_written,object_reserved,depth_direct,gbuffer_direct,depth_indirect,gbuffer_indirect,"
               "gpu_commands,ranges,stream_depth_gpu_ms,late_cull_gpu_ms,hzb_gpu_ms,zprepass_gpu_ms,"
               "gbuffer_gpu_ms,tlas_built,lighting_gpu_ms,gi_gpu_ms,reflections_gpu_ms,nrd_gpu_ms,"
               "csm_gpu_ms,ddgi_wait_gpu_ms,depth_ia_primitives,depth_ia_vertices,depth_vs_invocations,"
               "depth_ps_invocations,depth_clip_invocations,depth_clip_primitives,"
               "recovery_stream_gpu_ms,recovery_depth_gpu_ms\n" << std::setprecision(10);
        std::ofstream Captures(Dir / "captures.csv");
        Captures << "arm,png,manifest\n";

        enum class EMainPath { Classic, BindlessDirect, BindlessFrustum, Flat, Spatial, TemporalSpatial };
        const auto IsSpatial = [](EMainPath Path) {
            return Path == EMainPath::Spatial || Path == EMainPath::TemporalSpatial;
        };
        const auto IsIndirect = [&](EMainPath Path) { return IsSpatial(Path) || Path == EMainPath::Flat; };
        const auto Select = [&](EMainPath Path) {
            const bool Bindless = Path != EMainPath::Classic;
            const bool Indirect = IsIndirect(Path);
            const bool Spatial = IsSpatial(Path);
            if (Bindless) {
                S.SetBindlessMaterials(true);
                S.SetBindlessTransforms(true);
            }
            S.SetGpuIndirectMainView(Indirect);
            S.SetGpuCulling(Indirect);
            S.SetSpatialMainView(Spatial);
            S.SetGpuTemporalDepth(Path == EMainPath::TemporalSpatial);
            const bool Occlusion = Path != EMainPath::BindlessFrustum;
            S.SetOcclusionCulling(Occlusion);
            if (!Bindless) S.SetBindlessMaterials(false);
            Require(S.GetBindlessMaterials() == Bindless && S.GetBindlessTransforms() == Bindless &&
                    S.GetGpuIndirectMainView() == Indirect && S.GetGpuCulling() == Indirect &&
                    S.GetSpatialMainView() == Spatial && S.GetOcclusionCulling() == Occlusion &&
                    S.GetGpuTemporalDepth() == (Path == EMainPath::TemporalSpatial),
                    "main-view promotion or rollback was refused");
        };
        const auto Validate = [&](const FCpuFrameStats& C, EMainPath Path) {
            const bool Bindless = Path != EMainPath::Classic;
            const bool Indirect = IsIndirect(Path);
            const auto& G = C.Pass(ESubmitPass::GBuffer);
            const auto& Z = C.Pass(ESubmitPass::ZPrepassOpaque);
            const auto& Mask = C.Pass(ESubmitPass::ZPrepassMasked);
            Require(!C.GpuSunActive && !C.GpuLocalActive, "shadow submission changed");
            Require(C.GpuIndirectMainViewActive == Indirect &&
                    C.SpatialMainViewActive == IsSpatial(Path),
                    "effective main-view path changed");
            Require((C.ObjectConstantBytes == 0) == Bindless &&
                    (C.ObjectConstantBytesReserved == 0) == Bindless, "unexpected ObjectCB usage");
            if (Indirect) {
                Require(C.GpuIndirectCountersValid && C.GpuIndirectStatus == 1 &&
                        C.GpuIndirectGpuReason == 0 && C.GpuIndirectLastReason == 0 &&
                        C.GpuIndirectCommands > 0 && C.DrawListSceneScanned == 0 && G.IndirectCalls > 0 &&
                        Z.IndirectCalls + Mask.IndirectCalls > 0, "candidate main view fell back or hit a canary");
            } else {
                Require(G.IndirectCalls + Z.IndirectCalls + Mask.IndirectCalls == 0 &&
                        G.Draws > 0 && Z.Draws + Mask.Draws > 0, "direct main view did not restore draws");
                Require((G.TransformSlotSets > 0) == Bindless && (G.TransformBinds > 0) == !Bindless,
                        "direct main view used the wrong transform binding");
            }
        };
        enum ETiming {
            FrameGpu, Tlas, StreamDepth, LateCull, Hzb, ZPrepass, GBuffer,
            LightingPass, Gi, Reflections, Nrd, Csm, DdgiWait, RecoveryStream, RecoveryDepth, TimingCount
        };
        constexpr std::array<std::string_view, TimingCount> ScopeNames{
            "Frame (GPU)", FRaytracingScene::kTlasBuildGpuScope, "GPU main-view stream - depth",
            "GPU culling - late", "HZB", "Z-prepass", "G-buffer (geometria)", "Deferred lighting",
            "ReSTIR GI", "Reflexos (trace)", "NRD denoise", "Sombras — sol (CSM)", "Espera do DDGI",
            "GPU depth recovery stream", "Z-prepass recovery"
        };
        struct FMainSample {
            FCpuFrameStats Cpu;
            Vec3 Position;
            double WallMs;
            float Yaw;
            u64 GpuSource = ~u64(0);
            std::array<double, TimingCount> Gpu;
            D3D12_QUERY_DATA_PIPELINE_STATISTICS Depth{};
        };
        constexpr u32 SamplesPerArm = 48;
        struct FArm { const char* Name; EMainPath Path; };
        using enum EMainPath;
        constexpr FArm PromotionArms[]{
            {"off_a", Classic}, {"on_a", Spatial}, {"off_b", Classic}, {"on_b", Spatial}
        };
        // Reverse the second sequence so each path sees both sides of the run's drift.
        constexpr FArm AttributionArms[]{
            {"off_a", Classic}, {"bindless_a", BindlessDirect}, {"flat_a", Flat}, {"on_a", Spatial},
            {"on_b", Spatial}, {"flat_b", Flat}, {"bindless_b", BindlessDirect}, {"off_b", Classic}
        };
        // The prepass in Spatial uses frustum before writing depth. Frustum-only direct
        // gives the same shaders and an independent control for the geometry it receives.
        constexpr FArm DepthArms[]{
            {"bindless_a", BindlessDirect}, {"frustum_a", BindlessFrustum}, {"on_a", Spatial},
            {"on_b", Spatial}, {"frustum_b", BindlessFrustum}, {"bindless_b", BindlessDirect}
        };
        constexpr FArm TemporalArms[]{
            {"off_a", Spatial}, {"temporal_a", TemporalSpatial},
            {"temporal_b", TemporalSpatial}, {"off_b", Spatial}
        };
        std::span<const FArm> Arms = PromotionArms;
        if (Attribution) Arms = AttributionArms;
        if (DepthWork) Arms = DepthArms;
        if (TemporalDepth) Arms = TemporalArms;
        for (const FArm& Arm : Arms) {
            const bool Indirect = IsIndirect(Arm.Path);
            Select(Arm.Path);
            R.SetCameraPose(Base, Pitch, Yaw);
            for (u32 I = 0; I < (Lighting ? 128u : 24u); ++I) Frame(R);
            std::vector<FMainSample> Samples;
            Samples.reserve(SamplesPerArm);
            const auto Collect = [&] {
                const auto& Profiler = R.GetGpuProfiler();
                for (auto& Sample : Samples) {
                    if (Sample.Cpu.SourceFrameIndex != Profiler.ResultsFrameIndex() ||
                        Sample.GpuSource != ~u64(0)) continue;
                    Sample.GpuSource = Profiler.ResultsFrameIndex();
                    Sample.Gpu.fill(-1);
                    for (const auto& Scope : Profiler.Results()) {
                        const auto It = std::find(ScopeNames.begin(), ScopeNames.end(), Scope.Name);
                        if (It == ScopeNames.end()) continue;
                        auto& Duration = Sample.Gpu[static_cast<std::size_t>(It - ScopeNames.begin())];
                        Require(Duration < 0, "duplicate main-view GPU timing scope");
                        Duration = Scope.RawMilliseconds;
                    }
                    const auto& Gpu = Sample.Gpu;
                    const bool Occlusion = Arm.Path != BindlessFrustum;
                    const bool Temporal = Arm.Path == TemporalSpatial;
                    Require(Gpu[FrameGpu] > 0 && Gpu[Tlas] <= Gpu[FrameGpu] &&
                            (Gpu[Hzb] >= 0) == Occlusion && Gpu[ZPrepass] >= 0 && Gpu[GBuffer] >= 0 &&
                            (Gpu[StreamDepth] >= 0) == Indirect && (Gpu[LateCull] >= 0) == Indirect &&
                            (Gpu[RecoveryStream] >= 0) == Temporal && (Gpu[RecoveryDepth] >= 0) == Temporal,
                            "missing or unexpected main-view GPU timing scope");
                    if (DepthWork) {
                        const auto& Stats = Profiler.PipelineStatistics();
                        Require(Stats && Stats->IAPrimitives > 0 && Stats->IAVertices > 0 &&
                                Stats->VSInvocations > 0, "missing Z-prepass primitive counts for timed frame");
                        Sample.Depth = *Stats;
                    }
                    break;
                }
            };
            for (u32 Step = 0; Step < SamplesPerArm; ++Step) {
                const float T = static_cast<float>(Step) / 60.0f;
                const float SampleYaw = Yaw + T * 3.0f;
                R.SetCameraPose(Base + Vec3{T, 0, 0}, Pitch, SampleYaw, false);
                const auto Start = std::chrono::steady_clock::now();
                Frame(R);
                const double Ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - Start).count();
                Validate(R.CpuStats(), Arm.Path);
                Samples.push_back({R.CpuStats(), R.GetCameraPos(), Ms, SampleYaw});
                Collect();
            }
            for (u32 I = 0; I < 8 && Samples.back().GpuSource == ~u64(0); ++I) {
                Frame(R);
                Collect();
            }
            for (u32 Step = 0; Step < Samples.size(); ++Step) {
                const auto& Sample = Samples[Step];
                const auto& C = Sample.Cpu;
                const auto& G = C.Pass(ESubmitPass::GBuffer);
                const auto& Z = C.Pass(ESubmitPass::ZPrepassOpaque);
                const auto& Mask = C.Pass(ESubmitPass::ZPrepassMasked);
                Require(Sample.GpuSource == C.SourceFrameIndex && Sample.Gpu[FrameGpu] > 0 &&
                        Sample.Gpu[FrameGpu] < 1000 && Sample.WallMs < 1000,
                        "missing or interrupted benchmark sample");
                const auto Ms = [&](ETiming Scope) { return std::max(0.0, Sample.Gpu[Scope]); };
                const auto& Depth = Sample.Depth;
                Csv << Arm.Name << ',' << Step << ',' << C.SourceFrameIndex << ',' << Sample.GpuSource << ','
                    << Sample.Position.X << ',' << Sample.Position.Y << ',' << Sample.Position.Z << ','
                    << Pitch << ',' << Sample.Yaw << ',' << Sample.WallMs << ',' << Ms(FrameGpu) << ','
                    << Ms(Tlas) << ',' << C.BuildDrawListsMs << ','
                    << C.CullSortMs << ',' << C.SubmitMs << ',' << C.DrawListSceneScanned << ','
                    << C.ObjectConstantBytes << ',' << C.ObjectConstantBytesReserved << ',' << Z.Draws + Mask.Draws << ','
                    << G.Draws << ',' << Z.IndirectCalls + Mask.IndirectCalls << ',' << G.IndirectCalls << ','
                    << (Indirect ? C.GpuIndirectCommands : 0u) << ',' << C.SpatialMainViewRanges << ','
                    << Ms(StreamDepth) << ',' << Ms(LateCull) << ',' << Ms(Hzb) << ',' << Ms(ZPrepass) << ','
                    << Ms(GBuffer) << ',' << (Sample.Gpu[Tlas] >= 0) << ',' << Ms(LightingPass) << ','
                    << Ms(Gi) << ',' << Ms(Reflections) << ',' << Ms(Nrd) << ',' << Ms(Csm) << ',' << Ms(DdgiWait) << ','
                    << Depth.IAPrimitives << ',' << Depth.IAVertices << ',' << Depth.VSInvocations << ','
                    << Depth.PSInvocations << ',' << Depth.CInvocations << ',' << Depth.CPrimitives << ','
                    << Ms(RecoveryStream) << ',' << Ms(RecoveryDepth) << '\n';
            }
            Csv.flush();
            R.SetCameraPose(Base, Pitch, Yaw);
            const auto Cap = Capture(R, Dir, Arm.Name, false, Lighting ? 128u : 16u, "Phase8 main-view promotion");
            Captures << Arm.Name << ',' << std::filesystem::path(Cap.PngPath).generic_string() << ','
                     << std::filesystem::path(Cap.ManifestPath).generic_string() << '\n';
            Captures.flush();
            std::cout << "main promotion/" << Arm.Name << ": " << Samples.size() << " matched frames\n" << std::flush;
        }
        Select(Classic);
        Frame(R);
        Validate(R.CpuStats(), Classic);
        Require(static_cast<bool>(Csv) && static_cast<bool>(Captures), "failed to write main-view measurements");
        std::ofstream(Dir / "main-promotion-build.txt") << SMILE_BUILD_COMMIT << '\n';
    }
}
int wmain(int Argc,wchar_t** Argv) try {
    Require(Argc==8 || (Argc==9 && (std::wstring_view(Argv[8])==L"--smoke" ||
        std::wstring_view(Argv[8])==L"--cpu-control" || std::wstring_view(Argv[8])==L"--cpu-control-no-cache" ||
        std::wstring_view(Argv[8])==L"--cpu-control-no-ddgi" || std::wstring_view(Argv[8])==L"--cpu-control-no-nrd" ||
        std::wstring_view(Argv[8])==L"--cpu-control-nrd-probe" ||
        std::wstring_view(Argv[8])==L"--spatial-main" ||
        std::wstring_view(Argv[8])==L"--draw-list-cache" ||
        std::wstring_view(Argv[8])==L"--main-promotion" ||
        std::wstring_view(Argv[8])==L"--main-promotion-isolated" ||
        std::wstring_view(Argv[8])==L"--main-attribution" ||
        std::wstring_view(Argv[8])==L"--main-attribution-isolated" ||
        std::wstring_view(Argv[8])==L"--main-depth-work" ||
        std::wstring_view(Argv[8])==L"--main-depth-work-isolated" ||
        std::wstring_view(Argv[8])==L"--main-temporal-depth" ||
        std::wstring_view(Argv[8])==L"--main-temporal-depth-isolated")),
        "usage: SmileShadowWorkloadBenchmark <scene> <out> <x> <y> <z> <pitch> <yaw> [--smoke|--cpu-control|--cpu-control-no-cache|--cpu-control-no-ddgi|--cpu-control-no-nrd|--cpu-control-nrd-probe|--spatial-main|--draw-list-cache|--main-promotion|--main-promotion-isolated|--main-attribution|--main-attribution-isolated|--main-depth-work|--main-depth-work-isolated|--main-temporal-depth|--main-temporal-depth-isolated]");
    const bool Smoke=Argc==9 && std::wstring_view(Argv[8])==L"--smoke";
    const bool NrdProbe=Argc==9 && std::wstring_view(Argv[8])==L"--cpu-control-nrd-probe";
    const bool NoNrd=Argc==9 && std::wstring_view(Argv[8])==L"--cpu-control-no-nrd";
    const bool NoDdgi=NoNrd || (Argc==9 && std::wstring_view(Argv[8])==L"--cpu-control-no-ddgi");
    const bool NoCache=NoDdgi || (Argc==9 && std::wstring_view(Argv[8])==L"--cpu-control-no-cache");
    const bool CpuControl=NrdProbe || NoCache || (Argc==9 && std::wstring_view(Argv[8])==L"--cpu-control");
    FKeepAwake Awake;
    const auto Dir=std::filesystem::absolute(Argv[2]);
    std::filesystem::create_directories(Dir);
    Require(InitializeLogger({Dir/"renderer.log",false}),"logger initialization failed");
    FWindow Window; Require(Window.Handle!=nullptr,"benchmark window creation failed");
    Renderer R; R.Initialize(Window.Handle,1300,730);
    const Vec3 Base{std::stof(Argv[3]),std::stof(Argv[4]),std::stof(Argv[5])};
    const float Pitch=std::stof(Argv[6]),Yaw=std::stof(Argv[7]);
    auto& S=R.Settings(); S.SetVSync(false); S.SetUpscaler(EUpscaler::None); S.SetUseTAA(false);
    S.SetDenoiser(EDenoiser::None); S.SetUseGI(false); S.SetUseReflections(false); S.SetUseAO(false);
    S.SetUseReSTIRDI(false); S.SetUseClouds(false); S.SetUseVolumetricFog(false);
    S.SetUseWater(false); S.SetRainAmount(0); S.SetRadianceCacheAutoWarmup(false);
    Require(R.LoadCookedScene(Argv[1]),"authored scene load failed");
    // Reassert after load as well: scene import must not silently redefine the experiment.
    S.SetVSync(false); S.SetUpscaler(EUpscaler::None); S.SetRenderScale(1); S.SetUseTAA(false);
    S.SetUseReSTIRDI(false); S.SetUseClouds(false); S.SetUseVolumetricFog(false);
    S.SetUseWater(false); S.SetRainAmount(0);
    R.SetCameraPose(Base,Pitch,Yaw);
    const auto Mode = Argc == 9 ? std::wstring_view(Argv[8]) : std::wstring_view{};
    const bool Attribution = Mode == L"--main-attribution" || Mode == L"--main-attribution-isolated";
    const bool TemporalDepth = Mode == L"--main-temporal-depth" || Mode == L"--main-temporal-depth-isolated";
    const bool DepthWork = TemporalDepth || Mode == L"--main-depth-work" || Mode == L"--main-depth-work-isolated";
    if (DepthWork || Attribution || Mode == L"--main-promotion" || Mode == L"--main-promotion-isolated") {
        const bool Lighting = Mode == L"--main-promotion" || Mode == L"--main-attribution" ||
                              Mode == L"--main-depth-work" || Mode == L"--main-temporal-depth";
        MeasureMainPromotion(R, Dir, Base, Pitch, Yaw, Lighting, Attribution, DepthWork, TemporalDepth);
        R.Shutdown();
        ShutdownLogger();
        return 0;
    }
    S.SetBindlessMaterials(true); S.SetBindlessTransforms(true);
    S.SetGpuIndirectMainView(true); S.SetGpuCulling(true); S.SetGpuIndirectLocal(true);
    S.SetGpuShadowSourceSharing(false); // isolate CSM submission from Local source availability
    S.SetUseSunShadows(true);
    Require(S.GetBindlessTransforms() && S.GetGpuIndirectMainView() && S.GetGpuCulling(),
        "benchmark needs bindless and GPU culling support");
    if (Mode == L"--spatial-main" || Mode == L"--draw-list-cache") {
        MeasureSpatialMain(R, Dir, Base, Pitch, Yaw, Mode == L"--draw-list-cache");
        R.Shutdown();
        ShutdownLogger();
        return 0;
    }
    auto& Scene=R.GetScene();
    // Pick existing nearby props by world size, without moving them into the view or replacing
    // authored content. Dynamic membership is changed once, not invalidated as static per tick.
    std::vector<std::pair<float,u32>> Candidates;
    for(u32 I=0;I<Scene.Renderables().size();++I) {
        const auto& O=Scene.Renderables()[I];
        const float Size=(O.AABBMax-O.AABBMin).Length();
        const float Distance=((O.AABBMax+O.AABBMin)*0.5f-Base).Length();
        if(O.Visible && !O.RaytracingOnly && O.Mesh && O.Material && !O.Material->Blend &&
           !O.Material->Constants.HasEmissiveMap && O.Material->Constants.EmissiveFactor.X==0 &&
           O.Material->Constants.EmissiveFactor.Y==0 && O.Material->Constants.EmissiveFactor.Z==0 &&
           Size>0.4f && Size<6.0f && Distance<40)
            Candidates.emplace_back(Distance,I);
    }
    std::sort(Candidates.begin(),Candidates.end());
    Require(!Candidates.empty(),"no nearby authored prop for dynamic workload");
    std::vector<FMover> Movers;
    for(size_t I=0;I<std::min<size_t>(8,Candidates.size());++I)
        Movers.push_back({Candidates[I].second,Scene.Renderables()[Candidates[I].second].Transform,
            Scene.Renderables()[Candidates[I].second].Mobility});
    std::ofstream Meta(Dir/"metadata.json");
    Meta << std::setprecision(10) << "{\"schema\":1,\"build\":" << std::quoted(SMILE_BUILD_COMMIT)
         << ",\"scene\":" << std::quoted(std::filesystem::path(Argv[1]).generic_string())
         << ",\"gpu\":" << std::quoted(std::filesystem::path(R.GetGpuDescription()).string())
         << ",\"renderables\":" << Scene.Renderables().size()
         << ",\"width\":1300,\"height\":730,\"samplesPerArm\":" << (Smoke?16:120)
         << ",\"warmupFrames\":" << (Smoke?16:64)
         << ",\"minimumWarmupSeconds\":" << (Smoke?0:2)
         << ",\"preventIdleSleep\":true"
         << ",\"cpuControl\":" << (CpuControl?"true":"false")
         << ",\"captureResetContract\":3"
         << ",\"radianceCacheAllowed\":" << (NoCache?"false":"true")
         << ",\"ddgiTerminatorOff\":" << (NoDdgi?"true":"false")
         << ",\"nrdAllowed\":" << (NoNrd?"false":"true")
         << ",\"nrdIndirectDiagnostics\":" << (NrdProbe?"true":"false")
         << ",\"simulationHz\":60,\"dayLengthSeconds\":600,\"gpuShadowSourceSharing\":false,\"smoke\":" << (Smoke?"true":"false")
         << ",\"camera\":[" << Base.X << ',' << Base.Y << ',' << Base.Z << ',' << Pitch << ',' << Yaw
         << "],\"movers\":[";
    for(size_t I=0;I<Movers.size();++I) {
        const auto& O=Scene.Renderables()[Movers[I].Index];
        if(I) Meta << ',';
        Meta << "{\"index\":" << Movers[I].Index << ",\"id\":" << O.Id
             << ",\"name\":" << std::quoted(O.Name) << '}';
    }
    Meta << "]}\n"; Meta.close();
    std::ofstream Csv(Dir/"samples.csv");
    Csv << "regime,workload,arm,step,cpuFrame,gpuFrame,wallMs,buildMs,cullMs,batchMs,shadowListsMs,submitMs,"
           "refreshMask,sunActive,lastReason,gpuReason,validViews,indirectCalls,directDraws,staticCandidates,"
           "dynamicCandidates,fullListBuilds,sunMs,streamMs,rasterMs,frameGpuMs,cameraX,cameraY,cameraZ,hours,sunX,sunY,sunZ,moverDisplacement,giMs,reflectionsMs,cpuDynamicDraws,gpuDynamicLast,warmupHours\n";
    Csv << std::setprecision(10);
    std::ofstream Captures(Dir/"captures.csv"); Captures << "regime,workload,arm,png,manifest\n";
    const FWorkload Cases[]{
        {"idle",false,false,false,true}, {"camera",true,false,false,true},
        {"dynamic",false,true,false,true}, {"sun",false,false,true,true},
        {"combined",true,true,true,true}, {"uncached",false,false,false,false}};
    for(bool Lighting : {false,true}) {
        if(Smoke && Lighting) break;
        if(CpuControl && !Lighting) continue;
        const char* Regime=Lighting?"raster_gi":"isolated";
        S.SetUseGI(Lighting); S.SetUseReSTIRGI(Lighting); S.SetUseReflections(Lighting);
        S.SetUseAO(Lighting); S.SetRadianceCacheEnabled(Lighting&&!NoCache); S.SetRadianceCacheQuery(Lighting&&!NoCache);
        S.SetIndirectPrimary(Lighting?EIndirectPrimary::ReSTIR_SHaRC:EIndirectPrimary::Off);
        S.SetDenoiser(Lighting&&!NoNrd?EDenoiser::NRD:EDenoiser::None);
        S.SetGIMeasureTerminatorOff(NoDdgi);
        for(const auto& Case:Cases) {
            if(CpuControl && std::string_view(Case.Name)!="combined") continue;
            if((Lighting || Smoke) && std::string_view(Case.Name)!="idle" &&
               std::string_view(Case.Name)!="combined") continue;
            for(u32 Arm=0;Arm<4;++Arm) {
                const bool Indirect=!CpuControl && (Arm==1 || Arm==3);
                static constexpr const char* StandardNames[]{"off_a","on_a","off_b","on_b"};
                static constexpr const char* ControlNames[]{"cpu_a","cpu_b","cpu_c","cpu_d"};
                const char* ArmName=CpuControl?ControlNames[Arm]:StandardNames[Arm];
                S.SetGpuIndirectSun(Indirect);
                Require(S.GetGpuIndirectSun()==Indirect,"CSM submission toggle refused");
                auto& Tod=R.GetTimeOfDay(); Tod.Enabled=true; Tod.Running=false; Tod.TimeHours=16;
                R.SetCameraPose(Base,Pitch,Yaw);
                for(const auto& M:Movers) {
                    auto& O=Scene.Renderables()[M.Index]; O.Transform=M.Original; O.RefreshWorldBounds();
                    O.Mobility=Case.Objects?EMobility::Dynamic:M.OriginalMobility;
                    Scene.BumpTransformsVersion(M.Index); Scene.BumpStaticCastersVersion(M.Index);
                }
                S.SetShadowCascadeCache(Case.Cache);
                Require(S.GetShadowCascadeCache()==Case.Cache,"CSM cache policy refused");
                S.NotifyDeterministicCapture();
                const auto WarmStart=std::chrono::steady_clock::now();
                for(u32 I=0; I<(Smoke?16u:64u) || (!Smoke &&
                    std::chrono::steady_clock::now()-WarmStart<std::chrono::seconds(2)); ++I) Frame(R);
                const float WarmupHours=Tod.TimeHours;
                Require(WarmupHours==16.0f,"capture restore changed benchmark warmup time");
                const u32 N=Smoke?16:120;
                std::vector<FRow> Rows; Rows.reserve(N);
                for(u32 Step=0;Step<N;++Step) {
                    // A fixed 60-Hz input trajectory, independent of measured throughput.
                    const float T=static_cast<float>(Step)/60.0f;
                    const Vec3 Position=Base+Vec3{Case.Camera?1.5f*T:0,0,0};
                    R.SetCameraPose(Position,Pitch,Yaw+(Case.Camera?3.0f*T:0),false);
                    Tod.TimeHours=16.0f+(Case.Sun?T*24.0f/600.0f:0);
                    if(Case.Objects) for(size_t J=0;J<Movers.size();++J) {
                        const auto& M=Movers[J]; auto& O=Scene.Renderables()[M.Index];
                        const auto OldMin=O.AABBMin,OldMax=O.AABBMax;
                        O.Transform=M.Original;
                        O.Transform.Position.X+=0.5f*(std::sin(T*3.14159265f+J*0.7f)-std::sin(J*0.7f));
                        O.RefreshWorldBounds(); Scene.BumpTransformsVersion(M.Index);
                        R.NotifyGIRegionChanged(OldMin,OldMax,EGIRegionChange::Geometry);
                        R.NotifyGIRegionChanged(O.AABBMin,O.AABBMax,EGIRegionChange::Geometry);
                    }
                    const auto Start=std::chrono::steady_clock::now(); Frame(R);
                    FRow Row; Row.Step=Step; Row.Cpu=R.CpuStats();
                    Row.Wall=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-Start).count();
                    Row.Camera=R.GetCameraPos(); Row.Hours=Tod.TimeHours; Row.Sun=S.GetSunDirection();
                    for(const auto& M:Movers)
                        Row.Motion+=(Scene.Renderables()[M.Index].Transform.Position-M.Original.Position).Length();
                    for(u32 C=0;C<FSunShadows::kNumCascades;++C) {
                        const auto& Stats=R.GetSunShadows().CascadeStats(C);
                        Row.CpuDynamicDraws+=Stats.SubmittedDynamic;
                        Row.GpuDynamicLast+=Stats.GpuDynamic; // delayed telemetry, not CPU/GPU frame-paired
                    }
                    Require(Row.Cpu.GpuSunActive==Indirect,"CSM effective path changed during measurement");
                    Require(Row.Cpu.GpuIndirectMainViewActive && Row.Cpu.GpuIndirectStatus==1 &&
                        Row.Cpu.GpuIndirectGpuReason==0,"main-view baseline changed during measurement");
                    Require(S.GetUseGI()==Lighting && S.GetUseReflections()==Lighting &&
                        S.GetDenoiser()==(Lighting&&!NoNrd?EDenoiser::NRD:EDenoiser::None),
                        "lighting regime changed during measurement");
                    Require(S.GetRadianceCacheEnabled()==(Lighting&&!NoCache) &&
                        S.GetRadianceCacheQuery()==(Lighting&&!NoCache),"radiance cache isolation changed during measurement");
                    Require(S.GetGIMeasureTerminatorOff()==NoDdgi,"DDGI terminator isolation changed during measurement");
                    Require(R.RenderWidth()==1300 && R.RenderHeight()==730 &&
                        R.OutputWidth()==1300 && R.OutputHeight()==730 && !S.GetUseTAA(),
                        "native resolution or jitter regime changed during measurement");
                    if(Indirect) Require(Row.Cpu.GpuSunLastReason==0 && Row.Cpu.GpuSunReason==0 &&
                        Row.Cpu.GpuSunFullListBuilds==0,"indirect CSM rejected a representative frame");
                    Rows.push_back(Row); CollectGpu(R,Rows,Lighting&&!NoNrd);
                }
                // Drain profiler latency with the final pose; never join CPU frame F to GPU F-2.
                for(u32 I=0;I<8 && !std::all_of(Rows.begin(),Rows.end(),[](const auto& X){return X.Matched;});++I) {
                    Frame(R); CollectGpu(R,Rows,Lighting&&!NoNrd);
                }
                for(const auto& X:Rows) {
                    Require(X.Matched,"GPU timestamp frame was lost");
                    const auto& C=X.Cpu; const auto& P=C.Pass(ESubmitPass::SunShadows);
                    Csv << Regime << ',' << Case.Name << ',' << ArmName << ',' << X.Step << ','
                        << C.SourceFrameIndex << ',' << X.GpuSource << ',' << X.Wall << ','
                        << C.BuildDrawListsMs << ',' << C.CullSortMs << ',' << C.BatchSortMs << ','
                        << C.ShadowListsMs << ',' << C.SubmitMs << ',' << C.SunRefreshMask << ','
                        << C.GpuSunActive << ',' << C.GpuSunLastReason << ',' << C.GpuSunReason << ','
                        << C.GpuSunValidViews << ',' << P.IndirectCalls << ',' << P.Draws << ','
                        << C.GpuSunStaticCandidates << ',' << C.GpuSunDynamicCandidates << ','
                        << C.GpuSunFullListBuilds << ',' << X.Csm << ',' << X.Stream << ',' << X.Raster << ','
                        << X.GpuFrame << ',' << X.Camera.X << ',' << X.Camera.Y << ',' << X.Camera.Z << ','
                        << X.Hours << ',' << X.Sun.X << ',' << X.Sun.Y << ',' << X.Sun.Z << ',' << X.Motion << ','
                        << X.Gi << ',' << X.Reflections << ',' << X.CpuDynamicDraws << ',' << X.GpuDynamicLast << ',' << WarmupHours << '\n';
                }
                Csv.flush();
                if(!Smoke && (std::string_view(Case.Name)=="idle" || std::string_view(Case.Name)=="combined")) {
                    const auto Cap=Capture(R,Dir,std::string(Regime)+"_"+Case.Name+"_"+ArmName,NrdProbe);
                    Captures << Regime << ',' << Case.Name << ',' << ArmName << ','
                             << std::filesystem::path(Cap.PngPath).generic_string() << ','
                             << std::filesystem::path(Cap.ManifestPath).generic_string() << '\n';
                    Captures.flush();
                    if(!Lighting && std::string_view(Case.Name)=="idle" && Arm==3) {
                        S.SetUseSunShadows(false);
                        const auto Negative=Capture(R,Dir,"isolated_idle_sun_off",false);
                        Captures << Regime << ',' << Case.Name << ",sun_off,"
                            << std::filesystem::path(Negative.PngPath).generic_string() << ','
                            << std::filesystem::path(Negative.ManifestPath).generic_string() << '\n';
                        Captures.flush(); S.SetUseSunShadows(true);
                    }
                }
                std::cout << Regime << '/' << Case.Name << '/' << ArmName << ": " << N
                          << " matched CPU/GPU frames\n" << std::flush;
            }
        }
    }
    R.Shutdown(); std::ofstream(Dir/"complete.txt") << SMILE_BUILD_COMMIT << '\n';
    return 0;
} catch(const std::exception& E) { std::cerr<<"FAIL: "<<E.what()<<'\n'; return 1; }
