#pragma once

#include "Smile/Graphics/Scene/Camera.h"
#include "Smile/Graphics/Renderer/PassContext.h"
#include "Smile/Graphics/Scene/GpuRasterFallback.h"
#include "Smile/Scene/Scene.h"
#include "Smile/Graphics/Renderer/Renderer.h"
#include "Smile/Scene/CookedMeshStream.h"
#include "Smile/Scene/SceneStreamingCatalog.h"
#include "Smile/Scene/CookedMeshGpuUploads.h"
#include <map>
#include <algorithm>
#include <array>
#include <vector>

namespace Smile {
    struct FDrawListCache {
        struct FKey {
            const FRenderable* Renderables = nullptr;
            const FMaterial* FallbackMaterial = nullptr;
            u64 Materials = 0, MeshSetup = 0, MeshRows = 0;
            u32 MainClasses = 0;
            u32 MaxObjects = 0;
            bool operator==(const FKey&) const = default;
        };

        FKey Key;
        bool Valid = false;
        std::vector<FDrawItem> All;
        std::vector<FDrawItem> ShadowFallback;
        std::vector<u32> MainFallbackSceneIndices;
        std::vector<u32> MainMaterialCounts, ShadowMaterialCounts;
        FGpuRasterFallbackStats MainStats;
        FGpuRasterFallbackStats ShadowStats;
        u32 StaticCasters = 0, DynamicCasters = 0;
        u64 RasterInputs = 0, StaticCastersVersion = 0;
        u64 CapturedStructure = 0, CapturedTransforms = 0, CapturedStaticCasters = 0;
        u64 StructureVersion = 0;
        size_t SceneRows = 0;

        // Small edits may shift the sorted draw vectors. A burst uses one linear rebuild.
        std::array<u32, 8> PendingIndices{};
        u32 PendingCount = 0;
        u32 PendingPageFirst = FScene::kNoChangedPageIndex;
        bool PendingComplete = true;

        void CaptureEdits(const FScene& Scene) {
            if (!Valid || !PendingComplete) return;
            const auto Hints = Scene.DirtyRenderableHints();
            const u32 First = Scene.FirstChangedPageIndex();
            const bool HasPageChange = First != FScene::kNoChangedPageIndex;
            if (!Scene.DirtyHintComplete() ||
                (CapturedStructure != Scene.StructureVersion() && !HasPageChange) ||
                (Hints.empty() && !HasPageChange && !EditsCapturedThrough(Scene))) {
                PendingComplete = false;
                return;
            }
            if (First < PendingPageFirst) {
                PendingPageFirst = First;
                const auto End = PendingIndices.begin() + PendingCount;
                PendingCount = static_cast<u32>(std::remove_if(PendingIndices.begin(), End,
                    [First](u32 Index) { return Index >= First; }) - PendingIndices.begin());
            }
            for (u32 Index : Hints) {
                if (Index >= Scene.Renderables().size()) {
                    PendingComplete = false;
                    return;
                }
                if (Index >= PendingPageFirst) continue;
                const auto End = PendingIndices.begin() + PendingCount;
                if (std::find(PendingIndices.begin(), End, Index) != End) continue;
                if (PendingCount == PendingIndices.size()) {
                    PendingComplete = false;
                    return;
                }
                PendingIndices[PendingCount++] = Index;
            }
            CapturedStructure = Scene.StructureVersion();
            CapturedTransforms = Scene.TransformsVersion();
            CapturedStaticCasters = Scene.StaticCastersVersion();
        }

        bool EditsCapturedThrough(const FScene& Scene) const {
            return CapturedStructure == Scene.StructureVersion() &&
                   CapturedTransforms == Scene.TransformsVersion() &&
                   CapturedStaticCasters == Scene.StaticCastersVersion();
        }
    };

    struct FCameraGeometryStreaming {
        using FCatalogEntry = FSceneStreamingCatalog::FAsset;
        struct FAsset {
            u64 Ticket = 0;
            u32 ResidentPages = 0;
            bool Uploaded = false;
            bool Registered = false;
            bool Retiring = false;
        };

        FCameraGeometryStreaming(ID3D12Device& Device, FUploadQueue& Queue,
                                 FCameraGeometryStreamingConfig Limits)
            : Config(Limits), Reads(std::make_unique<FCookedMeshStream>(Limits.CpuBytes, Limits.ReadRequests)),
              Uploads(Device, Queue, {Limits.StagingBytes, Limits.GeometryBytes}) {}

        FCameraGeometryStreamingConfig Config;
        u32 ImportedInstanceReserve = 0;
        std::unique_ptr<FCookedMeshStream> Reads;
        FCookedMeshGpuUploads Uploads;
        std::vector<FCatalogEntry> Catalog;
        std::map<std::pair<std::filesystem::path, u32>, u64> CatalogIds;
        std::unordered_map<u64, FAsset> Assets;
        std::unordered_map<u64, u64> ResidentPages;
    };

    // Estado CPU persistente que descreve a cena observada pelo renderer.
    struct FRendererSceneState {
        FCamera Camera;
        FScene  Scene;
        FDrawListCache DrawLists;
        EInstancePageResult LastCameraPageResult = EInstancePageResult::Unchanged;
        std::unique_ptr<FCameraGeometryStreaming> GeometryStreaming;

        // O Id sobrevive a mudancas nas listas; o indice e apenas o cache do frame atual.
        FSceneObjectRef Selection;
        // Bounds definidos pelo loader e reutilizados por rebuilds que nao recarregam a cena.
        Vec3 BoundsMin{ 0.0f, 0.0f, 0.0f };
        Vec3 BoundsMax{ 0.0f, 0.0f, 0.0f };

        u64 DraggingRenderableId       = 0;
        u64 TlasTransformsVersion      = 0;
        u64 MeshLightTransformsVersion = 0;

        bool TlasFlagsDirty         = false;
        bool MaterialRTStateDirty   = false;
        // Uma ENTRADA de bake de micro-map mudou (alpha, cutoff, textura de BaseColor, toggle de
        // alpha test). Separado do MaterialRTStateDirty porque o custo e outra ordem de grandeza:
        // aquele sobe uma linha de 64 B, este rebakeia o par e reconstroi BLAS.
        //
        // Marcado no COMMIT da edicao, e nao por tick de slider: arrastar o corte de alpha numa
        // folhagem dispararia um rebake por movimento do mouse. Quem publica isto e o
        // MaterialsBridge quando o controle e solto.
        bool OmmInputsDirty         = false;
        bool MeshLightEmissiveDirty = false;
        bool IndirectLightingDirty  = false;
        bool SceneContentDirty      = false;
    };
}
