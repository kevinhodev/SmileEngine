#include "Smile/Scene/CookedMeshGpuUploads.h"

#include "Smile/Graphics/Backend/D3D12/GpuResources.h"
#include "Smile/Graphics/Backend/D3D12/UploadQueue.h"
#include "Smile/Scene/SceneLoader.h"
#include <d3d12sdklayers.h>
#include <dxgi1_4.h>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

namespace Smile {
    struct FCookedMeshGpuUploadTestAccess {
        static ID3D12CommandQueue& Native(FUploadQueue& Queue) { return *Queue.Queue.Get(); }
    };
}

namespace {
    using namespace Smile;
    using namespace std::chrono_literals;

    void Require(bool Condition, const char* What) {
        if (!Condition) throw std::runtime_error(What);
    }

    void Hr(HRESULT Result, const char* What) {
        Require(SUCCEEDED(Result), What);
    }

    struct FTestQueue : FUploadQueue {
        ~FTestQueue() { Shutdown(); }
    };

    // Hold a real COPY queue while two batches are submitted. The watchdog
    // releases the fence if a regression blocks, so the test reports rather than hangs.
    class FHoldCopyQueue {
    public:
        FHoldCopyQueue(ID3D12Device& Device, FUploadQueue& Queue) : Queue_(Queue) {
            Hr(Device.CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate_)), "create copy gate");
            Watchdog_ = std::jthread([this](std::stop_token Stop) {
                std::unique_lock Lock(Mutex_);
                Wake_.wait_for(Lock, Stop, 5s, [] { return false; });
                Gate_->Signal(1);
            });
            Hr(FCookedMeshGpuUploadTestAccess::Native(Queue_).Wait(Gate_.Get(), 1), "queue copy gate");
        }
        ~FHoldCopyQueue() {
            Watchdog_.request_stop();
            Watchdog_.join();
            Queue_.WaitIdle(); // owns the gate until the submitted copies have completed
        }
        bool StillHeld() const { return Gate_->GetCompletedValue() == 0; }

    private:
        FUploadQueue& Queue_;
        ComPtr<ID3D12Fence> Gate_;
        std::mutex Mutex_;
        std::condition_variable_any Wake_;
        std::jthread Watchdog_;
    };

    FCookedMeshPayload MakeTriangle() {
        FCookedMeshPayload Result;
        auto& Mesh = Result.Mesh;
        Mesh.Vertices = {
            {{0, 0, 0}, {0, 0, 1}, {0, 0}},
            {{1, 0, 0}, {0, 0, 1}, {1, 0}},
            {{0, 1, 0}, {0, 0, 1}, {0, 1}},
        };
        Mesh.Indices = {0, 1, 2};
        BuildRTTriangles(Mesh.Vertices.data(), 3, Mesh.Indices.data(), 3, Mesh.RTTriangles);
        Result.Entry.VertexCount = 3;
        Result.Entry.IndexCount = 3;
        Result.Entry.RTTriangleCount = 1;
        Result.Entry.AABBMax[0] = Result.Entry.AABBMax[1] = 1.0f;
        return Result;
    }

    void VerifyCopiedBytes(ID3D12Device& Device, FUploadQueue& Queue,
                           const FCookedMeshPayload& Input, const FCookedMeshGpuPayload& Output) {
        const FGpuMesh& Mesh = Output.Mesh;
        auto* Buffer = Mesh.VertexResource();
        Require(Buffer && Buffer == Mesh.IndexResource() && Buffer == Mesh.RTTriangleResource(),
                "all three views must share the streamed geometry buffer");
        Require(Mesh.VertexCount() == 3 && Mesh.GetIndexCount() == 3 && Mesh.RTTriangleCount() == 1 &&
                    Mesh.VertexFirstElement() == 0 && Mesh.IndexFirstElement() == 24 &&
                    Mesh.RTTriangleFirstElement() == 4,
                "VB, IB, and RT views must address the independently computed packed offsets");
        Require(Output.Entry.AABBMax[0] == 1.0f, "local bounds must travel with the uploaded mesh");

        const u64 Bytes = Buffer->GetDesc().Width;
        Require(Bytes == 160, "triangle with padded RT payload must occupy 160 bytes");
        auto Readback = GpuResources::CreateReadbackBuffer(&Device, Bytes);
        auto* List = Queue.TryBegin();
        Require(List != nullptr, "readback must get a free copy slot");
        List->CopyBufferRegion(Readback.Get(), 0, Buffer, 0, Bytes);
        Queue.Submit();
        Queue.WaitIdle();

        void* Data = nullptr;
        const D3D12_RANGE Range{0, static_cast<SIZE_T>(Bytes)};
        Hr(Readback->Map(0, &Range, &Data), "map geometry readback");
        const auto* Src = static_cast<const u8*>(Data);
        const bool Matches = std::memcmp(Src, Input.Mesh.Vertices.data(), 96) == 0 &&
                             std::memcmp(Src + 96, Input.Mesh.Indices.data(), 12) == 0 &&
                             std::memcmp(Src + 128, Input.Mesh.RTTriangles.data(), 32) == 0;
        const D3D12_RANGE NoWrites{};
        Readback->Unmap(0, &NoWrites);
        Require(Matches, "actual GPU buffer must contain the original VB, IB, and RT bytes");
    }

    void VerifyUploads(ID3D12Device& Device, FUploadQueue& Queue) {
        using Result = ECookedMeshUpload;
        const auto Input = MakeTriangle();
        const auto Desc = GpuResources::BufferDesc(160);
        const u64 Charge = Device.GetResourceAllocationInfo(0, 1, &Desc).SizeInBytes;
        Require(Charge > Desc.Width && Charge < UINT64_MAX / 2, "fixture must exercise allocation alignment");
        {
            FCookedMeshGpuUploads StagingLimit(Device, Queue, {Charge - 1, Charge});
            FCookedMeshGpuUploads GeometryLimit(Device, Queue, {Charge, Charge - 1});
            Require(StagingLimit.TryQueue(1, Input) == Result::StagingBudget &&
                        GeometryLimit.TryQueue(1, Input) == Result::GeometryBudget,
                    "each budget must reject an allocation that fits only by payload size");
            Require(StagingLimit.Stats().TrackedMeshes == 0 && GeometryLimit.Stats().TrackedMeshes == 0,
                    "refused uploads must never enter either budget");
        }

        FCookedMeshGpuUploads Uploads(Device, Queue, {2 * Charge, 2 * Charge});
        {
            GpuResources::FUploadFailureInjection FailStaging(1);
            Require(Uploads.TryQueue(1, Input) == Result::AllocationFailed &&
                        GpuResources::PendingUploadFailures() == 0 &&
                        Uploads.Stats().TrackedMeshes == 0 && Queue.HasAvailableSlot(),
                    "a staging allocation failure must leave the queue and ticket retryable");
        }

        {
            FHoldCopyQueue Hold(Device, Queue);
            Require(Uploads.TryQueue(1, Input) == Result::Submitted, "first upload must submit");
            Require(Uploads.TryQueue(1, Input) == Result::AlreadyTracked &&
                        Uploads.Stats().StagingBytes == Charge && Uploads.Stats().GeometryBytes == Charge &&
                        !Uploads.Ready(1),
                    "duplicate ticket must use the single existing allocation and await COPY");
            Uploads.Discard(1, {});
            Uploads.Collect({12, 15});
            Require(!Uploads.Ready(1) && Uploads.Stats().RetiringGeometryBytes == Charge &&
                        Uploads.Stats().StagingBytes == Charge && Uploads.Stats().GeometryBytes == Charge,
                    "retiring a copy must retain both resources until COPY completes");
            Require(Uploads.TryQueue(2, Input) == Result::Submitted, "second free COPY slot must submit");
            Require(Uploads.TryQueue(3, Input) == Result::CopyBusy && Queue.TryBegin() == nullptr &&
                        Hold.StillHeld() && Queue.CompletedValue() == 0 &&
                        Uploads.Stats().StagingBytes == 2 * Charge,
                    "a full copy queue must refuse without waiting or allocating");
        }

        Uploads.Collect({});
        const auto* Ready = Uploads.Ready(2);
        Require(!Uploads.Ready(1) && Ready && Uploads.Stats().StagingBytes == 0 &&
                    Uploads.Stats().GeometryBytes == Charge &&
                    Uploads.Stats().RetiringGeometryBytes == 0 && Uploads.Stats().TrackedMeshes == 1,
                "COPY completion must reclaim obsolete data and expose only the surviving upload");
        VerifyCopiedBytes(Device, Queue, Input, *Ready);

        Uploads.Discard(2, {7, 11});
        Uploads.Collect({7, 10});
        Require(!Uploads.Ready(2) && Uploads.Stats().RetiringGeometryBytes == Charge &&
                    Uploads.Stats().GeometryBytes == Charge,
                "an outstanding compute reader must preserve the geometry bytes");
        Uploads.Collect({6, 11});
        Require(Uploads.Stats().GeometryBytes == Charge,
                "an outstanding direct reader must preserve the geometry bytes");
        Uploads.Collect({7, 11});
        Require(Uploads.Stats().RetiringGeometryBytes == 0 && Uploads.Stats().GeometryBytes == 0 &&
                    Uploads.Stats().TrackedMeshes == 0,
                "geometry credit is reusable only after all readers and the copy have completed");
    }

    void CheckDebugMessages(ID3D12Device& Device) {
        ComPtr<ID3D12InfoQueue> Info;
        if (FAILED(Device.QueryInterface(IID_PPV_ARGS(&Info)))) return;
        for (u64 I = 0; I < Info->GetNumStoredMessagesAllowedByRetrievalFilter(); ++I) {
            SIZE_T Bytes = 0;
            Hr(Info->GetMessage(I, nullptr, &Bytes), "size D3D12 debug message");
            std::vector<u8> Storage(Bytes);
            auto* Message = reinterpret_cast<D3D12_MESSAGE*>(Storage.data());
            Hr(Info->GetMessage(I, Message, &Bytes), "read D3D12 debug message");
            if (Message->Severity == D3D12_MESSAGE_SEVERITY_ERROR ||
                Message->Severity == D3D12_MESSAGE_SEVERITY_CORRUPTION)
                throw std::runtime_error(Message->pDescription);
        }
    }
}

int main() try {
    ComPtr<ID3D12Debug> Debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&Debug)))) Debug->EnableDebugLayer();
    ComPtr<IDXGIFactory4> Factory;
    ComPtr<IDXGIAdapter> Adapter;
    ComPtr<ID3D12Device> Device;
    Hr(CreateDXGIFactory1(IID_PPV_ARGS(&Factory)), "create DXGI factory");
    Hr(Factory->EnumWarpAdapter(IID_PPV_ARGS(&Adapter)), "select WARP adapter");
    Hr(D3D12CreateDevice(Adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&Device)), "create WARP device");
    FTestQueue Queue;
    Queue.Initialize(Device.Get());
    VerifyUploads(*Device.Get(), Queue);
    CheckDebugMessages(*Device.Get());
    std::cout << "Cooked mesh COPY uploads, budgets, and retirement passed\n";
    return 0;
} catch (const std::exception& Error) {
    std::cerr << "FAIL: " << Error.what() << '\n';
    return 1;
}
