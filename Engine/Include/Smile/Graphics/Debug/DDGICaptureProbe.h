#pragma once
#include "Smile/Core/Types.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <array>
#include <vector>
#include <filesystem>

namespace Smile {
    // Offline observation only: full selected IDs for every warmup frame, volume on Shoot.
    class FDDGICaptureProbe {
    public:
        struct FSources {
            std::array<ID3D12Resource*,4> Volume{}; // irradiance, distance, probe data, ray counts
            std::array<D3D12_RESOURCE_STATES,4> States{};
            ID3D12Resource* Indices=nullptr; ID3D12Resource* Counters=nullptr;
            D3D12_RESOURCE_STATES IndexState{},CounterState{};
            ID3D12Resource* Constants=nullptr;
            u64 ConstantOffset=0; u32 ConstantBytes=0;
            bool Compacted=false,Ordered=false;
        };
        bool Prepare(ID3D12Device* Device,const FSources& Sources,u32 Warmup);
        void Record(ID3D12GraphicsCommandList* CL,const FSources& Sources,
                    u32 SourceFrame,u32 Sample,bool Shoot);
        void MarkSubmitted(u64 Fence) { if(Pending&&Fence) {FenceTicket=Fence;Pending=false;} }
        bool CanRelease(u64 Completed) const {return !Pending&&FenceTicket<=Completed;}
        bool HasResources() const {return Timeline!=nullptr;}
        bool Complete(u32 SourceFrame,u32 Sample) const;
        // Requires the submitted queue fence to have completed; Complete only validates the cohort.
        bool Write(const std::filesystem::path& Path) const;
        void Release(); // caller owns completion/cancellation lifetime
        u32 RecordedFrames() const {return Recorded;}
        bool WasInvalid() const {return Invalid;}
        u32 FrameCount() const {return static_cast<u32>(Stamps.size());}
    private:
        struct FSnapshot {
            ID3D12Resource* Source=nullptr;
            Microsoft::WRL::ComPtr<ID3D12Resource> Readback;
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT Layout{};
            u64 Bytes=0,RowBytes=0,Width=0;u32 Height=0,Format=0,Dimension=0;
        };
        struct FStamp {u32 Frame=0,Sample=0,Compacted=0;};
        std::array<FSnapshot,4> Volume;
        Microsoft::WRL::ComPtr<ID3D12Resource> Timeline;
        ID3D12Resource* IndexSource=nullptr;ID3D12Resource* CounterSource=nullptr;
        ID3D12Resource* ConstantSource=nullptr;
        std::vector<FStamp> Stamps;
        u64 IndexBytes=0,CounterBytes=0,Stride=0,FenceTicket=0;
        u32 CbBytes=0,Recorded=0;
        bool Invalid=false,Shot=false,Pending=false;
    };
}
