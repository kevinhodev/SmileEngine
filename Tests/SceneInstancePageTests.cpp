#include "Smile/Scene/Scene.h"

#include <cstdio>
#include <cstdlib>
#include <exception>
#ifdef _MSC_VER
#include <crtdbg.h>
#endif
#include <iostream>
#include <limits>
#include <new>
#include <stdexcept>
#include <vector>

namespace {
    int SuccessfulAllocationsBeforeFailure = -1;

    struct FFailAllocation {
        explicit FFailAllocation(int Count) { SuccessfulAllocationsBeforeFailure = Count; }
        ~FFailAllocation() { SuccessfulAllocationsBeforeFailure = -1; }
    };
}

void* operator new(std::size_t Bytes) {
    if (SuccessfulAllocationsBeforeFailure >= 0 && SuccessfulAllocationsBeforeFailure-- == 0)
        throw std::bad_alloc{};
    if (void* Pointer = std::malloc(Bytes ? Bytes : 1)) return Pointer;
    throw std::bad_alloc{};
}
void operator delete(void* Pointer) noexcept { std::free(Pointer); }
void operator delete(void* Pointer, std::size_t) noexcept { std::free(Pointer); }

namespace Smile {
    struct FGpuSceneSlotsTestAccess {
        static void Limit(FGpuSceneSlots& Slots, u32 Capacity) { Slots.MaxSlots = Capacity; }
    };
}

namespace {
    using namespace Smile;
    using E = EInstancePageResult;

    void Require(bool Condition, const char* Message) {
        if (!Condition) throw std::runtime_error(Message);
    }

    FTransform At(float X) {
        FTransform Transform;
        Transform.Position.X = X;
        return Transform;
    }

    void TestLifecycle() {
        FScene Scene;
        FRenderable Template;
        Template.LocalAABBMin = Vec3(-1);
        Template.LocalAABBMax = Vec3(1);
        Template.RefreshWorldBounds();
        const u64 Prototype = Scene.AddRenderable(Template).Id;
        auto& Pages = Scene.InstancePages();
        FInstancePageChange Change{};
        const u64 BeforeRegister = Scene.StructureVersion();
        Require(Pages.Register(10, Prototype, {At(4), At(8)}) &&
                    Pages.Register(20, Prototype, {At(12), At(16)}) &&
                    Pages.Register(30, 123456, {At(0)}), "valid logical pages refused");
        Require(!Pages.Register(0, Prototype, {At(0)}) && !Pages.Register(10, Prototype, {At(0)}) &&
                    !Pages.Register(40, Prototype, {}) &&
                    !Pages.Register(40, Prototype, {At(std::numeric_limits<float>::quiet_NaN())}),
                "malformed or duplicate logical pages accepted");
        Require(Pages.Stats().LogicalPages == 3 && Pages.Stats().LogicalInstances == 5 &&
                    Scene.StructureVersion() == BeforeRegister && Scene.GpuSlots().LiveCount() == 1,
                "registration must only create logical data");
        Require(Scene.AdmitInstancePage(999, Change) == E::UnknownPage &&
                    Scene.AdmitInstancePage(10, Change) == E::OverBudget,
                "admission must distinguish absent pages and a closed budget");
        Require(Pages.SetBudget({4, 1}) && Scene.AdmitInstancePage(10, Change) == E::OverBudget &&
                    Scene.AdmitInstancePage(30, Change) == E::MissingPrototype,
                "instance limit and missing prototype must refuse independently");
        Require(Pages.SetBudget({1, 4}) && Scene.AdmitInstancePage(10, Change) == E::Applied &&
                    Scene.AdmitInstancePage(20, Change) == E::OverBudget,
                "the page limit must reject even when another instance batch fits");
        Require(Change.Minimum.X == 3 && Change.Maximum.X == 9 && Scene.Renderables().size() == 3 &&
                    Scene.StructureVersion() == BeforeRegister + 1,
                "admission must publish the complete page and its union bounds once");
        const auto Ids = Pages.ResidentIds(10);
        Require(Ids.size() == 2, "resident IDs must match the logical page ordinals");
        const u64 OldId = Ids[0];
        const u64 OtherId = Ids[1];
        const auto OldHandle = Scene.FindRenderable(OldId)->GpuHandle;
        Require(Scene.FindRenderable(OldId)->Transform.Position.X == 4 &&
                    Scene.FindRenderable(OtherId)->Transform.Position.X == 8 &&
                    Scene.FindRenderable(OldId)->FromInstancePage &&
                    Scene.FindRenderable(OldId)->CookedIndex == -1 &&
                    !Scene.RemoveRenderable(OldId, {}) && !Scene.DuplicateRenderable(OldId),
                "managed page instances must remain owned by the page");
        Require(Scene.AdmitInstancePage(10, Change) == E::Unchanged && !Pages.SetBudget({0, 0}),
                "budget must not shrink below already charged pages");

        const u64 Following = Scene.AddRenderable(Template).Id;
        const FGpuFenceSet Required{ 5, 7 };
        Require(Scene.EvictInstancePage(10, Required, Change) == E::Applied &&
                    Scene.EvictInstancePage(10, Required, Change) == E::Unchanged &&
                    !Scene.FindRenderable(OldId) && Scene.IndexOfRenderable(Following) == 1,
                "eviction must remove only page objects and preserve survivor order");
        Require(Pages.Stats().ResidentInstances == 0 && Pages.Stats().RetiringInstances == 2 &&
                    Pages.Stats().Evictions == 1 && Scene.GpuSlots().RetiredCount() == 2,
                "eviction must charge the retiring slots and retire their handles");

        Require(Scene.AdmitInstancePage(10, Change) == E::WaitingForFences &&
                    Scene.AdmitInstancePage(20, Change) == E::WaitingForFences &&
                    !Pages.SetBudget({1, 1}),
                "retiring page credit must prevent reuse and budget shrink");
        const FGpuFenceSet Partial[]{{5, 6}, {4, 7}};
        for (const auto& Completed : Partial) {
            Scene.GpuSlots().Collect(Completed);
            Pages.Collect(Completed);
            Require(Pages.Stats().RetiringPages == 1 && Pages.Stats().LastCollectVisits == 1 &&
                        Scene.AdmitInstancePage(20, Change) == E::WaitingForFences,
                    "one completed queue alone must not return page credit");
        }
        Require(Pages.Stats().BudgetRefusals == 3 && Pages.Stats().FenceRefusals == 4,
                "pressure diagnostics must distinguish configured limits and pending fences");
        Scene.GpuSlots().Collect(Required);
        Pages.Collect(Required);
        Require(Pages.Stats().RetiringPages == 0 && Scene.AdmitInstancePage(10, Change) == E::Applied,
                "both fences must return the page credit");
        Require(Scene.FindRenderable(Pages.ResidentIds(10)[0])->Transform.Position.X == 4 &&
                    Scene.FindRenderable(Pages.ResidentIds(10)[1])->Transform.Position.X == 8 &&
                    Scene.ResolveCapturedIdentity(OldHandle, OldId) == -1,
                "logical ordinals must survive eviction while old resident identities expire");
        Scene.GpuSlots().ReserveRetirements(Scene.GpuSlots().LiveCount());
        {
            const FFailAllocation Failure(0);
            Scene.Clear(Required);
        }
        Require(Scene.Renderables().empty() && Pages.Stats().LogicalPages == 0 &&
                    Pages.Stats().ResidentPages == 0 && Pages.Stats().RetiringPages == 0,
                "scene replacement must clear the page catalogue");
    }

#if !defined(_ITERATOR_DEBUG_LEVEL) || _ITERATOR_DEBUG_LEVEL == 0
    // MSVC's checked iterators allocate proxies even inside noexcept string moves.
    // The allocation sweep targets fallible preparation in the shipping STL.
    void TestAllocationFailures(bool Evict) {
        for (int Allocation = 0; Allocation < 32; ++Allocation) {
            FScene Scene;
            FRenderable Template;
            Template.Name.assign(96, 'P');
            const u64 Prototype = Scene.AddRenderable(Template).Id;
            auto& Pages = Scene.InstancePages();
            FInstancePageChange Change{};
            Require(Pages.SetBudget({1, 2}) && Pages.Register(1, Prototype, {At(1), At(2)}),
                    "allocation failure fixture could not register a page");
            if (Evict) Require(Scene.AdmitInstancePage(1, Change) == E::Applied, "eviction fixture must be resident");
            // The initial full preparation has consumed the mailbox. Exercise
            // the allocations needed for the next incremental delta as well.
            Scene.ConsumeDirtyRenderableHints();
            const auto Before = Scene.StructureVersion();
            const auto Mutate = [&] {
                return Evict ? Scene.EvictInstancePage(1, {5, 7}, Change) : Scene.AdmitInstancePage(1, Change);
            };
            try {
                E Result;
                {
                    const FFailAllocation Failure(Allocation);
                    Result = Mutate();
                }
                Require(Result == E::Applied && Allocation > 0,
                        "success must follow at least one exercised allocation failure");
                Require(Scene.DirtyHintComplete() &&
                            Scene.AddedPageRenderableIds().size() == (Evict ? 0u : 2u) &&
                            Scene.RetiredPageSlots().size() == (Evict ? 2u : 0u),
                        "successful page mutation must publish the complete delta");
                std::cout << (Evict ? "eviction" : "admission") << " allocation failures exercised: " << Allocation << std::endl;
                return;
            } catch (const std::bad_alloc&) {
                const u32 Residents = Evict ? 2 : 0;
                Require(Scene.StructureVersion() == Before && Scene.GpuSlots().LiveCount() == 1 + Residents &&
                            Scene.GpuSlots().RetiredCount() == 0 && Scene.Renderables().size() == 1 + Residents &&
                            Pages.Stats().ResidentInstances == Residents && Pages.Stats().RetiringInstances == 0 &&
                            Pages.ResidentIds(1).size() == Residents && Scene.FindRenderable(Prototype),
                        "allocation failure must leave the whole scene and page ledger intact");
                Require(Scene.DirtyHintComplete() && Scene.AddedPageRenderableIds().empty() &&
                            Scene.RetiredPageSlots().empty(),
                        "allocation failure must keep the delta empty");
                if (!Evict)
                    Require(Scene.IndexOfRenderable(Prototype + 1) == -1 && Scene.IndexOfRenderable(Prototype + 2) == -1,
                            "a failed admission must remove prepared entries from the renderable index");
                for (u64 Id : Pages.ResidentIds(1))
                    Require(Scene.FindRenderable(Id) && Scene.GpuSlots().IsAlive(Scene.FindRenderable(Id)->GpuHandle),
                            "failed eviction must preserve all resident IDs");
                Require(Mutate() == E::Applied, "retry after allocation failure must publish the whole page");
            }
        }
        Require(false, "allocation failure loop never reached a complete publication");
    }

#endif

    void TestCameraPlan() {
        FScene Scene;
        const u64 Prototype = Scene.AddRenderable({}).Id;
        auto& Pages = Scene.InstancePages();
        FInstancePageChange Change{};
        Require(Pages.SetBudget({3, 3}) && Pages.SetCameraPolicy({10.0f, 0, 1, true}) &&
                    Pages.Register(900, Prototype, {At(100)}) &&
                    Scene.AdmitInstancePage(900, Change) == E::Applied,
                "camera fixture needs one manual resident charging both dimensions");
        Require(Pages.RegisterSpatial(10, Prototype, {At(-0.25f)}) &&
                    Pages.RegisterSpatial(11, Prototype, {At(-3), At(-2), At(-1)}) &&
                    Pages.RegisterSpatial(20, Prototype, {At(0.25f)}) &&
                    Pages.RegisterSpatial(30, Prototype, {At(50)}),
                "spatial page registration failed");
        Require(!Pages.RegisterSpatial(40, Prototype, {At(-1), At(0)}) &&
                    !Pages.RegisterSpatial(10, Prototype, {At(0)}) &&
                    !Pages.SetCameraPolicy({20.0f, 0, 1, true}) &&
                    !Pages.SetCameraPolicy({10.0f, 2, 1, true}) &&
                    !Pages.SetCameraPolicy({10.0f, 0, 9, true}),
                "mixed cells, duplicate pages or invalid camera policies were accepted");
        auto& Negative = Scene.PlanInstancePages({-0.01f, 0, 0});
        Require(Negative.Valid && Negative.Admit == std::vector<u64>{10} && Negative.Evict.empty() &&
                    Negative.CellsVisited == 27 && Negative.PagesVisited == 3,
                "negative fractional position must use floor and skip the oversized page");
        const u64 Plans = Pages.Stats().CameraPlansBuilt;
        Scene.PlanInstancePages({-0.75f, 1, 1});
        Require(Pages.Stats().CameraPlansBuilt == Plans && Scene.GpuSlots().LiveCount() == 2,
                "moving inside a cell must reuse the plan without claiming any slot");

        Require(Scene.AdmitInstancePage(10, Change) == E::Applied, "near page admission failed");
        auto& Kept = Scene.PlanInstancePages({0.1f, 0, 0});
        Require(Kept.Admit == std::vector<u64>{20} && Kept.Evict.empty(),
                "resident page in the outer neighborhood must survive when both pages fit");
        Require(Pages.SetBudget({2, 3}), "existing residents should fit the smaller page limit");
        auto& Tight = Scene.PlanInstancePages({0.1f, 0, 0});
        Require(Tight.Admit == std::vector<u64>{20} && Tight.Evict == std::vector<u64>{10},
                "the closer page must win under pressure without evicting the manual one");
        Require(Pages.SetBudget({3, 3}) && Scene.AdmitInstancePage(20, Change) == E::Applied,
                "admitting the second spatial page failed");
        auto& Invalid = Scene.PlanInstancePages({std::numeric_limits<float>::quiet_NaN(), 0, 0});
        Require(!Invalid.Valid && Invalid.Admit.empty() && Invalid.Evict.empty(),
                "invalid camera coordinates must not issue evictions");
        auto& Far = Scene.PlanInstancePages({50.1f, 0, 0});
        Require(Far.Admit == std::vector<u64>{30} && Far.Evict == std::vector<u64>{10, 20} &&
                    Far.ResidentsVisited == 2 && Far.PagesVisited == 1,
                "teleport must target the new neighborhood and evict the old spatial residents");
        const FGpuFenceSet Required{5, 7};
        Require(Scene.EvictInstancePage(10, Required, Change) == E::Applied &&
                    Scene.EvictInstancePage(20, Required, Change) == E::Applied &&
                    Scene.AdmitInstancePage(30, Change) == E::WaitingForFences,
                "the desired plan must leave actual admission subject to retiring credit");
        Scene.GpuSlots().Collect(Required);
        Pages.Collect(Required);
        Require(Scene.PlanInstancePages({50.1f, 0, 0}).Admit == std::vector<u64>{30} &&
                    Scene.AdmitInstancePage(30, Change) == E::Applied,
                "the desired page must remain admissible after both fences");
        Require(Pages.SetCameraPolicy({10.0f, 0, 1, false}) && !Scene.PlanInstancePages({0, 0, 0}).Valid &&
                    Pages.ResidentIds(900).size() == 1 && Pages.ResidentIds(30).size() == 1,
                "disabling camera plans must leave existing residency under explicit control");
    }

    void TestCapacityAndScale() {
        FScene Scene;
        const u64 Prototype = Scene.AddRenderable({}).Id;
        auto& Pages = Scene.InstancePages();
        constexpr u32 PageCount = 1024, InstancesPerPage = 2048;
        Require(Pages.SetCameraPolicy({64, 0, 1, true}), "scale camera policy refused");
        for (u32 Page = 1; Page <= PageCount; ++Page) {
            const std::vector<FTransform> Transforms(InstancesPerPage, At(static_cast<float>(Page * 64)));
            Require(Pages.RegisterSpatial(Page, Prototype, Transforms), "scale registration failed");
        }
        Require(Pages.Stats().LogicalInstances == static_cast<u64>(PageCount) * InstancesPerPage &&
                    Scene.GpuSlots().Capacity() == 1, "logical scale must not grow the GPU slot pool");
        Pages.Collect({});
        Require(Pages.Stats().LastCollectVisits == 0, "coasting must not visit logical pages");

        FInstancePageChange Change{};
        Require(Pages.SetBudget({1, InstancesPerPage}), "scale budget refused");
        const Vec3 Camera{static_cast<float>(PageCount * 64), 0, 0};
        const auto& Local = Scene.PlanInstancePages(Camera);
        Require(Local.Admit == std::vector<u64>{PageCount} && Local.CellsVisited == 27 &&
                    Local.PagesVisited == 2 && Local.ResidentsVisited == 0,
                "2M logical instances must only visit pages indexed in the camera neighborhood");
        const u64 PlanBuilds = Pages.Stats().CameraPlansBuilt;
        for (int Frame = 0; Frame < 240; ++Frame)
            Scene.PlanInstancePages(Camera + Vec3{static_cast<float>(Frame % 16), 0, 0});
        Require(Pages.Stats().CameraPlansBuilt == PlanBuilds, "steady camera must not rebuild the plan");
        FGpuSceneSlotsTestAccess::Limit(Scene.GpuSlots(), InstancesPerPage);
        const u64 Before = Scene.StructureVersion();
        Require(Scene.AdmitInstancePage(PageCount, Change) == E::SceneCapacity &&
                    Scene.StructureVersion() == Before && Scene.GpuSlots().LiveCount() == 1 &&
                    Pages.Stats().ResidentInstances == 0 && Pages.ResidentIds(PageCount).empty(),
                "slot exhaustion must refuse the whole page before publishing any resident");
        FGpuSceneSlotsTestAccess::Limit(Scene.GpuSlots(), InstancesPerPage + 1);
        Require(Scene.AdmitInstancePage(PageCount, Change) == E::Applied &&
                    Pages.Stats().ResidentInstances == InstancesPerPage,
                "exact slot capacity must admit the full page");
        Require(Scene.EvictInstancePage(PageCount, {1, 1}, Change) == E::Applied,
                "scale eviction failed");
        Pages.Collect({1, 0});
        Require(Pages.Stats().LastCollectVisits == 1 && Pages.Stats().RetiringInstances == InstancesPerPage,
                "one pending ticket must visit one page even with millions of logical instances");
    }
}

int main() try {
#ifdef _MSC_VER
    // CI and local test runs must log crashes without pausing for a CRT dialog.
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
    _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
#endif
    std::set_terminate([] {
        if (const auto Error = std::current_exception()) {
            try { std::rethrow_exception(Error); }
            catch (const std::exception& E) { std::fprintf(stderr, "terminate: %s\n", E.what()); }
            catch (...) {}
        }
        std::_Exit(1);
    });
    TestLifecycle();
#if !defined(_ITERATOR_DEBUG_LEVEL) || _ITERATOR_DEBUG_LEVEL == 0
    TestAllocationFailures(false);
    TestAllocationFailures(true);
#endif
    TestCameraPlan();
    TestCapacityAndScale();
    std::cout << "Smile.SceneInstancePages passed\n";
    return 0;
} catch (const std::exception& Error) {
    std::cerr << "FAIL: " << Error.what() << '\n';
    return 1;
}
