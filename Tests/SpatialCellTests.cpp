#include "Smile/Scene/SpatialCells.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <iostream>
#include <limits>
#include <random>
#include <stdexcept>
#include <string_view>

using namespace Smile;

namespace {
    void Require(bool Condition, std::string_view Message) {
        if (!Condition) throw std::runtime_error(std::string(Message));
    }

    std::array<Vec4, 6> PlanesFor(Vec3 Minimum, Vec3 Maximum) {
        return { Vec4{ 1, 0, 0, -Minimum.X }, Vec4{ -1, 0, 0, Maximum.X },
                 Vec4{ 0, 1, 0, -Minimum.Y }, Vec4{ 0, -1, 0, Maximum.Y },
                 Vec4{ 0, 0, 1, -Minimum.Z }, Vec4{ 0, 0, -1, Maximum.Z } };
    }

    bool Overlaps(const FSpatialInstance& I, Vec3 Minimum, Vec3 Maximum) {
        return !(I.Maximum.X < Minimum.X || I.Minimum.X > Maximum.X ||
                 I.Maximum.Y < Minimum.Y || I.Minimum.Y > Maximum.Y ||
                 I.Maximum.Z < Minimum.Z || I.Minimum.Z > Maximum.Z);
    }

    std::vector<u32> Select(const FSpatialCells& Cells, std::span<const Vec4> Planes,
                            FSpatialQueryStats* OutStats = nullptr) {
        std::vector<FInstanceRange> Ranges;
        FSpatialQueryStats Stats;
        Require(Cells.Query(Planes, Ranges, Stats), "query refused a built index");
        std::vector<u32> Slots;
        Require(ExpandCandidateRanges(Ranges, Cells.InstanceIds(), Slots) == 0,
                "spatial ranges must address the actual candidate list");
        Require(Slots.size() == Stats.Candidates, "query count differs from expanded spans");
        std::sort(Slots.begin(), Slots.end());
        Require(std::adjacent_find(Slots.begin(), Slots.end()) == Slots.end(),
                "spatial traversal emitted an instance twice");
        if (OutStats) *OutStats = Stats;
        return Slots;
    }

    void CheckCoverage(const FSpatialCells& Cells, std::span<const FSpatialInstance> Instances,
                       Vec3 Minimum, Vec3 Maximum, bool Exact) {
        const auto Actual = Select(Cells, PlanesFor(Minimum, Maximum));
        std::vector<u32> Expected;
        for (const auto& I : Instances)
            if (Overlaps(I, Minimum, Maximum)) Expected.push_back(I.Identity.Slot);
        std::sort(Expected.begin(), Expected.end());
        Require(std::includes(Actual.begin(), Actual.end(), Expected.begin(), Expected.end()),
                "broad phase lost an intersecting resident");
        if (Exact) Require(Actual == Expected, "single-instance cells differ from box oracle");
    }

    std::vector<FSpatialInstance> Fixture() {
        std::vector<FSpatialInstance> Instances;
        const u32 Slots[] = { 7, 2, 31, 4, 19, 11, 25, 1 };
        for (u32 I = 0; I < 8; ++I) {
            const Vec3 P{ static_cast<float>(I * 10), static_cast<float>((I % 2) * 10), 0 };
            Instances.push_back({ { Slots[I], I + 3 }, P - Vec3(1), P + Vec3(1) });
        }
        return Instances;
    }

    void TestMembershipAndQueries() {
        auto Instances = Fixture();
        FSpatialCells Cells;
        Require(Cells.Build(Instances, 40, 1), "fixture build failed");
        Require(Cells.CellCount() == Instances.size(), "one cell per resident requested");
        Require(Cells.NodeCount() == 15, "balanced binary tree has the expected node count");
        const std::vector<FGpuCandidateId> Ids(Cells.InstanceIds().begin(), Cells.InstanceIds().end());
        CheckCoverage(Cells, Instances, { -1, -1, -1 }, { 71, 11, 1 }, true);
        CheckCoverage(Cells, Instances, { -1, 5, -1 }, { 71, 11, 1 }, true);
        CheckCoverage(Cells, Instances, { 0, -2, -2 }, { 0, 2, 2 }, true);
        CheckCoverage(Cells, Instances, { 999, 999, 999 }, { 1000, 1000, 1000 }, true);
        FSpatialQueryStats All;
        Require(Select(Cells, {}, &All).size() == Instances.size(), "empty plane set selects all");
        Require(All.NodesVisited == 1, "fully accepted root avoids descending into residents");

        auto First = Select(Cells, PlanesFor({ -1, 5, -1 }, { 71, 11, 1 }));
        auto Far = Select(Cells, PlanesFor({ 59, -2, -2 }, { 71, 11, 1 }));
        Require(First != Far, "teleport fixture must actually change selection");
        Require(First == Select(Cells, PlanesFor({ -1, 5, -1 }, { 71, 11, 1 })),
                "teleport back must reproduce the original membership");
        Require(std::equal(Ids.begin(), Ids.end(), Cells.InstanceIds().begin(), Cells.InstanceIds().end()),
                "camera queries must preserve the persistent identity array");
        for (const auto& Id : Ids) {
            const auto Found = std::find_if(Instances.begin(), Instances.end(), [&](const auto& I) {
                return I.Identity == Id;
            });
            Require(Found != Instances.end(), "spatial build changed a handle generation");
        }
    }

    void TestRefitAndReuse() {
        auto Instances = Fixture();
        FSpatialCells Cells;
        Require(Cells.Build(Instances, 40, 2), "refit fixture build failed");
        const std::vector<FGpuCandidateId> Ids(Cells.InstanceIds().begin(), Cells.InstanceIds().end());
        FSpatialUpdateStats Stats;
        auto Wrong = Instances[0];
        ++Wrong.Identity.Generation;
        Require(!Cells.Update(Wrong, Stats) && Stats.NodesRefitted == 0,
                "a new generation cannot move the old resident");
        Wrong.Identity = { 39, 1 };
        Require(!Cells.Update(Wrong, Stats), "unused slot must refuse refit");
        Instances[0].Minimum = { 1000, 1000, 1000 };
        Instances[0].Maximum = { 1002, 1002, 1002 };
        Require(Cells.Update(Instances[0], Stats), "known resident refit failed");
        Require(Stats.InstancesExamined <= 2 && Stats.NodesRefitted <= 4,
                "refit must touch one bounded cell and its ancestors");
        CheckCoverage(Cells, Instances, { 999, 999, 999 }, { 1003, 1003, 1003 }, false);
        Require(std::equal(Ids.begin(), Ids.end(), Cells.InstanceIds().begin(), Cells.InstanceIds().end()),
                "refit must preserve uploaded candidate addresses");

        const auto Old = Instances[0];
        Instances.erase(Instances.begin() + 3);
        ++Instances[0].Identity.Generation;
        Require(Cells.Build(Instances, 40, 2), "membership rebuild after removal/reuse failed");
        Require(!Cells.Update(Old, Stats), "old handle must fail after recycled-slot rebuild");
        Require(Cells.InstanceIds().size() == Instances.size(), "removed resident must leave membership");
    }

    void TestDormantResidents() {
        std::vector<FSpatialInstance> Instances{
            {{0, 1}, Vec3(0), Vec3(1)},
            {{1, 1}, Vec3(2), Vec3(3)},
            {{2, 1}, Vec3(10), Vec3(11), false},
            {{3, 1}, Vec3(12), Vec3(13), false},
        };
        FSpatialCells Cells;
        Require(Cells.Build(Instances, 4, 2), "dormant fixture build failed");
        Require(Select(Cells, {}) == std::vector<u32>{ 0, 1 }, "a wholly dormant leaf must emit nothing");

        const u32 Hidden = Cells.InstanceIds().front().Slot;
        const u32 Survivor = Cells.InstanceIds()[1].Slot;
        const auto Dormant = Cells.InstanceIds()[3];
        FSpatialUpdateStats Stats;
        Instances[Hidden].Active = false;
        Require(Cells.Update(Instances[Hidden], Stats) && Stats.MembershipChanged &&
                    Stats.ChangedIdCount == 2 && Stats.InstancesExamined == 1 && Stats.NodesRefitted == 2,
                "hiding a non-tail resident must compact exactly its leaf");
        Require(Cells.InstanceIds()[0].Slot == Survivor && Cells.InstanceIds()[1].Slot == Hidden &&
                    Cells.IdentityAtSlot(Hidden)->Slot == Hidden && Cells.IdentityAtSlot(Survivor)->Slot == Survivor,
                "swap must update both handles and reverse lookups");
        Require(Select(Cells, {}) == std::vector<u32>{ Survivor }, "inside parent emitted the dormant hole");

        auto Stale = Instances[Hidden];
        ++Stale.Identity.Generation;
        Stale.Active = true;
        Require(!Cells.Update(Stale, Stats) && Select(Cells, {}) == std::vector<u32>{ Survivor },
                "recycled generation must not wake the previous occupant");
        Instances[Hidden].Minimum = { 90, 0, 0 };
        Instances[Hidden].Maximum = { 91, 1, 1 };
        const auto NewPosition = PlanesFor({ 89, -1, -1 }, { 92, 2, 2 });
        Require(Cells.Update(Instances[Hidden], Stats) && Stats.NodesRefitted == 0 &&
                    Select(Cells, NewPosition).empty(),
                "movement of a dormant resident must not expand active bounds");
        Instances[Hidden].Active = true;
        Require(Cells.Update(Instances[Hidden], Stats) && Stats.MembershipChanged &&
                    Stats.ChangedIdCount == 0,
                "reactivating at the boundary must reuse its existing row");
        Require(Select(Cells, NewPosition) == std::vector<u32>{ 0, 1 },
                "reactivation must refit to the dormant resident's latest position");

        Instances[Dormant.Slot].Active = true;
        Require(Cells.Update(Instances[Dormant.Slot], Stats) && Stats.ChangedIdCount == 2 &&
                    Cells.InstanceIds()[2] == Dormant,
                "waking a resident in an empty leaf must put it at the start of its own span");
        Require(Select(Cells, PlanesFor(Vec3(9), Vec3(14))) == std::vector<u32>{ Dormant.Slot },
                "empty leaf activation did not propagate bounds or selected range");
        for (auto& Instance : Instances) {
            Instance.Active = false;
            Require(Cells.Update(Instance, Stats), "failed to deactivate resident");
        }
        Require(Select(Cells, {}).empty(), "the tree must accept a frame with zero active candidates");
    }

    void TestResidentChurn() {
        std::vector<FSpatialInstance> Instances{
            {{0, 2}, Vec3(0), Vec3(1)},
            {{1, 3}, Vec3(2), Vec3(3)},
            {{2, 4}, Vec3(4), Vec3(5), false},
            {{3, 5}, Vec3(6), Vec3(7), false},
        };
        FSpatialCells Cells;
        Require(Cells.Build(Instances, 16, 4), "churn fixture build failed");
        const auto Old = Cells.InstanceIds().front();
        FSpatialUpdateStats Stats;
        Require(Cells.Remove(Old, Stats) && Stats.ChangedIdCount == 3 &&
                    Stats.InstancesExamined == 1 && Stats.NodesRefitted == 1,
                "removing before the active and resident tails must compact both prefixes");
        Require(!Cells.IdentityAtSlot(Old.Slot) && !Cells.Remove(Old, Stats),
                "retired handles must stop resolving immediately");
        const auto Selected = Select(Cells, {});
        Require(Selected.size() == 1 && Selected[0] != Old.Slot,
                "query must drop the retired slot while preserving the survivor");
        auto Replacement = Instances[Old.Slot];
        ++Replacement.Identity.Generation;
        Replacement.Minimum = Vec3(100);
        Replacement.Maximum = Vec3(101);
        Require(Cells.Insert(Replacement, Stats) && Stats.ChangedIdCount == 2 &&
                    Cells.InstanceIds().size() == Instances.size() && Cells.CellCount() == 1,
                "recycled slot must use the vacancy and make room in front of dormant rows");
        Require(*Cells.IdentityAtSlot(Old.Slot) == Replacement.Identity &&
                    !Cells.Remove(Old, Stats) && !Cells.Insert(Replacement, Stats),
                "stale removal or duplicate insertion could replace a live generation");
        const auto Far = Select(Cells, PlanesFor(Vec3(99), Vec3(102)));
        Require(std::binary_search(Far.begin(), Far.end(), Old.Slot),
                "the replacement must appear at its own bounds");

        // Grow from both an empty index and a pre-existing median tree.
        constexpr u32 Capacity = 128;
        for (u32 Initial : { 0u, 5u }) {
            std::vector<FSpatialInstance> Input;
            for (u32 Slot = 0; Slot < Capacity; ++Slot) {
                const Vec3 P{ static_cast<float>(Slot * 8u), 0, 0 };
                Input.push_back({ {Slot, 1}, P, P + Vec3(1) });
            }
            Require(Cells.Build(std::span(Input).first(Initial), Capacity, 4), "initial growth build failed");
            const u64 Reserved = Cells.MemoryBytes();
            for (u32 Slot = Initial; Slot < Capacity; ++Slot) {
                Require(Cells.Insert(Input[Slot], Stats) && Stats.ChangedIdCount == 1 &&
                            Stats.InstancesExamined <= 4 && Stats.NodesRefitted <= 8,
                        "append must touch a bounded cell and a balanced ancestor chain");
                Require(Cells.MemoryBytes() == Reserved, "an append must fit the reserved slot budget");
            }
            const auto Tail = Select(Cells, PlanesFor({1016, 0, 0}, {1017, 1, 1}));
            Require(Select(Cells, {}).size() == Capacity && !Tail.empty() && Tail.back() == 127u,
                    "appended roots must emit all handles once and be searchable by bounds");
            auto Outside = Input.back();
            Outside.Identity.Slot = Capacity;
            Require(!Cells.Insert(Outside, Stats), "append beyond slot budget must refuse");
            for (const auto& Instance : Input)
                Require(Cells.Remove(Instance.Identity, Stats), "removing an appended handle failed");
            Require(Select(Cells, {}).empty(), "evicting the last resident must leave the query empty");
            const u32 Leaves = Cells.CellCount();
            std::reverse(Input.begin(), Input.end());
            for (auto& Instance : Input) {
                ++Instance.Identity.Generation;
                Require(Cells.Insert(Instance, Stats), "re-admitting into vacant cells failed");
            }
            Require(Cells.CellCount() == Leaves && Select(Cells, {}).size() == Capacity &&
                        Cells.MemoryBytes() == Reserved,
                    "vacancies must absorb a whole burst of replacements without adding leaves");
        }
    }

    void TestConservativeAndFailurePaths() {
        auto Instances = Fixture();
        Instances[2].Minimum.X = std::numeric_limits<float>::quiet_NaN();
        FSpatialCells Cells;
        Require(Cells.Build(Instances, 40, 1), "nonfinite bounds must remain conservative");
        auto Slots = Select(Cells, PlanesFor({ 999, 999, 999 }, { 1000, 1000, 1000 }));
        Require(Slots == std::vector<u32>{ Instances[2].Identity.Slot },
                "unknown bounds must always be admitted without admitting the entire scene");
        FSpatialQueryStats Stats;
        auto Planes = PlanesFor({}, Vec3(1));
        Planes[1].W = std::numeric_limits<float>::infinity();
        Require(Select(Cells, Planes, &Stats).size() == Instances.size() && Stats.InvalidPlanes,
                "nonfinite query must select the complete resident set");
        Instances = Fixture();
        Instances[1].Identity.Slot = Instances[0].Identity.Slot;
        Require(!Cells.Build(Instances, 40), "two owners of one slot must refuse build");
        std::vector<FInstanceRange> Ranges{ { 0, 1 } };
        Require(!Cells.IsBuilt() && Cells.InstanceIds().empty() && !Cells.Query({}, Ranges, Stats) && Ranges.empty(),
                "failed build must never expose old or partial membership");
        Instances = Fixture();
        Instances[0].Identity.Generation = 0;
        Require(!Cells.Build(Instances, 40), "generation zero must refuse build");
        Instances = Fixture();
        Require(!Cells.Build(Instances, 8), "slot pool capacity is independent of resident count");
        Require(!Cells.Build(Instances, 40, 0), "zero cell size must refuse build");
        Require(Cells.Build({}, 0) && Cells.IsBuilt(), "empty resident set is a valid index");
        Require(Select(Cells, {}).empty(), "empty resident set must query successfully");
    }

    void TestObliquePlanes() {
        std::mt19937 Random(8128);
        std::uniform_int_distribution<int> Position(-100, 100);
        std::vector<FSpatialInstance> Instances;
        for (u32 I = 0; I < 256; ++I) {
            const Vec3 Center{ static_cast<float>(Position(Random)), static_cast<float>(Position(Random)),
                               static_cast<float>(Position(Random)) };
            Instances.push_back({ { I * 3, I + 1 }, Center - Vec3(2), Center + Vec3(2) });
        }
        FSpatialCells Cells;
        Require(Cells.Build(Instances, 768, 1), "oblique-plane fixture failed");
        for (int X : { -2, -1, 1, 2 }) {
            for (int Y : { -2, -1, 1, 2 }) {
                for (int Z : { -2, -1, 1, 2 }) {
                    const Vec4 Plane{ static_cast<float>(X), static_cast<float>(Y), static_cast<float>(Z), 31 };
                    const auto Actual = Select(Cells, std::span<const Vec4>(&Plane, 1));
                    std::vector<u32> Expected;
                    for (const auto& I : Instances) {
                        bool Intersects = false;
                        // Independent corner oracle covers mixed plane signs and AABB extents.
                        for (float A : { I.Minimum.X, I.Maximum.X })
                            for (float B : { I.Minimum.Y, I.Maximum.Y })
                                for (float C : { I.Minimum.Z, I.Maximum.Z })
                                    Intersects |= X * A + Y * B + Z * C + 31 >= 0;
                        if (Intersects) Expected.push_back(I.Identity.Slot);
                    }
                    Require(!Expected.empty() && Expected.size() < Instances.size(), "oblique oracle needs both outcomes");
                    Require(Actual == Expected, "oblique query differs from independent eight-corner oracle");
                }
            }
        }
        const float Extreme = std::numeric_limits<float>::max() / 4;
        const FSpatialInstance Far{ { 0, 1 }, Vec3(Extreme), Vec3(Extreme * 2) };
        Require(Cells.Build(std::span<const FSpatialInstance>(&Far, 1), 1, 1), "extreme bounds build failed");
        const Vec4 P{ -Extreme, -Extreme, -Extreme, Extreme };
        Require(Select(Cells, std::span<const Vec4>(&P, 1)).empty(), "finite large plane arithmetic overflowed");
    }

    void TestOracleAndScale(bool Benchmark) {
        constexpr u32 Count = 1'000'000;
        std::vector<FSpatialInstance> Instances;
        Instances.reserve(Count);
        for (u32 I = 0; I < Count; ++I) {
            const Vec3 P{ static_cast<float>(I % 100) * 4, static_cast<float>((I / 100) % 100) * 4,
                          static_cast<float>(I / 10'000) * 4 };
            Instances.push_back({ { (I * 37) % Count, 1 + I % 13 }, P - Vec3(0.5f), P + Vec3(0.5f) });
        }
        const std::array<u32, 3> Sizes{ 16, 64, 256 };
        for (u32 Size : Sizes) {
            if (!Benchmark && Size != 64) continue;
            FSpatialCells Cells;
            const auto Start = std::chrono::steady_clock::now();
            Require(Cells.Build(Instances, Count, Size), "1M resident build failed");
            const auto Built = std::chrono::steady_clock::now();
            FSpatialQueryStats Stats;
            std::vector<FInstanceRange> Ranges;
            std::vector<u32> Slots;
            u64 Nodes = 0, Candidates = 0, Exact = 0;
            double QueryMs = 0, FlatMs = 0;
            for (u32 Step = 0; Step < 12; ++Step) {
                const float Position = static_cast<float>((Step * 31) % 370);
                const Vec3 Low{ Position, Position, Position }, High = Low + Vec3(20);
                const auto Planes = PlanesFor(Low, High);
                const auto QueryStart = std::chrono::steady_clock::now();
                Require(Cells.Query(Planes, Ranges, Stats), "scale query refused");
                QueryMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - QueryStart).count();
                Require(Stats.NodesVisited < Count / 100 && Stats.Candidates < Count / 100,
                        "local query must avoid a resident-wide traversal");
                Require(ExpandCandidateRanges(Ranges, Cells.InstanceIds(), Slots) == 0,
                        "scale spans must address persistent identities");
                std::sort(Slots.begin(), Slots.end());
                Require(std::adjacent_find(Slots.begin(), Slots.end()) == Slots.end(), "scale query duplicated a resident");
                Nodes += Stats.NodesVisited;
                Candidates += Stats.Candidates;
                const auto FlatStart = std::chrono::steady_clock::now();
                std::vector<u32> Expected;
                for (const auto& I : Instances)
                    if (Overlaps(I, Low, High)) Expected.push_back(I.Identity.Slot);
                FlatMs += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - FlatStart).count();
                Exact += Expected.size();
                std::sort(Expected.begin(), Expected.end());
                Require(std::includes(Slots.begin(), Slots.end(), Expected.begin(), Expected.end()),
                        "1M spatial candidates lost a resident from the independent flat oracle");
            }
            FSpatialUpdateStats Update;
            auto Moved = Instances[123456];
            Moved.Minimum = { 1000, 1000, 1000 };
            Moved.Maximum = { 1001, 1001, 1001 };
            Require(Cells.Update(Moved, Update) && Update.InstancesExamined <= Size && Update.NodesRefitted < 32,
                    "one movement in 1M must refit one cell and its ancestor chain");
            const auto AfterMove = Select(Cells, PlanesFor(Vec3(999), Vec3(1002)));
            Require(std::binary_search(AfterMove.begin(), AfterMove.end(), Moved.Identity.Slot),
                    "scale refit must make the moved resident reachable at its new position");
            Moved.Active = false;
            Require(Cells.Update(Moved, Update) && Update.MembershipChanged &&
                        Update.InstancesExamined < Size && Update.NodesRefitted < 32 && Update.ChangedIdCount <= 2,
                    "hiding one of 1M must only refit one leaf and change at most two ID rows");
            const auto Hidden = Select(Cells, PlanesFor(Vec3(999), Vec3(1002)));
            Require(Hidden.empty(), "hiding the sole distant resident must remove the distant bounds");
            const u32 HiddenRows = Update.ChangedIdCount;
            const u32 HiddenMembers = Update.InstancesExamined;
            const u32 HiddenNodes = Update.NodesRefitted;
            Moved.Active = true;
            Require(Cells.Update(Moved, Update) && Update.MembershipChanged &&
                        Select(Cells, PlanesFor(Vec3(999), Vec3(1002))) == AfterMove,
                    "revealing a member must restore the same query in a 1M tree");

            const u64 Reserved = Cells.MemoryBytes();
            Require(Cells.Remove(Moved.Identity, Update) && Update.ChangedIdCount <= 2 &&
                        Update.InstancesExamined < Size && Update.NodesRefitted < 32 &&
                        !Cells.IdentityAtSlot(Moved.Identity.Slot),
                    "eviction in 1M must release the handle with a bounded leaf update");
            const u32 EvictedMembers = Update.InstancesExamined;
            const u32 EvictedNodes = Update.NodesRefitted;
            auto Reused = Moved;
            ++Reused.Identity.Generation;
            Require(Cells.Insert(Reused, Update) && Update.ChangedIdCount == 1 &&
                        *Cells.IdentityAtSlot(Reused.Identity.Slot) == Reused.Identity &&
                        Cells.MemoryBytes() == Reserved && !Cells.Remove(Moved.Identity, Update),
                    "recycling at full capacity must reuse the vacancy and reject the old generation");
            Require(Select(Cells, PlanesFor(Vec3(999), Vec3(1002))) == AfterMove,
                    "recycling must restore the exact same spatial selection");

            std::cout << "cellSize=" << Size << " buildMs="
                      << std::chrono::duration<double, std::milli>(Built - Start).count()
                      << " query12Ms=" << QueryMs << " flat12Ms=" << FlatMs
                      << " visitedNodes=" << Nodes << " emitted=" << Candidates << " exact=" << Exact
                      << " hostBytes=" << Cells.MemoryBytes()
                      << " hideIdsChanged=" << HiddenRows << " hideMembersExamined=" << HiddenMembers
                      << " hideNodesRefitted=" << HiddenNodes
                      << " evictMembersExamined=" << EvictedMembers
                      << " evictNodesRefitted=" << EvictedNodes << '\n';
        }
    }
}

int main(int Argc, char** Argv) try {
    TestMembershipAndQueries();
    TestRefitAndReuse();
    TestDormantResidents();
    TestResidentChurn();
    TestConservativeAndFailurePaths();
    TestObliquePlanes();
    TestOracleAndScale(Argc == 2 && std::string_view(Argv[1]) == "--benchmark");
    std::cout << "Smile.SpatialCells passed\n";
    return 0;
} catch (const std::exception& Error) {
    std::cerr << "FAIL: " << Error.what() << '\n';
    return 1;
}
