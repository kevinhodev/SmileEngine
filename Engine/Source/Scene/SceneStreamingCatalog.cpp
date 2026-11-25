#include "Smile/Scene/SceneStreamingCatalog.h"

#include <charconv>
#include <fstream>
#include <iomanip>
#include <locale>
#include <sstream>
#include <stdexcept>

namespace Smile {
    namespace fs = std::filesystem;

    namespace {
        template<class T>
        bool ReadUnsigned(std::istream& In, T& Value) {
            std::string Token;
            if (!(In >> Token)) return false;
            const auto End = Token.data() + Token.size();
            const auto [Next, Error] = std::from_chars(Token.data(), End, Value);
            return Error == std::errc{} && Next == End;
        }

        bool EndOfRecord(std::istream& In) {
            In >> std::ws;
            return In.eof();
        }

        bool ReadVec3(std::istream& In, Vec3& V) {
            return static_cast<bool>(In >> V.X >> V.Y >> V.Z);
        }
    }

    std::shared_ptr<const FSceneStreamingCatalog> LoadSceneStreamingCatalog(
        const fs::path& SceneBase, const fs::path& ResidentMesh) {
        fs::path Path = SceneBase;
        Path += L".stream";
        if (!fs::exists(Path)) return {};
        std::ifstream File(Path);
        u64 Line = 0;
        auto Fail = [&](const char* Why) {
            throw std::runtime_error(Path.string() + ":" + std::to_string(Line) + " " + Why);
        };
        if (!File) Fail("cannot open streaming catalog");

        auto Catalog = std::make_shared<FSceneStreamingCatalog>();
        auto& Limits = Catalog->Limits;
        FInstancePageBudget Budget;
        FInstancePageCameraPolicy Camera;
        u32 HeaderLines = 0;
        u64 Page = 0, Asset = 0;
        std::vector<FTransform> Instances;
        std::map<fs::path, fs::path> ResolvedPaths;
        auto PublishPage = [&] {
            if (!Catalog->Pages.RegisterStreamedSpatial(Page, Asset, std::move(Instances)))
                Fail("duplicate page, missing instances, or transforms outside one cell");
            Instances.clear();
        };

        for (std::string Record; std::getline(File, Record);) {
            ++Line;
            std::istringstream In(Record);
            In.imbue(std::locale::classic());
            std::string Kind;
            if (!(In >> Kind) || Kind.starts_with('#')) continue;

            if (HeaderLines == 0) {
                u32 Version = 0;
                if (Kind != "smile-stream" || !ReadUnsigned(In, Version) || Version != 1 ||
                    !EndOfRecord(In)) Fail("expected smile-stream 1");
                ++HeaderLines;
                continue;
            }
            if (HeaderLines == 1) {
                if (Kind != "limits" || !ReadUnsigned(In, Limits.MeshSlots) || !Limits.MeshSlots ||
                    !ReadUnsigned(In, Limits.ReadRequests) || !Limits.ReadRequests ||
                    !ReadUnsigned(In, Limits.CpuBytes) || !Limits.CpuBytes ||
                    !ReadUnsigned(In, Limits.StagingBytes) || !Limits.StagingBytes ||
                    !ReadUnsigned(In, Limits.GeometryBytes) || !Limits.GeometryBytes ||
                    !ReadUnsigned(In, Limits.BlasBytes) || !Limits.BlasBytes ||
                    !EndOfRecord(In)) Fail("invalid resource limits");
                ++HeaderLines;
                continue;
            }
            if (HeaderLines == 2) {
                Camera.Enabled = Camera.AutomaticPublication = true;
                if (Kind != "camera" || !(In >> Camera.CellSize) ||
                    !ReadUnsigned(In, Camera.LoadRadius) || !ReadUnsigned(In, Camera.KeepRadius) ||
                    !ReadUnsigned(In, Budget.Pages) || !Budget.Pages ||
                    !ReadUnsigned(In, Budget.Instances) || !Budget.Instances ||
                    !EndOfRecord(In) || !Catalog->Pages.SetCameraPolicy(Camera) ||
                    !Catalog->Pages.SetBudget(Budget)) Fail("invalid camera policy or page limits");
                ++HeaderLines;
                continue;
            }
            if (Kind == "page") {
                if (Page) PublishPage();
                std::string Name;
                u32 Mesh = 0;
                if (!ReadUnsigned(In, Page) || !Page || (In >> std::ws).peek() != '"' ||
                    !(In >> std::quoted(Name)) || !ReadUnsigned(In, Mesh) ||
                    !EndOfRecord(In)) Fail("expected page id, quoted relative .smesh path, and mesh index");
                const fs::path Relative = fs::u8path(Name);
                if (Relative.has_root_path() || Relative.extension() != L".smesh")
                    Fail("page mesh path must be relative and end in .smesh");
                const auto [Resolved, NewPath] = ResolvedPaths.try_emplace(Relative.lexically_normal());
                if (NewPath) {
                    std::error_code Error;
                    Resolved->second = fs::canonical(Path.parent_path() / Relative, Error);
                    if (Error) Fail("could not resolve page mesh path");
                    if (fs::equivalent(Resolved->second, ResidentMesh, Error))
                        Fail("page mesh must be separate from the resident .smesh");
                    if (Error) Fail("could not compare page mesh and resident mesh paths");
                }
                const auto& MeshPath = Resolved->second;
                const auto [It, New] = Catalog->AssetIds.try_emplace(
                    std::make_pair(MeshPath, Mesh), Catalog->Assets.size() + 1);
                if (New) {
                    const FCookedMeshSource Source{MeshPath, Mesh};
                    const auto Bytes = ReadCookedMeshPayloadBytes(Source);
                    if (!Bytes || *Bytes > Limits.CpuBytes)
                        Fail("invalid mesh header, index, or CPU byte limit");
                    Catalog->Assets.push_back({Source, *Bytes});
                }
                Asset = It->second;
            } else if (Kind == "instance") {
                FTransform T;
                if (!Page || Instances.size() >= Budget.Instances || !ReadVec3(In, T.Position) ||
                    !ReadVec3(In, T.RotationEuler) || !ReadVec3(In, T.Scale) || !EndOfRecord(In) ||
                    T.Scale.X == 0 || T.Scale.Y == 0 || T.Scale.Z == 0)
                    Fail("invalid instance transform or page instance limit");
                Instances.push_back(T);
            } else {
                Fail("expected page or instance record");
            }
        }
        if (!File.eof()) Fail("could not read streaming catalog");
        if (!Page) Fail("catalog needs at least one page");
        PublishPage();
        return Catalog;
    }
}
