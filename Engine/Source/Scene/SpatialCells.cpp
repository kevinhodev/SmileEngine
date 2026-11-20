#include "Smile/Scene/SpatialCells.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace Smile {
    namespace {
        bool Finite(const Vec3& V) {
            return std::isfinite(V.X) && std::isfinite(V.Y) && std::isfinite(V.Z);
        }
        double Coordinate(const Vec3& V, u32 Axis) {
            if (Axis == 0) return V.X;
            if (Axis == 1) return V.Y;
            return V.Z;
        }
        double Center(const FSpatialInstance& Instance, u32 Axis) {
            const double A = Coordinate(Instance.Minimum, Axis);
            const double B = Coordinate(Instance.Maximum, Axis);
            return std::isfinite(A) && std::isfinite(B) ? (A + B) * 0.5 : 0.0;
        }
    }

    FSpatialCells::FBounds FSpatialCells::BoundsOf(const FSpatialInstance& Instance) {
        const auto& A = Instance.Minimum;
        const auto& B = Instance.Maximum;
        return { A, B, Finite(A) && Finite(B) && A.X <= B.X && A.Y <= B.Y && A.Z <= B.Z };
    }

    FSpatialCells::FBounds FSpatialCells::Union(const FBounds& A, const FBounds& B) {
        if (!A.Known || !B.Known) return {};
        return { { std::min(A.Minimum.X, B.Minimum.X), std::min(A.Minimum.Y, B.Minimum.Y),
                   std::min(A.Minimum.Z, B.Minimum.Z) },
                 { std::max(A.Maximum.X, B.Maximum.X), std::max(A.Maximum.Y, B.Maximum.Y),
                   std::max(A.Maximum.Z, B.Maximum.Z) }, true };
    }

    FSpatialCells::FBounds FSpatialCells::CellBounds(const FNode& Node) const {
        if (!Node.ActiveCount) return {};
        FBounds Bounds = BoundsOf(Entries_[Node.First].Instance);
        for (u32 I = 1; I < Node.ActiveCount; ++I)
            Bounds = Union(Bounds, BoundsOf(Entries_[Node.First + I].Instance));
        return Bounds;
    }

    void FSpatialCells::RefitParent(FNode& Node) const {
        const auto& Left = Nodes_[Node.Left];
        const auto& Right = Nodes_[Node.Right];
        Node.Count = Left.Count + Right.Count;
        Node.ResidentCount = Left.ResidentCount + Right.ResidentCount;
        Node.ActiveCount = Left.ActiveCount + Right.ActiveCount;
        if (!Left.ActiveCount) Node.Bounds = Right.Bounds;
        else if (!Right.ActiveCount) Node.Bounds = Left.Bounds;
        else Node.Bounds = Union(Left.Bounds, Right.Bounds);
    }

    u32 FSpatialCells::BuildNode(u32 First, u32 Count, u32 Parent, u32 CellSize) {
        const u32 Index = static_cast<u32>(Nodes_.size());
        Nodes_.push_back({ {}, First, Count, 0, Count, Parent });
        if (Count <= CellSize) {
            auto& Leaf = Nodes_[Index];
            const auto Begin = Entries_.begin() + First;
            const auto ActiveEnd = std::partition(Begin, Begin + Count,
                [](const FEntry& Entry) { return Entry.Instance.Active; });
            Leaf.ActiveCount = static_cast<u32>(ActiveEnd - Begin);
            Leaf.Bounds = CellBounds(Leaf);
            for (u32 I = First; I < First + Count; ++I) Entries_[I].Cell = Index;
            ++CellCount_;
            return Index;
        }

        double Low[3], High[3];
        for (u32 Axis = 0; Axis < 3; ++Axis) Low[Axis] = High[Axis] = Center(Entries_[First].Instance, Axis);
        for (u32 I = First + 1; I < First + Count; ++I) {
            for (u32 Axis = 0; Axis < 3; ++Axis) {
                const double Value = Center(Entries_[I].Instance, Axis);
                Low[Axis] = std::min(Low[Axis], Value);
                High[Axis] = std::max(High[Axis], Value);
            }
        }
        u32 Axis = 0;
        if (High[1] - Low[1] > High[Axis] - Low[Axis]) Axis = 1;
        if (High[2] - Low[2] > High[Axis] - Low[Axis]) Axis = 2;
        const u32 Middle = First + Count / 2;
        std::nth_element(Entries_.begin() + First, Entries_.begin() + Middle,
                         Entries_.begin() + First + Count, [Axis](const FEntry& A, const FEntry& B) {
            const double X = Center(A.Instance, Axis), Y = Center(B.Instance, Axis);
            if (X != Y) return X < Y;
            return A.Instance.Identity.Slot < B.Instance.Identity.Slot;
        });
        const u32 Left = BuildNode(First, Middle - First, Index, CellSize);
        const u32 Right = BuildNode(Middle, First + Count - Middle, Index, CellSize);
        Nodes_[Index].Left = Left;
        Nodes_[Index].Right = Right;
        RefitParent(Nodes_[Index]);
        return Index;
    }

    bool FSpatialCells::Build(std::span<const FSpatialInstance> Instances, u32 SlotCapacity,
                             u32 InstancesPerCell) {
        Built_ = false;
        if (!InstancesPerCell || Instances.size() > SlotCapacity ||
            SlotCapacity > std::numeric_limits<u32>::max() / 2u) return false;

        FSpatialCells Prepared;
        Prepared.CellSize_ = InstancesPerCell;
        Prepared.SlotToEntry_.assign(SlotCapacity, kInvalid);
        Prepared.Entries_.reserve(SlotCapacity);
        for (const auto& Instance : Instances) {
            const auto Id = Instance.Identity;
            if (!Id.Generation || Id.Slot >= SlotCapacity || Prepared.SlotToEntry_[Id.Slot] != kInvalid)
                return false;
            Prepared.SlotToEntry_[Id.Slot] = static_cast<u32>(Prepared.Entries_.size());
            Prepared.Entries_.push_back({ Instance });
        }
        if (!Instances.empty()) {
            Prepared.BuildNode(0, static_cast<u32>(Instances.size()), kInvalid, InstancesPerCell);
            Prepared.HasInitialRoot_ = true;
        }
        // Reserve the entire slot budget up front. Each added leaf can contribute at
        // most one internal node amortized; even bursts can update without reallocating.
        const size_t Spare = SlotCapacity - Instances.size();
        const size_t ExtraLeaves = Spare / InstancesPerCell + (Spare % InstancesPerCell != 0);
        Prepared.Nodes_.reserve(Prepared.Nodes_.size() + 2 * ExtraLeaves);
        Prepared.Ids_.reserve(SlotCapacity);
        for (u32 I = 0; I < Prepared.Entries_.size(); ++I) {
            const auto Id = Prepared.Entries_[I].Instance.Identity;
            Prepared.Ids_.push_back(Id);
            Prepared.SlotToEntry_[Id.Slot] = I;
        }
        Prepared.Built_ = true;
        *this = std::move(Prepared);
        return true;
    }

    bool FSpatialCells::Update(const FSpatialInstance& Instance, FSpatialUpdateStats& Stats) {
        Stats = {};
        const auto Id = Instance.Identity;
        if (!Built_ || !Id.Generation || Id.Slot >= SlotToEntry_.size()) return false;
        const u32 Entry = SlotToEntry_[Id.Slot];
        if (Entry == kInvalid || Entries_[Entry].Instance.Identity != Id) return false;
        auto& Row = Entries_[Entry];
        const bool WasActive = Row.Instance.Active;
        Row.Instance = Instance;
        if (!Instance.Active && !WasActive) return true;

        u32 Index = Row.Cell;
        auto& Leaf = Nodes_[Index];
        Stats.MembershipChanged = Instance.Active != WasActive;
        if (Stats.MembershipChanged) {
            // Removal swaps with the last active row. Insertion swaps with the first dormant
            // row. A leaf never grows, so no other leaf's span or address changes.
            if (WasActive) --Leaf.ActiveCount;
            const u32 Boundary = Leaf.First + Leaf.ActiveCount;
            if (!WasActive) ++Leaf.ActiveCount;
            if (Boundary != Entry) {
                std::swap(Entries_[Entry], Entries_[Boundary]);
                std::swap(Ids_[Entry], Ids_[Boundary]);
                SlotToEntry_[Ids_[Entry].Slot] = Entry;
                SlotToEntry_[Ids_[Boundary].Slot] = Boundary;
                Stats.ChangedIdRows = { Entry, Boundary };
                Stats.ChangedIdCount = 2;
            }
        }
        RefitLeaf(Index, Stats);
        return true;
    }

    void FSpatialCells::RefitLeaf(u32 Index, FSpatialUpdateStats& Stats) {
        auto& Leaf = Nodes_[Index];
        Stats.InstancesExamined = Leaf.ActiveCount;
        Leaf.Bounds = CellBounds(Leaf);
        ++Stats.NodesRefitted;
        while (Nodes_[Index].Parent != kInvalid) {
            Index = Nodes_[Index].Parent;
            RefitParent(Nodes_[Index]);
            ++Stats.NodesRefitted;
        }
    }

    void FSpatialCells::WriteEntry(u32 Index, const FEntry& Entry, FSpatialUpdateStats& Stats) {
        Entries_[Index] = Entry;
        const auto Id = Entry.Instance.Identity;
        Ids_[Index] = Id;
        if (Id.Generation) SlotToEntry_[Id.Slot] = Index;
        Stats.ChangedIdRows[Stats.ChangedIdCount++] = Index;
    }

    u32 FSpatialCells::FindVacancy(const FSpatialInstance& Instance) const {
        const auto Incoming = BoundsOf(Instance);
        const auto Growth = [&](u32 Index) {
            const auto& Node = Nodes_[Index];
            if (Node.ResidentCount == Node.Count) return std::numeric_limits<double>::infinity();
            if (!Node.ActiveCount || !Node.Bounds.Known || !Incoming.Known) return 0.0;
            const auto& Box = Node.Bounds;
            const auto Merged = Union(Box, Incoming);
            // Prefer a vacant leaf whose active bounds expand the least.
            const auto Extent = [](const FBounds& B) {
                return static_cast<double>(B.Maximum.X) - B.Minimum.X +
                       static_cast<double>(B.Maximum.Y) - B.Minimum.Y +
                       static_cast<double>(B.Maximum.Z) - B.Minimum.Z;
            };
            return Extent(Merged) - Extent(Box);
        };
        u32 Index = kInvalid;
        double Cost = std::numeric_limits<double>::infinity();
        const auto Consider = [&](u32 Root) {
            const double Next = Growth(Root);
            if (Next < Cost) { Index = Root; Cost = Next; }
        };
        if (HasInitialRoot_) Consider(0);
        for (u32 I = 0; I < AppendedRootCount_; ++I) Consider(AppendedRoots_[I].Node);
        if (Index == kInvalid) return kInvalid;
        while (Nodes_[Index].Left != kInvalid) {
            const auto& Node = Nodes_[Index];
            Index = Growth(Node.Left) <= Growth(Node.Right) ? Node.Left : Node.Right;
        }
        return Index;
    }

    u32 FSpatialCells::AppendRow() noexcept {
        if (Ids_.size() == SlotToEntry_.size()) return kInvalid;
        if (TailLeaf_ == kInvalid || Nodes_[TailLeaf_].Count == CellSize_) {
            // Binary-counter roots keep appended leaves balanced. They stay in row order
            // and never cause the original median tree's rows to move.
            TailLeaf_ = static_cast<u32>(Nodes_.size());
            Nodes_.push_back({ {}, static_cast<u32>(Ids_.size()) });
            ++CellCount_;
            FAppendedRoot New{ TailLeaf_, 0 };
            while (AppendedRootCount_ && AppendedRoots_[AppendedRootCount_ - 1].Level == New.Level) {
                const u32 Left = AppendedRoots_[--AppendedRootCount_].Node;
                const u32 Parent = static_cast<u32>(Nodes_.size());
                Nodes_.push_back({ {}, Nodes_[Left].First, 0, 0, 0, kInvalid, Left, New.Node });
                Nodes_[Left].Parent = Parent;
                Nodes_[New.Node].Parent = Parent;
                New = { Parent, New.Level + 1 };
            }
            AppendedRoots_[AppendedRootCount_++] = New;
        }
        Entries_.emplace_back();
        Ids_.emplace_back();
        ++Nodes_[TailLeaf_].Count;
        return TailLeaf_;
    }

    bool FSpatialCells::Insert(const FSpatialInstance& Instance, FSpatialUpdateStats& Stats) noexcept {
        Stats = {};
        const auto Id = Instance.Identity;
        if (!Built_ || !Id.Generation || Id.Slot >= SlotToEntry_.size() || SlotToEntry_[Id.Slot] != kInvalid)
            return false;

        u32 Index = FindVacancy(Instance);
        if (Index == kInvalid) Index = AppendRow();
        if (Index == kInvalid) return false;
        auto& Leaf = Nodes_[Index];
        const u32 End = Leaf.First + Leaf.ResidentCount++;
        const u32 Entry = Instance.Active ? Leaf.First + Leaf.ActiveCount++ : End;
        if (Entry != End) WriteEntry(End, Entries_[Entry], Stats);
        WriteEntry(Entry, { Instance, Index }, Stats);
        Stats.MembershipChanged = Instance.Active;
        RefitLeaf(Index, Stats);
        return true;
    }

    bool FSpatialCells::Remove(FGpuCandidateId Id, FSpatialUpdateStats& Stats) noexcept {
        Stats = {};
        const auto* Current = IdentityAtSlot(Id.Slot);
        if (!Current || *Current != Id) return false;

        u32 Entry = SlotToEntry_[Id.Slot];
        const u32 Index = Entries_[Entry].Cell;
        auto& Leaf = Nodes_[Index];
        Stats.MembershipChanged = Entries_[Entry].Instance.Active;
        if (Stats.MembershipChanged) {
            const u32 ActiveEnd = Leaf.First + --Leaf.ActiveCount;
            if (Entry != ActiveEnd) WriteEntry(Entry, Entries_[ActiveEnd], Stats);
            Entry = ActiveEnd;
        }
        const u32 End = Leaf.First + --Leaf.ResidentCount;
        if (Entry != End) WriteEntry(Entry, Entries_[End], Stats);
        WriteEntry(End, {}, Stats);
        SlotToEntry_[Id.Slot] = kInvalid;
        RefitLeaf(Index, Stats);
        return true;
    }

    u32 FSpatialCells::Classify(const FBounds& Bounds, std::span<const Vec4> Planes) {
        if (Planes.empty()) return 2;
        if (!Bounds.Known) return 1;
        bool Inside = true;
        for (const auto& P : Planes) {
            const double X = P.X >= 0 ? Bounds.Maximum.X : Bounds.Minimum.X;
            const double Y = P.Y >= 0 ? Bounds.Maximum.Y : Bounds.Minimum.Y;
            const double Z = P.Z >= 0 ? Bounds.Maximum.Z : Bounds.Minimum.Z;
            const double Positive = P.X * X + P.Y * Y + P.Z * Z + P.W;
            const double Scale = std::abs(P.X * X) + std::abs(P.Y * Y) + std::abs(P.Z * Z) + std::abs(P.W) + 1.0;
            const double Margin = 32.0 * std::numeric_limits<float>::epsilon() * Scale;
            if (Positive < -Margin) return 0;
            const double A = P.X >= 0 ? Bounds.Minimum.X : Bounds.Maximum.X;
            const double B = P.Y >= 0 ? Bounds.Minimum.Y : Bounds.Maximum.Y;
            const double C = P.Z >= 0 ? Bounds.Minimum.Z : Bounds.Maximum.Z;
            if (P.X * A + P.Y * B + P.Z * C + P.W < Margin) Inside = false;
        }
        return Inside ? 2u : 1u;
    }

    void FSpatialCells::Visit(u32 Index, std::span<const Vec4> Planes,
                             std::vector<FInstanceRange>& Ranges, FSpatialQueryStats& Stats) const {
        const auto& Node = Nodes_[Index];
        ++Stats.NodesVisited;
        if (!Node.ActiveCount) return;
        const u32 Classification = Classify(Node.Bounds, Planes);
        if (!Classification) return;
        if (Node.Left == kInvalid) ++Stats.CellsVisited;
        // A fully active internal node is contiguous. With dormant rows, only the
        // leaves guarantee packed spans, so descend even if the parent is fully inside.
        if (Node.Left == kInvalid || (Classification == 2 && Node.ActiveCount == Node.Count)) {
            if (!Ranges.empty() && Ranges.back().FirstCandidate + Ranges.back().CandidateCount == Node.First)
                Ranges.back().CandidateCount += Node.ActiveCount;
            else
                Ranges.push_back({ Node.First, Node.ActiveCount });
            Stats.Candidates += Node.ActiveCount;
            return;
        }
        Visit(Node.Left, Planes, Ranges, Stats);
        Visit(Node.Right, Planes, Ranges, Stats);
    }

    bool FSpatialCells::Query(std::span<const Vec4> Planes, std::vector<FInstanceRange>& Ranges,
                             FSpatialQueryStats& Stats) const {
        Ranges.clear();
        Stats = {};
        if (!Built_) return false;
        for (const auto& P : Planes) {
            if (!std::isfinite(P.X) || !std::isfinite(P.Y) || !std::isfinite(P.Z) || !std::isfinite(P.W)) {
                Stats.InvalidPlanes = true;
                Planes = {};
                break;
            }
        }
        Ranges.reserve(CellCount_);
        if (HasInitialRoot_) Visit(0, Planes, Ranges, Stats);
        for (u32 I = 0; I < AppendedRootCount_; ++I)
            Visit(AppendedRoots_[I].Node, Planes, Ranges, Stats);
        return true;
    }

    u64 FSpatialCells::MemoryBytes() const {
        return static_cast<u64>(Entries_.capacity()) * sizeof(FEntry) +
               static_cast<u64>(Ids_.capacity()) * sizeof(FGpuCandidateId) +
               static_cast<u64>(SlotToEntry_.capacity()) * sizeof(u32) +
               static_cast<u64>(Nodes_.capacity()) * sizeof(FNode);
    }
}
