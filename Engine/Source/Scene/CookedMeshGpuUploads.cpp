#include "Smile/Scene/CookedMeshGpuUploads.h"

#include "Smile/Graphics/Backend/D3D12/GpuResources.h"
#include "Smile/Graphics/Backend/D3D12/UploadQueue.h"
#include "Smile/Scene/SceneLoader.h"
#include <cstring>
#include <utility>

namespace Smile {
    FCookedMeshGpuUploads::FCookedMeshGpuUploads(ID3D12Device& Device, FUploadQueue& Queue,
                                                 FCookedMeshGpuBudget Budget)
        : Device_(Device), Queue_(Queue), Budget_(Budget) {}

    ECookedMeshUpload FCookedMeshGpuUploads::TryQueue(u64 Ticket, const FCookedMeshPayload& Payload) {
        using Result = ECookedMeshUpload;
        if (!Ticket) return Result::InvalidMesh;
        if (ByTicket_.contains(Ticket)) return Result::AlreadyTracked;
        if (!Queue_.HasAvailableSlot()) return Result::CopyBusy;

        const auto& Mesh = Payload.Mesh;
        const auto& Entry = Payload.Entry;
        if (Mesh.Vertices.size() != Entry.VertexCount || Mesh.Indices.size() != Entry.IndexCount ||
            Mesh.RTTriangles.size() != Entry.RTTriangleCount || !Entry.VertexCount ||
            !Entry.IndexCount || Entry.IndexCount % 3u || Entry.RTTriangleCount != Entry.IndexCount / 3u)
            return Result::InvalidMesh;

        // The same [VB][IB][RTTri] packing as the scene pool. Keep the entire
        // resource inside the UINT byte-size limit of the indirect pool views.
        const u64 VB = static_cast<u64>(Entry.VertexCount) * sizeof(Vertex);
        const u64 IB = static_cast<u64>(Entry.IndexCount) * sizeof(u32);
        const u64 AfterIndices = VB + IB;
        constexpr u64 RTStride = sizeof(FRTTriangle);
        const u64 RT = ((AfterIndices + RTStride - 1) / RTStride) * RTStride;
        const u64 RTTriangleBytes = static_cast<u64>(Entry.RTTriangleCount) * RTStride;
        const u64 End = RT + RTTriangleBytes;
        if (End > UINT32_MAX) return Result::InvalidMesh;

        const auto Desc = GpuResources::BufferDesc(End);
        const u64 AllocationBytes = Device_.GetResourceAllocationInfo(0, 1, &Desc).SizeInBytes;
        if (AllocationBytes == UINT64_MAX || AllocationBytes < End) return Result::InvalidMesh;
        if (AllocationBytes > Budget_.StagingBytes - Stats_.StagingBytes) return Result::StagingBudget;
        if (AllocationBytes > Budget_.GeometryBytes - Stats_.GeometryBytes) return Result::GeometryBudget;

        // All fallible allocations precede opening the copy list. No staging ring
        // chunk is allocated behind the budget for these streamed buffers.
        auto Staging = GpuResources::TryCreateUploadBuffer(&Device_, End, 1, false);
        if (!Staging) return Result::AllocationFailed;
        Microsoft::WRL::ComPtr<ID3D12Resource> Geometry;
        if (FAILED(GpuResources::TryCreateBuffer(&Device_, Geometry, End, D3D12_RESOURCE_FLAG_NONE,
                  D3D12_RESOURCE_STATE_COMMON, EVramCategory::Geometry, "Streamed mesh geometry")))
            return Result::AllocationFailed;
        std::memcpy(Staging.Mapped, Mesh.Vertices.data(), VB);
        std::memcpy(Staging.Mapped + VB, Mesh.Indices.data(), IB);
        std::memset(Staging.Mapped + AfterIndices, 0, RT - AfterIndices);
        std::memcpy(Staging.Mapped + RT, Mesh.RTTriangles.data(), RTTriangleBytes);

        std::list<FUpload> Prepared;
        auto& Upload = Prepared.emplace_back();
        Upload.Ticket = Ticket;
        Upload.AllocationBytes = AllocationBytes;
        Upload.Payload.Entry = Entry;
        Upload.Payload.Mesh.InitFromPool(Geometry, 0, VB, RT, Entry.VertexCount,
                                         Entry.IndexCount, Entry.RTTriangleCount);
        Upload.Staging = std::move(Staging.Resource);
        const auto Registration = ByTicket_.emplace(Ticket, Prepared.begin()).first;
        ID3D12GraphicsCommandList* List;
        try {
            List = Queue_.TryBegin();
        } catch (...) {
            ByTicket_.erase(Registration);
            throw;
        }
        if (!List) {
            ByTicket_.erase(Registration);
            return Result::CopyBusy;
        }
        Copying_.splice(Copying_.end(), Prepared);

        Stats_.StagingBytes += AllocationBytes;
        Stats_.GeometryBytes += AllocationBytes;
        ++Stats_.TrackedMeshes;
        List->CopyBufferRegion(Geometry.Get(), 0, Upload.Staging.Get(), 0, End);
        // The entry owns both resources before submission. If the queue cannot
        // signal completion, the sentinel leaves them charged until teardown.
        Upload.CopyFence = Queue_.Submit();
        return Result::Submitted;
    }

    void FCookedMeshGpuUploads::Collect(const FGpuFenceSet& Completed) {
        const u64 CopyDone = Queue_.CompletedValue();
        if (CopyDone == UINT64_MAX) return; // device removal is not a completed copy
        // Copies are submitted in fence order. Neither loop visits resident meshes.
        while (!Copying_.empty() && Copying_.front().CopyFence <= CopyDone) {
            auto& Upload = Copying_.front();
            Upload.Staging.Reset();
            Stats_.StagingBytes -= Upload.AllocationBytes;
            auto& Destination = Upload.Retiring ? Retiring_ : Resident_;
            Destination.splice(Destination.end(), Copying_, Copying_.begin());
        }
        for (auto It = Retiring_.begin(); It != Retiring_.end();) {
            if (!Completed.Covers(It->Readers)) {
                ++It;
                continue;
            }
            const u64 Bytes = It->AllocationBytes;
            ByTicket_.erase(It->Ticket);
            It = Retiring_.erase(It);
            Stats_.GeometryBytes -= Bytes;
            Stats_.RetiringGeometryBytes -= Bytes;
            --Stats_.TrackedMeshes;
        }
    }

    const FCookedMeshGpuPayload* FCookedMeshGpuUploads::Ready(u64 Ticket) const {
        const auto Found = ByTicket_.find(Ticket);
        if (Found == ByTicket_.end()) return nullptr;
        const auto& Upload = *Found->second;
        return !Upload.Staging && !Upload.Retiring ? &Upload.Payload : nullptr;
    }

    void FCookedMeshGpuUploads::Discard(u64 Ticket, const FGpuFenceSet& Readers) {
        const auto Found = ByTicket_.find(Ticket);
        if (Found == ByTicket_.end()) return;
        const auto It = Found->second;
        if (It->Retiring) return;
        It->Retiring = true;
        It->Readers = Readers;
        Stats_.RetiringGeometryBytes += It->AllocationBytes;
        if (!It->Staging) Retiring_.splice(Retiring_.end(), Resident_, It);
    }
}
