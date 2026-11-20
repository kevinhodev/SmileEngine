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
        FBounds Bounds = BoundsOf(Entries_[Node.First].Instance);
        for (u32 I = 1; I < Node.Count; ++I)
            Bounds = Union(Bounds, BoundsOf(Entries_[Node.First + I].Instance));
        return Bounds;
    }

    u32 FSpatialCells::BuildNode(u32 First, u32 Count, u32 Parent, u32 CellSize) {
        const u32 Index = static_cast<u32>(Nodes_.size());
        Nodes_.push_back({ {}, First, Count, Parent });
        if (Count <= CellSize) {
            Nodes_[Index].Bounds = CellBounds(Nodes_[Index]);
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
        Nodes_[Index].Bounds = Union(Nodes_[Left].Bounds, Nodes_[Right].Bounds);
        return Index;
    }

    bool FSpatialCells::Build(std::span<const FSpatialInstance> Instances, u32 SlotCapacity,
                             u32 InstancesPerCell) {
        Built_ = false;
        if (!InstancesPerCell || Instances.size() > SlotCapacity ||
            Instances.size() > std::numeric_limits<u32>::max() / 2u) return false;

        FSpatialCells Prepared;
        Prepared.SlotToEntry_.assign(SlotCapacity, kInvalid);
        Prepared.Entries_.reserve(Instances.size());
        for (const auto& Instance : Instances) {
            const auto Id = Instance.Identity;
            if (!Id.Generation || Id.Slot >= SlotCapacity || Prepared.SlotToEntry_[Id.Slot] != kInvalid)
                return false;
            Prepared.SlotToEntry_[Id.Slot] = static_cast<u32>(Prepared.Entries_.size());
            Prepared.Entries_.push_back({ Instance });
        }
        if (!Instances.empty()) Prepared.BuildNode(0, static_cast<u32>(Instances.size()), kInvalid, InstancesPerCell);
        Prepared.Ids_.reserve(Instances.size());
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
        Entries_[Entry].Instance = Instance;
        u32 Index = Entries_[Entry].Cell;
        Stats.InstancesExamined = Nodes_[Index].Count;
        Nodes_[Index].Bounds = CellBounds(Nodes_[Index]);
        ++Stats.NodesRefitted;
        while (Nodes_[Index].Parent != kInvalid) {
            Index = Nodes_[Index].Parent;
            const auto& Node = Nodes_[Index];
            Nodes_[Index].Bounds = Union(Nodes_[Node.Left].Bounds, Nodes_[Node.Right].Bounds);
            ++Stats.NodesRefitted;
        }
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
        const u32 Classification = Classify(Node.Bounds, Planes);
        if (!Classification) return;
        if (Node.Left == kInvalid) ++Stats.CellsVisited;
        if (Classification == 2 || Node.Left == kInvalid) {
            if (!Ranges.empty() && Ranges.back().FirstCandidate + Ranges.back().CandidateCount == Node.First)
                Ranges.back().CandidateCount += Node.Count;
            else
                Ranges.push_back({ Node.First, Node.Count });
            Stats.Candidates += Node.Count;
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
        if (!Nodes_.empty()) Visit(0, Planes, Ranges, Stats);
        return true;
    }

    u64 FSpatialCells::MemoryBytes() const {
        return static_cast<u64>(Entries_.capacity()) * sizeof(FEntry) +
               static_cast<u64>(Ids_.capacity()) * sizeof(FGpuCandidateId) +
               static_cast<u64>(SlotToEntry_.capacity()) * sizeof(u32) +
               static_cast<u64>(Nodes_.capacity()) * sizeof(FNode);
    }
}
