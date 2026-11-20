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
            std::cout << "cellSize=" << Size << " buildMs="
                      << std::chrono::duration<double, std::milli>(Built - Start).count()
                      << " query12Ms=" << QueryMs << " flat12Ms=" << FlatMs
                      << " visitedNodes=" << Nodes << " emitted=" << Candidates << " exact=" << Exact
                      << " hostBytes=" << Cells.MemoryBytes() << '\n';
        }
    }
}

int main(int Argc, char** Argv) try {
    TestMembershipAndQueries();
    TestRefitAndReuse();
    TestConservativeAndFailurePaths();
    TestObliquePlanes();
    TestOracleAndScale(Argc == 2 && std::string_view(Argv[1]) == "--benchmark");
    std::cout << "Smile.SpatialCells passed\n";
    return 0;
} catch (const std::exception& Error) {
    std::cerr << "FAIL: " << Error.what() << '\n';
    return 1;
}
