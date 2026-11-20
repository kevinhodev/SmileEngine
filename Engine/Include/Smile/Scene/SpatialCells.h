#pragma once

#include "Smile/Graphics/Scene/GpuSceneCandidates.h"
#include "Smile/Math/Vec3.h"
#include "Smile/Math/Vec4.h"

#include <array>
#include <span>
#include <vector>

namespace Smile {
    struct FSpatialInstance {
        FGpuCandidateId Identity;
        Vec3 Minimum;
        Vec3 Maximum;
        bool Active = true;
    };

    struct FSpatialQueryStats {
        u32 NodesVisited = 0;
        u32 CellsVisited = 0;
        u32 Candidates = 0;
        bool InvalidPlanes = false;
    };

    struct FSpatialUpdateStats {
        u32 InstancesExamined = 0;
        u32 NodesRefitted = 0;
        bool MembershipChanged = false;
        std::array<u32, 3> ChangedIdRows{};
        u32 ChangedIdCount = 0;
    };

    // Resident candidates partitioned into bounded cells under a balanced BVH.
    // Every node addresses a span of arbitrary handles in InstanceIds(), using the
    // existing expansion ABI. A query may keep an entire boundary cell conservatively.
    // Build assigns each resident a cell. Update refits bounds and packs active handles
    // at the front of that cell's span. Dormant residents and vacancies follow.
    // Insert reuses vacant rows or grows the appended cells within SlotCapacity.
    class FSpatialCells {
    public:
        // SlotCapacity is the resident slot pool capacity, not the number of objects.
        // Failure invalidates the index. No partial or previous membership is exposed.
        bool Build(std::span<const FSpatialInstance> Instances, u32 SlotCapacity,
                   u32 InstancesPerCell = 64);
        bool Update(const FSpatialInstance& Instance, FSpatialUpdateStats& Stats);
        bool Insert(const FSpatialInstance& Instance, FSpatialUpdateStats& Stats) noexcept;
        bool Remove(FGpuCandidateId Identity, FSpatialUpdateStats& Stats) noexcept;

        // Plane convention: inside when dot(xyz, position) + w >= 0.
        // Empty or nonfinite plane sets select all active residents.
        // Reuse Ranges across queries to reuse its allocation. No per-instance scan occurs.
        bool Query(std::span<const Vec4> Planes, std::vector<FInstanceRange>& Ranges,
                   FSpatialQueryStats& Stats) const;

        const FGpuCandidateId* IdentityAtSlot(u32 Slot) const {
            if (!Built_ || Slot >= SlotToEntry_.size() || SlotToEntry_[Slot] == kInvalid)
                return nullptr;
            return &Ids_[SlotToEntry_[Slot]];
        }
        bool IsBuilt() const { return Built_; }
        u32 CellCount() const { return CellCount_; }
        u32 NodeCount() const { return static_cast<u32>(Nodes_.size()); }
        u64 MemoryBytes() const;
        std::span<const FGpuCandidateId> InstanceIds() const {
            return Built_ ? std::span<const FGpuCandidateId>(Ids_) : std::span<const FGpuCandidateId>{};
        }

    private:
        static constexpr u32 kInvalid = 0xFFFFFFFFu;
        struct FBounds {
            Vec3 Minimum{};
            Vec3 Maximum{};
            bool Known = false;
        };
        struct FNode {
            FBounds Bounds;
            u32 First = 0;
            u32 Count = 0;
            u32 ActiveCount = 0;
            u32 ResidentCount = 0;
            u32 Parent = kInvalid;
            u32 Left = kInvalid;
            u32 Right = kInvalid;
        };
        struct FEntry {
            FSpatialInstance Instance;
            u32 Cell = kInvalid;
        };

        struct FAppendedRoot {
            u32 Node = kInvalid;
            u32 Level = 0;
        };

        static FBounds BoundsOf(const FSpatialInstance& Instance);
        static FBounds Union(const FBounds& A, const FBounds& B);
        static u32 Classify(const FBounds& Bounds, std::span<const Vec4> Planes);
        u32 BuildNode(u32 First, u32 Count, u32 Parent, u32 CellSize);
        FBounds CellBounds(const FNode& Node) const;
        void RefitParent(FNode& Node) const;
        void RefitLeaf(u32 Index, FSpatialUpdateStats& Stats);
        u32 FindVacancy(const FSpatialInstance& Instance) const;
        u32 AppendRow() noexcept;
        void WriteEntry(u32 Index, const FEntry& Entry, FSpatialUpdateStats& Stats);
        void Visit(u32 Node, std::span<const Vec4> Planes,
                   std::vector<FInstanceRange>& Ranges, FSpatialQueryStats& Stats) const;

        std::vector<FEntry> Entries_;
        std::vector<FGpuCandidateId> Ids_;
        std::vector<u32> SlotToEntry_;
        std::vector<FNode> Nodes_;
        std::array<FAppendedRoot, 32> AppendedRoots_{};
        u32 AppendedRootCount_ = 0;
        u32 TailLeaf_ = kInvalid;
        u32 CellSize_ = 0;
        u32 CellCount_ = 0;
        bool HasInitialRoot_ = false;
        bool Built_ = false;
    };
}
