#pragma once

#include "Smile/Graphics/Resources/GpuMesh.h"
#include "Smile/Scene/CookedFormat.h"
#include "Smile/Scene/GpuSceneHandle.h"
#include <list>
#include <unordered_map>

namespace Smile {
    class FUploadQueue;
    struct FCookedMeshPayload;

    enum class ECookedMeshUpload : u8 {
        Submitted, AlreadyTracked, CopyBusy, InvalidMesh, StagingBudget, GeometryBudget, AllocationFailed
    };

    struct FCookedMeshGpuBudget {
        u64 StagingBytes;
        u64 GeometryBytes;
    };

    struct FCookedMeshGpuUploadStats {
        u64 StagingBytes = 0;
        u64 GeometryBytes = 0; // includes uploads in flight and retired meshes
        u64 RetiringGeometryBytes = 0;
        u32 TrackedMeshes = 0;
    };

    struct FCookedMeshGpuPayload {
        SMeshEntry Entry{};
        FGpuMesh Mesh;
    };

    // One owner on the render thread. Tickets come from a single source catalog.
    // Destroy only after the copy queue and consumers of the returned mesh have drained.
    class FCookedMeshGpuUploads {
    public:
        FCookedMeshGpuUploads(ID3D12Device& Device, FUploadQueue& Queue, FCookedMeshGpuBudget Budget);
        FCookedMeshGpuUploads(const FCookedMeshGpuUploads&) = delete;
        FCookedMeshGpuUploads& operator=(const FCookedMeshGpuUploads&) = delete;

        // On Submitted the caller can release the CPU payload. On backpressure it
        // keeps the payload and retries on a later frame. No queue drains here.
        ECookedMeshUpload TryQueue(u64 Ticket, const FCookedMeshPayload& Payload);
        void Collect(const FGpuFenceSet& Completed);
        // Borrowed after Collect has observed the copy fence. Discard stops new
        // references, and the passed fences preserve references already submitted.
        const FCookedMeshGpuPayload* Ready(u64 Ticket) const;
        void Discard(u64 Ticket, const FGpuFenceSet& Readers);
        FCookedMeshGpuUploadStats Stats() const { return Stats_; }

    private:
        struct FUpload {
            u64 Ticket = 0;
            u64 CopyFence = UINT64_MAX;
            u64 AllocationBytes = 0;
            FCookedMeshGpuPayload Payload;
            Microsoft::WRL::ComPtr<ID3D12Resource> Staging;
            FGpuFenceSet Readers{};
            bool Retiring = false;
        };

        ID3D12Device& Device_;
        FUploadQueue& Queue_;
        FCookedMeshGpuBudget Budget_;
        FCookedMeshGpuUploadStats Stats_;
        std::list<FUpload> Copying_;
        std::list<FUpload> Resident_;
        std::list<FUpload> Retiring_;
        std::unordered_map<u64, std::list<FUpload>::iterator> ByTicket_;
    };
}
