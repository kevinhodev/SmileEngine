#include "Smile/Scene/CookedMeshStream.h"

#include <array>
#include <chrono>
#include <cstring>
#include <fstream>
#include <iostream>
#include <semaphore>
#include <stdexcept>
#include <thread>

namespace Smile {
    struct FCookedMeshStreamTestAccess {
        static FCookedMeshStream Make(u64 Bytes, u32 Jobs, auto Reader) {
            return FCookedMeshStream(Bytes, Jobs, std::move(Reader));
        }
    };
}

namespace {
    using namespace Smile;
    using namespace std::chrono_literals;
    namespace fs = std::filesystem;

    void Require(bool Condition, const char* Message) {
        if (!Condition) throw std::runtime_error(Message);
    }

    void WaitFor(auto Predicate, const char* Message) {
        const auto Deadline = std::chrono::steady_clock::now() + 5s;
        while (!Predicate()) {
            Require(std::chrono::steady_clock::now() < Deadline, Message);
            std::this_thread::sleep_for(1ms);
        }
    }

    struct FSceneFiles {
        fs::path Directory;
        fs::path Scene;
        fs::path Mesh;
        std::array<SMeshEntry, 2> Entries{};
        std::vector<u8> Blob;

        FSceneFiles() {
            const auto Timestamp = std::chrono::steady_clock::now().time_since_epoch().count();
            Directory = fs::temp_directory_path() / ("smile-mesh-stream-" + std::to_string(Timestamp));
            Require(fs::create_directory(Directory), "could not create the fixture directory");
            Scene = Directory / "mesh.sscene";
            Mesh = Directory / "mesh.smesh";

            const SSceneHeader SceneHeader{kSSceneMagic, kCookedVersion, 0, 0};
            {
                std::ofstream Out(Scene, std::ios::binary);
                Require(static_cast<bool>(Out.write(reinterpret_cast<const char*>(&SceneHeader),
                                                   sizeof(SceneHeader))), "could not write .sscene");
            }
            const std::array<FMesh, 2> Meshes{FMesh::CreateCube(), FMesh::CreatePlane()};
            auto Append = [&](const auto& Rows) {
                const u64 Start = Blob.size();
                const auto* Bytes = reinterpret_cast<const u8*>(Rows.data());
                Blob.insert(Blob.end(), Bytes, Bytes + Rows.size() * sizeof(Rows.front()));
                return Start;
            };
            for (u32 I = 0; I < Meshes.size(); ++I) {
                const auto& Object = Meshes[I];
                auto& Entry = Entries[I];
                Entry.VertexCount = static_cast<u32>(Object.Vertices.size());
                Entry.IndexCount = static_cast<u32>(Object.Indices.size());
                Entry.AABBMin[0] = Entry.AABBMin[1] = Entry.AABBMin[2] = -1.0f;
                Entry.AABBMax[0] = Entry.AABBMax[1] = Entry.AABBMax[2] = 1.0f;
                Entry.VertexOffset = Append(Object.Vertices);
                Entry.IndexOffset = Append(Object.Indices);
                std::vector<FRTTriangle> Scratch;
                const auto& RT = ResolveRTTriangles(Object, Scratch);
                Entry.RTTriangleCount = static_cast<u32>(RT.size());
                Entry.RTTriangleOffset = Append(RT);
            }
            WriteMesh();
        }

        ~FSceneFiles() {
            std::error_code Ignored;
            fs::remove(Mesh, Ignored);
            fs::remove(Scene, Ignored);
            fs::remove(Directory, Ignored);
        }

        void WriteMesh(u32 Version = kCookedVersion) const {
            const SMeshHeader Header{kSMeshMagic, Version, static_cast<u32>(Entries.size()), 0};
            std::ofstream Out(Mesh, std::ios::binary | std::ios::trunc);
            Out.write(reinterpret_cast<const char*>(&Header), sizeof(Header));
            Out.write(reinterpret_cast<const char*>(Entries.data()), sizeof(Entries));
            Out.write(reinterpret_cast<const char*>(Blob.data()), Blob.size());
            Require(static_cast<bool>(Out), "could not write .smesh");
        }

        FCookedMeshSource Source(u32 Index) const { return {Mesh, Index}; }
    };

    bool SameMesh(const FMesh& A, const FMesh& B) {
        auto SameBytes = [](const auto& X, const auto& Y) {
            return X.size() == Y.size() && std::memcmp(X.data(), Y.data(), X.size() * sizeof(X.front())) == 0;
        };
        return SameBytes(A.Vertices, B.Vertices) && SameBytes(A.Indices, B.Indices) &&
               SameBytes(A.RTTriangles, B.RTTriangles);
    }

    void VerifyRangeRead(FSceneFiles& Files) {
        const auto Full = LoadCookedSceneData(Files.Scene.wstring());
        Require(Full && Full->Meshes.size() == 2, "the full loader must accept both fixture meshes");
        for (u32 I = 0; I < Full->Meshes.size(); ++I) {
            const auto Bytes = CookedMeshPayloadBytes(Files.Entries[I]);
            const auto Selected = ReadCookedMesh(Files.Source(I), Bytes);
            Require(Selected && SameMesh(Selected->Mesh, Full->Meshes[I]),
                    "range read must match the full loader for VB, IB, and RT triangles");
        }

        const auto Source = Files.Source(1);
        const auto Bytes = CookedMeshPayloadBytes(Files.Entries[1]);
        Require(!ReadCookedMesh(Source, Bytes - 1) && !ReadCookedMesh(Source, Bytes + 1),
                "a changed payload size must be refused");
        Require(!ReadCookedMesh(Files.Source(2), Bytes), "invalid catalog index was accepted");
        Files.WriteMesh(kCookedVersion - 1);
        Require(!ReadCookedMesh(Source, Bytes), "invalid cooked version was accepted");
        Files.WriteMesh();
        fs::resize_file(Files.Mesh, fs::file_size(Files.Mesh) - 1);
        Require(!ReadCookedMesh(Source, Bytes), "truncated RT triangle range was accepted");

        const auto SavedOffset = Files.Entries[1].VertexOffset;
        Files.Entries[1].VertexOffset = ~u64{0};
        Files.WriteMesh();
        Require(!ReadCookedMesh(Source, Bytes), "wrapped vertex offset was accepted");
        Files.Entries[1].VertexOffset = SavedOffset;

        const u64 Offset = Files.Entries[1].IndexOffset;
        std::array<u8, sizeof(u32)> SavedIndex{};
        std::memcpy(SavedIndex.data(), Files.Blob.data() + Offset, SavedIndex.size());
        const u32 Invalid = Files.Entries[1].VertexCount;
        std::memcpy(Files.Blob.data() + Offset, &Invalid, sizeof(Invalid));
        Files.WriteMesh();
        Require(!ReadCookedMesh(Source, Bytes), "out-of-range vertex index was accepted");
        std::memcpy(Files.Blob.data() + Offset, SavedIndex.data(), SavedIndex.size());
        Files.WriteMesh();
    }

    void VerifyWorker(FSceneFiles& Files) {
        using Request = ECookedMeshRequest;
        using Read = ECookedMeshRead;
        const u64 Bytes = CookedMeshPayloadBytes(Files.Entries[1]);
        FCookedMeshStream Stream(Bytes, 2);
        Require(Stream.Request({L"relative.smesh", 1}, Bytes).Result == Request::InvalidSource,
                "a worker request must use an absolute catalog path");
        const auto Ticket = Stream.Request(Files.Source(1), Bytes);
        Require(Ticket.Result == Request::Queued, "valid disk read was refused");
        const auto Shared = Stream.Request({Files.Directory / "." / Files.Mesh.filename(), 1}, Bytes);
        Require(Shared.Result == Request::Shared && Shared.Id == Ticket.Id &&
                    Stream.Stats().ReservedBytes == Bytes,
                "two pages must share one read and one reservation");
        WaitFor([&] { return Stream.Status(Ticket.Id) == Read::Ready; }, "async read never became ready");
        const auto Reference = ReadCookedMesh(Files.Source(1), Bytes);
        const auto* Payload = Stream.Ready(Ticket.Id);
        Require(Payload && Reference && SameMesh(Payload->Mesh, Reference->Mesh) &&
                    Stream.Stats().ReadsStarted == 1,
                "worker must return the bytes read from the selected disk entry");
        Require(Stream.Request(Files.Source(0), 1).Result == Request::ByteBudget,
                "a ready payload must still occupy its reservation");
        Stream.Discard(Ticket.Id);
        Require(Stream.Ready(Ticket.Id) == nullptr && Stream.Stats().ReservedBytes == 0,
                "discard must release ready payload and credit together");

        const auto Missing = Stream.Request(Files.Source(2), Bytes);
        WaitFor([&] { return Stream.Status(Missing.Id) == Read::Failed; }, "bad read was not reported");
        Require(Stream.Stats().ReservedBytes == 0, "failed read must release its byte credit");
        Stream.Discard(Missing.Id);
        Require(Stream.Stats().Requests == 0, "acknowledging a failed ticket must release its request slot");
    }

    void VerifyTeleport(FSceneFiles& Files) {
        using Request = ECookedMeshRequest;
        using Read = ECookedMeshRead;
        const u64 BytesA = CookedMeshPayloadBytes(Files.Entries[0]);
        const u64 BytesB = CookedMeshPayloadBytes(Files.Entries[1]);
        std::binary_semaphore Started(0);
        std::binary_semaphore AllowRead(0);
        auto Stream = FCookedMeshStreamTestAccess::Make(BytesA + BytesB - 1, 2,
            [&](const FCookedMeshSource& Source, u64 Bytes) -> std::optional<FCookedMeshPayload> {
                if (Source.MeshIndex == 0) {
                    Started.release();
                    if (!AllowRead.try_acquire_for(5s)) return std::nullopt;
                }
                return ReadCookedMesh(Source, Bytes);
            });
        const auto Old = Stream.Request(Files.Source(0), BytesA);
        Require(Old.Result == Request::Queued && Started.try_acquire_for(5s),
                "the old cell's worker must be in flight for the negative control");
        const auto Queued = Stream.Request(Files.Source(2), 1);
        Require(Queued.Result == Request::Queued && Stream.Status(Queued.Id) == Read::Queued &&
                    Stream.Request(Files.Source(3), 1).Result == Request::RequestLimit,
                "a blocked reader must keep the pending queue bounded");
        Stream.Discard(Queued.Id);
        Require(Stream.Status(Queued.Id) == Read::Unknown && Stream.Stats().ReservedBytes == BytesA,
                "cancelled pending read must free credit without reaching the worker");

        Stream.Discard(Old.Id);
        Require(Stream.Status(Old.Id) == Read::Cancelling &&
                    Stream.Ready(Old.Id) == nullptr && Stream.Stats().ReservedBytes == BytesA,
                "cancelled read must retain bytes while its worker is still in flight");
        Require(Stream.Request(Files.Source(0), BytesA).Result == Request::Cancelling,
                "a source being cancelled must not hand out its obsolete ticket");
        Require(Stream.Request(Files.Source(1), BytesB).Result == Request::ByteBudget,
                "teleport must preserve backpressure until the old read returns");

        AllowRead.release();
        WaitFor([&] { return Stream.Status(Old.Id) == Read::Unknown; },
                "the cancelled read did not leave the queue");
        Require(Stream.Ready(Old.Id) == nullptr && Stream.Stats().ReservedBytes == 0 &&
                    Stream.Stats().ReadsStarted == 1,
                "a late result must disappear without becoming ready or leaking its credit");
        const auto Next = Stream.Request(Files.Source(1), BytesB);
        Require(Next.Result == Request::Queued && Next.Id != Old.Id,
                "destination must get a new ticket after the budget is returned");
        WaitFor([&] { return Stream.Status(Next.Id) == Read::Ready; }, "destination read never became ready");
        Require(Stream.Ready(Next.Id) && !Stream.Ready(Old.Id) &&
                    Stream.Stats().ReadsStarted == 2 && Stream.Stats().ByteRefusals == 1,
                "the worker must expose only the current demand after a delayed teleport");
    }
}

int main() try {
    FSceneFiles Files;
    VerifyRangeRead(Files);
    VerifyWorker(Files);
    VerifyTeleport(Files);
    std::cout << "Cooked mesh range reads, byte budget and cancellation passed\n";
    return 0;
} catch (const std::exception& Error) {
    std::cerr << "FAIL: " << Error.what() << '\n';
    return 1;
}
