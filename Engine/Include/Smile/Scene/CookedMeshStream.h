#pragma once

#include "Smile/Scene/SceneLoader.h"
#include <condition_variable>
#include <functional>
#include <list>
#include <mutex>
#include <thread>

namespace Smile {
    struct FCookedMeshStreamTestAccess;

    enum class ECookedMeshRequest : u8 {
        Queued, Shared, Cancelling, ByteBudget, RequestLimit, InvalidSource
    };
    enum class ECookedMeshRead : u8 {
        Unknown, Queued, Reading, Ready, Failed, Cancelling
    };

    struct FCookedMeshTicket {
        ECookedMeshRequest Result;
        u64 Id = 0;
    };

    struct FCookedMeshStreamStats {
        u64 ReservedBytes = 0;
        u64 ReadsStarted = 0;
        u64 ByteRefusals = 0;
        u32 Requests = 0;
    };

    // One worker for range reads. The caller reconciles demand by distinct source:
    // a shared ticket is discarded only when no page still needs it. The byte
    // limit covers decoded CPU payloads, including reads whose results were cancelled.
    // All public calls belong to one controlling thread. Destruction joins the worker.
    class FCookedMeshStream {
    public:
        FCookedMeshStream(u64 ByteBudget, u32 MaxRequests);

        FCookedMeshTicket Request(FCookedMeshSource Source, u64 PayloadBytes);
        void Discard(u64 Ticket);
        ECookedMeshRead Status(u64 Ticket) const;
        // Borrowed until Discard. The payload stays charged while the caller uses it.
        const FCookedMeshPayload* Ready(u64 Ticket) const;
        FCookedMeshStreamStats Stats() const;

    private:
        friend struct FCookedMeshStreamTestAccess;
        using FReader = std::function<std::optional<FCookedMeshPayload>(const FCookedMeshSource&, u64)>;
        FCookedMeshStream(u64 ByteBudget, u32 MaxRequests, FReader Reader);
        void Run(std::stop_token Stop);

        struct FJob {
            FCookedMeshSource Source;
            u64 Ticket;
            u64 Bytes;
            ECookedMeshRead State = ECookedMeshRead::Queued;
            std::optional<FCookedMeshPayload> Payload;
        };

        const u64 ByteBudget_;
        const u32 MaxRequests_;
        FReader Reader_;
        mutable std::mutex Mutex_;
        std::condition_variable_any Wake_;
        std::list<FJob> Jobs_;
        u64 NextTicket_ = 1;
        u64 ReservedBytes_ = 0;
        u64 ReadsStarted_ = 0;
        u64 ByteRefusals_ = 0;
        std::jthread Worker_; // joins before the mutex, reader and jobs are destroyed
    };
}
