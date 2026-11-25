#pragma once

#include "Smile/Scene/Scene.h"
#include "Smile/Scene/SceneLoader.h"
#include <map>

namespace Smile {
    struct FSceneStreamingCatalog {
        struct FAsset { FCookedMeshSource Source; u64 Bytes; };

        FCameraGeometryStreamingConfig Limits;
        FSceneInstancePages Pages;
        std::vector<FAsset> Assets;
        std::map<std::pair<std::filesystem::path, u32>, u64> AssetIds;
    };

    // A missing sidecar is the ordinary cooked-scene path. A malformed sidecar
    // throws before the renderer replaces the current scene.
    std::shared_ptr<const FSceneStreamingCatalog> LoadSceneStreamingCatalog(
        const std::filesystem::path& SceneBase, const std::filesystem::path& ResidentMesh);
}
