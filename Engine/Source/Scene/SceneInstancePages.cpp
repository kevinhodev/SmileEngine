#include "Smile/Scene/Scene.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <type_traits>
#include <utility>

namespace Smile {
    namespace {
        bool Finite(const Vec3& V) {
            return std::isfinite(V.X) && std::isfinite(V.Y) && std::isfinite(V.Z);
        }

        void Include(FInstancePageChange& Bounds, const FRenderable& R) {
            Bounds.Minimum = { std::min(Bounds.Minimum.X, R.AABBMin.X),
                               std::min(Bounds.Minimum.Y, R.AABBMin.Y),
                               std::min(Bounds.Minimum.Z, R.AABBMin.Z) };
            Bounds.Maximum = { std::max(Bounds.Maximum.X, R.AABBMax.X),
                               std::max(Bounds.Maximum.Y, R.AABBMax.Y),
                               std::max(Bounds.Maximum.Z, R.AABBMax.Z) };
        }
    }

    std::optional<FSceneInstancePages::FCell> FSceneInstancePages::CellFor(const Vec3& World) const {
        const double Size = CameraPolicy_.CellSize;
        const double X = std::floor(static_cast<double>(World.X) / Size);
        const double Y = std::floor(static_cast<double>(World.Y) / Size);
        const double Z = std::floor(static_cast<double>(World.Z) / Size);
        const auto Fits = [](double Axis) {
            return Axis >= std::numeric_limits<i32>::min() && Axis <= std::numeric_limits<i32>::max();
        };
        if (!Fits(X) || !Fits(Y) || !Fits(Z)) return std::nullopt;
        return FCell{static_cast<i32>(X), static_cast<i32>(Y), static_cast<i32>(Z)};
    }

    bool FSceneInstancePages::SetCameraPolicy(FInstancePageCameraPolicy Policy) {
        // A bounded cube of at most 17^3 cell lookups, even for an empty world.
        if (!std::isfinite(Policy.CellSize) || Policy.CellSize <= 0 ||
            Policy.LoadRadius > Policy.KeepRadius || Policy.KeepRadius > 8 ||
            (!CameraCells_.empty() && Policy.CellSize != CameraPolicy_.CellSize)) return false;
        if (Policy != CameraPolicy_) {
            CameraPolicy_ = Policy;
            InvalidateCameraPlan();
        }
        return true;
    }

    bool FSceneInstancePages::RegisterSpatial(u64 Page, u64 Prototype, std::vector<FTransform> Transforms) {
        return RegisterInCell(Page, Prototype, 0, std::move(Transforms));
    }

    bool FSceneInstancePages::RegisterStreamedSpatial(u64 Page, u64 Geometry, std::vector<FTransform> Transforms) {
        return RegisterInCell(Page, 0, Geometry, std::move(Transforms));
    }

    bool FSceneInstancePages::RegisterInCell(u64 Page, u64 Prototype, u64 Geometry,
                                             std::vector<FTransform> Transforms) {
        if (Transforms.empty() || Pages_.contains(Page)) return false;
        const auto Cell = CellFor(Transforms.front().Position);
        if (!Cell || std::any_of(Transforms.begin(), Transforms.end(), [&](const FTransform& T) {
            return CellFor(T.Position) != Cell;
        })) return false;

        auto [Bucket, Added] = CameraCells_.try_emplace(*Cell);
        auto& Members = Bucket->second;
        try {
            if (Members.size() == Members.capacity())
                Members.reserve(std::max<size_t>(1, Members.capacity() * 2));
            if (!RegisterPage(Page, Prototype, Geometry, std::move(Transforms))) {
                if (Added) CameraCells_.erase(Bucket);
                return false;
            }
        } catch (...) {
            if (Added) CameraCells_.erase(Bucket);
            throw;
        }
        Pages_.find(Page)->second.Cell = Cell;
        Members.push_back(Page);
        ++CameraRevision_;
        return true;
    }

    const FInstancePageCameraPlan& FSceneInstancePages::PlanForCamera(const FScene& Scene, const Vec3& World) {
        if (!CameraPolicy_.Enabled) return CameraPlan_;
        const auto Cell = CellFor(World);
        if (!Cell) {
            InvalidateCameraPlan();
            return CameraPlan_;
        }
        if (CameraPlan_.Valid && PlannedCell_ == *Cell && PlannedRevision_ == CameraRevision_ &&
            PlannedStructure_ == Scene.StructureVersion()) return CameraPlan_;

        FInstancePageCameraPlan Plan;
        Plan.Valid = true;
        struct FChoice {
            u64 Page;
            u32 Instances;
            u32 DistanceSquared;
            bool Resident;
        };
        std::vector<FChoice> Choices;
        const i64 Keep = CameraPolicy_.KeepRadius;
        const i64 Load = CameraPolicy_.LoadRadius;
        constexpr i64 Min = std::numeric_limits<i32>::min();
        constexpr i64 Max = std::numeric_limits<i32>::max();
        for (i64 Z = std::max(Min, Cell->Z - Keep); Z <= std::min(Max, Cell->Z + Keep); ++Z) {
            for (i64 Y = std::max(Min, Cell->Y - Keep); Y <= std::min(Max, Cell->Y + Keep); ++Y) {
                for (i64 X = std::max(Min, Cell->X - Keep); X <= std::min(Max, Cell->X + Keep); ++X) {
                    ++Plan.CellsVisited;
                    const auto Bucket = CameraCells_.find({static_cast<i32>(X), static_cast<i32>(Y), static_cast<i32>(Z)});
                    if (Bucket == CameraCells_.end()) continue;
                    const i64 Dx = X - Cell->X, Dy = Y - Cell->Y, Dz = Z - Cell->Z;
                    const bool Near = std::max({std::abs(Dx), std::abs(Dy), std::abs(Dz)}) <= Load;
                    const u32 Distance = static_cast<u32>(Dx * Dx + Dy * Dy + Dz * Dz);
                    for (u64 Id : Bucket->second) {
                        ++Plan.PagesVisited;
                        const auto& Entry = Pages_.find(Id)->second;
                        const bool Resident = Entry.State == EState::Resident;
                        if (!Resident) {
                            if (!Near) continue;
                            if (!Entry.Geometry) {
                                const auto* Prototype = Scene.FindRenderable(Entry.Prototype);
                                if (!Prototype || Prototype->FromInstancePage) continue;
                            }
                        }
                        Choices.push_back({Id, static_cast<u32>(Entry.Transforms.size()), Distance, Resident});
                    }
                }
            }
        }
        std::sort(Choices.begin(), Choices.end(), [](const FChoice& A, const FChoice& B) {
            if (A.DistanceSquared != B.DistanceSquared) return A.DistanceSquared < B.DistanceSquared;
            if (A.Resident != B.Resident) return A.Resident;
            return A.Page < B.Page;
        });

        // Manual residents are pinned. Retiring pages still charge admission but
        // are excluded here so the target describes what fits after fences pass.
        u32 Pages = Stats_.Budget.Pages - (Stats_.ResidentPages - static_cast<u32>(CameraResidents_.size()));
        u32 Instances = Stats_.Budget.Instances - (Stats_.ResidentInstances - CameraResidentInstances_);
        std::vector<u64> KeepResidents;
        for (const auto& Choice : Choices) {
            if (Pages == 0) break;
            if (Choice.Instances > Instances) continue;
            --Pages;
            Instances -= Choice.Instances;
            if (Choice.Resident) KeepResidents.push_back(Choice.Page);
            else Plan.Admit.push_back(Choice.Page);
        }
        std::sort(KeepResidents.begin(), KeepResidents.end());
        for (u64 Id : CameraResidents_) {
            ++Plan.ResidentsVisited;
            if (!std::binary_search(KeepResidents.begin(), KeepResidents.end(), Id))
                Plan.Evict.push_back(Id);
        }
        std::sort(Plan.Evict.begin(), Plan.Evict.end());
        CameraPlan_ = std::move(Plan);
        PlannedCell_ = *Cell;
        PlannedRevision_ = CameraRevision_;
        PlannedStructure_ = Scene.StructureVersion();
        ++Stats_.CameraPlansBuilt;
        return CameraPlan_;
    }

    bool FSceneInstancePages::Register(u64 Page, u64 Prototype, std::vector<FTransform> Transforms) {
        return RegisterPage(Page, Prototype, 0, std::move(Transforms));
    }

    bool FSceneInstancePages::RegisterPage(u64 Page, u64 Prototype, u64 Geometry,
                                          std::vector<FTransform> Transforms) {
        if (!Page || bool(Prototype) == bool(Geometry) || Transforms.empty() || Transforms.size() > std::numeric_limits<u32>::max())
            return false;
        if (std::any_of(Transforms.begin(), Transforms.end(), [](const FTransform& T) {
            return !Finite(T.Position) || !Finite(T.RotationEuler) || !Finite(T.Scale);
        })) return false;
        const size_t Count = Transforms.size();
        const auto [It, Inserted] = Pages_.try_emplace(Page,
            FPage{ Prototype, std::move(Transforms), {}, {}, EState::Logical });
        if (!Inserted) return false;
        It->second.Geometry = Geometry;
        ++Stats_.LogicalPages;
        Stats_.LogicalInstances += Count;
        return true;
    }

    bool FSceneInstancePages::SetBudget(FInstancePageBudget Budget) {
        if (static_cast<u64>(Stats_.ResidentPages) + Stats_.RetiringPages > Budget.Pages ||
            static_cast<u64>(Stats_.ResidentInstances) + Stats_.RetiringInstances > Budget.Instances)
            return false;
        if (Stats_.Budget.Pages != Budget.Pages || Stats_.Budget.Instances != Budget.Instances) {
            Stats_.Budget = Budget;
            ++CameraRevision_;
        }
        return true;
    }

    std::optional<FInstancePageSource> FSceneInstancePages::Source(u64 Page) const {
        const auto It = Pages_.find(Page);
        if (It == Pages_.end()) return std::nullopt;
        return FInstancePageSource{It->second.Prototype, static_cast<u32>(It->second.Transforms.size()),
                                   It->second.Geometry};
    }

    std::span<const u64> FSceneInstancePages::ResidentIds(u64 Page) const {
        const auto It = Pages_.find(Page);
        return It != Pages_.end() ? std::span<const u64>(It->second.Residents) : std::span<const u64>{};
    }

    EInstancePageResult FSceneInstancePages::Admit(FScene& Scene, u64 Page, FInstancePageChange& Change,
                                                   const FRenderable* StreamedTemplate) {
        using E = EInstancePageResult;
        const auto It = Pages_.find(Page);
        if (It == Pages_.end()) return E::UnknownPage;
        auto& Entry = It->second;
        if (Entry.State == EState::Resident) return E::Unchanged;
        if (Entry.State == EState::Retiring) {
            ++Stats_.FenceRefusals;
            return E::WaitingForFences;
        }

        const u32 Count = static_cast<u32>(Entry.Transforms.size());
        const u64 Pages = static_cast<u64>(Stats_.ResidentPages) + 1u;
        const u64 Instances = static_cast<u64>(Stats_.ResidentInstances) + Count;
        if (Pages > Stats_.Budget.Pages || Instances > Stats_.Budget.Instances) {
            ++Stats_.BudgetRefusals;
            return E::OverBudget;
        }
        if (Pages + Stats_.RetiringPages > Stats_.Budget.Pages ||
            Instances + Stats_.RetiringInstances > Stats_.Budget.Instances) {
            ++Stats_.FenceRefusals;
            return E::WaitingForFences;
        }

        if (Entry.Geometry && (!StreamedTemplate || !StreamedTemplate->Mesh ||
                               !StreamedTemplate->Mesh->IsValid())) return E::GeometryPending;
        const auto* Prototype = Entry.Geometry ? StreamedTemplate : Scene.FindRenderable(Entry.Prototype);
        if (!Prototype || Prototype->FromInstancePage) return E::MissingPrototype;
        std::vector<FRenderable> Batch(Count, *Prototype);
        for (u32 Index = 0; Index < Count; ++Index) {
            auto& Object = Batch[Index];
            Object.Transform = Entry.Transforms[Index];
            Object.CookedIndex = -1; // these runtime instances are outside the authored sidecar
            Object.Spawned = false;
            Object.RefreshWorldBounds();
        }
        FInstancePageChange Bounds{ Batch.front().AABBMin, Batch.front().AABBMax };
        for (const auto& Object : Batch) Include(Bounds, Object);
        std::vector<u64> Ids(Count);
        if (Entry.Cell && CameraResidents_.size() == CameraResidents_.capacity())
            CameraResidents_.reserve(std::max<size_t>(1, CameraResidents_.capacity() * 2));
        if (!Scene.AppendPageRenderables(Batch, Ids)) return E::SceneCapacity;

        Entry.Residents = std::move(Ids);
        Entry.State = EState::Resident;
        if (Entry.Cell) {
            Entry.CameraResidentIndex = CameraResidents_.size();
            CameraResidents_.push_back(Page);
            CameraResidentInstances_ += Count;
        }
        ++CameraRevision_;
        ++Stats_.ResidentPages;
        Stats_.ResidentInstances += Count;
        Change = Bounds;
        return E::Applied;
    }

    EInstancePageResult FSceneInstancePages::Evict(FScene& Scene, u64 Page, const FGpuFenceSet& Required,
                                                   FInstancePageChange& Change) {
        using E = EInstancePageResult;
        const auto It = Pages_.find(Page);
        if (It == Pages_.end()) return E::UnknownPage;
        auto& Entry = It->second;
        if (Entry.State != EState::Resident) return E::Unchanged;

        // Allocate the retirement entry before deleting any object.
        if (Retiring_.size() == Retiring_.capacity())
            Retiring_.reserve(std::max<size_t>(1, Retiring_.capacity() * 2));
        // MSVC's Debug STL allocates an iterator proxy even for an empty vector.
        // Construct it on the preparation side and release the old IDs by swap.
        std::vector<u64> ReleasedIds(size_t{0});
        if (!Scene.RemovePageRenderables(Entry.Residents, Required, Change)) return E::InvalidResident;
        const u32 Count = static_cast<u32>(Entry.Residents.size());
        Entry.Residents.swap(ReleasedIds);
        Entry.Required = Required;
        Entry.State = EState::Retiring;
        if (Entry.Cell) {
            const u64 Last = CameraResidents_.back();
            CameraResidents_[Entry.CameraResidentIndex] = Last;
            Pages_.find(Last)->second.CameraResidentIndex = Entry.CameraResidentIndex;
            CameraResidents_.pop_back();
            CameraResidentInstances_ -= Count;
        }
        ++CameraRevision_;
        Retiring_.push_back(Page);
        --Stats_.ResidentPages;
        Stats_.ResidentInstances -= Count;
        ++Stats_.RetiringPages;
        Stats_.RetiringInstances += Count;
        ++Stats_.Evictions;
        return E::Applied;
    }

    void FSceneInstancePages::Collect(const FGpuFenceSet& Completed) noexcept {
        size_t Kept = 0;
        Stats_.LastCollectVisits = 0;
        for (u64 Page : Retiring_) {
            ++Stats_.LastCollectVisits;
            auto& Entry = Pages_.find(Page)->second;
            if (!Completed.Covers(Entry.Required)) {
                Retiring_[Kept++] = Page;
                continue;
            }
            Entry.State = EState::Logical;
            --Stats_.RetiringPages;
            Stats_.RetiringInstances -= static_cast<u32>(Entry.Transforms.size());
        }
        Retiring_.resize(Kept);
    }

    EInstancePageResult FScene::AdmitInstancePage(u64 Page, FInstancePageChange& Change,
                                                  const FRenderable* StreamedTemplate) {
        return InstancePages_.Admit(*this, Page, Change, StreamedTemplate);
    }

    EInstancePageResult FScene::EvictInstancePage(u64 Page, const FGpuFenceSet& Required,
                                                  FInstancePageChange& Change) {
        return InstancePages_.Evict(*this, Page, Required, Change);
    }

    bool FScene::AppendPageRenderables(std::span<FRenderable> Batch, std::span<u64> Ids) {
        static_assert(std::is_nothrow_move_constructible_v<FRenderable>);
        const size_t OldCount = RenderableList.size();
        const size_t FinalCount = OldCount + Batch.size();
        if (FinalCount > std::numeric_limits<int>::max() ||
            Batch.size() > std::numeric_limits<u64>::max() - NextObjectId_ ||
            !GpuSlots_.ReserveAllocations(static_cast<u32>(Batch.size()))) return false;

        // Prepare the index nodes, list and delta before the first slot is claimed.
        // The appended objects and IDs stay private until commit.
        if (DirtyHintComplete_ && AddedPageRenderableIds_.size() + Batch.size() > AddedPageRenderableIds_.capacity())
            AddedPageRenderableIds_.reserve(std::max(AddedPageRenderableIds_.size() + Batch.size(),
                                                    AddedPageRenderableIds_.capacity() * 2));
        RenderableIndexById_.reserve(FinalCount);
        size_t Prepared = 0;
        try {
            for (; Prepared < Batch.size(); ++Prepared)
                RenderableIndexById_.emplace(NextObjectId_ + Prepared + 1,
                                             static_cast<u32>(OldCount + Prepared));
            if (FinalCount > RenderableList.capacity())
                RenderableList.reserve(std::max(FinalCount, RenderableList.capacity() * 2));
            for (auto& R : Batch) RenderableList.push_back(std::move(R));
        } catch (...) {
            RenderableList.resize(OldCount);
            for (size_t I = 0; I < Prepared; ++I)
                RenderableIndexById_.erase(NextObjectId_ + I + 1);
            throw;
        }

        for (size_t I = 0; I < Batch.size(); ++I) {
            auto& R = RenderableList[OldCount + I];
            R.Id = AllocObjectId();
            R.FromInstancePage = true;
            R.GpuHandle = GpuSlots_.Allocate();
            Ids[I] = R.Id;
            if (DirtyHintComplete_) AddedPageRenderableIds_.push_back(R.Id);
        }
        if (DirtyHintComplete_)
            FirstChangedPageIndex_ = std::min(FirstChangedPageIndex_, static_cast<u32>(OldCount));
        BumpRenderableStructureVersions();
        return true;
    }

    bool FScene::RemovePageRenderables(std::span<const u64> Ids, const FGpuFenceSet& Required,
                                        FInstancePageChange& Change) {
        static_assert(std::is_nothrow_move_assignable_v<FRenderable>);
        std::vector<u32> Indices(Ids.size());
        for (size_t I = 0; I < Ids.size(); ++I) {
            const int Index = IndexOfRenderable(Ids[I]);
            if (Index < 0) return false;
            const auto& R = RenderableList[Index];
            if (!R.FromInstancePage || !GpuSlots_.IsAlive(R.GpuHandle)) return false;
            Indices[I] = static_cast<u32>(Index);
        }
        std::sort(Indices.begin(), Indices.end());
        if (Indices.empty() || std::adjacent_find(Indices.begin(), Indices.end()) != Indices.end()) return false;
        const auto& First = RenderableList[Indices.front()];
        FInstancePageChange Bounds{ First.AABBMin, First.AABBMax };
        GpuSlots_.ReserveRetirements(static_cast<u32>(Indices.size()));
        if (DirtyHintComplete_ && RetiredPageSlots_.size() + Indices.size() > RetiredPageSlots_.capacity())
            RetiredPageSlots_.reserve(std::max(RetiredPageSlots_.size() + Indices.size(),
                                              RetiredPageSlots_.capacity() * 2));

        size_t Next = 0;
        u32 Write = Indices.front();
        for (u32 Read = Write; Read < RenderableList.size(); ++Read) {
            auto& R = RenderableList[Read];
            if (Next < Indices.size() && Read == Indices[Next]) {
                Include(Bounds, R);
                GpuSlots_.Retire(R.GpuHandle, Required);
                if (DirtyHintComplete_) RetiredPageSlots_.push_back(R.GpuHandle.Slot);
                RenderableIndexById_.erase(R.Id);
                ++Next;
            } else {
                RenderableIndexById_.find(R.Id)->second = Write;
                if (Read != Write) RenderableList[Write] = std::move(R);
                ++Write;
            }
        }
        RenderableList.resize(Write);
        if (DirtyHintComplete_) {
            FirstChangedPageIndex_ = std::min(FirstChangedPageIndex_, Indices.front());
            size_t Kept = 0;
            for (u32 Hint : DirtyRenderables_) {
                const auto Position = std::lower_bound(Indices.begin(), Indices.end(), Hint);
                if (Position == Indices.end() || *Position != Hint)
                    DirtyRenderables_[Kept++] = Hint - static_cast<u32>(Position - Indices.begin());
            }
            DirtyRenderables_.resize(Kept);
        }
        BumpRenderableStructureVersions();
        Change = Bounds;
        return true;
    }
}
