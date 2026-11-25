#include "Smile/Scene/CookedMeshStream.h"

#include <algorithm>
#include <utility>

namespace Smile {
    FCookedMeshStream::FCookedMeshStream(u64 ByteBudget, u32 MaxRequests)
        : FCookedMeshStream(ByteBudget, MaxRequests, ReadCookedMesh) {}

    FCookedMeshStream::FCookedMeshStream(u64 ByteBudget, u32 MaxRequests, FReader Reader)
        : ByteBudget_(ByteBudget), MaxRequests_(MaxRequests), Reader_(std::move(Reader)),
          Worker_([this](std::stop_token Stop) { Run(Stop); }) {}

    FCookedMeshTicket FCookedMeshStream::Request(FCookedMeshSource Source, u64 PayloadBytes) {
        using Result = ECookedMeshRequest;
        if (!Source.MeshFile.is_absolute() || !PayloadBytes) return {Result::InvalidSource};
        // Lexical normalization needs no filesystem work on the controlling thread.
        Source.MeshFile = Source.MeshFile.lexically_normal();
        std::lock_guard Lock(Mutex_);
        const auto Existing = std::ranges::find(Jobs_, Source, &FJob::Source);
        if (Existing != Jobs_.end()) {
            if (Existing->Bytes != PayloadBytes) return {Result::InvalidSource};
            if (Existing->State == ECookedMeshRead::Cancelling) return {Result::Cancelling};
            return {Result::Shared, Existing->Ticket};
        }
        if (PayloadBytes > ByteBudget_ - ReservedBytes_) {
            ++ByteRefusals_;
            return {Result::ByteBudget};
        }
        if (Jobs_.size() >= MaxRequests_) return {Result::RequestLimit};

        Jobs_.push_back({std::move(Source), NextTicket_, PayloadBytes});
        ReservedBytes_ += PayloadBytes;
        Wake_.notify_one();
        return {Result::Queued, NextTicket_++};
    }

    void FCookedMeshStream::Discard(u64 Ticket) {
        std::lock_guard Lock(Mutex_);
        const auto Job = std::ranges::find(Jobs_, Ticket, &FJob::Ticket);
        if (Job == Jobs_.end() || Job->State == ECookedMeshRead::Cancelling) return;
        if (Job->State == ECookedMeshRead::Reading) {
            Job->State = ECookedMeshRead::Cancelling;
            return;
        }

        const u64 Bytes = Job->State == ECookedMeshRead::Failed ? 0 : Job->Bytes;
        Jobs_.erase(Job);
        ReservedBytes_ -= Bytes;
    }

    ECookedMeshRead FCookedMeshStream::Status(u64 Ticket) const {
        std::lock_guard Lock(Mutex_);
        const auto Job = std::ranges::find(Jobs_, Ticket, &FJob::Ticket);
        return Job != Jobs_.end() ? Job->State : ECookedMeshRead::Unknown;
    }

    const FCookedMeshPayload* FCookedMeshStream::Ready(u64 Ticket) const {
        std::lock_guard Lock(Mutex_);
        const auto Job = std::ranges::find(Jobs_, Ticket, &FJob::Ticket);
        return Job != Jobs_.end() && Job->Payload ? &*Job->Payload : nullptr;
    }

    FCookedMeshStreamStats FCookedMeshStream::Stats() const {
        std::lock_guard Lock(Mutex_);
        return {ReservedBytes_, ReadsStarted_, ByteRefusals_, static_cast<u32>(Jobs_.size())};
    }

    void FCookedMeshStream::Run(std::stop_token Stop) {
        using State = ECookedMeshRead;
        std::unique_lock Lock(Mutex_);
        while (!Stop.stop_requested()) {
            auto Job = Jobs_.end();
            if (!Wake_.wait(Lock, Stop, [&] {
                    Job = std::ranges::find(Jobs_, State::Queued, &FJob::State);
                    return Job != Jobs_.end();
                }) || Stop.stop_requested()) return;

            // Discard can mark this job but cannot erase it during the read.
            auto& Reading = *Job;
            Reading.State = State::Reading;
            ++ReadsStarted_;
            Lock.unlock();
            std::optional<FCookedMeshPayload> Payload;
            try {
                Payload = Reader_(Reading.Source, Reading.Bytes);
            } catch (...) {
                // An unsuccessful file read or allocation is reported on the ticket.
            }
            Lock.lock();

            if (Job->State == State::Cancelling) {
                Payload.reset();
                ReservedBytes_ -= Job->Bytes;
                Jobs_.erase(Job);
            } else if (Payload) {
                Job->Payload = std::move(Payload);
                Job->State = State::Ready;
            } else {
                Job->State = State::Failed;
                ReservedBytes_ -= Job->Bytes;
            }
        }
    }
}
