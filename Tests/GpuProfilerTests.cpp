// Real timestamp placement when the scope budget overflows: a dropped child must
// not write its parent's end query before subsequent GPU work has executed.
#include "Smile/Graphics/Debug/GpuProfiler.h"
#include "Smile/Graphics/Backend/D3D12/GpuResources.h"
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <iostream>
#include <stdexcept>
#include <vector>
#include <cstring>
using namespace Smile;
namespace wrl=Microsoft::WRL;
namespace Smile {
    struct FGpuProfilerTestAccess {
        static u64 EndTick(const FGpuProfiler& P,u32 Scope) {
            return P.ReadbackMapped[static_cast<size_t>(P.FrameSlot_)*P.QueriesPerFrame+P.CurrentScopes.at(Scope).EndQuery];
        }
    };
}
static void Hr(HRESULT H){if(FAILED(H))throw std::runtime_error("profiler WARP device/queue operation failed");}
static void Require(bool B,const char* M){if(!B)throw std::runtime_error(M);}
int main() try {
    wrl::ComPtr<ID3D12Debug> Debug;Hr(D3D12GetDebugInterface(IID_PPV_ARGS(&Debug)));Debug->EnableDebugLayer();
    wrl::ComPtr<IDXGIFactory4> Factory;Hr(CreateDXGIFactory1(IID_PPV_ARGS(&Factory)));
    wrl::ComPtr<IDXGIAdapter> Warp;Hr(Factory->EnumWarpAdapter(IID_PPV_ARGS(&Warp)));
    wrl::ComPtr<ID3D12Device> Device;Hr(D3D12CreateDevice(Warp.Get(),D3D_FEATURE_LEVEL_11_0,IID_PPV_ARGS(&Device)));
    wrl::ComPtr<ID3D12InfoQueue> Info;Hr(Device.As(&Info));
    wrl::ComPtr<ID3D12CommandQueue> Queue;D3D12_COMMAND_QUEUE_DESC Q{};Hr(Device->CreateCommandQueue(&Q,IID_PPV_ARGS(&Queue)));
    wrl::ComPtr<ID3D12CommandAllocator> Alloc;Hr(Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&Alloc)));
    wrl::ComPtr<ID3D12GraphicsCommandList> List;Hr(Device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,Alloc.Get(),nullptr,IID_PPV_ARGS(&List)));
    wrl::ComPtr<ID3D12Fence> Fence;Hr(Device->CreateFence(0,D3D12_FENCE_FLAG_NONE,IID_PPV_ARGS(&Fence)));
    auto Submit=[&](u64 Ticket){
        Hr(List->Close());ID3D12CommandList* Lists[]{List.Get()};Queue->ExecuteCommandLists(1,Lists);Hr(Queue->Signal(Fence.Get(),Ticket));
        if(Fence->GetCompletedValue()<Ticket){HANDLE E=CreateEventW(nullptr,FALSE,FALSE,nullptr);Require(E!=nullptr,"fence event failed");
            Hr(Fence->SetEventOnCompletion(Ticket,E));WaitForSingleObject(E,INFINITE);CloseHandle(E);}
    };
    FGpuProfiler P;P.Initialize(Device.Get(),Queue.Get(),2);Require(P.IsInitialized(),"timestamps unavailable on WARP");
    constexpr u64 Bytes=4*1024*1024;
    auto Upload=GpuResources::CreateUploadBuffer(Device.Get(),Bytes,1,false);std::memset(Upload.Mapped,0x5a,static_cast<size_t>(Bytes));
    auto Copy=GpuResources::CreateBuffer(Device.Get(),Bytes,D3D12_RESOURCE_FLAG_NONE,D3D12_RESOURCE_STATE_COMMON,EVramCategory::Misc);
    wrl::ComPtr<ID3D12QueryHeap> Markers;D3D12_QUERY_HEAP_DESC Desc{};Desc.Type=D3D12_QUERY_HEAP_TYPE_TIMESTAMP;Desc.Count=2;
    Hr(Device->CreateQueryHeap(&Desc,IID_PPV_ARGS(&Markers)));auto Readback=GpuResources::CreateReadbackBuffer(Device.Get(),2*sizeof(u64));
    P.BeginFrame(0,41);P.Begin(List.Get(),"parent");
    for(u32 I=1;I<FGpuProfiler::kMaxScopes;++I){P.Begin(List.Get(),"filler");P.End(List.Get());}
    P.Begin(List.Get(),"dropped child");P.Begin(List.Get(),"dropped grandchild");
    P.End(List.Get());P.End(List.Get());
    List->EndQuery(Markers.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0);
    List->CopyBufferRegion(Copy.Get(),0,Upload.Get(),0,Bytes);
    List->EndQuery(Markers.Get(),D3D12_QUERY_TYPE_TIMESTAMP,1);
    P.End(List.Get());P.Resolve(List.Get());
    List->ResolveQueryData(Markers.Get(),D3D12_QUERY_TYPE_TIMESTAMP,0,2,Readback.Get(),0);Submit(1);
    u64* T=nullptr;D3D12_RANGE Range{0,2*sizeof(u64)};Hr(Readback->Map(0,&Range,reinterpret_cast<void**>(&T)));
    Require(T[1]>T[0],"GPU copy markers must span measurable work");
    Require(FGpuProfilerTestAccess::EndTick(P,0)>=T[1],"dropped scope ended the parent before GPU work completed");
    D3D12_RANGE Empty{};Readback->Unmap(0,&Empty);
    // Reading that fenced slot preserves the original global frame, excludes dropped names,
    // and starts a new, balanced stack. Exercise RAII on the following frame as well.
    Hr(Alloc->Reset());Hr(List->Reset(Alloc.Get(),nullptr));P.BeginFrame(0,42);
    Require(P.ResultsFrameIndex()==41&&P.Results().size()==FGpuProfiler::kMaxScopes,"overflow changed recorded scope count or frame provenance");
    Require(P.Results()[0].Depth==0&&P.Results()[1].Depth==1,"overflow changed recorded hierarchy");
    {FGpuScope S(P,List.Get(),"next frame");}P.Resolve(List.Get());Submit(2);
    P.BeginFrame(0,43);Require(P.ResultsFrameIndex()==42&&P.Results().size()==1&&P.Results()[0].Depth==0,"overflow leaked into the next frame");
    Require(!P.PipelineStatistics(), "disabled pipeline statistics appeared in the timestamp results");

    P.EnablePipelineStatistics(Device.Get(), "counted");
    Hr(Alloc->Reset());
    Hr(List->Reset(Alloc.Get(), nullptr));
    P.BeginFrame(1, 44);
    // A recorded empty scope publishes zero primitives. A frame with no such scope
    // publishes no result. Keep the two in different slots to exercise fence provenance.
    { FGpuScope Scope(P, List.Get(), "counted"); }
    P.Resolve(List.Get());
    Submit(3);
    Hr(Alloc->Reset());
    Hr(List->Reset(Alloc.Get(), nullptr));
    P.BeginFrame(0, 45);
    { FGpuScope Scope(P, List.Get(), "unrelated"); }
    P.Resolve(List.Get());
    Submit(4);
    P.BeginFrame(1, 46);
    Require(P.ResultsFrameIndex() == 44 && P.PipelineStatistics() &&
            P.PipelineStatistics()->IAPrimitives == 0, "recorded pipeline scope did not publish its zero count");
    P.BeginFrame(0, 47);
    Require(P.ResultsFrameIndex() == 45 && !P.PipelineStatistics(), "pipeline counters leaked into an unmeasured frame");

    for(UINT64 I=0;I<Info->GetNumStoredMessages();++I){
        SIZE_T N=0;Hr(Info->GetMessage(I,nullptr,&N));std::vector<u8> B(N);auto* M=reinterpret_cast<D3D12_MESSAGE*>(B.data());Hr(Info->GetMessage(I,M,&N));
        if(M->Severity<=D3D12_MESSAGE_SEVERITY_ERROR)throw std::runtime_error(M->pDescription);
    }
    std::cout<<"PASS: dropped profiler children preserve parent GPU end timestamp and next frame\n";return 0;
} catch(const std::exception& E){std::cerr<<"FAIL: "<<E.what()<<'\n';return 1;}
