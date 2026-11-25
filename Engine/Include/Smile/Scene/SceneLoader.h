#pragma once

#include "Smile/Graphics/Resources/Mesh.h"
#include "Smile/Graphics/Resources/Texture.h"
#include "Smile/Scene/CookedFormat.h"
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace Smile {
    // Dados CPU prontos para o Renderer criar os recursos GPU da cena.
    struct FSceneImportResult {
        std::filesystem::path BasePath;
        std::filesystem::path ScenePath;
        std::filesystem::path SceneDir;

        SSceneHeader SceneHeader{};
        SMeshHeader  MeshHeader{};
        std::vector<SSceneMaterial>   Materials;
        std::vector<SSceneRenderable> Renderables;
        std::vector<SMeshEntry>       MeshEntries;
        std::vector<std::string>      TexturePaths;
        std::vector<FTextureCPUData>  TextureData;
        std::vector<FMesh>            Meshes;

        double ReadMs    = 0.0;
        double DecodeMs  = 0.0;
        double MeshMs    = 0.0;
        double PrepareMs = 0.0;
    };

    using FSceneImportResultPtr = std::shared_ptr<FSceneImportResult>;

    FSceneImportResultPtr LoadCookedSceneData(const std::wstring& ScenePath);

    struct FCookedMeshSource {
        // Use the same absolute catalog path for every page that shares this mesh.
        std::filesystem::path MeshFile;
        u32 MeshIndex = 0;
        bool operator==(const FCookedMeshSource&) const = default;
    };

    struct FCookedMeshPayload {
        SMeshEntry Entry{};
        FMesh Mesh;
    };

    u64 CookedMeshPayloadBytes(const SMeshEntry& Entry);
    // Reads the selected entry and its three ranges from one open file. The
    // catalog reservation must match the payload size before any vectors grow.
    std::optional<FCookedMeshPayload> ReadCookedMesh(const FCookedMeshSource& Source,
                                                   u64 ReservedBytes);
}
