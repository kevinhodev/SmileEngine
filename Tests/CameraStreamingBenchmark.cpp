#include "Smile/Core/Logger.h"
#include "Smile/Graphics/Renderer/Renderer.h"
#include "Smile/Graphics/Renderer/RenderSettings.h"
#include "Smile/Scene/Scene.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <locale>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

namespace {
    using namespace Smile;
    namespace fs = std::filesystem;
    using Clock = std::chrono::steady_clock;

    constexpr u32 kLogicalPages = 8192;
    constexpr u32 kPageSize = 256;
    constexpr u32 kPageLimit = 4;
    constexpr u32 kInstanceLimit = kPageLimit * kPageSize;
    constexpr u64 kCpuBudget = 128 * 1024;
    constexpr u64 kStagingBudget = 64 * 1024;
    constexpr u64 kGeometryBudget = kPageLimit * 64 * 1024;
    constexpr u64 kBlasBudget = 16 * 1024 * 1024;
    constexpr Vec3 kAway{3840.5f, 128.5f, 4096.5f};
    constexpr Vec3 kA{4096.5f, 128.5f, 4096.5f};
    constexpr Vec3 kB{4352.5f, 128.5f, 4096.5f};

    void Require(bool Ok, const char* Why) {
        if (!Ok) throw std::runtime_error(Why);
    }

    double Milliseconds(Clock::time_point Start) {
        return std::chrono::duration<double, std::milli>(Clock::now() - Start).count();
    }

    struct FWindow {
        HWND Handle = CreateWindowExW(0, L"STATIC", L"Smile camera streaming benchmark",
            WS_OVERLAPPED, 0, 0, 640, 360, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
        ~FWindow() { if (Handle) DestroyWindow(Handle); }
    };

    void LinkOrCopy(const fs::path& Source, const fs::path& Destination) {
        std::error_code Error;
        fs::create_hard_link(Source, Destination, Error);
        if (Error) fs::copy_file(Source, Destination);
    }

    void WriteFixture(const fs::path& Source, const fs::path& Directory) {
        Require(fs::create_directory(Directory), "output already contains a fixture");
        LinkOrCopy(Source, Directory / "base.sscene");
        auto Mesh = Source;
        Mesh.replace_extension(".smesh");
        LinkOrCopy(Mesh, Directory / "base.smesh");
        fs::copy_file(Mesh, Directory / "pages.smesh");

        const fs::path CatalogPath = Directory / "base.stream";
        std::ofstream Out(CatalogPath);
        Out.imbue(std::locale::classic());
        Out << "smile-stream 1\nlimits " << kPageLimit << " 2 " << kCpuBudget << ' '
            << kStagingBudget << ' ' << kGeometryBudget << ' ' << kBlasBudget
            << "\ncamera 64 0 0 " << kPageLimit << ' ' << kInstanceLimit << '\n';
        for (u32 P = 0; P < kLogicalPages; ++P) {
            Out << "page " << P + 1 << " \"pages.smesh\" " << P % (2 * kPageLimit) << '\n';
            // Four demanded pages in each destination cell. All other pages
            // occupy remote cells and remain logical throughout the run.
            const u32 X = P < kPageLimit ? 4096 : P < 2 * kPageLimit ? 4352 : 8192 + P * 64;
            const u32 Y = 128 + (P % kPageLimit) * 2;
            for (u32 I = 0; I < kPageSize; ++I)
                Out << "instance " << X + 2 + I % 16 << ' ' << Y << ' ' << 4100 + I / 16
                    << " 0 0 0 0.7 0.7 0.7\n";
        }
        Out.close();
        Require(static_cast<bool>(Out), "could not write the catalog fixture");
    }

    void Configure(FRenderSettings& S) {
        S.SetVSync(false);
        S.SetUpscaler(EUpscaler::None);
        S.SetUseTAA(false);
        S.SetUseGI(false);
        S.SetUseReflections(false);
        S.SetUseReSTIRDI(false);
        S.SetUseSunShadows(false);
        S.SetUseWater(false);
        S.SetUseClouds(false);
        S.SetUseSunShafts(false);
        S.SetUseVolumetricFog(false);
        S.SetRainAmount(0);
        S.SetRainOcclusion(false);
    }
}

int wmain(int Argc, wchar_t** Argv) try {
    Require(Argc == 3, "usage: SmileCameraStreamingBenchmark <synthetic.sscene> <output-dir>");
    const auto Source = fs::absolute(Argv[1]);
    const auto Output = fs::absolute(Argv[2]);
    Require(fs::is_regular_file(Source), "cooked scene is missing");
    fs::create_directories(Output);
    const auto Fixture = Output / "fixture";
    WriteFixture(Source, Fixture);
    Require(InitializeLogger({Output / "renderer.log", false}), "logger initialization failed");

    FWindow Window;
    Require(Window.Handle, "hidden renderer window creation failed");
    Renderer R;
    R.Initialize(Window.Handle, 640, 360);
    auto& S = R.Settings();
    Configure(S);
    const auto LoadStart = Clock::now();
    Require(R.LoadCookedScene((Fixture / "base.sscene").wstring()), "catalog scene failed to load");
    std::cout << "load_ms=" << Milliseconds(LoadStart) << std::endl;
    S.SetBindlessMaterials(true);
    S.SetBindlessTransforms(true);
    S.SetGpuIndirectMainView(true);
    S.SetSpatialMainView(true);
    S.SetGpuCulling(true);
    Require(S.GetGpuIndirectMainView() && S.GetSpatialMainView() && S.GetGpuCulling(),
            "GPU-driven spatial main view unavailable");

    auto& Scene = R.GetScene();
    auto& Pages = Scene.InstancePages();
    const size_t BaseCount = Scene.Renderables().size();
    Require(Pages.Stats().LogicalInstances == kLogicalPages * kPageSize &&
            Pages.Stats().ResidentPages == 0, "fixture catalog did not start entirely logical");

    const auto& Profiler = R.GetGpuProfiler();
    Require(Profiler.IsInitialized(), "GPU timestamps unavailable");
    std::ofstream Csv(Output / "frames.csv");
    Require(static_cast<bool>(Csv), "could not open timing CSV");
    Csv.imbue(std::locale::classic());
    Csv << "phase,frame,wall_ms,plan_ms,publish_ms,table_ms,main_view_ms,tlas_ms,draw_lists_ms,renderables,"
           "draw_list_scan,instance_scan,instance_dirty,spatial_active,indirect_reason,candidates,"
           "plans,cells_visited,pages_visited,residents_visited,pages_resident,pages_retiring,"
           "instances_resident,instances_retiring,result,cpu_bytes,staging_bytes,geometry_bytes,"
           "blas_bytes,scratch_bytes,reads_started,active_assets,evictions,fence_refusals,"
           "tlas_scene_scan,tlas_upload_rows,tlas_build_instances,tlas_origin_changed,"
           "gpu_source_frame,gpu_frame_ms,tlas_gpu_ms\n";

    // A profiler result belongs to the previous occupant of a fence-protected
    // frame slot. Keep the CPU row until that exact submitted frame is resolved.
    struct FPendingSample {
        u64 Frame;
        bool BuiltTlas;
        std::string CpuColumns;
    };
    std::deque<FPendingSample> Pending;
    const auto CollectGpu = [&] {
        if (Pending.empty() || Profiler.Results().empty() ||
            Profiler.ResultsFrameIndex() < Pending.front().Frame) return;
        const auto& Sample = Pending.front();
        Require(Profiler.ResultsFrameIndex() == Sample.Frame, "GPU timestamps skipped a submitted CPU row");
        u32 FrameScopes = 0, TlasScopes = 0;
        f64 GpuFrameMs = 0, TlasGpuMs = 0;
        for (const auto& Scope : Profiler.Results()) {
            const std::string_view Name = Scope.Name;
            if (Name == "Frame (GPU)") {
                ++FrameScopes;
                GpuFrameMs = Scope.RawMilliseconds;
            }
            if (Name == FRaytracingScene::kTlasBuildGpuScope) {
                ++TlasScopes;
                TlasGpuMs = Scope.RawMilliseconds;
            }
        }
        Require(FrameScopes == 1 && GpuFrameMs > 0, "missing or invalid GPU frame timing");
        Require(TlasScopes == static_cast<u32>(Sample.BuiltTlas) &&
                (!Sample.BuiltTlas || (TlasGpuMs > 0 && TlasGpuMs <= GpuFrameMs)),
                "GPU TLAS timestamps must match the recorded build");
        Csv << Sample.CpuColumns << ',' << Profiler.ResultsFrameIndex() << ',' << GpuFrameMs << ',' << TlasGpuMs << '\n';
        Csv.flush();
        Require(static_cast<bool>(Csv), "could not write timing CSV");
        Pending.pop_front();
    };

    auto Pose = [&](const Vec3& Position) { R.SetCameraPose(Position, 0, 0); };
    const auto SubmitFrame = [&] {
        const auto FrameBefore = R.GetFrameIndex();
        const auto Start = Clock::now();
        R.RenderFrame();
        R.PresentFrame();
        const double Wall = Milliseconds(Start);
        Require(R.GetFrameIndex() == FrameBefore + 1 && R.CpuStats().SourceFrameIndex == FrameBefore,
                "renderer did not publish the submitted frame's CPU stats");
        CollectGpu();
        return Wall;
    };
    auto Frame = [&](std::string_view Phase) {
        const double Wall = SubmitFrame();
        const auto& C = R.CpuStats();
        const auto Pg = Pages.Stats();
        const auto& Plan = Pages.CameraPlan();
        const auto G = R.CameraGeometryStreamingStats();
        const auto Result = R.LastCameraInstancePageResult();
        Require(C.SpatialMainViewActive, "benchmark fell back from the spatial main view");
        if (Phase != "warmup") {
            Require(C.DrawListCacheActive && C.DrawListSceneScanned <= kInstanceLimit,
                    "streaming must patch the draw list without scanning the base scene");
        }
        if (Result == EInstancePageResult::Applied) {
            Require(C.TlasBuildInstances > 0, "a page publication needs a recorded TLAS rebuild");
            Require(C.TlasSceneRowsScanned <= kInstanceLimit,
                    "page rebuild must reuse the stable TLAS descriptor prefix");
            Require(C.InstanceRowsScanned == FGpuSceneInstanceTable::kColumns * kPageSize &&
                    C.InstanceRowsDirty == kPageSize,
                    "the instance table must visit only the slots in the published page");
        }
        if (Phase == "move_inside_b") {
            Require(Result == EInstancePageResult::Unchanged && Pg.ResidentPages == kPageLimit &&
                    !C.TlasOriginChanged && C.TlasBuildInstances == 0 &&
                    C.TlasSceneRowsScanned == 0 && C.TlasUploadRowsWritten == 0,
                    "motion within the origin cell must reuse the TLAS");
        }
        if (Phase == "rebase_boundary_b") {
            Require(Result == EInstancePageResult::Unchanged && Pg.ResidentPages == kPageLimit &&
                    C.TlasOriginChanged && C.TlasBuildInstances > 0 &&
                    C.TlasSceneRowsScanned == 0 && C.TlasUploadRowsWritten == C.TlasBuildInstances,
                    "the origin boundary must rebuild the TLAS without changing page residency");
        }
        Require(Pg.ResidentPages + Pg.RetiringPages <= kPageLimit &&
                Pg.ResidentInstances + Pg.RetiringInstances <= kInstanceLimit &&
                Scene.Renderables().size() == BaseCount + Pg.ResidentInstances &&
                Plan.CellsVisited == 1 && Plan.PagesVisited <= kPageLimit &&
                Plan.ResidentsVisited <= kPageLimit,
                "scene bounds or camera planner exceeded the fixture limits");
        Require(G.CpuBytes <= kCpuBudget && G.StagingBytes <= kStagingBudget &&
                G.GeometryBytes <= kGeometryBudget && G.BlasBytes + G.ScratchBytes <= kBlasBudget,
                "streaming exceeded an allocation budget");

        std::ostringstream Cpu;
        Cpu.imbue(std::locale::classic());
        Cpu << Phase << ',' << C.SourceFrameIndex << ',' << Wall << ',' << C.CameraPagePlanMs << ','
            << C.CameraPagePublishMs << ',' << C.SceneTablePrepareMs << ',' << C.MainViewPrepareMs << ','
            << C.TlasRecordMs << ','
            << C.BuildDrawListsMs << ',' << C.Renderables << ',' << C.DrawListSceneScanned << ','
            << C.InstanceRowsScanned << ',' << C.InstanceRowsDirty << ',' << C.SpatialMainViewActive << ','
            << C.GpuIndirectLastReason << ',' << C.GpuIndirectOutputs << ',' << Pg.CameraPlansBuilt << ','
            << Plan.CellsVisited << ',' << Plan.PagesVisited << ',' << Plan.ResidentsVisited << ','
            << Pg.ResidentPages << ',' << Pg.RetiringPages << ',' << Pg.ResidentInstances << ','
            << Pg.RetiringInstances << ',' << static_cast<unsigned>(Result) << ','
            << G.CpuBytes << ',' << G.StagingBytes << ',' << G.GeometryBytes << ',' << G.BlasBytes << ','
            << G.ScratchBytes << ',' << G.ReadsStarted << ',' << G.ActiveAssets << ',' << Pg.Evictions << ','
            << Pg.FenceRefusals << ',' << C.TlasSceneRowsScanned << ',' << C.TlasUploadRowsWritten << ','
            << C.TlasBuildInstances << ',' << C.TlasOriginChanged;
        Pending.push_back({C.SourceFrameIndex, C.TlasBuildInstances > 0, std::move(Cpu).str()});
        Require(Pending.size() <= FCommandQueue::kFramesInFlight, "GPU timings lagged past the frame-slot ring");
    };
    auto Frames = [&](const char* Phase, u32 Count) {
        for (u32 I = 0; I < Count; ++I) Frame(Phase);
    };
    auto Reach = [&](const char* Phase, u64 First, u64 Other) {
        const auto Start = Clock::now();
        for (u32 I = 0; I < 144; ++I) {
            Frame(Phase);
            bool All = true;
            for (u32 P = 0; P < kPageLimit; ++P)
                All = All && Pages.ResidentIds(First + P).size() == kPageSize &&
                    Pages.ResidentIds(Other + P).empty();
            if (All) {
                std::cout << Phase << " frames=" << I + 1 << " wall_ms=" << Milliseconds(Start) << std::endl;
                return;
            }
        }
        throw std::runtime_error(std::string(Phase) + " did not settle");
    };

    Pose(kAway);
    Frames("warmup", 12);
    Frames("idle", 16);
    Pose(kA);
    Reach("admit_a", 1, kPageLimit + 1);
    Frames("steady_a", 16);
    std::vector<u64> OldIds;
    for (u32 P = 0; P < kPageLimit; ++P) {
        const auto Ids = Pages.ResidentIds(1 + P);
        OldIds.insert(OldIds.end(), Ids.begin(), Ids.end());
    }
    Pose(kB);
    Reach("teleport_b", kPageLimit + 1, 1);
    Require(std::ranges::none_of(OldIds, [&](u64 Id) { return Scene.FindRenderable(Id); }),
            "the old destination still has live identities");
    Frames("steady_b", 16);
    for (u32 I = 1; I <= 16; ++I) {
        R.SetCameraPose(kB + Vec3{static_cast<f32>(I) * 0.125f, 0, 0}, 0, 0, false);
        Frame("move_inside_b");
    }
    R.SetCameraPose(kB + Vec3{32, 0, 0}, 0, 0, false);
    Frame("rebase_boundary_b");
    for (u32 I = 0; I < 10; ++I) {
        Pose(I % 2 == 0 ? kA : kB);
        Frame("oscillation");
    }
    Pose(kA);
    Reach("settle_a", 1, kPageLimit + 1);
    Pose(kAway);
    for (u32 I = 0; I < 144; ++I) {
        Frame("evict");
        const auto G = R.CameraGeometryStreamingStats();
        if (!Pages.Stats().ResidentPages && !Pages.Stats().RetiringPages && !G.ActiveAssets &&
            !G.CpuBytes && !G.StagingBytes && !G.GeometryBytes && !G.BlasBytes && !G.ScratchBytes) {
            std::cout << "evict frames=" << I + 1 << " base=" << BaseCount
                      << " logical=" << Pages.Stats().LogicalInstances << std::endl;
            for (u32 Tail = 0; Tail < FCommandQueue::kFramesInFlight; ++Tail) SubmitFrame();
            Require(Pending.empty(), "missing GPU timestamps at the tail of the run");
            R.Shutdown();
            return 0;
        }
    }
    throw std::runtime_error("streaming did not return all resource charges");
} catch (const std::exception& Error) {
    std::cerr << "FAIL: " << Error.what() << '\n';
    return 1;
}
