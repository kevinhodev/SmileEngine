// Opt-in HARDWARE integration. A private, unsaved synthetic scene exercises the real renderer
// between submissions. WARP tests cover shader math; this covers lifecycle/wiring with history
// active. Includes exact CSM depth parity (not final-color parity), and never edits scene assets.
#include "Smile/Graphics/Renderer/Renderer.h"
#include "Smile/Graphics/Renderer/RendererSceneState.h"
#include "Smile/Graphics/Renderer/RendererCaptureState.h"
#include "Smile/Graphics/Renderer/FrameContext.h"
#include "Smile/Graphics/Renderer/RenderSettings.h"
#include "Smile/Graphics/Backend/RenderBackend.h"
#include "Smile/Graphics/Backend/D3D12/GpuResources.h"
#include "Smile/Graphics/Backend/D3D12/ComputePipeline.h"
#include "Smile/Scene/CookedMeshGpuUploads.h"
#include "Smile/Scene/SceneLoader.h"
#include "Smile/Graphics/Resources/Mesh.h"
#include "Smile/Graphics/Resources/Texture.h"
#include "Smile/Graphics/RayTracing/OpacityMicromap.h"
#include "Smile/Core/HResultCheck.h"
#include <iostream>
#include <stdexcept>
#include <cstring>
#include <algorithm>
#include <array>
#include <string_view>
#include <fstream>
#include <cmath>
#include <chrono>
#include <exception>
#include <filesystem>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <semaphore>

namespace {
    // Pasta exclusiva desta execucao. Some no fim do bloco; se o teste falhar, fica para inspecao.
    struct FCaptureScratch {
        std::filesystem::path Directory;
        int Exceptions = std::uncaught_exceptions();

        explicit FCaptureScratch(const char* Name)
            : Directory(std::filesystem::path("Captures/Validation") / (std::string(Name) + "-" +
                  std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
            std::filesystem::create_directories(Directory.parent_path());
            // Precisa ser nova: o destrutor apaga a pasta inteira.
            if (!std::filesystem::create_directory(Directory))
                throw std::runtime_error("capture scratch directory already exists");
        }
        ~FCaptureScratch() {
            if (std::uncaught_exceptions() > Exceptions) {
                std::cerr << "captures kept in " << Directory.string() << '\n';
                return;
            }
            std::error_code Error;
            std::filesystem::remove_all(Directory, Error);
            if (Error) std::cerr << "could not remove " << Directory.string() << ": " << Error.message() << '\n';
        }
        FCaptureScratch(const FCaptureScratch&) = delete;
        FCaptureScratch& operator=(const FCaptureScratch&) = delete;
    };
}

namespace Smile {
    struct FCookedMeshStreamTestAccess {
        static std::unique_ptr<FCookedMeshStream> Make(u64 Bytes, u32 Jobs, auto Reader) {
            return std::unique_ptr<FCookedMeshStream>(new FCookedMeshStream(Bytes, Jobs, std::move(Reader)));
        }
    };

    struct FRendererIdentityTestAccess {
        struct FVolumeFrame {u32 Frame,Sample,Compacted;std::vector<u32> Ids,Counts;std::array<u8,640> Constants;};
        static FVolumeFrame ObserveVolume(Renderer& R) {
            auto& D=R.DDGI;FVolumeFrame F{};F.Frame=R.GetFrameIndex()-1;F.Compacted=D.LastUpdateUsedProbeCompaction_?(D.LastOrderedSelection_?2:1):0;
            const auto* C=D.MappedCB+static_cast<size_t>(D.FrameSlot)*sizeof(DDGIConstants);
            std::memcpy(F.Constants.data(),C,F.Constants.size());
            float Sample;std::memcpy(&Sample,C+80,4);F.Sample=static_cast<u32>(Sample);
            F.Counts=ReadBufferWords(R,D.ActiveProbeCountBuf.Get(),D.ActiveProbeCountState);
            F.Ids=ReadBufferWords(R,D.ActiveProbeIndicesBuf.Get(),D.ActiveProbeIndicesState);
            if(F.Counts.size()!=7||F.Counts[0]>F.Ids.size())throw std::runtime_error("invalid actual DDGI count");
            F.Ids.resize(F.Counts[0]);return F;
        }
        static void CheckVolumePayload(Renderer& R,const FFrameCapture::FResult& Result,
                                       const std::vector<FVolumeFrame>& Expected) {
            std::ifstream File(std::filesystem::path(Result.DdgiPath),std::ios::binary|std::ios::ate);
            if(!File)throw std::runtime_error("DDGI binary missing");
            const size_t Size=static_cast<size_t>(File.tellg());File.seekg(0);
            std::vector<u8> B(Size);File.read(reinterpret_cast<char*>(B.data()),Size);size_t Offset=0;
            auto Take=[&](size_t N){if(N>B.size()-Offset)throw std::runtime_error("DDGI binary truncated");
                const u8* P=B.data()+Offset;Offset+=N;return P;};
            auto U32=[&](){u32 V;std::memcpy(&V,Take(4),4);return V;};
            auto U64=[&](){u64 V;std::memcpy(&V,Take(8),8);return V;};
            if(std::memcmp(Take(8),"SMDDGI2\0",8)||U32()!=2)throw std::runtime_error("DDGI binary ABI");
            const u32 Frames=U32(),Capacity=U32(),Counters=U32(),CbBytes=U32(),Volumes=U32();
            if(Frames!=Result.WarmupFrames+1||Counters!=7||CbBytes!=640||Volumes!=4||
               U32()!=Result.NrdSourceFrame||U32()!=Result.NrdTemporalSample)
                throw std::runtime_error("DDGI binary and PNG identify different frames");
            std::array<u64,4> Bytes{};
            for(u32 I=0;I<4;++I){U32();U32();U64();U32();U64();Bytes[I]=U64();}
            const auto Last=ObserveVolume(R);
            if(!Expected.empty()&&Expected.size()!=Frames)throw std::runtime_error("DDGI oracle skipped warmup");
            for(u32 I=0;I<Frames;++I) {
                const u32 Frame=U32(),Sample=U32(),Compacted=U32();
                const auto* Ids=Take(static_cast<size_t>(Capacity)*4);
                const auto* Counts=Take(28);const auto* Constants=Take(640);
                if(Compacted>2)throw std::runtime_error("unknown DDGI selection mode");
                const FVolumeFrame* F=Expected.empty()?(I+1==Frames?&Last:nullptr):&Expected[I];
                if(F&&(Frame!=F->Frame||Sample!=F->Sample||Compacted!=F->Compacted||F->Ids.size()>Capacity||
                    std::memcmp(Counts,F->Counts.data(),28)||std::memcmp(Ids,F->Ids.data(),F->Ids.size()*4)||
                    std::memcmp(Constants,F->Constants.data(),640)))
                    throw std::runtime_error("DDGI history differs from actual GPU warmup frame");
            }
            auto& D=R.DDGI;
            std::array<std::vector<u8>,4> Actual;
            Actual[0]=ReadPixels(R,D.IrradAtlas.Get(),D.AtlasState,8);
            Actual[1]=ReadPixels(R,D.DistAtlas.Get(),D.DistState,4);
            for(u32 I=2;I<4;++I){const auto W=ReadBufferWords(R,I==2?D.ProbeDataBuf.Get():D.ProbeRayCountBuf.Get(),
                I==2?D.ProbeDataState:D.ProbeRayCountState);Actual[I].resize(W.size()*4);
                std::memcpy(Actual[I].data(),W.data(),Actual[I].size());}
            for(u32 I=0;I<4;++I)if(Bytes[I]!=Actual[I].size()||std::memcmp(Take(Bytes[I]),Actual[I].data(),Actual[I].size()))
                throw std::runtime_error("DDGI volume differs from actual capture frame");
            if(Offset!=B.size())throw std::runtime_error("DDGI probe has trailing bytes");
        }
        static void CheckNrdCapturePayloads(Renderer& R,const FFrameCapture::FResult& Result,
                                            const std::vector<FVolumeFrame>& Expected={}) {
            CheckVolumePayload(R,Result,Expected);
            const u32 BytesPerPixel[]{4,4,4,8,8,8,8,16,16,8,8,8,8,16,16,16};
            const char* Names[]{"mv","normal_roughness","viewz","diffuse_in","specular_in","diffuse_out","specular_out",
                "gi_reservoir0","gi_reservoir1","gi_raw","reflection_trace","reflection_raydata","reflection_raw",
                "reflection_direct","reflection_fallback","reflection_terminal"};
            const auto& GI=R.ReSTIRGI;const auto& Spec=R.Reflections;
            const u32 Parity=1u-GI.FrameParity;
            ID3D12Resource* Producers[]{GI.Res0[Parity].Get(),GI.Res1[Parity].Get(),GI.GITexture.Get(),
                Spec.Radiance.Get(),Spec.RayData.Get(),Spec.Resolved.Get(),
                Spec.HitTerms[0].Get(),Spec.HitTerms[1].Get(),Spec.HitTerms[2].Get()};
            const D3D12_RESOURCE_STATES States[]{GI.Res0State[Parity],GI.Res1State[Parity],GI.GITextureState,
                Spec.RadianceState,Spec.RayDataState,Spec.ResolvedState,
                Spec.HitTermStates[0],Spec.HitTermStates[1],Spec.HitTermStates[2]};
            std::vector<u8> Trace;
            std::array<std::vector<u8>,3> Terms;
            for(u32 I=0;I<FFrameCapture::kNrdSignalCount;++I) {
                const auto& P=Result.NrdSignalPaths[I];
                if(P.empty() || std::filesystem::path(P).filename().wstring().find(
                    std::filesystem::path(std::string("_nrd_")+Names[I]+".bin").wstring())==std::wstring::npos)
                    throw std::runtime_error("NRD signal role/name differs from production IO");
                std::ifstream File(std::filesystem::path(P),std::ios::binary|std::ios::ate);
                if(!File)throw std::runtime_error("NRD signal sidecar missing");
                const auto Bytes=File.tellg();File.seekg(0);
                std::vector<u8> Payload(static_cast<size_t>(Bytes));
                File.read(reinterpret_cast<char*>(Payload.data()),static_cast<std::streamsize>(Payload.size()));
                auto* Resource=I<7?R.Nrd.Io[I].Res.Get():Producers[I-7];
                const auto State=I<7?R.Nrd.Io[I].State:States[I-7];
                const auto Actual=ReadPixels(R,Resource,State,BytesPerPixel[I]);
                if(!File || Payload!=Actual)throw std::runtime_error(std::string("NRD payload differs from exact capture frame: ")+Names[I]);
                if(I==10) Trace=Payload;
                if(I>=13) Terms[I-13]=Payload;
                if(I==13) for(size_t Offset=12;Offset<Payload.size();Offset+=16) {
                    float Tag;std::memcpy(&Tag,Payload.data()+Offset,sizeof(Tag));
                    if(!std::isfinite(Tag)||Tag<0||Tag>6||std::floor(Tag)!=Tag)
                        throw std::runtime_error("invalid reflection hit source tag");
                }
            }
            if(Trace.empty()||Terms[0].size()!=Trace.size()*2||Terms[1].size()!=Terms[0].size()||
               Terms[2].size()!=Terms[0].size())throw std::runtime_error("hit terms have wrong extent");
            for(size_t Pixel=0;Pixel<Trace.size()/8;++Pixel)for(u32 C=0;C<3;++C) {
                u16 Bits;std::memcpy(&Bits,Trace.data()+Pixel*8+C*2,2);
                const u32 Exp=(Bits>>10)&31, M=Bits&1023;
                const float V=std::ldexp(static_cast<float>(Exp?1024+M:M),Exp?static_cast<int>(Exp)-25:-24)*
                              ((Bits&0x8000)?-1.0f:1.0f);
                float Sum=0;
                for(const auto& T:Terms){float X;std::memcpy(&X,T.data()+Pixel*16+C*4,4);Sum+=X;}
                if(Exp==31||!std::isfinite(Sum)||std::abs(Sum-V)>std::abs(V)*0.001f+0.000001f)
                    throw std::runtime_error("hit terms do not reconstruct actual reflection trace");
            }
        }
        static void CheckOrderedSelectionFixture(Renderer& R) {
            auto& D=R.DDGI;auto* Device=R.Backend->Device.Native();auto& Heap=R.Backend->SRVHeap;
            Drain(R);if(!D.PrepareCaptureSelection(Device))throw std::runtime_error("ordered selector unavailable");
            DDGIConstants C{};C.GridCountRays={4,4,4,128};C.AtlasParams.W=128;
            C.Cascades.Params={2,64,128,1};
            for(auto& G:C.Cascades.GridMinSpacing)G={0,0,0,1};
            auto CB=GpuResources::CreateUploadBuffer(Device,sizeof(C),1);
            std::memcpy(CB.Mapped,&C,sizeof(C));
            auto Input=GpuResources::CreateUploadBuffer(Device,128*sizeof(Vec4),1,false);
            std::array<Vec4,128> InputData{};
            for(u32 I=0;I<64;++I)InputData[I].W=-1; // first normal threadgroup has no eligible probe
            std::memcpy(Input.Mapped,InputData.data(),sizeof(InputData));
            const u32 Srv=Heap.Allocate(1);
            D3D12_SHADER_RESOURCE_VIEW_DESC S{};S.ViewDimension=D3D12_SRV_DIMENSION_BUFFER;
            S.Format=DXGI_FORMAT_R32G32B32A32_FLOAT;S.Shader4ComponentMapping=D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            S.Buffer.NumElements=128;Heap.CreateSRV(Device,Input.Resource.Get(),S,Srv);
            auto Hr=[](HRESULT H){if(FAILED(H))throw std::runtime_error("ordered fixture D3D12 failure");};
            Microsoft::WRL::ComPtr<ID3D12CommandAllocator> A;
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> L;
            Hr(Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&A)));
            Hr(Device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,A.Get(),nullptr,IID_PPV_ARGS(&L)));
            ID3D12DescriptorHeap* Heaps[]{Heap.Native()};L->SetDescriptorHeaps(1,Heaps);
            D.Transition(L.Get(),D.ActiveProbeIndicesBuf.Get(),D.ActiveProbeIndicesState,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            D.Transition(L.Get(),D.ActiveProbeCountBuf.Get(),D.ActiveProbeCountState,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            const UINT Zero[4]{};
            L->ClearUnorderedAccessViewUint(Heap.GpuHandle(D.ActiveProbeCountUAVSlot),
                Heap.CpuHandleStaging(D.ActiveProbeCountUAVSlot),D.ActiveProbeCountBuf.Get(),Zero,0,nullptr);
            D3D12_RESOURCE_BARRIER B{};B.Type=D3D12_RESOURCE_BARRIER_TYPE_UAV;B.UAV.pResource=D.ActiveProbeCountBuf.Get();
            L->ResourceBarrier(1,&B);
            D.BindProbeSelection(L.Get(),true);L->SetComputeRootConstantBufferView(0,CB.Resource->GetGPUVirtualAddress());
            L->SetComputeRootDescriptorTable(1,Heap.GpuHandle(Srv));
            L->SetComputeRootDescriptorTable(2,Heap.GpuHandle(D.ActiveProbeBuildUAVStart));
            // Only ordinals 64..127 are eligible; the budget admits precisely IDs 64,65,66.
            const u32 Params[16]{4,192,64,16,0,0,128,128,0,0,0,0,0,0,0,0};
            L->SetComputeRoot32BitConstants(3,16,Params,0);D.DispatchProbeSelection(L.Get(),128,true);
            D.Transition(L.Get(),D.ActiveProbeIndicesBuf.Get(),D.ActiveProbeIndicesState,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            D.Transition(L.Get(),D.ActiveProbeCountBuf.Get(),D.ActiveProbeCountState,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            Hr(L->Close());ID3D12CommandList* Lists[]{L.Get()};R.Backend->DirectQueue.ExecuteAndSync(Lists,1);
            Heap.Free(Srv,1);
            const auto Counts=ReadBufferWords(R,D.ActiveProbeCountBuf.Get(),D.ActiveProbeCountState);
            const auto Ids=ReadBufferWords(R,D.ActiveProbeIndicesBuf.Get(),D.ActiveProbeIndicesState);
            if(Counts[0]!=3||Counts[1]!=192||Counts[6]!=3||Ids[0]!=64||Ids[1]!=65||Ids[2]!=66)
                throw std::runtime_error("ordered selection did not admit the ordinal prefix under budget");
        }
        static bool OrderedWasUsed(Renderer& R){return R.DDGI.LastOrderedSelection();}
        static void CheckVolumeBudgetGuard(Renderer& R) {
            FDDGICaptureProbe Probe;
            if(Probe.Prepare(R.Backend->Device.Native(),R.DDGI.CaptureSources(),0xFFFFFFFFu)||Probe.HasResources())
                throw std::runtime_error("unbounded DDGI capture allocation was accepted");
        }
        static void CancelVolumeCapture(Renderer& R) {
            auto& P=R.CaptureState->Session.DdgiDiagnostics();
            if(!P.HasResources()||P.CanRelease(0))throw std::runtime_error("DDGI readback ignores its submission fence");
            R.CaptureState->Session.Cancel("test cancellation with warmup copies");
            R.Backend->DirectQueue.Flush();
            if(!P.CanRelease(R.Backend->DirectQueue.NativeFence()->GetCompletedValue()))
                throw std::runtime_error("completed DDGI readback cannot retire");
        }
        static void CheckVolumeReleased(Renderer& R) {
            if(R.CaptureState->Session.DdgiDiagnostics().HasResources())
                throw std::runtime_error("canceled DDGI capture readback was retained");
        }
        static void CheckHitTermsReleased(const Renderer& R) {
            if(R.Reflections.HitTermsTable!=FReflections::kInvalidSlot||R.Reflections.HitTerms[0]||
               R.Reflections.HitTerms[1]||R.Reflections.HitTerms[2])
                throw std::runtime_error("capture hit terms retained after restore");
        }
        static void CheckDdgiCaptureSchedulerReset(Renderer& R) {
            auto& D=R.DDGI;
            if(!D.IsReady()) throw std::runtime_error("DDGI capture reset needs a live volume");
            // Distinct prior phases, not just the default freshly-created volume.
            D.ProbeWorkCursor_=731u;D.UpdateSerial_=1234u;D.LastProbeWakeSerial_=1200u;
            D.LastForcedUpdateSerial_=1178u;D.CoarseDue_=false;
            for(u32 C=0;C<D.kMaxCascades;++C) {
                D.CascadeWorkCursor_[C]=31u+C;D.CascadeUpdateAge_[C]=7u+C;
            }
            R.Settings().NotifyDeterministicCapture();
            if(D.ProbeWorkCursor_!=0 || D.UpdateSerial_!=0 || D.LastProbeWakeSerial_!=0 ||
               D.LastForcedUpdateSerial_!=0 || !D.CoarseDue_)
                throw std::runtime_error("DDGI deterministic reset preserved previous scheduler phase");
            for(u32 C=0;C<D.kMaxCascades;++C)
                if(D.CascadeWorkCursor_[C]!=0 || D.CascadeUpdateAge_[C]!=0)
                    throw std::runtime_error("DDGI deterministic reset preserved a cascade cursor/age");
        }
        struct FNrdTiming { f32 DeltaMs; u64 Version; };
        static std::array<FNrdTiming,2> NrdTiming(const Renderer& R) {
            return {{{R.Nrd.LastCommonTimeDeltaMs,R.Nrd.CommonSettingsVersion},
                     {R.NrdDirect.LastCommonTimeDeltaMs,R.NrdDirect.CommonSettingsVersion}}};
        }
        static bool NrdAvailable(const Renderer& R) {
            return R.Nrd.IsAvailable() && R.NrdDirect.IsAvailable();
        }
        static bool History(const Renderer& R) { return R.TemporalMotion.HasHistory(); }
        static std::array<u64,4> DdgiCaptureSchedule(const Renderer& R) {
            const auto& D=R.DDGI;
            if(D.CaptureResetPending_)throw std::runtime_error("renderer did not record the pending DDGI capture reset");
            return {D.UpdateSerial_,D.ScheduledProbeStart_,D.ScheduledProbeCount_,D.LastForcedUpdateSerial_};
        }
        static std::vector<u32> ReadBufferWords(Renderer& R, ID3D12Resource* Resource,
                                               D3D12_RESOURCE_STATES State) {
            Drain(R);const auto Bytes=Resource->GetDesc().Width;
            auto Hr=[](HRESULT H){if(FAILED(H))throw std::runtime_error("GPU buffer readback failed");};
            auto Readback=GpuResources::CreateReadbackBuffer(R.Backend->Device.Native(),Bytes);
            Microsoft::WRL::ComPtr<ID3D12CommandAllocator> A;
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> L;
            Hr(R.Backend->Device.Native()->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&A)));
            Hr(R.Backend->Device.Native()->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,A.Get(),nullptr,IID_PPV_ARGS(&L)));
            D3D12_RESOURCE_BARRIER B{};B.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            B.Transition={Resource,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,State,D3D12_RESOURCE_STATE_COPY_SOURCE};
            L->ResourceBarrier(1,&B);L->CopyBufferRegion(Readback.Get(),0,Resource,0,Bytes);
            std::swap(B.Transition.StateBefore,B.Transition.StateAfter);L->ResourceBarrier(1,&B);
            Hr(L->Close());ID3D12CommandList* Lists[]{L.Get()};R.Backend->DirectQueue.ExecuteAndSync(Lists,1);
            const D3D12_RANGE Range{0,static_cast<SIZE_T>(Bytes)};void* P=nullptr;Hr(Readback->Map(0,&Range,&P));
            std::vector<u32> Result(static_cast<size_t>(Bytes)/sizeof(u32));std::memcpy(Result.data(),P,static_cast<size_t>(Bytes));
            const D3D12_RANGE Empty{};Readback->Unmap(0,&Empty);return Result;
        }
        static void CheckDdgiGpuReset(Renderer& R) {
            auto& D=R.DDGI;Drain(R);
            auto Record=[&](auto Body){
                auto Hr=[](HRESULT H){if(FAILED(H))throw std::runtime_error("DDGI reset recording failed");};
                Microsoft::WRL::ComPtr<ID3D12CommandAllocator> A;
                Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> L;
                Hr(R.Backend->Device.Native()->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&A)));
                Hr(R.Backend->Device.Native()->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,A.Get(),nullptr,IID_PPV_ARGS(&L)));
                ID3D12DescriptorHeap* Heaps[]{R.Backend->SRVHeap.Native()};L->SetDescriptorHeaps(1,Heaps);
                Body(L.Get());Hr(L->Close());ID3D12CommandList* Lists[]{L.Get()};R.Backend->DirectQueue.ExecuteAndSync(Lists,1);
            };
            // Poison every history independently: a zero-created resource is not a positive
            // control for a missing clear. No trace runs between reset and these readbacks.
            Record([&](ID3D12GraphicsCommandList* L){
                const float Ones[]{1,1,1,1};const UINT Sixteen[]{16,16,16,16};
                auto SeedFloat=[&](ID3D12Resource* P,D3D12_RESOURCE_STATES& S,u32 Slot){
                    D.Transition(L,P,S,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                    L->ClearUnorderedAccessViewFloat(R.Backend->SRVHeap.GpuHandle(Slot),
                        R.Backend->SRVHeap.CpuHandleStaging(Slot),P,Ones,0,nullptr);
                    D.Transition(L,P,S,D.kAtlasRead);
                };
                SeedFloat(D.IrradAtlas.Get(),D.AtlasState,D.AtlasUAVSlot);
                SeedFloat(D.DistAtlas.Get(),D.DistState,D.DistUAVSlot);
                SeedFloat(D.ProbeDataBuf.Get(),D.ProbeDataState,D.ProbeDataUAVSlot);
                D.Transition(L,D.ProbeRayCountBuf.Get(),D.ProbeRayCountState,D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
                L->ClearUnorderedAccessViewUint(R.Backend->SRVHeap.GpuHandle(D.ProbeRayCountUAVSlot),
                    R.Backend->SRVHeap.CpuHandleStaging(D.ProbeRayCountUAVSlot),D.ProbeRayCountBuf.Get(),Sixteen,0,nullptr);
                D.Transition(L,D.ProbeRayCountBuf.Get(),D.ProbeRayCountState,D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            });
            const auto SeedRays=ReadBufferWords(R,D.ProbeRayCountBuf.Get(),D.ProbeRayCountState);
            if(SeedRays.empty()||!std::all_of(SeedRays.begin(),SeedRays.end(),[](u32 V){return V==16;}))
                throw std::runtime_error("DDGI poison fixture did not initialize ray counts");
            CheckDdgiCaptureSchedulerReset(R);
            Record([&](ID3D12GraphicsCommandList* L){D.RecordCaptureReset(L,R.Backend->SRVHeap);});
            auto AllZero=[](const auto& V){return !V.empty()&&std::all_of(V.begin(),V.end(),[](auto X){return X==0;});};
            if(!AllZero(ReadPixels(R,D.IrradAtlas.Get(),D.AtlasState,8)))throw std::runtime_error("DDGI capture retained irradiance atlas");
            if(!AllZero(ReadPixels(R,D.DistAtlas.Get(),D.DistState,4)))throw std::runtime_error("DDGI capture retained distance atlas");
            if(!AllZero(ReadBufferWords(R,D.ProbeDataBuf.Get(),D.ProbeDataState)))throw std::runtime_error("DDGI capture retained relocation/classification");
            const auto Rays=ReadBufferWords(R,D.ProbeRayCountBuf.Get(),D.ProbeRayCountState);
            if(Rays.empty()||!std::all_of(Rays.begin(),Rays.end(),[](u32 V){return V==64;}))
                throw std::runtime_error("DDGI capture retained adaptive ray counts");
            if(D.CaptureResetPending_)throw std::runtime_error("DDGI GPU reset was not consumed");
        }
        static FCaptureState CaptureState(const Renderer& R) {
            return R.CollectCaptureState(FFrameModes{}, FEffectiveIndirectPolicy{});
        }
        static const auto& GpuScopes(const Renderer& R) { return R.Backend->DirectProfiler.Results(); }
        static Mat44 Previous(Renderer& R, FGpuSceneHandle H, const Mat44& Fallback) {
            Mat44 Current{}, Previous{};
            return R.InstanceTable.TransformsFor(H, Current, Previous) ? Previous : Fallback;
        }
        static bool Meta(Renderer& R, FGpuSceneHandle H, FGpuSceneInstanceMeta& Out) {
            return R.InstanceTable.MetaFor(H, Out);
        }
        static u64 Dragged(Renderer& R) { return R.SceneState->DraggingRenderableId; }
        static void Dragged(Renderer& R, u64 Id) { R.SceneState->DraggingRenderableId = Id; }
        static u64 ObjectCBReserved(const Renderer& R) { return R.ObjectCBReservedBytes(); }
        // Ciclo de vida do ObjectCB, para o teste montar os dois estados anomalos que a
        // reconciliacao existe para desfazer -- e que nenhum toggle produz.
        static void   ReleaseObjectCB(Renderer& R) { R.ReleaseObjectCB(); }
        static bool   AllocateObjectCB(Renderer& R) { return R.AllocateObjectCB(); }
        static size_t RetiredObjectCBs(const Renderer& R) { return R.RetiredObjectCBs.size(); }
        // O release direto acima nao drena, e frames em voo podem estar lendo o buffer. Isto e
        // seguranca do APARATO, nao a propriedade sob teste.
        static void Drain(Renderer& R) {
            R.Backend->DirectQueue.Flush();
            R.Backend->ComputeQueue.WaitIdle();
        }
        static EInstancePageResult TryPublishCameraPageWithoutCapacity(Renderer& R) {
            const auto& Plan = R.GetScene().PlanInstancePages(R.SceneState->Camera.GetPosition());
            const u32 Saved = R.MaxObjects;
            R.MaxObjects = R.GetSceneRenderableCount();
            const auto Result = R.TryPublishCameraInstancePage(Plan);
            R.MaxObjects = Saved;
            return Result;
        }

        // Hold two real submissions in flight. The watchdog unblocks the queue if a
        // regression waits on the CPU, so the test can report a failure and clean up.
        static bool WithDirectWorkInFlight(Renderer& R, auto&& Body) {
            Drain(R);
            auto& Queue = R.Backend->DirectQueue;
            Microsoft::WRL::ComPtr<ID3D12Fence> Gate;
            SMILE_HR(R.Backend->Device.Native()->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Gate)));
            std::mutex Mutex;
            std::condition_variable_any Wake;
            bool TimedOut = false;
            HRESULT Unblocked = E_FAIL;
            std::jthread Watchdog([&](std::stop_token Stop) {
                std::unique_lock Lock(Mutex);
                Wake.wait_for(Lock, Stop, std::chrono::seconds(5), [] { return false; });
                TimedOut = !Stop.stop_requested();
                Unblocked = Gate->Signal(1);
            });
            auto Finish = [&] {
                Watchdog.request_stop();
                Watchdog.join();
                SMILE_HR(Unblocked);
                Drain(R);
            };
            try {
                Queue.GpuWait(Gate.Get(), 1);
                Queue.ResetForRecording();
                Queue.SubmitSegmentAndContinue();
                SMILE_HR(Queue.List()->Close());
                Body();
            } catch (...) {
                Finish();
                throw;
            }
            Finish();
            return !TimedOut;
        }

        struct FQueuedGeoRead {
            Microsoft::WRL::ComPtr<ID3D12Resource> Buffer;
            Microsoft::WRL::ComPtr<ID3D12CommandAllocator> Allocator;
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> List;

            FGpuInstanceGeo Read() const {
                FGpuInstanceGeo Row{};
                const D3D12_RANGE Range{0, sizeof(Row)};
                void* Mapped = nullptr;
                SMILE_HR(Buffer->Map(0, &Range, &Mapped));
                std::memcpy(&Row, Mapped, sizeof(Row));
                const D3D12_RANGE Empty{};
                Buffer->Unmap(0, &Empty);
                return Row;
            }
        };
        static u32 TraceStreamedBlasProbe(Renderer& R, const Vec3& WorldOrigin) {
            auto* Device = R.Backend->Device.Native();
            auto& Heap = R.Backend->SRVHeap;
            FComputePipeline Pipeline;
            Pipeline.Initialize(Device, "StreamedBlasProbe.cs_6_5.cso", false);
            auto Result = GpuResources::CreateBuffer(Device, sizeof(u32),
                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COMMON,
                EVramCategory::Misc);
            const u32 Slot = Heap.Allocate(1);
            D3D12_UNORDERED_ACCESS_VIEW_DESC UAV{};
            UAV.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
            UAV.Buffer.NumElements = 1;
            UAV.Buffer.StructureByteStride = sizeof(u32);
            Heap.CreateUAV(Device, Result.Get(), UAV, Slot);

            auto& Queue = R.Backend->DirectQueue;
            Queue.ResetForRecording();
            auto* List = Queue.List();
            ID3D12DescriptorHeap* Heaps[]{Heap.Native()};
            List->SetDescriptorHeaps(1, Heaps);
            Pipeline.Bind(List);
            const auto Origin = WorldOrigin - R.RaytracingScene.TlasOrigin();
            const float Constants[8]{Origin.X, Origin.Y, Origin.Z};
            List->SetComputeRoot32BitConstants(0, 8, Constants, 0);
            List->SetComputeRootDescriptorTable(1, Heap.GpuHandle(R.RaytracingScene.TlasSRVSlot()));
            List->SetComputeRootDescriptorTable(2, Heap.GpuHandle(Slot));
            List->Dispatch(1, 1, 1);
            SMILE_HR(List->Close());
            ID3D12CommandList* Lists[]{List};
            Queue.ExecuteAndSync(Lists, 1);

            const auto Words = ReadBufferWords(R, Result.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            Heap.Free(Slot, 1);
            if (Words.size() != 1) throw std::runtime_error("streamed BLAS probe must return one word");
            return Words.front();
        }

        static void CheckStreamedBlas(Renderer& R) {
            using Build = EStreamedBlasBuild;
            using State = EStreamedBlasState;
            auto Check = [](bool Valid, const char* What) {
                if (!Valid) throw std::runtime_error(What);
            };
            auto& Rt = R.RaytracingScene;
            auto& Scene = R.SceneState->Scene;
            auto& Backend = *R.Backend;
            auto* Device = Backend.Device.Device5();
            Check(Rt.IsBuilt() && Device != nullptr, "streaming fixture requires a built DXR scene");

            R.Settings().SetGpuIndirectMainView(false);
            R.Settings().SetGpuIndirectSun(false);
            R.Settings().SetGpuIndirectLocal(false);
            Drain(R);
            R.MeshTable.SetupForScene(Device, Backend.SRVHeap, Scene, 1);
            Rt.MarkInstanceGeoDirty();
            R.SceneState->TlasFlagsDirty = true;

            FCookedMeshGpuUploads Uploads(*Device, Backend.UploadQueue, {4ull << 20, 4ull << 20});
            FCookedMeshPayload Input;
            Input.Mesh = FMesh::CreateCube();
            auto& Mesh = Input.Mesh;
            Input.Entry.VertexCount = static_cast<u32>(Mesh.Vertices.size());
            Input.Entry.IndexCount = static_cast<u32>(Mesh.Indices.size());
            BuildRTTriangles(Mesh.Vertices.data(), Input.Entry.VertexCount, Mesh.Indices.data(),
                             Input.Entry.IndexCount, Mesh.RTTriangles);
            Input.Entry.RTTriangleCount = static_cast<u32>(Mesh.RTTriangles.size());
            const auto UploadedA = Uploads.TryQueue(1, Input);
            const auto UploadedB = Uploads.TryQueue(2, Input);
            Backend.UploadQueue.WaitIdle(); // fixture only
            Check(UploadedA == ECookedMeshUpload::Submitted && UploadedB == ECookedMeshUpload::Submitted,
                  "streaming fixture requires two actual COPY uploads");
            Uploads.Collect({});
            const auto* A = Uploads.Ready(1);
            const auto* B = Uploads.Ready(2);
            Check(A && B, "streaming fixture requires two ready meshes");

            const Vec3 Position{17317.0f, 9.0f, 8.0f};
            const Vec3 RayOrigin = Position - Vec3{0.0f, 0.0f, 5.0f};
            Check(TraceStreamedBlasProbe(R, RayOrigin) == 0, "streamed probe must miss before admission");

            const auto SubmittedBefore = R.CurrentFenceSet();
            Check(Rt.TryBuildStreamedOpaqueBlas(*Device, Backend.DirectQueue, A->Mesh, 1) == Build::Budget &&
                      Rt.StreamedOpaqueBlasState(A->Mesh) == State::Unknown &&
                      R.CurrentFenceSet().Direct == SubmittedBefore.Direct,
                  "BLAS budget refusal must precede publication and submission");
            constexpr u64 Budget = 16ull << 20;
            const bool Nonblocking = WithDirectWorkInFlight(R, [&] {
                Check(Rt.TryBuildStreamedOpaqueBlas(*Device, Backend.DirectQueue, A->Mesh, Budget) ==
                          Build::Submitted, "streamed BLAS must submit while earlier direct work is pending");
                Check(Rt.TryBuildStreamedOpaqueBlas(*Device, Backend.DirectQueue, B->Mesh, Budget) == Build::Busy,
                      "streaming build allocator must defer another build");
                Rt.CollectStreamedBlas(R.CompletedFenceSet());
                const auto Bytes = Rt.StreamedBlasStats();
                Check(Rt.StreamedOpaqueBlasState(A->Mesh) == State::Building &&
                          Rt.FindBlasAddress(&A->Mesh, nullptr) == 0 &&
                          Bytes.ResultBytes > 0 && Bytes.ScratchBytes > 0,
                      "result must stay unpublished and scratch charged while build is pending");
            });
            Check(Nonblocking, "streamed build must not block on the direct queue");
            // RenderFrame's collection is the publication boundary for finished builds.
            R.RenderFrame();
            R.PresentFrame();
            Check(Rt.StreamedOpaqueBlasState(A->Mesh) == State::Ready &&
                      Rt.StreamedBlasStats().ScratchBytes == 0,
                  "completed build must become addressable and return scratch credit");
            Check(R.MeshTable.TryRegisterStreamedMesh(Device, Backend.SRVHeap, *A),
                  "ready streamed mesh must register");
            FRenderable Obj;
            Obj.Mesh = const_cast<FGpuMesh*>(&A->Mesh); // borrowed from the upload owner
            Obj.Material = &R.DefaultMaterial;
            Obj.Transform.Position = Position;
            Obj.LocalAABBMin = {-0.5f, -0.5f, -0.5f};
            Obj.LocalAABBMax = {0.5f, 0.5f, 0.5f};
            Obj.RefreshWorldBounds();
            const u32 Index = static_cast<u32>(Scene.Renderables().size());
            const u64 Id = Scene.AddRenderable(Obj).Id;
            Rt.MarkInstanceGeoDirty(Index);
            R.RenderFrame();
            R.PresentFrame();
            Check(TraceStreamedBlasProbe(R, RayOrigin) == Index + 1u,
                  "real RayQuery must hit the streamed instance in the published TLAS");

            Check(Scene.RemoveRenderable(Id, R.CurrentFenceSet()), "streaming fixture must detach its instance");
            Rt.MarkInstanceGeoDirty(Index);
            Check(Rt.RetireStreamedOpaqueBlas(A->Mesh) && Rt.NeedsStreamedTlasReplacement(),
                  "retirement must wait for a replacing TLAS submission");
            Rt.CollectStreamedBlas(R.CompletedFenceSet());
            Check(Rt.StreamedOpaqueBlasState(A->Mesh) == State::Retiring &&
                      Rt.FindBlasAddress(&A->Mesh, nullptr) == 0 &&
                      Rt.StreamedBlasStats().ResultBytes > 0,
                  "completed old readers alone must not free the BLAS in the current TLAS");
            Check(TraceStreamedBlasProbe(R, RayOrigin) == Index + 1u,
                  "a reader before replacement must still be able to traverse the retired BLAS");

            R.RenderFrame();
            R.PresentFrame();
            const auto Replacement = R.CurrentFenceSet();
            Check(!Rt.NeedsStreamedTlasReplacement() && Replacement.AsyncCompute > 0,
                  "renderer must ticket retirement after a successful replacing frame");
            Check(TraceStreamedBlasProbe(R, RayOrigin) == 0, "replacement TLAS must miss the detached instance");
            Rt.CollectStreamedBlas({Replacement.Direct - 1, Replacement.AsyncCompute});
            Check(Rt.StreamedOpaqueBlasState(A->Mesh) == State::Retiring,
                  "completion of the replacement direct fence is required");
            Rt.CollectStreamedBlas({Replacement.Direct, Replacement.AsyncCompute - 1});
            Check(Rt.StreamedOpaqueBlasState(A->Mesh) == State::Retiring,
                  "completion of the compute reader fence is required");
            Rt.CollectStreamedBlas(R.CompletedFenceSet());
            Check(Rt.StreamedOpaqueBlasState(A->Mesh) == State::Unknown &&
                      Rt.StreamedBlasStats().ResultBytes == 0,
                  "both fences must return the retired result budget");
            Check(R.MeshTable.RetireStreamedMesh(A->Mesh, Replacement), "streamed mesh slot must retire");
            R.MeshTable.CollectRetiredStreamedMeshes(R.CompletedFenceSet());
            Uploads.Discard(1, Replacement);
            Uploads.Collect(R.CompletedFenceSet());

            const bool CancelNonblocking = WithDirectWorkInFlight(R, [&] {
                Check(Rt.TryBuildStreamedOpaqueBlas(*Device, Backend.DirectQueue, B->Mesh, Budget) ==
                          Build::Submitted && Rt.RetireStreamedOpaqueBlas(B->Mesh) &&
                          !Rt.NeedsStreamedTlasReplacement(),
                      "an unexposed build can cancel without replacing a TLAS");
                Rt.CollectStreamedBlas(R.CompletedFenceSet());
                Check(Rt.StreamedOpaqueBlasState(B->Mesh) == State::Retiring &&
                          Rt.StreamedBlasStats().ScratchBytes > 0,
                      "cancelled build must remain alive until its direct fence");
            });
            Check(CancelNonblocking, "cancelling a build must not wait");
            Rt.CollectStreamedBlas(R.CompletedFenceSet());
            Check(Rt.StreamedOpaqueBlasState(B->Mesh) == State::Unknown &&
                      Rt.StreamedBlasStats().ResultBytes == 0 && Rt.StreamedBlasStats().ScratchBytes == 0,
                  "the cancelled build must return both charges without publishing its address");
        }

        static void CheckCameraGeometryStreaming(Renderer& R, const wchar_t* ReloadPath) {
            using Result = EInstancePageResult;
            auto Check = [](bool Valid, const char* What) {
                if (!Valid) throw std::runtime_error(What);
            };

            struct FFixtureFiles {
                std::filesystem::path Directory;
                ~FFixtureFiles() {
                    std::error_code Ignored;
                    for (const auto* Name : {"base.sscene", "base.smesh", "base.stream", "pages.smesh"})
                        std::filesystem::remove(Directory / Name, Ignored);
                    std::filesystem::remove(Directory, Ignored);
                }
            } Fixture{std::filesystem::temp_directory_path() /
                ("smile-camera-geometry-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))};
            Check(std::filesystem::create_directory(Fixture.Directory), "could not create streaming fixture directory");
            const auto StreamedMesh = Fixture.Directory / "pages.smesh";
            auto OriginalMesh = std::filesystem::path(ReloadPath);
            OriginalMesh.replace_extension(".smesh");
            const auto BaseScene = Fixture.Directory / "base.sscene";
            std::filesystem::copy_file(ReloadPath, BaseScene);
            std::filesystem::copy_file(OriginalMesh, Fixture.Directory / "base.smesh");
            FMesh Mesh = FMesh::CreateCube();
            const u32 Verts = static_cast<u32>(Mesh.Vertices.size());
            const u32 Indices = static_cast<u32>(Mesh.Indices.size());
            BuildRTTriangles(Mesh.Vertices.data(), Verts, Mesh.Indices.data(), Indices, Mesh.RTTriangles);
            const u64 Vb = Verts * sizeof(Vertex);
            const u64 Ib = Indices * sizeof(u32);
            const u64 Rt = Mesh.RTTriangles.size() * sizeof(FRTTriangle);
            const u64 Bytes = Vb + Ib + Rt;
            const SMeshHeader Header{kSMeshMagic, kCookedVersion, 2, 0};
            SMeshEntry Entries[2]{};
            for (u32 I = 0; I < 2; ++I) {
                auto& E = Entries[I];
                E.VertexCount = Verts;
                E.IndexCount = Indices;
                E.RTTriangleCount = static_cast<u32>(Mesh.RTTriangles.size());
                E.AABBMin[0] = E.AABBMin[1] = E.AABBMin[2] = -0.5f;
                E.AABBMax[0] = E.AABBMax[1] = E.AABBMax[2] = 0.5f;
                E.VertexOffset = I * Bytes;
                E.IndexOffset = E.VertexOffset + Vb;
                E.RTTriangleOffset = E.IndexOffset + Ib;
            }
            {
                std::ofstream Out(StreamedMesh, std::ios::binary);
                Out.write(reinterpret_cast<const char*>(&Header), sizeof(Header));
                Out.write(reinterpret_cast<const char*>(Entries), sizeof(Entries));
                for (u32 I = 0; I < 2; ++I) {
                    Out.write(reinterpret_cast<const char*>(Mesh.Vertices.data()), Vb);
                    Out.write(reinterpret_cast<const char*>(Mesh.Indices.data()), Ib);
                    Out.write(reinterpret_cast<const char*>(Mesh.RTTriangles.data()), Rt);
                }
                Check(static_cast<bool>(Out), "could not write the camera-streaming mesh fixture");
            }

            auto* Device = R.Backend->Device.Native();
            const u64 PackedRt = (Vb + Ib + sizeof(FRTTriangle) - 1) / sizeof(FRTTriangle) * sizeof(FRTTriangle);
            const auto Desc = GpuResources::BufferDesc(PackedRt + Rt);
            const u64 Allocation = Device->GetResourceAllocationInfo(0, 1, &Desc).SizeInBytes;
            constexpr u64 A = 10001, B = 10002, C = 10003;
            constexpr u32 Reserve = 2048;
            FTransform AtA, AtB, AtC;
            AtA.Position = {17408.0f, 12.0f, 8.0f};
            AtB.Position = AtA.Position + Vec3{128.0f, 0.0f, 0.0f};
            AtC.Position = AtB.Position + Vec3{128.0f, 0.0f, 0.0f};
            const auto WriteCatalog = [&](const char* FirstMesh, u32 FirstIndex) {
                std::ofstream Out(Fixture.Directory / "base.stream");
                Out << "smile-stream 1\nlimits 1 2 " << Bytes << ' ' << Allocation << ' '
                    << Allocation << ' ' << (16ull << 20)
                    << "\ncamera 64 0 0 1 " << Reserve << '\n';
                const auto Page = [&](u64 Id, const char* File, u32 Index, const Vec3& At) {
                    Out << "page " << Id << " \"" << File << "\" " << Index
                        << "\ninstance " << At.X << ' ' << At.Y << ' ' << At.Z << " 0 0 0 1 1 1\n";
                };
                Page(A, FirstMesh, FirstIndex, AtA.Position);
                Page(B, "./pages.smesh", 1, AtB.Position);
                Page(C, "pages.smesh", 1, AtC.Position);
                Check(static_cast<bool>(Out), "could not write authored streaming catalog");
            };
            const auto AuthoredScene = BaseScene.wstring();
            const auto OldStructure = R.GetScene().StructureVersion();
            WriteCatalog("pages.smesh", 2);
            Check(!R.LoadCookedScene(AuthoredScene) && R.GetScene().StructureVersion() == OldStructure,
                  "an out-of-range mesh index must reject the catalog before replacing the active scene");
            WriteCatalog("base.smesh", 0);
            Check(!R.LoadCookedScene(AuthoredScene) && R.GetScene().StructureVersion() == OldStructure,
                  "a disk-backed page must not source the mesh file loaded with the base scene");
            WriteCatalog("pages.smesh", 0);
            Check(R.LoadCookedScene(AuthoredScene), "normal scene load did not ingest the streaming catalog");
            auto& Scene = R.GetScene();
            auto& Pages = Scene.InstancePages();
            const u32 Required = static_cast<u32>(Scene.Renderables().size()) + Reserve;
            Check(SceneCapacityFor(static_cast<u32>(Scene.Renderables().size())) < Required &&
                      R.MaxObjects >= Required && R.HiZ.Capacity() >= Required &&
                      R.RaytracingScene.InstanceCapacity() >= Required &&
                      R.RaytracingScene.InstanceGeoCapacity() >= Required &&
                      R.TemporalMotion.InstanceCount() >= Required && R.InstanceTable.Capacity() >= Required,
                  "the catalog reserve must cover more than the ordinary load headroom");
            Check(Pages.AutomaticallyPublishes() && Pages.Stats().LogicalPages == 3 &&
                      Pages.Stats().ResidentPages == 0 && R.CameraGeometryStreamingStats().ReadsStarted == 0 &&
                      R.CameraGeometryStreamingStats().ActiveAssets == 0 &&
                      R.SceneState->GeometryStreaming->Catalog.size() == 2,
                  "load must publish a deduplicated logical catalog without demanding any mesh");
            Check(Pages.SetBudget({1, 1}), "could not tighten camera page budget for the teleport test");
            auto& Settings = R.Settings();
            Settings.SetBindlessMaterials(true);
            Settings.SetBindlessTransforms(true);
            Settings.SetGpuIndirectMainView(true);
            Settings.SetSpatialMainView(true);
            Settings.SetGpuCulling(true);
            Check(Settings.GetGpuCulling(), "camera streaming fixture needs the cached draw partition");

            struct FReadGate {
                std::binary_semaphore Started{0};
                std::binary_semaphore Release{0};
                bool Held = false; // used by the worker
            };
            const auto Gate = std::make_shared<FReadGate>();
            R.SceneState->GeometryStreaming->Reads = FCookedMeshStreamTestAccess::Make(Bytes, 2,
                [Gate](const FCookedMeshSource& Source, u64 Size) -> std::optional<FCookedMeshPayload> {
                    auto Payload = ReadCookedMesh(Source, Size);
                    if (Source.MeshIndex == 0 && !Gate->Held) {
                        Gate->Held = true;
                        Gate->Started.release();
                        if (!Gate->Release.try_acquire_for(std::chrono::seconds(10))) return std::nullopt;
                    }
                    return Payload;
                });

            Check(Pages.Source(B)->Geometry == Pages.Source(C)->Geometry, "shared pages need one catalog asset");

            u32 SubmittedSlot = 0;
            const auto Frame = [&] {
                R.RenderFrame();
                SubmittedSlot = R.Backend->DirectQueue.FrameIndex();
                R.PresentFrame();
                CheckDevice(R);
                const auto Stat = R.CameraGeometryStreamingStats();
                Check(Stat.CpuBytes <= Bytes && Stat.GeometryBytes <= Allocation && Stat.StagingBytes <= Allocation,
                      "camera streaming exceeded the one-mesh budget");
            };
            const auto WaitPage = [&](u64 Page) -> u64 {
                for (u32 I = 0; I < 150 && Pages.ResidentIds(Page).empty(); ++I) {
                    Frame();
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                if (Pages.ResidentIds(Page).size() != 1) {
                    throw std::runtime_error("camera did not publish the ready page " + std::to_string(Page) +
                        ", result=" + std::to_string(static_cast<int>(R.LastCameraInstancePageResult())));
                }
                return Pages.ResidentIds(Page).front();
            };
            const auto Trace = [&](const FTransform& Where) {
                return TraceStreamedBlasProbe(R, Where.Position - Vec3{0, 0, 5});
            };
            const auto CheckDescriptors = [&] {
                std::vector<D3D12_RAYTRACING_INSTANCE_DESC> Reference;
                auto& Rt = R.RaytracingScene;
                Rt.AppendInstances(Scene, 0, Rt.TlasOrigin(), Reference);
                Check(Rt.InstanceCount() == Reference.size() &&
                      std::memcmp(Reference.data(), Rt.InstanceMapped[SubmittedSlot],
                                  Reference.size() * sizeof(D3D12_RAYTRACING_INSTANCE_DESC)) == 0,
                      "cached TLAS upload must match a full recollection at the current origin");
            };

            // Establish an actual published mesh-light domain in the base scene.
            auto& Emitter = Scene.Renderables().front();
            const u64 EmitterId = Emitter.Id;
            Emitter.Material->Constants.EmissiveFactor = Vec4{1, 0.5f, 0.25f, 1};
            Emitter.Material->Constants.EmissiveStrength = 1.0f;
            Emitter.Material->Constants.RTEmissiveScale = 1.0f;
            Emitter.Material->UpdateConstants();
            Settings.MarkMaterialRTStateDirty();
            for (u32 I = 0; I < 12 && !R.MeshLights.LightCount(); ++I) Frame();
            Check(FMeshLights::TracksRenderable(Emitter) && R.MeshLights.LightCount() > 0,
                  "streaming fixture needs a published mesh-light domain");
            const auto BaseMeshLights = R.MeshLights.Stats();
            const u32 PublishedLights = R.MeshLights.LightCount();
            const auto CheckMeshLights = [&](u32 Added) {
                const auto& Current = R.MeshLights.Stats();
                Check(Current.Totals.TotalRenderables == BaseMeshLights.Totals.TotalRenderables + Added &&
                          Current.Totals.TotalTriangles == BaseMeshLights.Totals.TotalTriangles + Added * (Indices / 3u),
                      "mesh-light totals must include exactly the resident page geometry");
                Check(Current.EmissiveMeshes == BaseMeshLights.EmissiveMeshes &&
                          Current.EmissiveTriangles == BaseMeshLights.EmissiveTriangles &&
                          R.MeshLights.LightCount() == PublishedLights,
                      "nonemissive page publication must preserve the published mesh-light domain");
                Check(R.SceneState->MeshLightTransformsVersion == Scene.TransformsVersion(),
                      "a page-only transform bump must not require a full mesh-light refresh next frame");
            };

            R.SetCameraPose(AtA.Position, 0, 0);
            Frame();
            Check(Gate->Started.try_acquire_for(std::chrono::seconds(5)),
                  "camera must request the first cell from disk");
            Check(Pages.ResidentIds(A).empty() && R.CameraGeometryStreamingStats().CpuBytes == Bytes,
                  "a delayed disk payload cannot admit a page");

            R.SetCameraPose(AtB.Position, 0, 0);
            Frame();
            Check(R.LastCameraInstancePageResult() == Result::GeometryBudget &&
                      Pages.ResidentIds(A).empty() && Pages.ResidentIds(B).empty() &&
                      R.CameraGeometryStreamingStats().ReadsStarted == 1,
                  "teleport must wait for the cancelled read to return its charge");
            Gate->Release.release();
            const u64 BId = WaitPage(B);
            const auto& BObject = *Scene.FindRenderable(BId);
            const auto BAddress = BObject.Mesh->VertexBufferGPUVA();
            const auto BHandle = BObject.GpuHandle;
            const auto ReadGeneration = [&](u32 Slot) {
                const auto Words = ReadBufferWords(R, R.InstanceTable.MetaResource(), FGpuTableStorage::kShaderReadState);
                const size_t Offset = static_cast<size_t>(Slot) * sizeof(FGpuSceneInstanceMeta) +
                    offsetof(FGpuSceneInstanceMeta, Generation);
                return Words.at(Offset / sizeof(u32));
            };
            Check(R.CpuStats().InstanceRowsScanned == FGpuSceneInstanceTable::kColumns &&
                      ReadGeneration(BHandle.Slot) == BHandle.Generation,
                  "page admission must compare one slot and publish its actual GPU generation");
            Check(Pages.ResidentIds(A).empty() &&
                      Trace(AtB) == static_cast<u32>(Scene.IndexOfRenderable(BId)) + 1u,
                  "the destination must appear in the actual TLAS without the cancelled page");
            Check(R.CameraGeometryStreamingStats().GeometryBytes == Allocation &&
                      R.CameraGeometryStreamingStats().BlasBytes > 0 &&
                      R.CameraGeometryStreamingStats().ReadsStarted == 2,
                  "the admitted page must own one uploaded mesh and a BLAS");
            Check(R.CpuStats().TlasSceneRowsScanned == 1,
                  "admitting one object must recollect only the TLAS suffix");
            Check(R.CpuStats().DrawListCacheActive && R.CpuStats().DrawListSceneScanned == 1 &&
                      !R.SceneState->DrawLists.All.empty() && R.SceneState->DrawLists.All.back().R->Id == BId,
                  "admitting one object must append only the new draw");
            CheckMeshLights(1);
            CheckDescriptors();

            // B and C share ready geometry, so no asynchronous work can hide an admission refusal.
            Check(Pages.SetBudget({2, 2}), "cannot reserve a second streaming page for the emission gate");
            const Vec4 PreviousEmission = R.DefaultMaterial.Constants.EmissiveFactor;
            R.DefaultMaterial.Constants.EmissiveFactor = Vec4{1, 1, 1, 1};
            FInstancePageCameraPlan EmissiveAdmission;
            EmissiveAdmission.Admit.push_back(C);
            const auto EmissiveResult = R.TryPublishCameraInstancePage(EmissiveAdmission);
            R.DefaultMaterial.Constants.EmissiveFactor = PreviousEmission;
            Check(EmissiveResult == Result::RequiresExplicitPublication && Pages.ResidentIds(C).empty() &&
                      Pages.SetBudget({1, 1}), "automatic publication must refuse emissive disk geometry");
            CheckMeshLights(1);

            const Vec3 OriginB{AtB.Position.X, 0, 0};
            Check(R.RaytracingScene.IsTlasOriginCurrent(OriginB),
                  "the published origin must snap on all three axes");
            R.SetDebugToolsWindowActive(true);
            R.SetBvhDebugMode(FBvhDebugView::EMode::Category);
            R.SetBvhDebug(true);
            R.SetCameraPose(AtB.Position - Vec3{0, 0, 5}, 0, 0);
            Frame();
            Check(!R.CpuStats().TlasOriginChanged && R.CpuStats().TlasBuildInstances == 0 &&
                      R.CpuStats().TlasUploadRowsWritten == 0,
                  "camera motion within the origin cell must reuse the complete TLAS");
            // The cube is centered five metres ahead. A ray launched from TLAS
            // zero instead of camera-relative-to-origin misses it by twelve metres.
            const auto Pixels = ReadPixels(R, R.BvhDebug.Target.Get(), R.BvhDebug.State, 4);
            const auto DebugDesc = R.BvhDebug.Target->GetDesc();
            const size_t Center = ((DebugDesc.Height / 2) * DebugDesc.Width + DebugDesc.Width / 2) * 4;
            Check(Pixels.at(Center + 1u) > 64 && Pixels.at(Center + 1u) > Pixels.at(Center),
                  "the real BVH debug shader must hit the opaque cube with an off-origin camera");
            R.SetBvhDebug(false);
            R.SetDebugToolsWindowActive(false);

            const Vec3 BeforeBoundary = AtB.Position + Vec3{31.75f, 0, 0};
            R.SetCameraPose(BeforeBoundary, 0, 0);
            Frame();
            Check(R.CpuStats().TlasBuildInstances == 0, "rebased only a quarter metre before the boundary");

            R.SetCameraPose(AtB.Position + Vec3{32.25f, 0, 0}, 0, 0);
            Frame();
            Check(Pages.ResidentIds(B).size() == 1 &&
                      R.RaytracingScene.IsTlasOriginCurrent(OriginB + Vec3{64, 0, 0}) &&
                      R.CpuStats().TlasOriginChanged && R.CpuStats().TlasSceneRowsScanned == 0 &&
                      R.CpuStats().TlasUploadRowsWritten == R.RaytracingScene.InstanceCount(),
                  "crossing the origin boundary must rewrite the slice without changing residency");
            CheckDescriptors();
            Check(Trace(AtB) == static_cast<u32>(Scene.IndexOfRenderable(BId)) + 1u,
                  "the real ray query must still find the object at its world position after rebasing");

            R.SetCameraPose(BeforeBoundary, 0, 0);
            Frame(); // rotates back onto the slot that already contains the old origin
            Check(R.RaytracingScene.IsTlasOriginCurrent(OriginB) && R.CpuStats().TlasOriginChanged &&
                      R.CpuStats().TlasSceneRowsScanned == 0 && R.CpuStats().TlasUploadRowsWritten == 0,
                  "returning to a matching upload slice must keep the entire valid prefix");
            CheckDescriptors();

            R.SetCameraPose(AtC.Position, 0, 0);
            Frame();
            Check(Pages.ResidentIds(B).empty() &&
                      R.CpuStats().InstanceRowsScanned == FGpuSceneInstanceTable::kColumns &&
                      ReadGeneration(BHandle.Slot) == 0,
                  "page retirement must compare one slot and clear it in the actual GPU table");
            Check(R.CpuStats().DrawListCacheActive && R.CpuStats().DrawListSceneScanned == 0 &&
                      !R.SceneState->DrawLists.All.empty() &&
                      R.SceneState->DrawLists.All.back().SceneIndex < Scene.Renderables().size(),
                  "evicting the last page must truncate the draw tail without scanning the prefix");
            CheckMeshLights(0);
            const u64 CId = WaitPage(C);
            CheckMeshLights(1);
            Check(Pages.ResidentIds(B).empty() &&
                      Scene.FindRenderable(CId)->Mesh->VertexBufferGPUVA() == BAddress &&
                      R.CameraGeometryStreamingStats().ReadsStarted == 2,
                  "shared geometry must survive a handoff between pages with only one resident slot");
            Check(Trace(AtC) == static_cast<u32>(Scene.IndexOfRenderable(CId)) + 1u && Trace(AtB) == 0,
                  "shared handoff must update the TLAS to the new cell only");
            CheckDescriptors();

            const bool TwoSided = R.DefaultMaterial.TwoSided;
            R.DefaultMaterial.TwoSided = !TwoSided;
            R.SceneState->TlasFlagsDirty = true;
            Frame();
            Check(R.CpuStats().TlasSceneRowsScanned == Scene.Renderables().size(),
                  "material flag edits without a transform bump must invalidate cached descriptors");
            CheckDescriptors();
            R.DefaultMaterial.TwoSided = TwoSided;
            R.SceneState->TlasFlagsDirty = true;
            Frame();

            // In the same frame, hide a base object and evict C. The page suffix
            // alone cannot describe the new hole near the beginning of the list.
            const u64 LastMeshLightVersion = R.SceneState->MeshLightTransformsVersion;
            R.SetDraggingRenderable(EmitterId);
            Scene.Renderables().front().Visible = false;
            Scene.BumpTransformsVersion(0);
            Scene.BumpStaticCastersVersion(0);
            R.SetCameraPose(AtA.Position, 0, 0);
            Frame();
            R.SetDraggingRenderable(0);
            Check(R.SceneState->MeshLightTransformsVersion == LastMeshLightVersion &&
                      R.MeshLights.LightCount() == PublishedLights,
                  "streaming must leave an emissive edit deferred while the emitter is dragged");
            Check(Pages.ResidentIds(C).empty() &&
                  R.CpuStats().TlasSceneRowsScanned == Scene.Renderables().size(),
                  "a concurrent base edit must prevent prefix reuse across page eviction");
            CheckDescriptors();

            const u64 AId = WaitPage(A);
            Check(R.MeshLights.Stats().EmissiveMeshes + 1 == BaseMeshLights.EmissiveMeshes &&
                      R.SceneState->MeshLightTransformsVersion == Scene.TransformsVersion(),
                  "the pending emissive edit must reconcile after the drag ends");
            CheckDescriptors();
            Check(Pages.ResidentIds(C).empty() && R.CameraGeometryStreamingStats().ActiveAssets == 1 &&
                      R.CameraGeometryStreamingStats().ReadsStarted == 3 &&
                      Trace(AtA) == static_cast<u32>(Scene.IndexOfRenderable(AId)) + 1u && Trace(AtC) == 0,
                  "an unrelated page must reuse the retired resource budget and replace the TLAS hit");
            Check(R.LoadCookedScene(ReloadPath), "reload with a streamed page resident failed");
            const auto After = R.CameraGeometryStreamingStats();
            Check(!Pages.Source(A) && !Pages.AutomaticallyPublishes() && !R.SceneState->GeometryStreaming &&
                      After.ActiveAssets == 0 && After.CpuBytes == 0 &&
                      After.StagingBytes == 0 && After.GeometryBytes == 0 && After.BlasBytes == 0,
                  "reload must clear streamed instances, catalog and GPU charges");
        }

        static FQueuedGeoRead QueueGeoRead(Renderer& R, u32 Index) {
            auto* Device = R.Backend->Device.Native();
            auto* Snapshot = R.RaytracingScene.InstanceGeoBuf.Get();
            if (!Snapshot || Index >= R.RaytracingScene.InstanceGeoCapacity())
                throw std::runtime_error("test needs an RT snapshot row within capacity");
            FQueuedGeoRead Read;
            Read.Buffer = GpuResources::CreateReadbackBuffer(Device, sizeof(FGpuInstanceGeo));
            SMILE_HR(Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&Read.Allocator)));
            SMILE_HR(Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, Read.Allocator.Get(), nullptr,
                                               IID_PPV_ARGS(&Read.List)));
            D3D12_RESOURCE_BARRIER B{};
            B.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            B.Transition = {Snapshot, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                            FGpuTableStorage::kShaderReadState, D3D12_RESOURCE_STATE_COPY_SOURCE};
            Read.List->ResourceBarrier(1, &B);
            Read.List->CopyBufferRegion(Read.Buffer.Get(), 0, Snapshot,
                                        static_cast<u64>(Index) * sizeof(FGpuInstanceGeo), sizeof(FGpuInstanceGeo));
            std::swap(B.Transition.StateBefore, B.Transition.StateAfter);
            Read.List->ResourceBarrier(1, &B);
            SMILE_HR(Read.List->Close());
            ID3D12CommandList* Lists[]{Read.List.Get()};
            R.Backend->DirectQueue.Native()->ExecuteCommandLists(1, Lists);
            return Read;
        }
        static FGpuInstanceGeo ExpectedInstanceGeo(Renderer& R, const FRenderable& Obj) {
            const u32 Mesh = R.MeshTable.RowOf(Obj.Mesh);
            return FGpuInstanceGeo{
                .TriangleSrv = R.MeshTable.GeometrySlotOf(Obj.Mesh) + 2u,
                .MeshSrv = R.MeshTable.Srv(), .MeshId = Mesh,
                .MaterialSrv = R.MaterialTable.Srv(), .MaterialId = R.MaterialTable.RowOf(Obj.Material)
            };
        }
        static void CollectCompletedSceneSlots(Renderer& R) {
            Drain(R);
            R.GetScene().GpuSlots().Collect(R.CompletedFenceSet());
        }
        static void CheckDevice(Renderer& R) {
            if (FAILED(R.Backend->Device.Native()->GetDeviceRemovedReason()))
                throw std::runtime_error("device removed during identity integration");
        }
        static std::vector<u8> ReadPixels(Renderer& R, ID3D12Resource* Texture,
            D3D12_RESOURCE_STATES State, u32 BytesPerPixel) {
            Drain(R);
            auto Hr=[](HRESULT H){if(FAILED(H)) throw std::runtime_error("selection pixel readback failed");};
            const auto Desc=Texture->GetDesc();
            if(Desc.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D || Desc.DepthOrArraySize!=1)
                throw std::runtime_error("selection fixture expects a single 2D texture");
            D3D12_PLACED_SUBRESOURCE_FOOTPRINT Layout{}; UINT64 Row=0,Bytes=0;
            auto* Device=R.Backend->Device.Native();
            Device->GetCopyableFootprints(&Desc,0,1,0,&Layout,nullptr,&Row,&Bytes);
            if(Row!=Desc.Width*BytesPerPixel) throw std::runtime_error("selection readback texel size differs");
            auto Readback=GpuResources::CreateReadbackBuffer(Device,Bytes);
            Microsoft::WRL::ComPtr<ID3D12CommandAllocator> Allocator;
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> List;
            Hr(Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&Allocator)));
            Hr(Device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,Allocator.Get(),nullptr,IID_PPV_ARGS(&List)));
            D3D12_RESOURCE_BARRIER B{}; B.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            B.Transition={Texture,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,State,D3D12_RESOURCE_STATE_COPY_SOURCE};
            List->ResourceBarrier(1,&B);
            D3D12_TEXTURE_COPY_LOCATION Dst{},Src{};
            Dst.pResource=Readback.Get();Dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;Dst.PlacedFootprint=Layout;
            Src.pResource=Texture;Src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            List->CopyTextureRegion(&Dst,0,0,0,&Src,nullptr);
            std::swap(B.Transition.StateBefore,B.Transition.StateAfter);List->ResourceBarrier(1,&B);
            Hr(List->Close());ID3D12CommandList* Lists[]{List.Get()};R.Backend->DirectQueue.ExecuteAndSync(Lists,1);
            std::vector<u8> Out(static_cast<size_t>(Desc.Width)*Desc.Height*BytesPerPixel);
            void* Mapped=nullptr;const D3D12_RANGE Range{0,static_cast<SIZE_T>(Bytes)};Hr(Readback->Map(0,&Range,&Mapped));
            for(u32 Y=0;Y<Desc.Height;++Y)std::memcpy(Out.data()+static_cast<size_t>(Y)*Row,
                static_cast<const u8*>(Mapped)+Layout.Offset+static_cast<size_t>(Y)*Layout.Footprint.RowPitch,static_cast<size_t>(Row));
            const D3D12_RANGE Empty{};Readback->Unmap(0,&Empty);return Out;
        }
        static std::vector<u8> OutlineMask(Renderer& R) {
            return ReadPixels(R,R.SelectionOutline.MaskTarget.Get(),R.SelectionOutline.MaskState,1);
        }
        struct FOverlayPixels { std::vector<u8> Actual, WithoutOverlay; };
        static FOverlayPixels OverlayPixels(Renderer& R) {
            if(R.UseTAA||R.Upscaler!=EUpscaler::None||R.FlickerMode!=0)
                throw std::runtime_error("selection color fixture requires direct HDR tonemap without temporal resolve");
            R.RenderFrame();CheckDevice(R);
            FOverlayPixels Out;
            Out.Actual=ReadPixels(R,R.Backend->SwapChain.CurrentBackBuffer(),D3D12_RESOURCE_STATE_PRESENT,4);
            // Re-tonemap the SAME frame/HDR to a separate target, never another RenderFrame.
            // A selected-object positive control below must differ, so copying the actual
            // backbuffer twice cannot make the cleared-selection comparison falsely green.
            auto* Device=R.Backend->Device.Native();
            const u32 W=R.Backend->SwapChain.GetWidth(),H=R.Backend->SwapChain.GetHeight();
            auto Target=GpuResources::CreateTex2D(Device,W,H,FSwapChain::kFormat,D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                D3D12_RESOURCE_STATE_RENDER_TARGET,EVramCategory::Misc,nullptr,1,1,"Selection test tonemap reference");
            FDescriptorHeap Rtv;Rtv.Initialize(Device,D3D12_DESCRIPTOR_HEAP_TYPE_RTV,1,false);
            Device->CreateRenderTargetView(Target.Get(),nullptr,Rtv.CpuHandle(0));
            auto Hr=[](HRESULT H){if(FAILED(H))throw std::runtime_error("selection tonemap reference failed");};
            Microsoft::WRL::ComPtr<ID3D12CommandAllocator> Allocator;
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> List;
            Hr(Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&Allocator)));
            Hr(Device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,Allocator.Get(),nullptr,IID_PPV_ARGS(&List)));
            ID3D12DescriptorHeap* Heaps[]{R.Backend->SRVHeap.Native()};List->SetDescriptorHeaps(1,Heaps);
            R.PostProcessor.Execute(List.Get(),R.Backend->SRVHeap,R.Targets.HDRColorBuffer.Get(),Rtv.CpuHandle(0),
                R.Targets.HDRSRVSlot,R.Backend->DirectQueue.FrameIndex(),W,H);
            Hr(List->Close());ID3D12CommandList* Lists[]{List.Get()};R.Backend->DirectQueue.ExecuteAndSync(Lists,1);
            Out.WithoutOverlay=ReadPixels(R,Target.Get(),D3D12_RESOURCE_STATE_RENDER_TARGET,4);
            R.PresentFrame();return Out;
        }
        static FObjectPicker::FPickIdentity CopiedPick(Renderer& R) {
            Drain(R);auto& P=R.ObjectPicker;
            if(P.State!=FObjectPicker::EState::Copied)throw std::runtime_error("selection test needs a copied, unconsumed pick");
            u32 Raw=0;void* Data=nullptr;const D3D12_RANGE Range{0,sizeof(Raw)};
            if(FAILED(P.Readback->Map(0,&Range,&Data)))throw std::runtime_error("pending pick map failed");
            std::memcpy(&Raw,Data,sizeof(Raw));const D3D12_RANGE Empty{};P.Readback->Unmap(0,&Empty);
            if(!Raw||Raw>P.PickIdentities.size())throw std::runtime_error("pending pick must contain a real nonzero hit");
            return P.PickIdentities[Raw-1];
        }
        static void PrepareInstancesWithoutRecordingFrame(Renderer& R) {
            auto& Scene = R.SceneState->Scene;
            R.SceneState->DrawLists.CaptureEdits(Scene);
            R.InstanceTable.PrepareFrame(Scene, R.MeshTable, R.MaterialTable, R.ActiveMaterial);
        }
        static std::span<const FGpuCandidateId> SpatialSourceIds(const Renderer& R) {
            return R.IndirectMainView.SourceIds();
        }
        static bool SpatialCandidateBufferMatches(Renderer& R) {
            const auto Ids = SpatialSourceIds(R);
            const auto Words = ReadBufferWords(R, R.IndirectMainView.CandidateResource(),
                                               FGpuTableStorage::kShaderReadState);
            if (Ids.size() > Words.size() / 2) return false;
            for (size_t Row = 0; Row < Ids.size(); ++Row)
                if (Words[Row * 2] != Ids[Row].Slot || Words[Row * 2 + 1] != Ids[Row].Generation)
                    return false;
            return true;
        }
        static const FGpuMainViewStats& SpatialStats(const Renderer& R) {
            return R.IndirectMainView.Stats();
        }
        static std::array<FGpuMainViewGpuCounters, 3> TemporalDepthCounters(Renderer& R) {
            Drain(R);
            auto& Main = R.IndirectMainView;
            Main.CollectFrame(R.Backend->DirectQueue.FrameIndex());
            return {Main.ViewCounters(0), Main.ViewCounters(2), Main.ViewCounters(1)};
        }
        static u64 AddSpatialTestCards(Renderer& R, u64 Template, const Vec3& Center) {
            Drain(R);
            auto& Scene = R.SceneState->Scene;
            auto Card = *Scene.FindRenderable(Template);
            Card.Mobility = EMobility::Dynamic;
            u64 Mover = 0;
            for (u32 I = 0; I < 256; ++I) {
                Card.Transform.Position = Center + Vec3{ 280 + static_cast<f32>(I % 16u) * 7,
                                                        2, static_cast<f32>(I / 16u) * 7 };
                Card.RefreshWorldBounds();
                const u64 Id = Scene.AddRenderable(Card).Id;
                if (I == 0) Mover = Id;
            }
            R.BuildRaytracingScene();
            R.SetupGIForScene(R.SceneState->BoundsMin, R.SceneState->BoundsMax);
            R.Settings().NotifySceneStructureChanged();
            return Mover;
        }
        static u32 MainSlotOutcome(Renderer& R, FGpuSceneHandle Handle) {
            Drain(R);const auto& C=R.IndirectMainView.Candidates();const auto Ids=C.InstanceIds();
            const auto I=std::find_if(Ids.begin(),Ids.end(),[&](const auto& Id){return Id.Slot==Handle.Slot&&Id.Generation==Handle.Generation;});
            if(I==Ids.end()||C.Ranges().size()!=1||C.Ranges()[0].FirstCandidate!=0||C.Ranges()[0].CandidateCount!=Ids.size())
                throw std::runtime_error("selection fixture needs its handle in the single positional candidate range");
            const u64 Offset=static_cast<u64>(I-Ids.begin())*sizeof(u32);
            auto* Source=R.IndirectMainView.ExpandedSlots();auto* Device=R.Backend->Device.Native();
            auto Readback=GpuResources::CreateReadbackBuffer(Device,sizeof(u32));
            auto Hr=[](HRESULT H){if(FAILED(H))throw std::runtime_error("selection slot outcome readback failed");};
            Microsoft::WRL::ComPtr<ID3D12CommandAllocator> Allocator;
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> List;
            Hr(Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&Allocator)));
            Hr(Device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,Allocator.Get(),nullptr,IID_PPV_ARGS(&List)));
            D3D12_RESOURCE_BARRIER B{};B.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            B.Transition={Source,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,FGpuIndirectMainView::kExpandedRestState,D3D12_RESOURCE_STATE_COPY_SOURCE};
            List->ResourceBarrier(1,&B);List->CopyBufferRegion(Readback.Get(),0,Source,Offset,sizeof(u32));
            std::swap(B.Transition.StateBefore,B.Transition.StateAfter);List->ResourceBarrier(1,&B);Hr(List->Close());
            ID3D12CommandList* Lists[]{List.Get()};R.Backend->DirectQueue.ExecuteAndSync(Lists,1);
            u32 Out=0;void* Data=nullptr;const D3D12_RANGE Range{0,sizeof(Out)};Hr(Readback->Map(0,&Range,&Data));
            std::memcpy(&Out,Data,sizeof(Out));const D3D12_RANGE Empty{};Readback->Unmap(0,&Empty);return Out;
        }
        static std::array<u64,3> InstallSelectionFixture(Renderer& R) {
            Drain(R);auto& Scene=R.SceneState->Scene;
            for(auto& Item:Scene.Renderables())Item.Visible=false;
            for(auto& Light:Scene.Lights())Light.Enabled=false;
            Scene.BumpStaticCastersVersion();
            auto* Mesh=Scene.AddMesh(R.Backend->Device.Native(),FMesh::CreateCube());
            auto Mat=std::make_unique<FMaterial>();Mat->Constants.BaseColorFactor={0.4f,0.7f,0.2f,1};
            Mat->Finalize(R.Backend->Device.Native(),R.Backend->SRVHeap);
            std::array<u64,3> Ids{};
            const Vec3 Positions[]{{0,0,30},{-2,0,0},{2,0,0}};
            for(u32 I=0;I<3;++I){
                FRenderable Item;Item.Name="Selection identity fixture "+std::to_string(I);
                Item.Mesh=Mesh;Item.Material=Mat.get();Item.LocalAABBMin={-0.5f,-0.5f,-0.5f};Item.LocalAABBMax={0.5f,0.5f,0.5f};
                Item.Transform.Position=Positions[I];Item.RefreshWorldBounds();Ids[I]=Scene.AddRenderable(Item).Id;
            }
            R.ImportedMaterials.push_back(std::move(Mat));R.BuildRaytracingScene();
            R.SetupGIForScene(R.SceneState->BoundsMin,R.SceneState->BoundsMax);R.Settings().NotifySceneStructureChanged();return Ids;
        }
        static void SunBatchCapacity(Renderer& R, bool Refuse) {
            Drain(R);
            R.IndirectSun.Setup(R.Backend->Device.Native(), R.Backend->SRVHeap,
                R.InstanceTable.Capacity(), Refuse ? 0u : static_cast<u32>(R.MeshTable.GeometryPools().size()));
        }
        static FGpuMainViewStats SunWork(const Renderer& R) { return R.IndirectSun.Stats(); }
        static u32 SunSpatialRejected(const Renderer& R) {
            u32 N = 0;
            for (u32 V = 0; V < FSunShadows::kNumCascades * 2; ++V) {
                const auto& C = R.IndirectSun.ViewCounters(V);
                if (C.Valid) N += C.Classify[GpuClassifyFrustumRejected] + C.Classify[GpuClassifyPassRejected] +
                    C.Classify[GpuClassifySizeRejected];
            }
            return N;
        }
        // Actual four-cascade depth, not draw counters: a fallback that draws nothing must fail.
        // Independent copy list on the same direct queue; the renderer's frame/list stays closed.
        static std::vector<u16> SunDepth(Renderer& R) {
            Drain(R);
            auto Hr = [](HRESULT Result) {
                if (FAILED(Result)) throw std::runtime_error("sun depth readback failed");
            };
            auto* Device = R.Backend->Device.Native();
            auto* Depth = R.SunShadows.DepthArray.Get();
            const auto Desc = Depth->GetDesc();
            if (Desc.Format != DXGI_FORMAT_R16_TYPELESS)
                throw std::runtime_error("sun readback expects the actual D16 shadow layout");
            std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT, FSunShadows::kNumCascades> Footprints{};
            std::array<UINT, FSunShadows::kNumCascades> Rows{};
            UINT64 Bytes = 0;
            Device->GetCopyableFootprints(&Desc, 0, FSunShadows::kNumCascades, 0,
                Footprints.data(), Rows.data(), nullptr, &Bytes);
            auto Readback = GpuResources::CreateReadbackBuffer(Device, Bytes);
            Microsoft::WRL::ComPtr<ID3D12CommandAllocator> Allocator;
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> List;
            Hr(Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&Allocator)));
            Hr(Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator.Get(), nullptr,
                                        IID_PPV_ARGS(&List)));
            D3D12_RESOURCE_BARRIER Barrier{};
            Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            Barrier.Transition = {Depth, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_SOURCE};
            List->ResourceBarrier(1, &Barrier);
            for (u32 C = 0; C < FSunShadows::kNumCascades; ++C) {
                D3D12_TEXTURE_COPY_LOCATION Dst{}, Src{};
                Dst.pResource = Readback.Get(); Dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                Dst.PlacedFootprint = Footprints[C];
                Src.pResource = Depth; Src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                Src.SubresourceIndex = C;
                List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
            }
            std::swap(Barrier.Transition.StateBefore, Barrier.Transition.StateAfter);
            List->ResourceBarrier(1, &Barrier);
            Hr(List->Close());
            ID3D12CommandList* Lists[]{List.Get()};
            R.Backend->DirectQueue.ExecuteAndSync(Lists, 1);
            const size_t Width = static_cast<size_t>(Desc.Width);
            std::vector<u16> Out(Width * Desc.Height * FSunShadows::kNumCascades);
            void* Mapped = nullptr;
            D3D12_RANGE Range{0, static_cast<SIZE_T>(Bytes)};
            Hr(Readback->Map(0, &Range, &Mapped));
            for (u32 C = 0; C < FSunShadows::kNumCascades; ++C)
                for (u32 Y = 0; Y < Rows[C]; ++Y)
                    std::memcpy(Out.data() + (C * Desc.Height + Y) * Width,
                        static_cast<const u8*>(Mapped) + Footprints[C].Offset +
                            static_cast<size_t>(Y) * Footprints[C].Footprint.RowPitch,
                        Width * sizeof(u16));
            const D3D12_RANGE Empty{};
            Readback->Unmap(0, &Empty);
            return Out;
        }
        static void ResetLocalSlots(Renderer& R) { Drain(R); R.LocalShadows.ResetSlots(); }
        struct FAlphaCards { FMaterial* Masked; u64 BlendId; u64 MaskedId; };
        static FAlphaCards InstallAlphaCards(Renderer& R, const Vec3& Center) {
            Drain(R);
            auto& Scene = R.SceneState->Scene;
            for (auto& Item : Scene.Renderables()) Item.Visible = false;
            Scene.BumpStaticCastersVersion();
            FTextureCPUData Alpha;
            Alpha.Width = Alpha.Height = 64;
            auto& Mip = Alpha.Mips.emplace_back();
            Mip.Width = Mip.Height = 64;
            Mip.Pixels.assign(64 * 64 * 4, 255u);
            for (u32 Y = 0; Y < 64; ++Y)
                for (u32 X = 0; X < 32; ++X) Mip.Pixels[(Y*64+X)*4+3] = 0u;
            auto Texture = std::make_unique<FTexture>(FTexture::CreateFromCPU(R.Backend->Device.Native(),
                R.Backend->UploadQueue, R.Backend->SRVHeap, Alpha));
            R.Backend->UploadQueue.WaitIdle();
            FTexture* TexturePtr = Texture.get();
            R.ImportedTextures.push_back(std::move(Texture));
            const FMesh Plane = FMesh::CreatePlane(6.0f);
            auto* Mesh = Scene.AddMesh(R.Backend->Device.Native(), Plane);
            FAlphaCards Out{};
            for (u32 Class = 0; Class < 4; ++Class) {
                auto Mat = std::make_unique<FMaterial>();
                Mat->TwoSided = Class == 1;
                Mat->Blend = Class == 3;
                Mat->Constants.AlphaTest = Class == 2;
                Mat->Constants.BaseColorFactor = {0.2f + Class*0.2f, 0.8f - Class*0.1f, 0.3f, 1};
                Mat->Constants.MetallicFactor = 0.2f + Class*0.2f;
                Mat->Constants.RoughnessFactor = 0.3f + Class*0.1f;
                if (Class == 2) Mat->Albedo = TexturePtr;
                Mat->Finalize(R.Backend->Device.Native(), R.Backend->SRVHeap);
                FRenderable Item;
                Item.Name = "Shadow alpha card " + std::to_string(Class);
                Item.Mesh = Mesh; Item.Material = Mat.get();
                Item.LocalAABBMin = {-3, -0.01f, -3}; Item.LocalAABBMax = {3, 0.01f, 3};
                Item.Transform.Position = Center + Vec3{static_cast<f32>(Class)*8-12, 2, 0};
                Item.RefreshWorldBounds();
                if (Class == 2) {
                    Item.OpacityMicromap = FOpacityMicromapBaker::Bake(Plane, &Alpha, 1.0f, 0.5f, false);
                    if (!Item.OpacityMicromap || !Item.OpacityMicromap->Valid())
                        throw std::runtime_error("alpha-card fixture requires a valid OMM");
                    Item.OpacityMicromap->BakedInputs = FOmmInputKey::From(Mesh, Mat.get());
                    Out.Masked = Mat.get();
                }
                const u64 Id = Scene.AddRenderable(Item).Id;
                if (Class == 2) Out.MaskedId = Id;
                if (Class == 3) Out.BlendId = Id;
                R.ImportedMaterials.push_back(std::move(Mat));
            }
            R.BuildRaytracingScene();
            // Build replaces InstanceGeo/TLAS resources: every RT descriptor owner must follow,
            // just as in a production scene rebuild. Reusing the old GI bindings is a device fault.
            R.SetupGIForScene(R.SceneState->BoundsMin, R.SceneState->BoundsMax);
            R.Settings().NotifySceneStructureChanged();
            return Out;
        }
        // Depth, the three canonical G-buffer RTs, prepass normal and velocity. Read actual
        // resources rather than final lighting/TAA, whose histories vary between A/B frames.
        static std::array<std::vector<u32>,6> MainGeometry(Renderer& R) {
            Drain(R);
            auto Hr = [](HRESULT H) { if(FAILED(H)) throw std::runtime_error("main geometry readback failed"); };
            auto* Device = R.Backend->Device.Native();
            ID3D12Resource* Resources[]{R.Targets.DepthBuffer.Get(), R.GBuffer.Resource(0),
                R.GBuffer.Resource(1), R.GBuffer.Resource(2), R.Targets.NormalBuffer.Get(),
                R.Targets.VelocityBuffer.Get()};
            const D3D12_RESOURCE_STATES States[]{D3D12_RESOURCE_STATE_DEPTH_WRITE,
                D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COMMON,D3D12_RESOURCE_STATE_COMMON,
                R.Targets.NormalBufferState,R.Targets.VelocityState};
            std::array<Microsoft::WRL::ComPtr<ID3D12Resource>,6> Readbacks;
            std::array<D3D12_PLACED_SUBRESOURCE_FOOTPRINT,6> Layouts{};
            std::array<UINT64,6> Sizes{};
            Microsoft::WRL::ComPtr<ID3D12CommandAllocator> Allocator;
            Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> List;
            Hr(Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,IID_PPV_ARGS(&Allocator)));
            Hr(Device->CreateCommandList(0,D3D12_COMMAND_LIST_TYPE_DIRECT,Allocator.Get(),nullptr,IID_PPV_ARGS(&List)));
            auto Transition = [&](u32 I,bool Restore) {
                D3D12_RESOURCE_BARRIER B{}; B.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                B.Transition={Resources[I],D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                    States[I],D3D12_RESOURCE_STATE_COPY_SOURCE};
                if(Restore) std::swap(B.Transition.StateBefore,B.Transition.StateAfter);
                if(B.Transition.StateBefore!=B.Transition.StateAfter) List->ResourceBarrier(1,&B);
            };
            R.GBuffer.TransitionToRead(List.Get(),D3D12_RESOURCE_STATE_COPY_SOURCE);
            for(u32 I: {0u,4u,5u}) Transition(I,false);
            for(u32 I=0;I<6;++I) {
                const auto Desc=Resources[I]->GetDesc(); UINT64 RowBytes=0;
                Device->GetCopyableFootprints(&Desc,0,1,0,&Layouts[I],nullptr,&RowBytes,&Sizes[I]);
                if(RowBytes!=Desc.Width*sizeof(u32)) throw std::runtime_error("main geometry fixture needs four-byte texels");
                Readbacks[I]=GpuResources::CreateReadbackBuffer(Device,Sizes[I]);
                D3D12_TEXTURE_COPY_LOCATION Dst{},Src{};
                Dst.pResource=Readbacks[I].Get();Dst.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;Dst.PlacedFootprint=Layouts[I];
                Src.pResource=Resources[I];Src.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                List->CopyTextureRegion(&Dst,0,0,0,&Src,nullptr);
            }
            R.GBuffer.TransitionToRead(List.Get(),D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE|D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            for(u32 I: {0u,4u,5u}) Transition(I,true);
            Hr(List->Close());ID3D12CommandList* Lists[]{List.Get()};R.Backend->DirectQueue.ExecuteAndSync(Lists,1);
            std::array<std::vector<u32>,6> Out;
            for(u32 I=0;I<6;++I) {
                const auto Desc=Resources[I]->GetDesc();Out[I].resize(static_cast<size_t>(Desc.Width)*Desc.Height);
                void* Data=nullptr; const D3D12_RANGE Range{0,static_cast<SIZE_T>(Sizes[I])};
                Hr(Readbacks[I]->Map(0,&Range,&Data));
                for(u32 Y=0;Y<Desc.Height;++Y) std::memcpy(Out[I].data()+Y*Desc.Width,
                    static_cast<const u8*>(Data)+Layouts[I].Offset+Y*Layouts[I].Footprint.RowPitch,
                    static_cast<size_t>(Desc.Width)*sizeof(u32));
                const D3D12_RANGE Empty{};Readbacks[I]->Unmap(0,&Empty);
            }
            return Out;
        }
        static FGpuMainViewStats LocalStreamStats(const Renderer& R) { return R.IndirectLocal.Stats(); }
        static u32 MaterialRow(Renderer& R, const FMaterial* M) { return R.MaterialTable.RowOf(M); }
        static u32 LocalSpotFrustumRejected(const Renderer& R) {
            u32 Rejected = 0;
            for (u32 S = 0; S < FLocalShadows::kMaxShadows; ++S)
                if (R.LocalShadows.SpotOwnerAt(S))
                    Rejected += R.IndirectLocal.ViewCounters(S).Classify[GpuClassifyFrustumRejected];
            return Rejected;
        }
        static void LocalBatchCapacity(Renderer& R, bool Refuse) {
            Drain(R);
            R.IndirectLocal.Setup(R.Backend->Device.Native(), R.Backend->SRVHeap,
                R.InstanceTable.Capacity(), Refuse ? 0u : static_cast<u32>(R.MeshTable.GeometryPools().size()));
        }
        struct FLocalDepth {
            std::vector<u32> Spot, Cube;
            bool operator==(const FLocalDepth&) const = default;
        };
        static FLocalDepth LocalDepth(Renderer& R) {
            Drain(R);
            auto Read = [&](ID3D12Resource* Texture, D3D12_RESOURCE_STATES State, const std::vector<u32>& Slices) {
                auto Hr = [](HRESULT H) { if (FAILED(H)) throw std::runtime_error("local depth readback failed"); };
                const auto Desc = Texture->GetDesc();
                if (Desc.Format != DXGI_FORMAT_R32_TYPELESS || Slices.empty())
                    throw std::runtime_error("local depth fixture requires owned D32 slices");
                auto* Device = R.Backend->Device.Native();
                std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> Layouts(Desc.DepthOrArraySize);
                UINT64 Bytes = 0;
                Device->GetCopyableFootprints(&Desc, 0, Desc.DepthOrArraySize, 0, Layouts.data(), nullptr, nullptr, &Bytes);
                auto Readback = GpuResources::CreateReadbackBuffer(Device, Bytes);
                Microsoft::WRL::ComPtr<ID3D12CommandAllocator> Allocator;
                Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> List;
                Hr(Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&Allocator)));
                Hr(Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator.Get(), nullptr, IID_PPV_ARGS(&List)));
                D3D12_RESOURCE_BARRIER B{};
                B.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                B.Transition = {Texture, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, State, D3D12_RESOURCE_STATE_COPY_SOURCE};
                List->ResourceBarrier(1, &B);
                for (u32 S : Slices) {
                    D3D12_TEXTURE_COPY_LOCATION Dst{}, Src{};
                    Dst.pResource = Readback.Get(); Dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
                    Dst.PlacedFootprint = Layouts.at(S);
                    Src.pResource = Texture; Src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; Src.SubresourceIndex = S;
                    List->CopyTextureRegion(&Dst, 0, 0, 0, &Src, nullptr);
                }
                std::swap(B.Transition.StateBefore, B.Transition.StateAfter);
                List->ResourceBarrier(1, &B); Hr(List->Close());
                ID3D12CommandList* Lists[]{List.Get()}; R.Backend->DirectQueue.ExecuteAndSync(Lists, 1);
                const size_t Width = static_cast<size_t>(Desc.Width), Pixels = Width * Desc.Height;
                std::vector<u32> Out(Pixels * Slices.size());
                void* Mapped = nullptr; const D3D12_RANGE Range{0,static_cast<SIZE_T>(Bytes)};
                Hr(Readback->Map(0,&Range,&Mapped));
                for (size_t I=0; I<Slices.size(); ++I)
                    for (u32 Y=0; Y<Desc.Height; ++Y)
                        std::memcpy(Out.data()+I*Pixels+Y*Width,
                            static_cast<const u8*>(Mapped)+Layouts[Slices[I]].Offset+
                                static_cast<size_t>(Y)*Layouts[Slices[I]].Footprint.RowPitch, Width*sizeof(u32));
                const D3D12_RANGE Empty{}; Readback->Unmap(0,&Empty);
                return Out;
            };
            std::vector<u32> Spots, Cubes;
            for (u32 S=0; S<FLocalShadows::kMaxShadows; ++S)
                if (R.LocalShadows.SpotOwnerAt(S)) Spots.push_back(S);
            for (u32 C=0; C<FLocalShadows::kMaxCubeShadows; ++C)
                if (R.LocalShadows.CubeOwnerAt(C)) for(u32 F=0; F<6; ++F) Cubes.push_back(C*6+F);
            return {Read(R.LocalShadows.DepthArray.Get(),R.LocalShadows.ArrayState,Spots),
                    Read(R.LocalShadows.CubeArray.Get(),R.LocalShadows.CubeState,Cubes)};
        }
    };
}
using namespace Smile;
namespace {
    void Require(bool Condition, const char* Message) {
        if (!Condition) throw std::runtime_error(Message);
    }
    struct FWindow {
        HWND Handle = nullptr;
        FWindow() {
            Handle = CreateWindowExW(0, L"STATIC", L"Smile identity test", WS_OVERLAPPED,
                                     0, 0, 640, 360, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            Require(Handle != nullptr, "CreateWindowEx failed");
            // Deliberately never shown: this is a renderer test, not a user editor window.
        }
        ~FWindow() { if (Handle) DestroyWindow(Handle); }
    };
    void Frames(Renderer& R, unsigned Count) {
        for (unsigned i = 0; i < Count; ++i) {
            R.RenderFrame();
            R.PresentFrame();
            FRendererIdentityTestAccess::CheckDevice(R);
        }
    }
    bool Same(const Mat44& A, const Mat44& B) { return std::memcmp(&A, &B, sizeof A) == 0; }

    void CaptureStreamingPage(Renderer& R, const std::wstring& ScenePath,
                              const std::filesystem::path& Output) {
        auto& S = R.Settings();
        S.SetUseTAA(false);
        S.SetUseWater(false);
        S.SetUseGI(false);
        S.SetUseReflections(false);
        S.SetUseSunShadows(true);
        Require(R.LoadCookedScene(ScenePath), "could not load the visual streaming scene");
        S.SetBindlessMaterials(true);
        S.SetBindlessTransforms(true);
        S.SetGpuIndirectMainView(true);
        Require(S.GetGpuIndirectMainView(), "visual streaming scene needs the GPU-driven path");
        auto& Pages = R.GetScene().InstancePages();
        constexpr u64 Page = 101;
        Require(Pages.AutomaticallyPublishes() && Pages.Source(Page).has_value(),
                "visual streaming scene needs catalog page 101");

        const Vec3 Pose{2.35f, 3.15f, 72.5f};
        auto SameCamera = [&] { R.SetCameraPose(Pose, -5.0f, 179.0f); };
        auto Capture = [&](const char* Label) {
            FCaptureRequest Request;
            Request.OutputDir = Output.wstring();
            Request.Label = Label;
            Request.SceneName = "Emerald Square / geometry streaming";
            Request.WarmupFrames = 32;
            Request.PinTimeOfDayHours = 10;
            Request.Preset = ECapturePreset::Gameplay;
            Require(R.RequestCapture(Request), "streaming screenshot was refused");
            FFrameCapture::FResult Result;
            bool Complete = false;
            for (u32 Frame = 0; Frame < 96 && !Complete; ++Frame) {
                Frames(R, 1);
                Complete = R.ConsumeCaptureResult(Result);
            }
            if (!Complete || !Result.Success) {
                std::cerr << "Capture failure for " << Label << ": " << Result.Error << '\n';
                throw std::runtime_error("could not capture the streaming scene");
            }
            std::wcout << L"CAPTURE " << Result.PngPath << L'\n';
        };

        // Finish the base scene's asynchronous mesh-light publication outside
        // the requested cell, since a lighting change cancels capture warmup.
        const Vec3 Away = Pose + Vec3{256, 0, 0};
        R.SetCameraPose(Away, -5.0f, 179.0f);
        Frames(R, 96);
        SameCamera();
        Capture("01-before-admission");
        Require(Pages.ResidentIds(Page).empty() && R.CameraGeometryStreamingStats().ReadsStarted == 0,
                "before screenshot unexpectedly contains streamed instances");
        for (u32 Frame = 0; Frame < 192 && Pages.ResidentIds(Page).empty(); ++Frame) {
            Frames(R, 1);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        Require(Pages.ResidentIds(Page).size() == Pages.Source(Page)->Instances &&
                    R.CameraGeometryStreamingStats().ReadsStarted == 1,
                "streamed instances failed to become resident for capture");
        Frames(R, 8);
        Capture("02-page-resident");

        R.SetCameraPose(Away, -5.0f, 179.0f);
        const auto EvictionComplete = [&] {
            const auto Stats = R.CameraGeometryStreamingStats();
            return Pages.ResidentIds(Page).empty() && Stats.ActiveAssets == 0 &&
                Stats.GeometryBytes == 0 && Stats.BlasBytes == 0;
        };
        for (u32 Frame = 0; Frame < 192 && !EvictionComplete(); ++Frame) Frames(R, 1);
        Require(EvictionComplete(), "streamed geometry did not evict and return its budget");
        Frames(R, 8);
        SameCamera();
        Capture("03-after-eviction");
        Require(Pages.ResidentIds(Page).empty() && R.CameraGeometryStreamingStats().ReadsStarted == 1,
                "the comparison capture must finish before readmission");
    }
}
int wmain(int Argc, wchar_t** Argv) try {
    const bool VisualStreaming = Argc == 4 && std::wstring_view(Argv[1]) == L"--streaming-captures";
    Require(Argc == 2 || VisualStreaming,
            "usage: SmileRendererIdentityTests <synthetic.sscene> or --streaming-captures <scene> <dir>");
    FWindow Window;
    Renderer R;
    R.Initialize(Window.Handle, VisualStreaming ? 1280 : 640, VisualStreaming ? 720 : 360);
    auto& Settings = R.Settings();
    Settings.SetVSync(false);
    Settings.SetUpscaler(EUpscaler::None);
    Settings.SetDenoiser(EDenoiser::NRD);
    Settings.SetUseGI(true);
    Settings.SetUseReSTIRGI(true);
    Settings.SetUseReSTIRDI(true);
    Settings.SetUseReflections(true);
    Settings.SetOcclusionCulling(true);
    if (VisualStreaming) {
        CaptureStreamingPage(R, Argv[2], Argv[3]);
        R.Shutdown();
        return 0;
    }
    Require(R.LoadCookedScene(Argv[1]), "scene load failed");
    auto& Scene = R.GetScene();
    Require(Scene.Renderables().size() >= 8, "integration needs at least eight objects");
    R.SetCameraPose({0, 30, -120}, -12, 0);
    Frames(R, 8);
    // Exercise the production manifest collector. Camera's public contract already uses
    // degrees; another radians-to-degrees conversion corrupts provenance without changing pixels.
    const auto SavedPosition=R.GetCameraPos();
    const auto SavedPitch=R.GetPitch(),SavedYaw=R.GetYaw();
    for(const auto& Angles:std::array<std::array<float,2>,2>{{{-17.25f,541.5f},{43.75f,-721.25f}}}) {
        R.SetCameraPose(SavedPosition,Angles[0],Angles[1],false);
        const auto Capture=FRendererIdentityTestAccess::CaptureState(R);
        Require(Capture.PitchDeg==Angles[0] && Capture.YawDeg==Angles[1],
            "capture manifest converted camera degrees a second time");
    }
    R.SetCameraPose(SavedPosition,SavedPitch,SavedYaw,false);
    Require(FRendererIdentityTestAccess::History(R), "temporal history never became active");
    const u64 Source = Scene.IdAt(3);
    const u64 Copy = R.DuplicateRenderable(Source);
    Require(Copy && Copy != Source, "duplicate failed");
    Require(Scene.FindRenderable(Copy)->GpuHandle != Scene.FindRenderable(Source)->GpuHandle,
            "duplicate shares source residency");
    Require(FRendererIdentityTestAccess::History(R), "duplicate discarded temporal identity history");
    Frames(R, 4);

    // Find an actual raster hit, then leave another readback for that pixel pending across erase.
    u32 PickX = 0, PickY = 0;
    u64 PickedId = 0;
    for (u32 Y = 60; Y < 340 && !PickedId; Y += 40) {
        for (u32 X = 40; X < 620 && !PickedId; X += 60) {
            R.RequestPick(X, Y);
            Frames(R, 3);
            int Index = -1;
            if (R.TryGetPickResult(Index) && Index >= 0) {
                PickedId = Scene.IdAt(static_cast<u32>(Index));
                PickX = X; PickY = Y;
            }
        }
    }
    Require(PickedId != 0, "picking never hit the synthetic scene");

    const u64 Victim = Scene.IdAt(0) != PickedId ? Scene.IdAt(0) : Scene.IdAt(1);
    const auto OldHandle = Scene.FindRenderable(Victim)->GpuHandle;
    const auto Survivor = Scene.FindRenderable(PickedId)->GpuHandle;
    const Mat44 Fallback = Mat44::Identity();
    const Mat44 Before = FRendererIdentityTestAccess::Previous(R, Survivor, Fallback);
    R.RequestPick(PickX, PickY);
    Frames(R, 1);
    Require(R.RemoveRenderable(Victim), "remove failed");
    Require(!Scene.GpuSlots().IsAlive(OldHandle), "removed residency still alive");
    Require(FRendererIdentityTestAccess::History(R), "erase discarded temporal identity history");
    Require(Same(Before, FRendererIdentityTestAccess::Previous(R, Survivor, Fallback)),
            "erase changed survivor model history");
    Frames(R, 3);
    int Resolved = -1;
    Require(R.TryGetPickResult(Resolved), "erase cancelled the pending pick");
    Require(Resolved >= 0 && Scene.IdAt(static_cast<u32>(Resolved)) == PickedId,
            "pending pick resolved to a different object after erase");
    Require(Scene.GpuSlots().RetiredCount() == 0, "frame boundary did not collect retired slots");
    const u64 Reused = R.DuplicateRenderable(Source);
    const auto NewHandle = Scene.FindRenderable(Reused)->GpuHandle;
    Require(NewHandle.Slot == OldHandle.Slot && NewHandle.Generation > OldHandle.Generation,
            "did not exercise slot reuse with a newer generation");
    Frames(R, 4);

    auto ChangeVisibility = [&](bool Visible) {
        auto* Object = Scene.FindRenderable(Reused);
        Object->Visible = Visible;
        Object->Transform.Position.X += 0.25f;
        Object->RefreshWorldBounds();
        Scene.BumpTransformsVersion();
        Scene.BumpStaticCastersVersion();
        Settings.MarkSceneContentDirty();
        Frames(R, 4);
        Require(FRendererIdentityTestAccess::History(R), "visibility discarded temporal history");
    };
    ChangeVisibility(false);
    Require(Scene.FindRenderable(Reused)->RaytracingHandle().Generation == 0,
            "hidden object still enters temporal RT table");
    Mat44 Sentinel = Mat44::Identity(); Sentinel.M[3][0] = 123456;
    Require(!Same(FRendererIdentityTestAccess::Previous(R, NewHandle, Sentinel), Sentinel),
            "hidden object disappeared from the canonical instance table");
    ChangeVisibility(true);
    Require(!Same(FRendererIdentityTestAccess::Previous(R, NewHandle, Sentinel), Sentinel),
            "visible object did not rebuild model history");

    // Mobilidade possui versao propria: nao muda transform nem estrutura. A tabela canonica tem
    // de observar esse canal, ou o bit Dynamic fica congelado enquanto o Outliner mostra outro
    // estado. Este caso nao bumpa TransformsVersion de proposito.
    {
        FRenderable* Object = Scene.FindRenderable(Reused);
        Require(Object != nullptr, "reused object disappeared before mobility check");
        Object->Mobility = EMobility::Dynamic;
        Scene.BumpStaticCastersVersion();
        Frames(R, 2);
        FGpuSceneInstanceMeta Meta{};
        Require(FRendererIdentityTestAccess::Meta(R, NewHandle, Meta),
                "canonical instance meta did not resolve after mobility edit");
        Require((Meta.Flags & GpuSceneInstanceDynamic) != 0,
                "canonical instance meta ignored mobility-only version change");
        Object->Mobility = EMobility::Static;
        Scene.BumpStaticCastersVersion();
        Frames(R, 2);
        Require(FRendererIdentityTestAccess::Meta(R, NewHandle, Meta) &&
                    (Meta.Flags & GpuSceneInstanceDynamic) == 0,
                "canonical instance meta kept stale dynamic flag");
    }

    for (unsigned Position = 0; Position != 3; ++Position) {
        const auto Count = static_cast<u32>(Scene.Renderables().size());
        const u32 Index = Position == 0 ? 0 : Position == 1 ? Count / 2 : Count - 1;
        const auto H = Scene.Renderables()[Index].GpuHandle;
        Require(R.RemoveRenderable(Scene.IdAt(Index)), "first/middle/last erase failed");
        Require(FRendererIdentityTestAccess::History(R), "structural edit reset identity history");
        Frames(R, 4);
        Require(!Scene.GpuSlots().IsAlive(H), "erased handle resurrected");
    }
    const auto Capacity = Scene.GpuSlots().Capacity();
    const auto PreReload = Scene.Renderables()[0].GpuHandle;
    Require(R.LoadCookedScene(Argv[1]), "reload failed");
    Require(&R.GetScene() == &Scene, "reload replaced the scene owner");
    Require(Scene.GpuSlots().Capacity() == Capacity, "reload grew the residency pool");
    Require(!Scene.GpuSlots().IsAlive(PreReload), "reload resurrected an old handle");
    Frames(R, 8);
    Require(FRendererIdentityTestAccess::History(R), "history failed to resume after reload");

    // --- A/B do picking: classico contra transform bindless (Fase 4) -------------------------
    //
    // O picking COMPOE a MVP no vertex shader, e nao a recebe pronta. Se a composicao bindless
    // divergir da classica, o objeto sob o cursor deixa de ser o objeto desenhado ali — e o
    // sintoma e "selecionou o vizinho" numa borda, nao uma tela quebrada.
    //
    // NO FIM e AUTOCONTIDO, com pixel proprio. A primeira versao ficava no meio, reusando o pixel
    // do teste de pick pendente, e derrubava uma assercao 40 linhas ABAIXO: os frames a mais
    // mudavam a fase do jitter, e aquele pixel e marginal. Um bloco de cobertura nova nao pode
    // mudar o resultado da cobertura que ja existia.
    //
    // O TAA sai porque OFF e ON sao medidos em FRAMES diferentes, logo em fases diferentes do
    // jitter: a MVP jitterada move a geometria por fracao de pixel entre as duas medidas, e num
    // pixel de borda isso troca a identidade sem que nada esteja errado.
    {
        const bool TAAWas = Settings.GetUseTAA();
        Settings.SetUseTAA(false);
        Frames(R, 3);

        // Drena ate o resultado chegar: `RequestPick` sai cedo com um pick em voo, entao um
        // resultado nao consumido faria a proxima chamada ser ignorada em silencio.
        auto PickAt = [&](u32 X, u32 Y) -> u64 {
            R.RequestPick(X, Y);
            int Index = -1;
            bool Arrived = false;
            for (unsigned Tries = 0; Tries < 16 && !Arrived; ++Tries) {
                Frames(R, 1);
                Arrived = R.TryGetPickResult(Index);
            }
            Require(Arrived, "pick do A/B nao resolveu; ficaria pendente e engoliria o proximo");
            return Index >= 0 ? Scene.IdAt(static_cast<u32>(Index)) : 0;
        };

        // Um hit qualquer, so para escolher QUAL objeto vai ser transformado.
        u32 HitX = 0, HitY = 0;
        u64 HitId = 0;
        for (u32 Y = 80; Y < 300 && !HitId; Y += 40) {
            for (u32 X = 60; X < 600 && !HitId; X += 24) {
                const u64 Id = PickAt(X, Y);
                if (Id != 0) { HitId = Id; HitX = X; HitY = Y; }
            }
        }
        Require(HitId != 0, "A/B do picking nao achou hit nenhum apos o reload");

        // Escala NAO UNIFORME + rotacao: e onde a ordem do produto e a convencao de linha/coluna
        // divergem. Com escala uniforme as duas composicoes coincidem mesmo estando erradas.
        FRenderable* Skewed = Scene.FindRenderable(HitId);
        Require(Skewed != nullptr, "objeto do A/B sumiu");
        Skewed->Transform.Scale = { 1.7f, 0.6f, 1.15f };
        Skewed->Transform.RotationEuler.Y += 27.0f;
        Skewed->RefreshWorldBounds();
        Scene.BumpTransformsVersion();
        Scene.BumpStaticCastersVersion();
        Frames(R, 3);

        // REACHA o objeto DEPOIS da transformacao, no classico. O pixel de antes pode ter deixado
        // de acerta-lo — a transformacao muda a silhueta — e comparar um pixel que virou FUNDO
        // com o mesmo pixel de fundo no bindless daria verde sem exercitar nada. Este teste ja
        // teve exatamente esse defeito.
        auto FindPixelFor = [&](u64 Id, u32& OutX, u32& OutY) -> bool {
            if (PickAt(HitX, HitY) == Id) { OutX = HitX; OutY = HitY; return true; }
            // Cruz em torno do hit original: a transformacao mexe em escala e rotacao, e nao na
            // posicao, entao a pegada de tela continua sobreposta. Limitada de proposito — este e
            // um teste de hardware e cada pick custa frames.
            for (i32 D = 3; D <= 60; D += 3) {
                const i32 Xs[4] = { static_cast<i32>(HitX) + D, static_cast<i32>(HitX) - D,
                                    static_cast<i32>(HitX),     static_cast<i32>(HitX) };
                const i32 Ys[4] = { static_cast<i32>(HitY),     static_cast<i32>(HitY),
                                    static_cast<i32>(HitY) + D, static_cast<i32>(HitY) - D };
                for (int K = 0; K < 4; ++K) {
                    if (Xs[K] < 1 || Xs[K] > 630 || Ys[K] < 1 || Ys[K] > 350) continue;
                    const u32 X = static_cast<u32>(Xs[K]), Y = static_cast<u32>(Ys[K]);
                    if (PickAt(X, Y) == Id) { OutX = X; OutY = Y; return true; }
                }
            }
            return false;
        };

        u32 SkewX = 0, SkewY = 0;
        Require(FindPixelFor(HitId, SkewX, SkewY),
                "caso de escala nao uniforme perdeu o objeto e compararia fundo com fundo");
        const u64 SkewedClassic = PickAt(SkewX, SkewY);
        Require(SkewedClassic == HitId,
                "o pixel do caso transformado nao resolve para o objeto transformado");

        // Borda ADJACENTE de verdade, achada DEPOIS da transformacao e a partir do proprio objeto
        // transformado: caminha de um em um pixel ate a identidade mudar. Dois pixels a 8 de
        // distancia nao sao uma borda — sao duas amostras, e uma divergencia de fracao de pixel
        // cabe inteira entre elas.
        u32 BorderX = 0;
        u64 BorderLeft = 0, BorderRight = 0;
        for (u32 X = SkewX; X + 1 < 632; ++X) {
            const u64 Right = PickAt(X + 1, SkewY);
            if (Right != HitId) { BorderX = X; BorderLeft = HitId; BorderRight = Right; break; }
        }
        // OBRIGATORIA, e nao "se achar". Ela e propriedade declarada deste teste; pular em
        // silencio quando nao acha e o mesmo gate-fantasma de sempre.
        Require(BorderX != 0, "A/B do picking nao achou borda adjacente do objeto transformado");
        Require(BorderLeft != BorderRight, "a borda encontrada tem a mesma identidade dos dois lados");

        // INVARIANTE ESTRUTURAL, antes do A/B: transform bindless => material bindless. As PSOs
        // de transform sao gemeas das de material, entao com o material desligado os passes que
        // consomem material escolhem a PSO CLASSICA -- e o classico le o CBV por draw. Ligar so
        // este eixo e liberar o ObjectCB deixaria o G-buffer com `ObjectCBBase == 0`.
        //
        // O estado inicial e classico nos dois eixos: se o buffer some aqui, a regressao e
        // exatamente essa.
        Settings.SetBindlessMaterials(false);
        Settings.SetBindlessTransforms(true);
        Require(!Settings.GetBindlessTransforms(),
                "transform bindless ligou sem material bindless");
        Require(FRendererIdentityTestAccess::ObjectCBReserved(R) > 0,
                "transform bindless ligou sem material bindless e liberou o ObjectCB do fallback");

        Settings.SetBindlessMaterials(true);
        Settings.SetBindlessTransforms(true);
        if (!Settings.GetBindlessTransforms()) {
            // Device sem Resource Binding Tier 3, ou PSOs ausentes. Dizer ALTO: um A/B que some
            // sozinho num device nao suportado e o gate-fantasma que o plano proibe.
            std::cout << "  (A/B do picking PULADO: transform bindless indisponivel neste device)\n";
        } else {
            Frames(R, 3);
            // Prova de MEMORIA, e nao de escrita: com o bindless ligado o ObjectCB nao existe.
            // Separada de `objectConstantBytes` de proposito -- durante seis das sete migracoes
            // desta fase a escrita caiu por passe enquanto a memoria ficou intacta.
            Require(FRendererIdentityTestAccess::ObjectCBReserved(R) == 0,
                    "ligar transform bindless nao liberou o ObjectCB");
            Require(PickAt(SkewX, SkewY) == HitId,
                    "picking bindless resolveu outro objeto com escala nao uniforme");
            Require(PickAt(BorderX, SkewY) == BorderLeft,
                    "picking bindless trocou a identidade do lado esquerdo da borda");
            Require(PickAt(BorderX + 1, SkewY) == BorderRight,
                    "picking bindless trocou a identidade do lado direito da borda");
            // A VOLTA pela CASCATA: desliga so o material. O outro sentido do invariante — o
            // usuario que destica "bindless materials" na UI com transform ligado — e o que
            // deixaria os passes de material no classico sem buffer. Desligar material tem de
            // derrubar transform junto, e a queda tem de recriar o ObjectCB antes de efetivar.
            Settings.SetBindlessMaterials(false);
            Require(!Settings.GetBindlessTransforms(),
                    "desligar material deixou o transform bindless ligado");
            Frames(R, 3);
            // E a volta e TRANSACIONAL: o buffer classico tem de existir de novo antes de o
            // toggle mudar, senao o raster ficaria sem de onde ler transform.
            Require(FRendererIdentityTestAccess::ObjectCBReserved(R) > 0,
                    "voltar ao classico nao recriou o ObjectCB");
            Require(PickAt(SkewX, SkewY) == HitId,
                    "voltar ao classico nao restaurou a identidade do objeto transformado");
            Require(PickAt(BorderX, SkewY) == BorderLeft &&
                        PickAt(BorderX + 1, SkewY) == BorderRight,
                    "voltar ao classico nao restaurou a borda");

            // E o sentido que NAO cascateia: desligar transform sozinho e legal e deixa o
            // material ligado — esse degrau da escada do A/B (material bindless + transform
            // classico) e um estado valido, e cascatear para cima o apagaria. Sem frames: os
            // setters sao sincronos e o que se mede aqui e a memoria, nao a imagem.
            Settings.SetBindlessMaterials(true);
            Settings.SetBindlessTransforms(true);
            Require(FRendererIdentityTestAccess::ObjectCBReserved(R) == 0,
                    "religar o par nao liberou o ObjectCB");
            Settings.SetBindlessTransforms(false);
            Require(Settings.GetBindlessMaterials(),
                    "desligar transform derrubou o material junto (a cascata e so no outro sentido)");
            Require(FRendererIdentityTestAccess::ObjectCBReserved(R) > 0,
                    "desligar transform sozinho nao recriou o ObjectCB");

            // FALHA DE ALOCACAO no setter: RECUSA, nunca excecao.
            //
            // Por FAILPOINT, e nao por alocacao absurda. A versao anterior pedia ~274 GB de upload
            // heap e confiava na recusa do driver -- o que depende da maquina: com muita RAM, ou
            // num driver que over-commita system memory, a mesma alocacao pode demorar, criar
            // pressao real ou ser ACEITA, e ai o teste passa provando o contrario do que diz.
            //
            // Se o AllocateObjectCB voltar a LANCAR -- e lancava, porque o CreateUploadBuffer usa
            // SMILE_HR na criacao e no Map --, a excecao sai por aqui como sairia pelo setter do
            // editor/MCP, e o teste inteiro vira FAIL.
            Settings.SetBindlessTransforms(true);
            {
                GpuResources::FUploadFailureInjection Falha(1);
                Settings.SetBindlessTransforms(false);
                // A injecao tem de ter sido gasta AQUI. Sem esta linha, uma alocacao qualquer no
                // meio do caminho poderia consumi-la e o resto passaria sem exercitar nada.
                Require(GpuResources::PendingUploadFailures() == 0,
                        "a injecao de falha nao foi consumida pela alocacao do ObjectCB");
                Require(Settings.GetBindlessTransforms(),
                        "falha ao recriar o ObjectCB nao preservou o caminho bindless");
                Require(FRendererIdentityTestAccess::ObjectCBReserved(R) == 0,
                        "a recusa deixou o ObjectCB meio alocado");
            }
            Settings.SetBindlessTransforms(false);
            Require(!Settings.GetBindlessTransforms(),
                    "com memoria de novo, desligar o transform continuou recusado");
            Require(FRendererIdentityTestAccess::ObjectCBReserved(R) > 0,
                    "a recusa envenenou o estado: o ObjectCB nao voltou depois dela");

            // RECONCILIACAO, sentido 1: o buffer sumiu com o caminho classico alcancavel. Nenhum
            // toggle produz este estado -- um hot reload que derruba uma PSO bindless produz. O
            // teste o monta na mao, drenando antes porque frames em voo podem estar lendo.
            FRendererIdentityTestAccess::Drain(R);
            FRendererIdentityTestAccess::ReleaseObjectCB(R);
            Require(FRendererIdentityTestAccess::ObjectCBReserved(R) == 0,
                    "o aparato nao conseguiu liberar o ObjectCB");
            {
                // Com a recriacao FALHANDO, a unica saida honesta e nao ter frame: gravar draws
                // com `ObjectCBBase == 0` e amarrar root CBV em endereco invalido.
                const u32 FrameAntes = R.GetFrameIndex();
                GpuResources::FUploadFailureInjection Falha(1);
                Frames(R, 1);
                Require(GpuResources::PendingUploadFailures() == 0,
                        "a injecao de falha nao foi consumida pela reconciliacao");
                Require(R.GetFrameIndex() == FrameAntes,
                        "o frame sem ObjectCB nao foi abortado: ele desenhou assim mesmo");
                Require(FRendererIdentityTestAccess::ObjectCBReserved(R) == 0,
                        "o frame abortado deixou o ObjectCB meio alocado");
            }
            {
                const u32 FrameAntes = R.GetFrameIndex();
                Frames(R, 1);
                Require(R.GetFrameIndex() == FrameAntes + 1u,
                        "com memoria de novo, o frame continuou abortado");
                Require(FRendererIdentityTestAccess::ObjectCBReserved(R) > 0,
                        "a reconciliacao nao recriou o ObjectCB");
            }

            // RECONCILIACAO, sentido 2: o buffer EXISTE com o bindless ligado. E o estado em que o
            // hot reload seguinte deixa a maquina depois de reconstruir a PSO que faltava -- e sem
            // este caminho ele ficaria residente ate alguem mexer num toggle.
            Settings.SetBindlessTransforms(true);
            Require(FRendererIdentityTestAccess::ObjectCBReserved(R) == 0,
                    "ligar o transform bindless nao liberou o ObjectCB");
            Require(FRendererIdentityTestAccess::AllocateObjectCB(R),
                    "o aparato nao conseguiu realocar o ObjectCB");
            Require(FRendererIdentityTestAccess::ObjectCBReserved(R) > 0,
                    "o aparato realocou e o contador nao viu");
            Frames(R, 1);
            Require(FRendererIdentityTestAccess::RetiredObjectCBs(R) == 1,
                    "a reconciliacao e unilateral: o ObjectCB voltou e nunca mais foi liberado");
            // APOSENTADO NAO E LIBERADO. Enquanto a fence nao passa, a memoria continua retida, e
            // a telemetria do gate tem de dizer isso -- senao ela chega a zero antes da hora, e
            // continua em zero para sempre se a coleta quebrar.
            Require(FRendererIdentityTestAccess::ObjectCBReserved(R) > 0,
                    "o ObjectCB aposentado desapareceu da telemetria antes da fence");
            // E aposentar tem de ACABAR em liberar. Sem estas duas, uma fila que so cresce passaria
            // como se fosse coleta.
            Frames(R, FCommandQueue::kFramesInFlight + 1u);
            Require(FRendererIdentityTestAccess::RetiredObjectCBs(R) == 0,
                    "o ObjectCB aposentado nunca foi coletado");
            Require(FRendererIdentityTestAccess::ObjectCBReserved(R) == 0,
                    "depois da coleta a telemetria continua contando os bytes do aposentado");

            Settings.SetGpuIndirectMainView(true);
            Settings.SetGpuCulling(true);
            Require(Settings.GetGpuCulling(), "GPU culling unavailable on capable test device");
            Frames(R, 6);
            Require(R.CpuStats().GpuIndirectMainViewActive && R.CpuStats().GpuIndirectCountersValid &&
                        R.CpuStats().GpuIndirectStatus == 1 && R.CpuStats().GpuIndirectGpuReason == 0 &&
                        R.CpuStats().GpuIndirectLastReason == 0,
                    "GPU culling failed in actual renderer");
            Require(PickAt(SkewX, SkewY) == HitId,
                    "GPU culling changed selected transformed object's identity");
            R.Resize(641, 361);
            Frames(R, 4);
            Settings.SetRenderScale(0.75f);
            Frames(R, 4);
            Require(R.CpuStats().GpuIndirectStatus == 1 && R.CpuStats().GpuIndirectGpuReason == 0,
                    "GPU culling failed after odd resize and render scale change");
            Settings.SetRenderScale(1.0f);
            R.Resize(640, 360);
            Frames(R, 4);
            Require(PickAt(SkewX, SkewY) == HitId, "GPU culling resize lost pick identity");
            Settings.SetGpuCulling(false);
            // Main-view partition also consumes the cached eligibility bit, with sun OFF.
            // No visibility filter: direct G-buffer draws must be exactly the non-blend exceptions.
            const bool FrustumWas = Settings.GetFrustumCulling();
            const bool OcclusionWas = Settings.GetOcclusionCulling();
            Settings.SetFrustumCulling(false);
            Settings.SetOcclusionCulling(false);
            Frames(R, 4);
            Require(R.CpuStats().Pass(ESubmitPass::GBuffer).Draws == 0 &&
                R.CpuStats().Pass(ESubmitPass::ZPrepassMasked).Draws == 0 &&
                R.CpuStats().Pass(ESubmitPass::ZPrepassMasked).IndirectCalls > 0,
                "main indirect path duplicated eligible objects while sun stream was off");
            Settings.SetFrustumCulling(FrustumWas);
            Settings.SetOcclusionCulling(OcclusionWas);
            Settings.SetGpuIndirectMainView(false);

            Settings.SetUseSunShadows(true);
            Settings.SetShadowCascadeCache(false);
            Frames(R, 4);
            auto CheckSunScopes = [&](bool Indirect, bool Sleeping) {
                const auto& Scopes = FRendererIdentityTestAccess::GpuScopes(R);
                u32 Streams = 0, Rasters = 0;
                for (const auto& Scope : Scopes) {
                    if (std::string_view(Scope.Name).starts_with("CSM stream ")) ++Streams;
                    if (std::string_view(Scope.Name).starts_with("CSM raster ")) ++Rasters;
                }
                Require(Sleeping ? Streams == 0 && Rasters == 0 :
                    Rasters >= 4 && (Indirect ? Streams >= 4 : Streams == 0),
                    "CSM GPU scopes do not distinguish generation, raster, and sleeping cache");
                if (!Sleeping) {
                    for (u32 C = 0; C < 4; ++C) {
                        const auto Name = "CSM raster S" + std::to_string(C);
                        Require(std::count_if(Scopes.begin(), Scopes.end(), [&](const auto& S) {
                            return Name == S.Name; }) == 1, "missing or duplicate static cascade raster timestamp");
                    }
                }
            };
            CheckSunScopes(false, false);
            const auto ClassicSunDepth = FRendererIdentityTestAccess::SunDepth(R);
            Require(std::find(ClassicSunDepth.begin(), ClassicSunDepth.end(), 0xffffu) != ClassicSunDepth.end() &&
                std::any_of(ClassicSunDepth.begin(), ClassicSunDepth.end(),
                    [](u16 D) { return D < 0xffffu; }), "CSM baseline needs both geometry and clear depth");
            const auto SunPass = static_cast<u32>(ESubmitPass::SunShadows);
            const u64 ClassicSunDraws = R.CpuStats().Passes[SunPass].Draws;
            auto ExpectedSun = [&]() {
                std::array<u32, 3> Counts{}; // CPU complement, migrated static, migrated dynamic
                for (const auto& Item : Scene.Renderables()) {
                    if (!Item.Visible || Item.RaytracingOnly || !Item.Mesh || !Item.Mesh->IsValid()) continue;
                    Require(Item.Material && Item.Material->IsFinalized(), "partition fixture needs finalized materials");
                    if (Item.Material->Blend) continue;
                    Require(Item.Mesh->GetIndexCount() && Item.Mesh->GetIndexCount()%3u==0,
                        "shadow partition fixture requires usable triangle meshes");
                    ++Counts[Item.Mobility == EMobility::Dynamic ||
                                  Item.Id == FRendererIdentityTestAccess::Dragged(R) ? 2 : 1];
                }
                return Counts;
            };
            auto CheckSunPartition = [&]() {
                const auto Expected = ExpectedSun();
                Require(R.CpuStats().GpuSunCpuListItems == Expected[0] &&
                    R.CpuStats().GpuSunStaticCandidates == Expected[1] &&
                    R.CpuStats().GpuSunDynamicCandidates == Expected[2], "CSM CPU/GPU partition lost or duplicated a caster");
                Require(R.CpuStats().GpuSunFullListBuilds == 0 && R.CpuStats().GpuSunFullListItems == 0,
                    "normal indirect CSM still constructs the full CPU caster list");
            };
            Settings.SetGpuIndirectSun(true);
            Require(Settings.GetGpuIndirectSun(), "GPU sun stream unavailable");
            Frames(R, 6);
            Require(R.CpuStats().GpuSunActive && R.CpuStats().GpuSunLastReason == 0 &&
                R.CpuStats().GpuSunValidViews >= 4 && R.CpuStats().GpuSunReason == 0,
                "sun stream did not execute four valid cascade views");
            const auto SunBefore = FRendererIdentityTestAccess::SunWork(R);
            Frames(R,1);
            const auto SunAfter = FRendererIdentityTestAccess::SunWork(R);
            Require(SunAfter.SunSourceExpansions - SunBefore.SunSourceExpansions == 1 &&
                SunAfter.SunMaskBuilds - SunBefore.SunMaskBuilds == 1 &&
                SunAfter.SunViewsCompacted - SunBefore.SunViewsCompacted == 4,
                "CSM renderer must build one shared pass mask and compact four active static views");
            Require(FRendererIdentityTestAccess::SunSpatialRejected(R) == 0,
                "CSM classify still receives plane/mobility/size rejections");
            Require(R.CpuStats().Passes[SunPass].IndirectCalls > 0, "sun stream never reached ExecuteIndirect");
            CheckSunPartition();
            CheckSunScopes(true, false);
            Require(FRendererIdentityTestAccess::SunDepth(R) == ClassicSunDepth,
                "partitioned indirect CSM depth differs from classic scene");
            // CPU preflight fails in RecordView, after Prepare succeeded: all cascades must
            // use one lazily materialized full list, with actual depth preserved.
            FRendererIdentityTestAccess::SunBatchCapacity(R, true);
            Frames(R, 2);
            const auto Expected = ExpectedSun();
            Require(R.CpuStats().GpuSunActive && R.CpuStats().GpuSunLastReason == GpuMainViewSmallBatchBuffers &&
                R.CpuStats().Passes[SunPass].IndirectCalls == 0, "apparatus did not reach CSM view refusal");
            Require(R.CpuStats().GpuSunFullListBuilds == 1 &&
                R.CpuStats().GpuSunFullListItems == Expected[0] + Expected[1] + Expected[2],
                "refused CSM did not build the full list exactly once per frame");
            Require(R.CpuStats().Passes[SunPass].Draws == ClassicSunDraws,
                "refused CSM did not restore all classic draws");
            Require(FRendererIdentityTestAccess::SunDepth(R) == ClassicSunDepth,
                "CSM refusal lost actual shadow geometry");
            FRendererIdentityTestAccess::SunBatchCapacity(R, false);
            Frames(R, 6);
            CheckSunPartition();
            Settings.SetShadowCascadeCache(true);
            Frames(R, 6);
            const u64 CachedChains = R.CpuStats().GpuSunChains;
            const auto CachedWork = FRendererIdentityTestAccess::SunWork(R);
            Frames(R, 4);
            Require(R.CpuStats().SunRefreshMask == 0 && R.CpuStats().GpuSunChains == CachedChains &&
                R.CpuStats().Passes[SunPass].IndirectCalls == 0,
                "GPU sun stream broke idle static CSM cache");
            Require(FRendererIdentityTestAccess::SunWork(R).SunSourceExpansions == CachedWork.SunSourceExpansions &&
                FRendererIdentityTestAccess::SunWork(R).SunMaskBuilds == CachedWork.SunMaskBuilds &&
                FRendererIdentityTestAccess::SunWork(R).SunViewsCompacted == CachedWork.SunViewsCompacted,
                "sleeping CSM cache still expands or compacts candidates");
            CheckSunScopes(true, true);
            FRenderable* MovingCaster = nullptr;
            for (auto& Candidate : Scene.Renderables()) {
                if (Candidate.Visible && !Candidate.RaytracingOnly && Candidate.Mesh && Candidate.Material &&
                    !Candidate.Material->Blend && !Candidate.Material->IsTwoSidedForRT()) {
                    MovingCaster = &Candidate; break;
                }
            }
            Require(MovingCaster != nullptr, "test requires an opaque one-sided dynamic caster");
            const u64 MovingId = MovingCaster->Id;
            FRendererIdentityTestAccess::Dragged(R, MovingId);
            Scene.BumpStaticCastersVersion(static_cast<u32>(Scene.IndexOfRenderable(MovingId)));
            Frames(R, 6);
            CheckSunPartition();
            Require(R.CpuStats().GpuSunDynamicCandidates > 0 && R.CpuStats().GpuSunValidViews == 8,
                "dragged static caster did not schedule GPU dynamic views");
            Require(FRendererIdentityTestAccess::SunDepth(R) == ClassicSunDepth,
                "dragging a static caster lost actual CSM depth");
            FRendererIdentityTestAccess::Dragged(R, 0);
            MovingCaster->Mobility = EMobility::Dynamic;
            Scene.BumpStaticCastersVersion(static_cast<u32>(Scene.IndexOfRenderable(MovingId)));
            Frames(R, 6);
            Require(R.CpuStats().Passes[SunPass].IndirectCalls > 0 && R.CpuStats().GpuSunValidViews == 8 &&
                R.CpuStats().GpuSunReason == 0, "dynamic CSM views did not execute");
            MovingCaster->Transform.Position.X += 2.0f;
            MovingCaster->RefreshWorldBounds();
            Scene.BumpTransformsVersion(static_cast<u32>(Scene.IndexOfRenderable(MovingId)));
            Frames(R, 4);
            Require(R.CpuStats().GpuSunReason == 0, "moving dynamic caster invalidated stream");
            CheckSunPartition();
            MovingCaster->Mobility = EMobility::Static;
            Scene.BumpStaticCastersVersion(static_cast<u32>(Scene.IndexOfRenderable(MovingId)));
            Frames(R, 6);
            const u64 Settled = R.CpuStats().GpuSunChains;
            Frames(R, 4);
            Require(R.CpuStats().GpuSunChains == Settled && R.CpuStats().SunRefreshMask == 0,
                "removing last dynamic caster left CSM updating forever");
            Settings.SetGpuIndirectSun(false);
            Settings.SetUseSunShadows(false);
            Frames(R, 1);
            Require(R.CpuStats().GpuSunCpuListItems == 0 && R.CpuStats().GpuSunFullListBuilds == 0 &&
                R.CpuStats().GpuSunFullListItems == 0, "disabled CSM retained previous CPU list telemetry");

            for (auto& L : Scene.Lights()) L.Enabled = false;
            FRendererIdentityTestAccess::ResetLocalSlots(R);
            const Vec3 Center = (MovingCaster->AABBMin + MovingCaster->AABBMax) * 0.5f;
            R.SetCameraPose(Center + Vec3{0,8,-18}, -20, 0);
            FLight Spot; Spot.Name = "Local parity spot"; Spot.Type = ELightType::Spot;
            Spot.Position = Center + Vec3{0,6,-6}; Spot.Direction = (Center-Spot.Position).NormalizedSafe({0,-1,0});
            Spot.AttenuationRadius = 30; Spot.Intensity = 500; Spot.OuterConeDeg = 60;
            Scene.AddLight(Spot);
            FLight Point; Point.Name = "Local parity point"; Point.Type = ELightType::Point;
            Point.Position = Center + Vec3{4,3,0}; Point.AttenuationRadius = 30; Point.Intensity = 500;
            Scene.AddLight(Point);
            Frames(R,6);
            Require(R.CpuStats().LocalSpotJobs == 1 && R.CpuStats().LocalCubeJobs == 1,
                "local fixture must actually schedule spot and point jobs");
            const auto ClassicLocal = FRendererIdentityTestAccess::LocalDepth(R);
            auto HasGeometry = [](const auto& Pixels) {
                return std::find(Pixels.begin(),Pixels.end(),0x3f800000u)!=Pixels.end() &&
                    std::any_of(Pixels.begin(),Pixels.end(),[](u32 D){return D<0x3f800000u;});
            };
            Require(HasGeometry(ClassicLocal.Spot) && HasGeometry(ClassicLocal.Cube),
                "local depth baseline needs geometry and clear values in both map types");
            const auto LocalPass = static_cast<u32>(ESubmitPass::LocalShadows);
            const u32 ClassicLocalDraws = R.CpuStats().Passes[LocalPass].Draws;
            Settings.SetGpuIndirectLocal(true); Frames(R,6);
            const auto WorkBefore = FRendererIdentityTestAccess::LocalStreamStats(R);
            Frames(R,1);
            const auto WorkAfter = FRendererIdentityTestAccess::LocalStreamStats(R);
            Require(WorkAfter.SphereCompactions - WorkBefore.SphereCompactions == 2 &&
                WorkAfter.SharedSphereViews - WorkBefore.SharedSphereViews == 7,
                "local renderer must compact one spot and one point, covering all seven views");
            Require(WorkAfter.LocalMaskBuilds - WorkBefore.LocalMaskBuilds == 1,
                "local renderer must build one mask for all six point faces, and none for the spot");
            Require(WorkAfter.LocalSourceExpansions - WorkBefore.LocalSourceExpansions == 1,
                "spot and point must share exactly one pristine expansion per frame");
            Require(FRendererIdentityTestAccess::LocalSpotFrustumRejected(R) == 0,
                "spot classification still receives candidates outside its planes");
            const auto LocalExpected = ExpectedSun();
            const auto& Policy = R.CpuStats().RasterFallbackShadows;
            Require(Policy.Enabled && Policy.Considered == LocalExpected[0]+LocalExpected[1]+LocalExpected[2] &&
                Policy.Reasons[GpuRasterEligible] == LocalExpected[1]+LocalExpected[2] && Policy.TopCount == 0,
                "shadow complement diagnostics must count unique eligible items, not seven views");
            Require(R.CpuStats().GpuLocalActive && R.CpuStats().GpuLocalViews == 7 &&
                R.CpuStats().GpuLocalValidViews >= 7 && R.CpuStats().GpuLocalReason == 0 &&
                R.CpuStats().GpuLocalCpuListItems == LocalExpected[0] &&
                R.CpuStats().GpuLocalCandidates == LocalExpected[1]+LocalExpected[2] &&
                R.CpuStats().GpuLocalFullListBuilds == 0,
                "local indirect path did not partition/execute all seven views");
            Require(FRendererIdentityTestAccess::LocalDepth(R) == ClassicLocal,
                "spot/cube indirect depth differs from classic geometry");
            Settings.SetUseSunShadows(true); Settings.SetShadowCascadeCache(false);
            Settings.SetGpuIndirectSun(true); Frames(R,4);
            const auto SharedBefore = FRendererIdentityTestAccess::LocalStreamStats(R);
            Frames(R,1);
            const auto SharedAfter = FRendererIdentityTestAccess::LocalStreamStats(R);
            Require(SharedAfter.ShadowSourceImports - SharedBefore.ShadowSourceImports == 1 &&
                SharedAfter.LocalSourceExpansions == SharedBefore.LocalSourceExpansions,
                "local renderer did not import the current CSM source instead of expanding it again");
            Require(FRendererIdentityTestAccess::LocalDepth(R) == ClassicLocal,
                "cross-owner source import changed actual spot/cube shadow depth");
            const auto SharedSunDepth = FRendererIdentityTestAccess::SunDepth(R);
            Settings.SetGpuShadowSourceSharing(false); Frames(R,2);
            Require(!Settings.GetGpuShadowSourceSharing(),"source sharing policy refused OFF");
            const auto ReferenceBefore = FRendererIdentityTestAccess::LocalStreamStats(R); Frames(R,1);
            const auto ReferenceAfter = FRendererIdentityTestAccess::LocalStreamStats(R);
            Require(R.CpuStats().GpuSunActive && R.CpuStats().GpuLocalActive &&
                ReferenceAfter.ShadowSourceImports == ReferenceBefore.ShadowSourceImports &&
                ReferenceAfter.LocalSourceExpansions-ReferenceBefore.LocalSourceExpansions==1,
                "source-sharing OFF must preserve both indirect owners and execute independent expansion");
            Require(FRendererIdentityTestAccess::LocalDepth(R)==ClassicLocal &&
                FRendererIdentityTestAccess::SunDepth(R)==SharedSunDepth,
                "source-sharing OFF changed the actual CSM or spot/cube depth");
            Settings.SetGpuShadowSourceSharing(true); Frames(R,2);
            const auto AgainBefore = FRendererIdentityTestAccess::LocalStreamStats(R); Frames(R,1);
            const auto AgainAfter = FRendererIdentityTestAccess::LocalStreamStats(R);
            Require(Settings.GetGpuShadowSourceSharing() &&
                AgainAfter.ShadowSourceImports-AgainBefore.ShadowSourceImports==1 &&
                AgainAfter.LocalSourceExpansions==AgainBefore.LocalSourceExpansions,
                "source-sharing ON did not restore import without independent expansion");
            Require(FRendererIdentityTestAccess::LocalDepth(R)==ClassicLocal &&
                FRendererIdentityTestAccess::SunDepth(R)==SharedSunDepth,
                "source-sharing ON changed the actual CSM or spot/cube depth");
            Settings.SetGpuIndirectSun(false); Settings.SetUseSunShadows(false); Frames(R,2);
            const auto UnsharedBefore = FRendererIdentityTestAccess::LocalStreamStats(R);
            Frames(R,1);
            const auto UnsharedAfter = FRendererIdentityTestAccess::LocalStreamStats(R);
            Require(UnsharedAfter.ShadowSourceImports == UnsharedBefore.ShadowSourceImports &&
                UnsharedAfter.LocalSourceExpansions - UnsharedBefore.LocalSourceExpansions == 1,
                "disabled CSM left a stale source imported by local lights");
            Require(FRendererIdentityTestAccess::LocalDepth(R) == ClassicLocal,
                "independent local expansion did not recover after disabling CSM");
            FRendererIdentityTestAccess::LocalBatchCapacity(R,true); Frames(R,2);
            Require(R.CpuStats().IndirectChainRefusals[2][GpuMainViewSmallBatchBuffers] > 0,
                "local chain refusal must reach the published reason totals");
            Require(R.CpuStats().GpuLocalLastReason == GpuMainViewSmallBatchBuffers &&
                R.CpuStats().GpuLocalViews == 0 && R.CpuStats().GpuLocalFullListBuilds == 1 &&
                R.CpuStats().GpuLocalFullListItems == LocalExpected[0]+LocalExpected[1]+LocalExpected[2] &&
                R.CpuStats().Passes[LocalPass].Draws == ClassicLocalDraws,
                "local view refusal failed to restore full CPU fallback once");
            Require(FRendererIdentityTestAccess::LocalDepth(R) == ClassicLocal,
                "local refusal lost real spot/cube depth");
            FRendererIdentityTestAccess::LocalBatchCapacity(R,false);
            Settings.SetGpuIndirectLocal(false);
            for(auto& L:Scene.Lights()) if(L.Enabled) L.Position.X += 1;
            Frames(R,4); const auto MovedLocal = FRendererIdentityTestAccess::LocalDepth(R);
            Require(!(MovedLocal == ClassicLocal),"moving the local lights did not change the shadow baseline");
            Settings.SetGpuIndirectLocal(true); Frames(R,6);
            Require(FRendererIdentityTestAccess::LocalDepth(R) == MovedLocal,
                "moving local lights changed indirect spot/cube identity");
            for(auto& L:Scene.Lights()) L.CastShadows = false;
            Frames(R,4); const u64 IdleLocal = R.CpuStats().GpuLocalChains; Frames(R,3);
            Require(!R.CpuStats().GpuLocalActive && R.CpuStats().GpuLocalViews == 0 &&
                R.CpuStats().LocalSpotJobs == 0 && R.CpuStats().LocalCubeJobs == 0 &&
                R.CpuStats().GpuLocalFullListBuilds == 0 && R.CpuStats().GpuLocalChains == IdleLocal,
                "castShadows false still records local views or retains CPU list counters");
            Settings.SetGpuIndirectLocal(false);

            // Real alpha, including the back of a single-sided card. The synthetic material's
            // alpha is always one, so it cannot distinguish masked and opaque shadow PSOs.
            const auto Cards = FRendererIdentityTestAccess::InstallAlphaCards(R, Center);
            for (auto& L : Scene.Lights()) L.Enabled = false;
            FRendererIdentityTestAccess::ResetLocalSlots(R);
            Spot.Position = Center + Vec3{0,12,0}; Spot.Direction = {0,-1,0};
            Spot.AttenuationRadius = 50; Spot.OuterConeDeg = 75;
            Scene.AddLight(Spot);
            Point.Position = Center + Vec3{0,-8,0}; Point.AttenuationRadius = 50;
            Scene.AddLight(Point);
            R.SetCameraPose(Center + Vec3{0,16,-26}, -25, 0);
            Settings.SetUseSunShadows(true); Settings.SetShadowCascadeCache(false);
            Settings.SetGpuIndirectSun(false); Frames(R,6);
            const auto AlphaSun = FRendererIdentityTestAccess::SunDepth(R);
            const auto AlphaLocal = FRendererIdentityTestAccess::LocalDepth(R);
            Require(HasGeometry(AlphaLocal.Spot) && HasGeometry(AlphaLocal.Cube),
                "alpha cards must cast both front-side spot and back-side point shadows");
            Require(std::any_of(AlphaSun.begin(),AlphaSun.end(),[](u16 D){return D<0xffffu;}),
                "alpha cards must actually enter CSM cascades");
            Settings.SetGpuIndirectSun(true); Settings.SetGpuIndirectLocal(true); Frames(R,6);
            Require(R.CpuStats().GpuSunCpuListItems==0 && R.CpuStats().GpuLocalCpuListItems==0 &&
                R.CpuStats().GpuSunStaticCandidates==3 && R.CpuStats().GpuLocalCandidates==3,
                "three raster classes must enter shadows exactly once, Blend excluded");
            Require(R.CpuStats().RasterFallbackShadows.Considered == 3 &&
                R.CpuStats().RasterFallbackShadows.Reasons[GpuRasterBlend] == 0,
                "blend must not enter shadow fallback diagnostics");
            Require(FRendererIdentityTestAccess::SunDepth(R)==AlphaSun,
                "masked/two-sided indirect CSM lost cutouts or geometry");
            Require(FRendererIdentityTestAccess::LocalDepth(R)==AlphaLocal,
                "masked/two-sided indirect local shadows lost cutouts or back-side geometry");
            // Independent control: filling the transparent half must change every shadow type.
            Cards.Masked->Constants.AlphaTest=0; Cards.Masked->UpdateConstants();
            Settings.NotifyMaterialRTStateChanged(); Frames(R,6);
            const auto FilledSun = FRendererIdentityTestAccess::SunDepth(R);
            const auto FilledLocal = FRendererIdentityTestAccess::LocalDepth(R);
            Require(FilledSun!=AlphaSun && FilledLocal.Spot!=AlphaLocal.Spot && FilledLocal.Cube!=AlphaLocal.Cube,
                "alpha control must change CSM, spot and cube depths; fixture did not exercise clip");
            Cards.Masked->Constants.AlphaTest=1; Cards.Masked->UpdateConstants();
            Settings.NotifyMaterialRTStateChanged(); Frames(R,6);
            Require(FRendererIdentityTestAccess::SunDepth(R)==AlphaSun &&
                FRendererIdentityTestAccess::LocalDepth(R)==AlphaLocal,
                "restoring masked classification did not restore actual cutout depths");
            Scene.Renderables()[Scene.IndexOfRenderable(Cards.BlendId)].Visible=false;
            Scene.BumpStaticCastersVersion(static_cast<u32>(Scene.IndexOfRenderable(Cards.BlendId)));
            Frames(R,6);
            Require(FRendererIdentityTestAccess::SunDepth(R)==AlphaSun &&
                FRendererIdentityTestAccess::LocalDepth(R)==AlphaLocal,
                "Blend material incorrectly cast a shadow");

            Settings.SetGpuIndirectMainView(true);
            Settings.SetGpuCulling(true);
            Frames(R,5);
            Require(R.CpuStats().DrawListCacheActive && R.CpuStats().DrawListSceneScanned == 0 &&
                        R.CpuStats().GpuSunStaticCandidates == 3 && R.CpuStats().GpuLocalCandidates == 3,
                    "cached partition must supply both indirect shadow owners");
            R.SetDraggingRenderable(Cards.MaskedId);
            Frames(R,1);
            Require(R.CpuStats().DrawListSceneScanned == 0 && R.CpuStats().GpuSunStaticCandidates == 2 &&
                        R.CpuStats().GpuSunDynamicCandidates == 1,
                    "drag ID must move one caster to the dynamic half without rebuilding the list");
            R.SetDraggingRenderable(0);
            const u32 MaskedIndex = static_cast<u32>(Scene.IndexOfRenderable(Cards.MaskedId));
            Scene.Renderables()[MaskedIndex].Mobility = EMobility::Dynamic;
            Scene.BumpTransformsVersion(MaskedIndex);
            Frames(R,1);
            Require(R.CpuStats().DrawListSceneScanned == 0 && R.CpuStats().DrawListRowsPatched == 1 &&
                        R.CpuStats().GpuSunStaticCandidates == 2 && R.CpuStats().GpuSunDynamicCandidates == 1 &&
                        R.CpuStats().GpuLocalCandidates == 3,
                    "published mobility change must patch both halves without rescanning");
            Scene.Renderables()[MaskedIndex].Mobility = EMobility::Static;
            Scene.BumpTransformsVersion(MaskedIndex);
            Frames(R,5);
            Require(R.CpuStats().GpuSunStaticCandidates == 3 && R.CpuStats().GpuSunDynamicCandidates == 0 &&
                        FRendererIdentityTestAccess::SunDepth(R) == AlphaSun &&
                        FRendererIdentityTestAccess::LocalDepth(R) == AlphaLocal,
                    "cached shadow owners must preserve masked depth and caster mobility");
            Settings.SetGpuIndirectSun(false); Settings.SetGpuIndirectLocal(false);
            Frames(R,5);
            Require(R.CpuStats().DrawListSceneScanned == 0 &&
                        FRendererIdentityTestAccess::SunDepth(R) == AlphaSun &&
                        FRendererIdentityTestAccess::LocalDepth(R) == AlphaLocal,
                    "CPU shadows must receive the full cached caster source");
            Settings.SetGpuIndirectMainView(false);
            Settings.SetGpuCulling(false);

            Settings.SetUseGI(false); Settings.SetUseReflections(false); Settings.SetUseReSTIRDI(false);
            Settings.SetFrustumCulling(true); Settings.SetOcclusionCulling(true);
            Scene.Renderables()[Scene.IndexOfRenderable(Cards.BlendId)].Visible=true;
            Scene.BumpStaticCastersVersion(static_cast<u32>(Scene.IndexOfRenderable(Cards.BlendId)));
            auto MetalPixels = [](const auto& Geometry,u32 Metal) {
                return std::count_if(Geometry[3].begin(),Geometry[3].end(),
                    [=](u32 P){return (P&255u)==Metal;});
            };
            for(bool Back: {false,true}) {
                R.SetCameraPose(Center+Vec3{0,Back?-12.0f:16.0f,-26},Back?25.0f:-25.0f,0);
                for(bool Normal: {false,true}) {
                    Settings.SetUseAO(Normal);
                    for(bool Cull: {false,true}) {
                        Settings.SetGpuCulling(Cull); Settings.SetGpuIndirectMainView(false); Frames(R,4);
                        const auto Classic = FRendererIdentityTestAccess::MainGeometry(R);
                        Require(MetalPixels(Classic,102)>0 && MetalPixels(Classic,153)>0 &&
                            (Back ? MetalPixels(Classic,51)==0 : MetalPixels(Classic,51)>0),
                            "main geometry fixture must see both two-sided classes and cull only the opaque back face");
                        Require(MetalPixels(Classic,204)==0,"Blend entered the G-buffer fixture");
                        Settings.SetGpuIndirectMainView(true); Frames(R,6);
                        Require(R.CpuStats().GpuIndirectMainViewActive && R.CpuStats().GpuIndirectStatus==1 &&
                            R.CpuStats().GpuIndirectGpuReason==0 && R.CpuStats().GpuIndirectLastReason==0 &&
                            R.CpuStats().Pass(ESubmitPass::ZPrepassOpaque).Draws==0 &&
                            R.CpuStats().Pass(ESubmitPass::ZPrepassMasked).Draws==0 &&
                            R.CpuStats().Pass(ESubmitPass::GBuffer).Draws==0 &&
                            R.CpuStats().Pass(ESubmitPass::Translucent).Draws==1 &&
                            R.CpuStats().Pass(ESubmitPass::ZPrepassMasked).IndirectCalls>0,
                            "main geometry must emit all three classes with no duplicated CPU draws");
                        Require(FRendererIdentityTestAccess::MainGeometry(R)==Classic,
                            "main indirect depth/G-buffer/normal/velocity differs for real alpha or back faces");
                        Settings.SetGpuIndirectMainView(false); Frames(R,4);
                        Require(FRendererIdentityTestAccess::MainGeometry(R)==Classic,
                            "returning to classic main geometry changed the alpha-card baseline");
                    }
                }
            }
            R.SetCameraPose(Center+Vec3{0,16,-26},-25,0);
            Settings.SetUseAO(true); Settings.SetGpuCulling(true);
            Settings.SetGpuIndirectMainView(true); Frames(R,6);
            const auto CutoutMain = FRendererIdentityTestAccess::MainGeometry(R);
            const auto& MainPolicy = R.CpuStats().RasterFallbackMain;
            u32 LiveItems = 0, BlendedItems = 0;
            for (const auto& Item : Scene.Renderables()) {
                if (!Item.Visible || Item.RaytracingOnly || !Item.Mesh || !Item.Mesh->IsValid()) continue;
                ++LiveItems;
                if (Item.Material && Item.Material->Blend) ++BlendedItems;
            }
            Require(MainPolicy.Enabled && MainPolicy.Considered == LiveItems &&
                MainPolicy.Reasons[GpuRasterBlend] == BlendedItems,
                "main complement diagnostics must come from the production partition");
            Require(BlendedItems > 0 && MainPolicy.TopCount > 0,
                "main diagnostic fixture needs a real CPU complement");
            const u32 BlendRow = FRendererIdentityTestAccess::MaterialRow(R, Scene.FindRenderable(Cards.BlendId)->Material);
            Require(std::any_of(MainPolicy.TopMaterials.begin(), MainPolicy.TopMaterials.begin()+MainPolicy.TopCount,
                [&](const auto& Top) { return Top.MaterialRow == BlendRow && Top.Items > 0; }),
                "real blend material must appear among top CPU offenders");
            Cards.Masked->Constants.AlphaTest=0; Cards.Masked->UpdateConstants();
            Settings.NotifyMaterialRTStateChanged(); Frames(R,6);
            const auto FilledMain = FRendererIdentityTestAccess::MainGeometry(R);
            Require(FilledMain[0]!=CutoutMain[0] && MetalPixels(FilledMain,153)>MetalPixels(CutoutMain,153),
                "main alpha control must fill transparent depth and material pixels");
            Cards.Masked->Constants.AlphaTest=1; Cards.Masked->UpdateConstants();
            Settings.NotifyMaterialRTStateChanged(); Frames(R,6);
            Require(FRendererIdentityTestAccess::MainGeometry(R)==CutoutMain,
                "main class change did not restore the masked material and depth");

            auto& MovingCard = Scene.Renderables()[Scene.IndexOfRenderable(Cards.MaskedId)];
            const Vec3 CardPosition = MovingCard.Transform.Position;
            auto MoveCard = [&](f32 Delta) {
                MovingCard.Transform.Position = CardPosition+Vec3{Delta,0,0}; MovingCard.RefreshWorldBounds();
                Scene.BumpTransformsVersion(static_cast<u32>(Scene.IndexOfRenderable(Cards.MaskedId)));
            };
            Settings.SetGpuIndirectMainView(false); Frames(R,4);
            MoveCard(1.0f); Frames(R,1);
            const auto ClassicMoving = FRendererIdentityTestAccess::MainGeometry(R);
            Require(std::any_of(ClassicMoving[5].begin(),ClassicMoving[5].end(),[](u32 P){return P!=0;}),
                "moving masked card must produce a nonzero velocity reference");
            MoveCard(0); Frames(R,4); Settings.SetGpuIndirectMainView(true); Frames(R,4);
            MoveCard(1.0f); Frames(R,1);
            Require(FRendererIdentityTestAccess::MainGeometry(R)==ClassicMoving,
                "moving masked card changed indirect transforms or motion vectors");
            // The offscreen group makes a silent flat fallback fail this renderer A/B.
            MoveCard(0);
            const u64 SpatialMover = FRendererIdentityTestAccess::AddSpatialTestCards(R, Cards.MaskedId, Center);
            Frames(R,4);
            Settings.SetGpuDrawListCache(false); Frames(R,4);
            Require(!R.CpuStats().DrawListCacheActive && R.CpuStats().DrawListSceneScanned >= 256,
                    "uncached control must scan the real scene");
            const auto Flat = FRendererIdentityTestAccess::MainGeometry(R);
            Settings.SetGpuDrawListCache(true); Frames(R,4);
            const auto& Cached = R.CpuStats();
            Require(Cached.DrawListCacheActive && Cached.DrawListSceneScanned == 0 &&
                        Cached.DrawListCullVisited == 1 &&
                        Cached.RasterFallbackMain.Reasons[GpuRasterBlend] == 1 &&
                        Cached.Pass(ESubmitPass::Translucent).Draws == 1,
                    "steady draw-list cache must visit only the real Blend complement");
            Require(FRendererIdentityTestAccess::MainGeometry(R) == Flat,
                    "cached CPU partition must match uncached depth/G-buffer/normal/velocity");

            const u32 BlendIndex = static_cast<u32>(Scene.IndexOfRenderable(Cards.BlendId));
            Scene.Renderables()[BlendIndex].Visible = false;
            Scene.BumpStaticCastersVersion(BlendIndex);
            Scene.BumpTransformsVersion(BlendIndex); // The same row can be hinted by two publishers.
            Frames(R,1);
            Require(R.CpuStats().DrawListSceneScanned == 0 && R.CpuStats().DrawListRowsPatched == 1 &&
                        R.CpuStats().DrawListCullVisited == 0 &&
                        R.CpuStats().RasterFallbackMain.Reasons[GpuRasterBlend] == 0 &&
                        R.CpuStats().RasterFallbackMain.TopCount == 0 &&
                        R.CpuStats().Pass(ESubmitPass::Translucent).Draws == 0,
                    "one hidden Blend must remove the cached row, draw and diagnostic count");
            Scene.Renderables()[BlendIndex].Visible = true;
            Scene.BumpStaticCastersVersion(BlendIndex);
            // The scene mailbox has been consumed, but recording did not reach BuildDrawLists.
            FRendererIdentityTestAccess::PrepareInstancesWithoutRecordingFrame(R);
            Require(Scene.DirtyRenderableHints().empty(), "the aborted preparation must have consumed the hint");
            Scene.BumpTransformsVersion(static_cast<u32>(Scene.IndexOfRenderable(SpatialMover)));
            Frames(R,1);
            const auto& Revealed = R.CpuStats();
            Require(Revealed.DrawListSceneScanned == 0 && Revealed.DrawListRowsPatched == 2 &&
                        Revealed.DrawListCullVisited == 1 && Revealed.Pass(ESubmitPass::Translucent).Draws == 1 &&
                        Revealed.RasterFallbackMain.Reasons[GpuRasterBlend] == 1 &&
                        Revealed.RasterFallbackMain.TopCount == 1 &&
                        Revealed.RasterFallbackMain.TopMaterials[0].MaterialRow == BlendRow &&
                        Revealed.RasterFallbackMain.TopMaterials[0].Items == 1,
                    "showing Blend must restore the cached fallback and its material count once");

            Scene.Renderables()[BlendIndex].Visible = false;
            Scene.BumpStaticCastersVersion(); // A scene-wide edit gives no complete set of hints.
            Frames(R,1);
            Require(R.CpuStats().DrawListSceneScanned >= 256 && R.CpuStats().DrawListRowsPatched == 0 &&
                        R.CpuStats().Pass(ESubmitPass::Translucent).Draws == 0,
                    "an unhinted visibility edit must rebuild and remove the hidden draw");
            Scene.Renderables()[BlendIndex].Visible = true;
            Scene.BumpStaticCastersVersion(BlendIndex);
            Frames(R,1);
            Require(R.CpuStats().DrawListRowsPatched == 1 &&
                        R.CpuStats().Pass(ESubmitPass::Translucent).Draws == 1,
                    "a rebuild must leave the CPU partition ready for the next sparse edit");
            auto* BlendMat = Scene.Renderables()[BlendIndex].Material;
            BlendMat->Blend = false;
            BlendMat->UpdateConstants();
            Settings.NotifyMaterialRTStateChanged();
            Frames(R,1);
            Require(R.CpuStats().DrawListSceneScanned >= 256 && R.CpuStats().DrawListCullVisited == 0 &&
                        R.CpuStats().Pass(ESubmitPass::Translucent).Draws == 0,
                    "published material class change must invalidate the cached CPU partition");
            BlendMat->Blend = true;
            BlendMat->UpdateConstants();
            Settings.NotifyMaterialRTStateChanged();
            Frames(R,4);
            Require(R.CpuStats().DrawListSceneScanned == 0 && R.CpuStats().DrawListCullVisited == 1 &&
                        FRendererIdentityTestAccess::MainGeometry(R) == Flat,
                    "restored material must return to the cached Blend complement");
            const auto& Spatial = FRendererIdentityTestAccess::SpatialStats(R);
            const u32 FlatOutputs = Spatial.Outputs;
            Require(FlatOutputs >= 256, "spatial A/B needs an offscreen group in the flat source");
            Settings.SetSpatialMainView(true); Frames(R,4);
            Require(Settings.GetSpatialMainView() && Spatial.SpatialActive && Spatial.Outputs < FlatOutputs &&
                        Spatial.Outputs > 0 && Spatial.SpatialRanges > 0 && Spatial.CandidateRowsUploaded == 0,
                    "spatial renderer must remove offscreen cells and keep IDs resident");
            Require(FRendererIdentityTestAccess::MainGeometry(R) == Flat,
                    "spatial depth/G-buffer/normal/velocity must match the flat source");
            const u64 Builds = Spatial.SpatialBuilds;

            auto MoveSpatial = [&](Vec3 Position) {
                const u32 Index = static_cast<u32>(Scene.IndexOfRenderable(SpatialMover));
                auto& Item = Scene.Renderables()[Index];
                Item.Transform.Position = Position;
                Item.RefreshWorldBounds();
                Scene.BumpTransformsVersion(Index);
            };
            MoveSpatial(Center + Vec3{ 0, 5, 0 }); Frames(R,1);
            Require(Spatial.SpatialRefits == 1 && Spatial.SpatialBuilds == Builds &&
                        Spatial.CandidateRowsUploaded == 0 && R.CpuStats().DrawListSceneScanned == 0,
                    "one dynamic movement must refit the spatial index and retain the GPU IDs");
            Frames(R,4);
            const auto MovedSpatial = FRendererIdentityTestAccess::MainGeometry(R);
            Require(MovedSpatial[0] != Flat[0], "moving a candidate into view must change depth");
            const u32 MoverIndex = static_cast<u32>(Scene.IndexOfRenderable(SpatialMover));
            const auto SetMoverVisible = [&](bool Visible) {
                Scene.Renderables()[MoverIndex].Visible = Visible;
                Scene.BumpStaticCastersVersion(MoverIndex);
                Frames(R,1);
                Require(Spatial.SpatialActive && Spatial.SpatialBuilds == Builds &&
                            Spatial.SpatialMembershipEdits == 1 && Spatial.SpatialRefits == 1 &&
                            Spatial.CandidateRowsCompared <= 2 &&
                            Spatial.CandidateRowsUploaded == Spatial.CandidateRowsCompared,
                        "visibility edit must only compare and upload rows swapped within the cell");
                Frames(R,3);
                Require(Spatial.CandidateRowsCompared == 0 && Spatial.CandidateRowsUploaded == 0,
                        "the edited candidate rows must only be copied once");
            };
            SetMoverVisible(false);
            Require(FRendererIdentityTestAccess::MainGeometry(R) == Flat,
                    "hiding a resident must remove its depth and G-buffer without rebuilding");
            SetMoverVisible(true);
            Require(FRendererIdentityTestAccess::MainGeometry(R) == MovedSpatial,
                    "revealing a resident must restore its exact geometry");

            // The BVH can put a wholly dormant terrain leaf first. Find a real swap
            // by comparing the CPU rows, independently of the upload counter.
            Require(FRendererIdentityTestAccess::SpatialCandidateBufferMatches(R),
                    "pre-edit spatial handles must match their GPU buffer");
            bool TestedSwap = false;
            for (u32 Index = 0; Index < Scene.Renderables().size(); ++Index) {
                auto& Candidate = Scene.Renderables()[Index];
                if (!Candidate.Visible || Candidate.RaytracingOnly || !Candidate.Mesh ||
                    !Candidate.Mesh->IsValid()) continue;
                const auto BeforeIds = FRendererIdentityTestAccess::SpatialSourceIds(R);
                const std::vector<FGpuCandidateId> OldIds(BeforeIds.begin(), BeforeIds.end());
                Candidate.Visible = false;
                Scene.BumpStaticCastersVersion(Index);
                Frames(R,1);
                const auto AfterIds = FRendererIdentityTestAccess::SpatialSourceIds(R);
                Require(Spatial.SpatialActive && Spatial.SpatialBuilds == Builds &&
                            Spatial.SpatialMembershipEdits == 1 && AfterIds.size() == OldIds.size(),
                        "a visibility edit must preserve the spatial storage and update membership");
                u32 Changed = 0;
                for (size_t Row = 0; Row < OldIds.size(); ++Row)
                    Changed += OldIds[Row] != AfterIds[Row];
                Require((Changed == 0 || Changed == 2) && Spatial.CandidateRowsCompared == Changed &&
                            Spatial.CandidateRowsUploaded == Changed,
                        "a local swap must compare and upload exactly the changed candidate rows");
                if (Changed != 0) {
                    Require(FRendererIdentityTestAccess::SpatialCandidateBufferMatches(R),
                            "both swapped slot/generation pairs must reach the GPU");
                    TestedSwap = true;
                }
                Candidate.Visible = true;
                Scene.BumpStaticCastersVersion(Index);
                Frames(R,1);
                if (TestedSwap) break;
            }
            Require(TestedSwap, "the fixture must exercise a non-tail visibility edit");
            Frames(R,3);
            Require(FRendererIdentityTestAccess::MainGeometry(R) == MovedSpatial,
                    "reactivating a swapped member must restore the view");

            Settings.SetSpatialMainView(false); Frames(R,4);
            Require(!Spatial.SpatialActive && Spatial.Outputs == FlatOutputs &&
                        FRendererIdentityTestAccess::MainGeometry(R) == MovedSpatial,
                    "flat source must restore full expansion and match the moved object");

            // Change membership while opted out with no bounds change. The next spatial
            // preparation has to notice the missed raster publication by itself.
            Scene.Renderables()[MoverIndex].Visible = false;
            Scene.BumpStaticCastersVersion(MoverIndex);
            Frames(R,4);
            Require(FRendererIdentityTestAccess::MainGeometry(R) == Flat,
                    "flat control must remove the hidden resident");
            Settings.SetSpatialMainView(true); Frames(R,4);
            Require(Spatial.SpatialActive && Spatial.SpatialBuilds == Builds + 1 &&
                        FRendererIdentityTestAccess::MainGeometry(R) == Flat,
                    "reenabling spatial after a membership-only publication must rebuild once");
            Settings.SetSpatialMainView(false); Frames(R,1);
            Scene.Renderables()[MoverIndex].Visible = true;
            Scene.BumpStaticCastersVersion(MoverIndex);
            MoveSpatial(Center + Vec3{ 280, 2, 0 }); Frames(R,4);
            const u32 First = static_cast<u32>(Scene.IndexOfRenderable(SpatialMover));
            for (u32 Index = First; Index < First + 12; ++Index) {
                auto& Item = Scene.Renderables()[Index];
                Require(Item.Mobility == EMobility::Dynamic, "transform burst fixture needs dynamic objects");
                Item.Transform.Position.Y += 0.25f;
                Item.RefreshWorldBounds();
                Scene.BumpTransformsVersion(Index);
            }
            Frames(R,1);
            Require(R.CpuStats().DrawListCacheActive && R.CpuStats().DrawListSceneScanned == 0 &&
                        R.CpuStats().DrawListRowsPatched == 0,
                    "a dynamic transform burst must retain the partition even without a complete patch");
            Settings.SetSpatialMainView(true); Frames(R,4);
            Require(Spatial.SpatialActive && Spatial.SpatialBuilds == Builds + 2 &&
                        FRendererIdentityTestAccess::MainGeometry(R) == Flat,
                    "reenabling spatial after a missed publication must rebuild from current bounds");
            {
                using PageResult = EInstancePageResult;
                auto& Pages = Scene.InstancePages();
                // Exercise a page-backed CPU fallback before the opaque page fixtures.
                // Evicting the first page compacts the surviving Blend object's scene index.
                const auto BlendTransform = Scene.FindRenderable(Cards.BlendId)->Transform;
                Require(Pages.SetBudget({2, 2}) && Pages.Register(33, Cards.BlendId, {BlendTransform}) &&
                            Pages.Register(34, Cards.BlendId, {BlendTransform}) &&
                            R.AdmitInstancePage(33) == PageResult::Applied &&
                            R.AdmitInstancePage(34) == PageResult::Applied,
                        "could not admit both Blend fallback pages");
                const u64 SurvivingBlend = Pages.ResidentIds(34).front();
                const auto BeforeCompaction = Scene.IndexOfRenderable(SurvivingBlend);
                FRendererIdentityTestAccess::PrepareInstancesWithoutRecordingFrame(R);
                Frames(R,1);
                const auto& AdmittedBlend = R.CpuStats();
                if (!AdmittedBlend.DrawListCacheActive || AdmittedBlend.DrawListSceneScanned != 2 ||
                    AdmittedBlend.RasterFallbackMain.Reasons[GpuRasterBlend] != 3 ||
                    AdmittedBlend.Pass(ESubmitPass::Translucent).Draws != 3)
                    throw std::runtime_error("admitted Blend: cache=" + std::to_string(AdmittedBlend.DrawListCacheActive) +
                        " scan=" + std::to_string(AdmittedBlend.DrawListSceneScanned) +
                        " fallback=" + std::to_string(AdmittedBlend.RasterFallbackMain.Reasons[GpuRasterBlend]) +
                        " draws=" + std::to_string(AdmittedBlend.Pass(ESubmitPass::Translucent).Draws));

                Require(R.EvictInstancePage(33) == PageResult::Applied, "could not evict the first Blend page");
                Frames(R,1);
                Require(Scene.IndexOfRenderable(SurvivingBlend) + 1 == BeforeCompaction &&
                            R.CpuStats().DrawListCacheActive && R.CpuStats().DrawListSceneScanned == 1 &&
                            R.CpuStats().RasterFallbackMain.Reasons[GpuRasterBlend] == 2 &&
                            R.CpuStats().RasterFallbackMain.TopMaterials[0].Items == 2 &&
                            R.CpuStats().Pass(ESubmitPass::Translucent).Draws == 2,
                        "compaction must keep the surviving Blend draw and material routing exactly once");
                Require(R.EvictInstancePage(34) == PageResult::Applied, "could not evict the second Blend page");
                FRendererIdentityTestAccess::Drain(R);
                Frames(R,4);
                Require(R.CpuStats().RasterFallbackMain.Reasons[GpuRasterBlend] == 1 &&
                            R.CpuStats().Pass(ESubmitPass::Translucent).Draws == 1,
                        "evicting both Blend pages must restore the original fallback");
            }

            R.SetCameraPose(Center + Vec3{ 310, 16, -26 }, -25, 0); Frames(R,4);
            const auto Teleported = FRendererIdentityTestAccess::MainGeometry(R);
            Require(Spatial.SpatialActive && Spatial.SpatialBuilds == Builds + 2 && Teleported[0] != Flat[0],
                    "camera teleport must query a different group without rebuilding");
            Settings.SetSpatialMainView(false); Frames(R,4);
            Require(FRendererIdentityTestAccess::MainGeometry(R) == Teleported,
                    "teleported view must match flat depth and G-buffer");

            Settings.SetSpatialMainView(true);
            Frames(R,4);
            const u64 BeforeChurn = Spatial.SpatialBuilds;
            const u64 Added = R.DuplicateRenderable(SpatialMover);
            Require(Added != 0, "resident append fixture failed to duplicate a renderable");
            const auto Retired = Scene.FindRenderable(Added)->GpuHandle;
            const auto HasSpatialHandle = [&](FGpuSceneHandle Handle) {
                const auto Ids = FRendererIdentityTestAccess::SpatialSourceIds(R);
                return std::find(Ids.begin(), Ids.end(), FGpuCandidateId{ Handle.Slot, Handle.Generation }) != Ids.end();
            };
            Frames(R,1);
            Require(Spatial.SpatialActive && Spatial.SpatialBuilds == BeforeChurn &&
                        Spatial.SpatialResidentsAdded == 1 && Spatial.CandidateRowsCompared == 1 &&
                        Spatial.CandidateRowsUploaded == 1 && HasSpatialHandle(Retired) &&
                        FRendererIdentityTestAccess::SpatialCandidateBufferMatches(R),
                    "new resident must append one candidate row and reach the GPU without a rebuild");
            Require(R.RemoveRenderable(Added), "resident eviction fixture failed");
            FRendererIdentityTestAccess::Drain(R);
            Frames(R,1);
            Require(Spatial.SpatialActive && Spatial.SpatialBuilds == BeforeChurn &&
                        Spatial.SpatialResidentsRemoved == 1 && Spatial.CandidateRowsCompared <= 3 &&
                        Spatial.CandidateRowsUploaded > 0 && !HasSpatialHandle(Retired) &&
                        FRendererIdentityTestAccess::SpatialCandidateBufferMatches(R),
                    "removing a resident must erase its handle from the GPU source");
            const u64 ReusedResident = R.DuplicateRenderable(SpatialMover);
            Require(ReusedResident != 0, "resident recycle fixture failed to duplicate a renderable");
            const auto Replacement = Scene.FindRenderable(ReusedResident)->GpuHandle;
            Require(Replacement.Slot == Retired.Slot && Replacement.Generation != Retired.Generation,
                    "resident recycle fixture must exercise the original slot with a new generation");
            Frames(R,1);
            Require(Spatial.SpatialActive && Spatial.SpatialBuilds == BeforeChurn &&
                        Spatial.SpatialResidentsAdded == 1 && Spatial.CandidateRowsCompared <= 2 &&
                        HasSpatialHandle(Replacement) && !HasSpatialHandle(Retired) &&
                        FRendererIdentityTestAccess::SpatialCandidateBufferMatches(R),
                    "recycled slot must publish only the new generation without rebuilding");
            Require(R.RemoveRenderable(ReusedResident), "resident recycle fixture failed to remove replacement");
            FRendererIdentityTestAccess::CollectCompletedSceneSlots(R);
            const u64 BatchedResident = R.DuplicateRenderable(SpatialMover);
            Require(BatchedResident != 0, "resident batch fixture failed to duplicate a renderable");
            const auto BatchedHandle = Scene.FindRenderable(BatchedResident)->GpuHandle;
            Require(BatchedHandle.Slot == Replacement.Slot && BatchedHandle.Generation != Replacement.Generation,
                    "the batch must replace a generation in one publication");
            Frames(R,1);
            Require(Spatial.SpatialActive && Spatial.SpatialBuilds == BeforeChurn &&
                        Spatial.SpatialResidentsRemoved == 1 && Spatial.SpatialResidentsAdded == 1 &&
                        Spatial.CandidateRowsCompared == 1 && Spatial.CandidateRowsUploaded == 1 &&
                        HasSpatialHandle(BatchedHandle) && !HasSpatialHandle(Replacement) &&
                        FRendererIdentityTestAccess::SpatialCandidateBufferMatches(R),
                    "the old generation must retire before its replacement is admitted in the same publication");
            Require(R.RemoveRenderable(BatchedResident), "resident batch fixture failed to clean up");
            Frames(R,4);
            Require(FRendererIdentityTestAccess::MainGeometry(R) == Teleported,
                    "resident churn must leave the surviving image intact");

            auto& Pages = Scene.InstancePages();
            using PageResult = EInstancePageResult;
            const u32 BeforePage = Scene.GpuSlots().LiveCount();
            const auto PrototypeTransform = Scene.FindRenderable(SpatialMover)->Transform;
            Require(Pages.SetBudget({1, 1}) && Pages.Register(31, SpatialMover, {PrototypeTransform}) &&
                        Pages.Register(32, SpatialMover, {PrototypeTransform}) &&
                        Scene.GpuSlots().LiveCount() == BeforePage,
                    "registering a logical page must not claim a GPU slot");
            Require(R.AdmitInstancePage(31) == PageResult::Applied &&
                        R.AdmitInstancePage(32) == PageResult::OverBudget && Pages.ResidentIds(32).empty(),
                    "renderer admission must obey the page and instance limits");
            const u64 PageObject = Pages.ResidentIds(31).front();
            const auto PageHandle = Scene.FindRenderable(PageObject)->GpuHandle;
            Frames(R,1);
            Require(Spatial.SpatialActive && Spatial.SpatialBuilds == BeforeChurn &&
                        Spatial.SpatialResidentsAdded == 1 && HasSpatialHandle(PageHandle) &&
                        FRendererIdentityTestAccess::SpatialCandidateBufferMatches(R),
                    "a logical page must enter the actual GPU candidate source after admission");
            Require(!R.RemoveRenderable(PageObject) && R.EvictInstancePage(31) == PageResult::Applied &&
                        Pages.Stats().RetiringInstances == 1 &&
                        R.AdmitInstancePage(32) == PageResult::WaitingForFences,
                    "managed instance eviction must hold its budget until frame collection");
            FRendererIdentityTestAccess::Drain(R);
            Frames(R,1);
            Require(Pages.Stats().RetiringInstances == 0 && !HasSpatialHandle(PageHandle) &&
                        R.AdmitInstancePage(32) == PageResult::Applied,
                    "frame collection must return the page credit and allow the waiting admission");
            const auto NextPageHandle = Scene.FindRenderable(Pages.ResidentIds(32).front())->GpuHandle;
            Require(NextPageHandle.Slot == PageHandle.Slot && NextPageHandle.Generation != PageHandle.Generation,
                    "the admitted page must get a fresh generation when using the freed slot");
            Frames(R,1);
            Require(HasSpatialHandle(NextPageHandle) && !HasSpatialHandle(PageHandle) &&
                        FRendererIdentityTestAccess::SpatialCandidateBufferMatches(R),
                    "late GPU readers must only see the new page's generation after recycling");
            Require(R.EvictInstancePage(32) == PageResult::Applied, "fixture must evict its final page");
            Frames(R,4);
            Require(FRendererIdentityTestAccess::MainGeometry(R) == Teleported,
                    "evicting the managed page must restore the surviving image");

            const Vec3 FirstCamera = Center + Vec3{310, 16, -26};
            const Vec3 NextCamera = FirstCamera + Vec3{128, 0, 0};
            auto FirstTransform = PrototypeTransform;
            auto NextTransform = PrototypeTransform;
            FirstTransform.Position = FirstCamera;
            NextTransform.Position = NextCamera;
            Require(Pages.SetCameraPolicy({32, 0, 1, true}) &&
                        Pages.RegisterSpatial(41, SpatialMover, {FirstTransform}) &&
                        Pages.RegisterSpatial(42, SpatialMover, {NextTransform}),
                    "renderer camera fixture must register two distinct cells");
            R.SetCameraPose(FirstCamera, -25, 0);
            Frames(R,1);
            Require(Pages.CameraPlan().Admit == std::vector<u64>{41} && Pages.ResidentIds(41).empty(),
                    "the render frame must publish demand for its current camera without editing residency");
            Require(R.ApplyCameraInstancePage() == PageResult::Applied, "camera admission refused");
            const auto FirstCameraHandle = Scene.FindRenderable(Pages.ResidentIds(41).front())->GpuHandle;
            Frames(R,1);
            Require(HasSpatialHandle(FirstCameraHandle) && FRendererIdentityTestAccess::SpatialCandidateBufferMatches(R),
                    "camera admission must publish the real resident source to the GPU");
            R.SetCameraPose(NextCamera, -25, 0);
            Frames(R,1);
            const auto& CameraPlan = Pages.CameraPlan();
            Require(CameraPlan.Evict == std::vector<u64>{41} && CameraPlan.Admit == std::vector<u64>{42} &&
                        HasSpatialHandle(FirstCameraHandle) && Pages.ResidentIds(42).empty(),
                    "teleport must exchange desired pages without mutating them during frame recording");
            Require(R.ApplyCameraInstancePage() == PageResult::Applied &&
                        R.ApplyCameraInstancePage() == PageResult::WaitingForFences,
                    "the explicit camera publication must evict first and keep credit until collection");
            FRendererIdentityTestAccess::Drain(R);
            Frames(R,1);
            Require(R.ApplyCameraInstancePage() == PageResult::Applied,
                    "the destination page must become admissible after frame collection");
            const auto NextCameraHandle = Scene.FindRenderable(Pages.ResidentIds(42).front())->GpuHandle;
            Frames(R,1);
            Require(NextCameraHandle.Slot == FirstCameraHandle.Slot &&
                        NextCameraHandle.Generation != FirstCameraHandle.Generation &&
                        HasSpatialHandle(NextCameraHandle) && !HasSpatialHandle(FirstCameraHandle) &&
                        FRendererIdentityTestAccess::SpatialCandidateBufferMatches(R),
                    "teleport must publish only the new slot generation");
            Require(Pages.SetCameraPolicy({32, 0, 1, false}) &&
                        R.EvictInstancePage(42) == PageResult::Applied, "camera fixture must evict its final page");
            R.SetCameraPose(FirstCamera, -25, 0);
            Frames(R,4);

            Require(Pages.SetCameraPolicy({32, 0, 1, true, true}), "automatic page policy refused");
            const u64 AutoStartFrame = R.GetFrameIndex();
            const FGpuFenceSet Submitted = R.CurrentFenceSet();
            Require(FRendererIdentityTestAccess::TryPublishCameraPageWithoutCapacity(R) ==
                        PageResult::RequiresExplicitPublication &&
                    Pages.ResidentIds(41).empty() && R.CurrentFenceSet().Direct == Submitted.Direct &&
                    R.CurrentFenceSet().AsyncCompute == Submitted.AsyncCompute,
                    "capacity refusal must leave residency unchanged and never submit a drain");

            const u32 PageRow = R.GetSceneRenderableCount();
            const auto ExpectedGeo = FRendererIdentityTestAccess::ExpectedInstanceGeo(
                R, *Scene.FindRenderable(SpatialMover));
            const bool GIWas = Settings.GetUseGI();
            const bool AsyncWas = Settings.GetUseAsyncCompute();
            Settings.SetUseGI(true);
            Settings.SetUseAsyncCompute(true);
            FGpuSceneHandle AutoFirstHandle;
            std::array<FRendererIdentityTestAccess::FQueuedGeoRead, 3> Readbacks;
            const bool SubmittedWithoutWaiting = FRendererIdentityTestAccess::WithDirectWorkInFlight(R, [&] {
                Require(!R.CompletedFenceSet().Covers(R.CurrentFenceSet()),
                        "the queue must still have submitted work before automatic admission");
                Readbacks[0] = FRendererIdentityTestAccess::QueueGeoRead(R, PageRow);
                // Deliberately omit Present while the queue is held. Both frame slots were idle
                // before the gate, so two RenderFrame calls can submit without reusing a slot.
                R.RenderFrame();
                Require(R.LastCameraInstancePageResult() == PageResult::Applied &&
                            Pages.ResidentIds(41).size() == 1,
                        "frame must admit the page even with an earlier direct reader in flight");
                AutoFirstHandle = Scene.FindRenderable(Pages.ResidentIds(41).front())->GpuHandle;
                Require(HasSpatialHandle(AutoFirstHandle), "admission must reach the candidate producer");
                const u64 AsyncReader = R.CurrentFenceSet().AsyncCompute;
                Require(AsyncReader > Submitted.AsyncCompute &&
                            R.CompletedFenceSet().AsyncCompute < AsyncReader,
                        "the admitted frame must have queued an actual async DDGI reader");
                Readbacks[1] = FRendererIdentityTestAccess::QueueGeoRead(R, PageRow);

                R.SetCameraPose(NextCamera, -25, 0);
                R.RenderFrame();
                Require(R.LastCameraInstancePageResult() == PageResult::Applied &&
                            Pages.ResidentIds(41).empty() && Pages.ResidentIds(42).empty() &&
                            Pages.Stats().RetiringInstances == 1 && !HasSpatialHandle(AutoFirstHandle),
                        "teleport must evict first and hold the retiring credit");
                Readbacks[2] = FRendererIdentityTestAccess::QueueGeoRead(R, PageRow);
                Require(R.CurrentFenceSet().AsyncCompute > AsyncReader,
                        "the evicted frame must also queue its async DDGI reader");
                Require(!R.CompletedFenceSet().Covers(R.CurrentFenceSet()),
                        "both frame submissions must precede completion of the queued reader");
            });
            Require(SubmittedWithoutWaiting, "CPU waited for an old reader before publishing residency");
            const FGpuInstanceGeo Empty{0, 0, 0, 0, 0};
            const auto InitialGeo = Readbacks[0].Read();
            const auto Admitted = Readbacks[1].Read();
            const auto Evicted = Readbacks[2].Read();
            Require(std::memcmp(&InitialGeo, &Empty, sizeof(Empty)) == 0 &&
                        std::memcmp(&Admitted, &ExpectedGeo, sizeof(ExpectedGeo)) == 0 &&
                        std::memcmp(&Evicted, &Empty, sizeof(Empty)) == 0,
                    "queued RT reads must see absent, admitted and evicted rows in submission order");
            Settings.SetUseGI(GIWas);
            Settings.SetUseAsyncCompute(AsyncWas);
            R.PresentFrame();
            Frames(R,1);
            Require(R.LastCameraInstancePageResult() == PageResult::Applied &&
                        Pages.ResidentIds(42).size() == 1u && R.GetFrameIndex() == AutoStartFrame + 3,
                    "the next frame must collect and automatically admit the destination");
            const auto AutoNextHandle = Scene.FindRenderable(Pages.ResidentIds(42).front())->GpuHandle;
            Require(AutoNextHandle.Slot == AutoFirstHandle.Slot &&
                        AutoNextHandle.Generation != AutoFirstHandle.Generation &&
                        HasSpatialHandle(AutoNextHandle) && !HasSpatialHandle(AutoFirstHandle) &&
                        FRendererIdentityTestAccess::SpatialCandidateBufferMatches(R),
                    "automatic teleport must publish the recycled slot with its new generation");
            Require(Pages.SetCameraPolicy({32, 0, 1, false}) &&
                        R.EvictInstancePage(42) == PageResult::Applied,
                    "automatic camera fixture must clear its destination page");
            Frames(R,4);
            Settings.SetSpatialMainView(false);
            Settings.SetGpuIndirectMainView(false); Settings.SetGpuCulling(false);

            Settings.SetBindlessTransforms(false);
            Settings.SetBindlessMaterials(false);
        }
        Settings.SetUseTAA(TAAWas);
    }

    // Independent final block: never perturb pixels/jitter assumed by earlier picking tests.
    {
        Settings.SetUseGI(false);Settings.SetUseReSTIRGI(false);Settings.SetUseReSTIRDI(false);
        Settings.SetUseReflections(false);Settings.SetUseAO(false);Settings.SetUseClouds(false);
        Settings.SetUseSunShadows(false);Settings.SetGpuIndirectSun(false);Settings.SetGpuIndirectLocal(false);
        Settings.SetUseTAA(false);Settings.SetDenoiser(EDenoiser::None);
        R.GetTimeOfDay().Running=false;
        Settings.SetBindlessMaterials(true);Settings.SetBindlessTransforms(true);
        const auto Ids=FRendererIdentityTestAccess::InstallSelectionFixture(R);
        const u64 BeforeId=Ids[0],LeftId=Ids[1],RightId=Ids[2];
        R.SetCameraPose({0,0,-8},0,0);Settings.SetGpuIndirectMainView(false);Settings.SetGpuCulling(false);Frames(R,4);
        auto Select=[&](u64 Id){R.SetSelectedObject(static_cast<int>(Scene.IndexOfRenderable(Id)));Frames(R,2);};
        auto MaskHasGeometry=[](const auto& M){return std::count(M.begin(),M.end(),255u)>100&&std::count(M.begin(),M.end(),0u)>100;};
        Select(LeftId);const auto LeftMask=FRendererIdentityTestAccess::OutlineMask(R);
        Select(RightId);const auto RightMask=FRendererIdentityTestAccess::OutlineMask(R);
        Require(MaskHasGeometry(LeftMask)&&MaskHasGeometry(RightMask)&&LeftMask!=RightMask,
            "selection reference needs two different, nonempty silhouettes with background");
        const size_t LeftCenter=static_cast<size_t>(180*2+1)*1280+(242*2+1);
        const size_t RightCenter=static_cast<size_t>(180*2+1)*1280+(398*2+1);
        Require(LeftMask.size()==1280u*720u&&LeftMask[LeftCenter]==255&&LeftMask[RightCenter]==0&&
            RightMask[RightCenter]==255&&RightMask[LeftCenter]==0,"selection references must occupy the independently predicted screen sides");
        if(Settings.GetBindlessTransforms()){
            Settings.SetGpuIndirectMainView(true);Settings.SetGpuCulling(true);
            Require(Settings.GetGpuIndirectMainView()&&Settings.GetGpuCulling(),"selection integration needs the migrated main-view path");
        } else std::cout<<"  (selection GPU visibility branch PULADO: transform bindless indisponivel)\n";
        Select(LeftId);
        Require(FRendererIdentityTestAccess::OutlineMask(R)==LeftMask,"indirect main-view selection changed the reference silhouette");
        auto PickAt=[&](u32 X,u32 Y){
            R.RequestPick(X,Y);int Index=-1;bool Arrived=false;
            for(u32 I=0;I<16&&!Arrived;++I){Frames(R,1);Arrived=R.TryGetPickResult(Index);}
            Require(Arrived,"selection integration pick did not arrive");return Index>=0?Scene.IdAt(static_cast<u32>(Index)):0;
        };
        Require(PickAt(242,180)==LeftId&&PickAt(398,180)==RightId,"selection fixture pixels must hit the two different objects");
        const auto BeforeHandle=Scene.FindRenderable(BeforeId)->GpuHandle;
        const auto LeftHandle=Scene.FindRenderable(LeftId)->GpuHandle;
        const auto OldIndex=Scene.IndexOfRenderable(LeftId);
        Require(R.RemoveRenderable(BeforeId),"selection predecessor removal failed");Frames(R,2);
        Require(FRendererIdentityTestAccess::OutlineMask(R)==LeftMask,"removing predecessor moved outline to a neighbor");
        Require(Scene.IndexOfRenderable(LeftId)==OldIndex-1&&R.GetSelectedObjectId()==LeftId&&
            R.GetSelectedObject()==Scene.IndexOfRenderable(LeftId),"selection did not follow its Id after the list shifted");
        const u64 RecycledBefore=R.DuplicateRenderable(RightId);Frames(R,2);
        const auto OtherHandle=Scene.FindRenderable(RecycledBefore)->GpuHandle;
        Require(OtherHandle.Slot==BeforeHandle.Slot&&OtherHandle.Generation>BeforeHandle.Generation,
            "selection fixture did not recycle the predecessor's actual residency");
        Require(R.GetSelectedObjectId()==LeftId&&FRendererIdentityTestAccess::OutlineMask(R)==LeftMask,
            "recycling a neighbor residency changed the selected silhouette");
        Select(RecycledBefore);Require(FRendererIdentityTestAccess::OutlineMask(R)==RightMask,
            "recycled neighbor must have its own distinct right-side silhouette");Select(LeftId);
        Require(PickAt(242,180)==LeftId,"selected object no longer has a real pick hit before erase");
        R.RequestPick(242,180);Frames(R,1);
        const auto Captured=FRendererIdentityTestAccess::CopiedPick(R);
        Require(Captured.Id==LeftId&&Captured.Handle==LeftHandle,"pending GPU texel must name the actual selected object");
        Require(R.RemoveRenderable(LeftId),"selected object removal failed");Frames(R,2);
        const u64 NewId=R.DuplicateRenderable(RightId);
        auto* NewObject=Scene.FindRenderable(NewId);NewObject->Transform.Position={-2,0,0};NewObject->RefreshWorldBounds();
        Scene.BumpTransformsVersion();Scene.BumpStaticCastersVersion();Frames(R,2);
        const auto NewSelectionHandle=Scene.FindRenderable(NewId)->GpuHandle;
        Require(NewSelectionHandle.Slot==LeftHandle.Slot&&NewSelectionHandle.Generation>LeftHandle.Generation,
            "selection fixture did not recycle the selected object's actual residency");
        int SelectionPickAfterErase=123;Require(R.TryGetPickResult(SelectionPickAfterErase)&&SelectionPickAfterErase==-1,
            "unconsumed pick of removed object resolved to the recycled occupant or was cancelled");
        const auto ClearColor=FRendererIdentityTestAccess::OverlayPixels(R);
        Require(ClearColor.Actual==ClearColor.WithoutOverlay,"cleared selection still composites a stale outline");
        Require(R.GetSelectedObjectId()==0&&R.GetSelectedObject()<0,"removing selected object silently selected a recycled occupant");
        Select(NewId);Require(FRendererIdentityTestAccess::OutlineMask(R)==LeftMask,
            "selecting new generation did not draw its own left-side silhouette");
        const auto SelectedColor=FRendererIdentityTestAccess::OverlayPixels(R);
        Require(SelectedColor.Actual!=SelectedColor.WithoutOverlay,"selected-object color control did not actually composite an outline");
        Require(PickAt(242,180)==NewId,"fresh pick at the reused residency did not resolve the new generation's Id");
        if(Settings.GetGpuCulling()){
            auto* Front=Scene.FindRenderable(RightId);Front->Transform.Position={-2,0,-2};Front->Transform.Scale={3,3,3};Front->RefreshWorldBounds();
            Scene.BumpTransformsVersion();Scene.BumpStaticCastersVersion();R.SetCameraPose({-2,0,-8},0,0);
            Settings.SetGpuCulling(false);Frames(R,4);const auto ThroughMask=FRendererIdentityTestAccess::OutlineMask(R);
            Require(MaskHasGeometry(ThroughMask),"occluded selection reference must contain a real silhouette");
            Require(PickAt(320,180)==RightId,"occluder must actually cover the selected object's center");
            Settings.SetGpuCulling(true);Frames(R,4);
            Require(FRendererIdentityTestAccess::MainSlotOutcome(R,NewSelectionHandle)==0xFFFFFFFDu,
                "selected object must actually be rejected by current-frame GPU HZB");
            Require(R.GetSelectedObjectId()==NewId&&FRendererIdentityTestAccess::OutlineMask(R)==ThroughMask,
                "GPU-visible stream incorrectly removed the occluded selected silhouette");

            // Use this proven occlusion pair to force a real disocclusion. Moving the
            // occluder leaves a usable prior HiZ, and the rear object has never moved.
            Front->Mobility = EMobility::Dynamic;
            const u32 FrontIndex = static_cast<u32>(Scene.IndexOfRenderable(RightId));
            Scene.BumpStaticCastersVersion(FrontIndex);
            Settings.SetUseAO(true);
            Settings.SetSpatialMainView(true);
            Settings.SetGpuTemporalDepth(true);
            Require(Settings.GetGpuTemporalDepth(), "temporal depth fixture needs the spatial path");
            Frames(R, 5);
            const auto Covered = FRendererIdentityTestAccess::TemporalDepthCounters(R);
            Require(Covered[0].Valid && Covered[0].Status == 1 &&
                    Covered[0].Classify[GpuClassifyOcclusionRejected] > 0 &&
                    Covered[1].Valid && Covered[1].Status == 1 &&
                    Covered[1].Classify[GpuClassifyIndirect] == 0,
                    "occluded rear object must be deferred and remain hidden");
            const auto CoveredGeometry = FRendererIdentityTestAccess::MainGeometry(R);

            const auto BeforeReveal = FRendererIdentityTestAccess::SpatialStats(R).ChainsRecorded;
            Front->Transform.Position.X += 8.0f;
            Front->RefreshWorldBounds();
            Scene.BumpTransformsVersion(FrontIndex);
            Frames(R, 1);
            const auto Revealed = FRendererIdentityTestAccess::TemporalDepthCounters(R);
            Require(FRendererIdentityTestAccess::SpatialStats(R).ChainsRecorded == BeforeReveal + 3 &&
                    Revealed[0].Status == 1 && Revealed[0].Classify[GpuClassifyOcclusionRejected] > 0 &&
                    Revealed[1].Status == 1 && Revealed[1].Classify[GpuClassifyIndirect] == 1 &&
                    Revealed[2].Status == 1, "newly visible rear object must write depth in recovery");
            const auto TemporalGeometry = FRendererIdentityTestAccess::MainGeometry(R);
            Require(TemporalGeometry[0] != CoveredGeometry[0], "disocclusion must actually change depth");
            const auto BeforeCut = FRendererIdentityTestAccess::SpatialStats(R).ChainsRecorded;
            R.SetCameraPose({-2,0,-8},0,0); // explicit camera cut, same pose for byte comparison
            Frames(R, 1);
            Require(FRendererIdentityTestAccess::SpatialStats(R).ChainsRecorded == BeforeCut + 2,
                    "first frame after camera cut must use conservative depth");
            const auto CompleteGeometry = FRendererIdentityTestAccess::MainGeometry(R);
            Require(std::equal(TemporalGeometry.begin(), TemporalGeometry.begin() + 5, CompleteGeometry.begin()),
                    "first disoccluded frame differs in depth, normals or G-buffer");
            Settings.SetGpuTemporalDepth(false);
            Settings.SetSpatialMainView(false);
            Settings.SetUseAO(false);
        }
        R.ClearSelection();Frames(R,1);
    }
    // Autonomous final block: extra capture frames must not perturb earlier picking tests.
    if(FRendererIdentityTestAccess::NrdAvailable(R)) {
        R.Resize(641,361); // deliberate row padding in every packed IO format
        Settings.SetDenoiser(EDenoiser::NRD);
        Settings.SetUseGI(true);Settings.SetUseReSTIRGI(true);Settings.SetUseReSTIRDI(true);
        Settings.SetUseReflections(true);Frames(R,4);
        auto Previous=FRendererIdentityTestAccess::NrdTiming(R);
        for(const auto& T:Previous) Require(T.Version>0 && T.DeltaMs==0.0f,
            "ordinary NRD frames must retain SDK automatic timing");
        const FCaptureScratch Scratch("nrd-timing");
        FCaptureRequest Q;Q.OutputDir=Scratch.Directory.wstring();
        Q.Label="identity_nrd_timing";Q.WarmupFrames=8;Q.Preset=ECapturePreset::Gameplay;
        Q.ResetHistory=true;Q.PinTimeOfDayHours=16.0f;
        Q.NrdIndirectDiagnostics=true;
        Require(R.RequestCapture(Q),"NRD timing capture refused");
        std::vector<FRendererIdentityTestAccess::FVolumeFrame> VolumeHistory;
        for(u32 I=0;I<4;++I) {
            Frames(R,1);VolumeHistory.push_back(FRendererIdentityTestAccess::ObserveVolume(R));
            const auto Now=FRendererIdentityTestAccess::NrdTiming(R);
            for(size_t J=0;J<Now.size();++J) {
                Require(Now[J].Version>Previous[J].Version,"NRD timing check did not execute denoising");
                Require(std::abs(Now[J].DeltaMs-1000.0f/60.0f)<0.00001f,
                    J==0?"indirect NRD capture uses wall-clock timing":"direct NRD capture uses wall-clock timing");
            }
            Previous=Now;
        }
        FFrameCapture::FResult Result;bool Finished=false;
        for(u32 I=0;I<32 && !Finished;++I) {Frames(R,1);
            VolumeHistory.push_back(FRendererIdentityTestAccess::ObserveVolume(R));Finished=R.ConsumeCaptureResult(Result);}
        Require(Finished,"NRD timing capture did not complete");
        Require(Result.Success,Result.Error.c_str());
        Require(Result.NrdSourceFrame+1==R.GetFrameIndex() && Result.NrdTemporalSample==8,
            "NRD sidecars do not name the frame that produced the PNG");
        FRendererIdentityTestAccess::CheckNrdCapturePayloads(R,Result,VolumeHistory);
        Frames(R,3);const auto Restored=FRendererIdentityTestAccess::NrdTiming(R);
        FRendererIdentityTestAccess::CheckHitTermsReleased(R);
        for(size_t J=0;J<Restored.size();++J) Require(Restored[J].Version>Previous[J].Version &&
            Restored[J].DeltaMs==0.0f,"NRD automatic timing was not restored after capture");
        Require(!FRendererIdentityTestAccess::OrderedWasUsed(R),"ordered selection leaked into gameplay");
        Q.Label="repeat_ordered_volume";Q.WarmupFrames=8;
        Require(R.RequestCapture(Q),"repeated ordered capture refused");
        std::vector<FRendererIdentityTestAccess::FVolumeFrame> RepeatedHistory;
        FFrameCapture::FResult Repeated;bool RepeatedDone=false;
        for(u32 I=0;I<32&&!RepeatedDone;++I){Frames(R,1);
            RepeatedHistory.push_back(FRendererIdentityTestAccess::ObserveVolume(R));
            RepeatedDone=R.ConsumeCaptureResult(Repeated);}
        Require(RepeatedDone&&Repeated.Success,"repeated ordered capture failed");
        FRendererIdentityTestAccess::CheckNrdCapturePayloads(R,Repeated,RepeatedHistory);
        Require(RepeatedHistory.size()==VolumeHistory.size(),"ordered selection histories have different lengths");
        for(size_t I=0;I<VolumeHistory.size();++I){auto A=VolumeHistory[I].Ids,B=RepeatedHistory[I].Ids;
            std::sort(A.begin(),A.end());std::sort(B.begin(),B.end());
            Require(A==B&&VolumeHistory[I].Compacted==RepeatedHistory[I].Compacted,
                "ordered capture selected different probe sets after the same reset");
            Require(VolumeHistory[I].Compacted!=1,"capture used the parallel nondeterministic selector");}
        Frames(R,1);
        FRendererIdentityTestAccess::CheckVolumeBudgetGuard(R);
        Q.Label="cancel_volume_warmup";Q.WarmupFrames=8;
        Require(R.RequestCapture(Q),"cancelable volume capture refused");Frames(R,1);
        FRendererIdentityTestAccess::CancelVolumeCapture(R);
        FFrameCapture::FResult Canceled;
        Require(R.ConsumeCaptureResult(Canceled)&&!Canceled.Success,"canceled DDGI capture did not report refusal");
        Frames(R,1);FRendererIdentityTestAccess::CheckVolumeReleased(R);

        // Cover no warmup and odd warmup after a resize of the GI producer itself.
        // Preparing at BeginSession would bind the wrong reservoir on an odd warmup.
        const bool HalfWas=Settings.GetGIHalfRes();
        for (u32 Warmup : {0u,9u}) {
            Settings.SetGIHalfRes(Warmup==9);
            Q.Label=Warmup?"producer_half_odd":"producer_full_zero";Q.WarmupFrames=Warmup;
            Require(R.RequestCapture(Q),"producer capture refused");
            FFrameCapture::FResult Probe;bool Done=false;
            for(u32 I=0;I<32&&!Done;++I){Frames(R,1);Done=R.ConsumeCaptureResult(Probe);}
            Require(Done&&Probe.Success,Probe.Error.empty()?"producer capture did not finish":Probe.Error.c_str());
            Require(Probe.NrdSourceFrame+1==R.GetFrameIndex()&&Probe.NrdTemporalSample==Warmup,
                "producer capture identifies the wrong PNG frame");
            FRendererIdentityTestAccess::CheckNrdCapturePayloads(R,Probe);
            Frames(R,1);
        }
        Settings.SetGIHalfRes(HalfWas);
        Settings.SetDenoiser(EDenoiser::None);
        Q.Label="reject_probe_without_nrd";Q.WarmupFrames=0;
        Require(R.RequestCapture(Q),"unsupported probe request was not queued for validation");
        Frames(R,1);FFrameCapture::FResult Refused;
        Require(R.ConsumeCaptureResult(Refused) && !Refused.Success && Refused.PngPath.empty(),
            "unsupported NRD probe published an ordinary capture as if diagnostics existed");
    } else std::cout << "SKIP: NRD capture timing requires both NRD instances\n";
    FRendererIdentityTestAccess::CheckDdgiCaptureSchedulerReset(R);
    FRendererIdentityTestAccess::CheckDdgiGpuReset(R);
    {
        // Same capture after different amounts of prior gameplay: verify the actual scheduled
        // updates, not merely that two CPU shadows agree with each other.
        const FCaptureScratch Scratch("ddgi-reset");
        std::array<std::array<u64,4>,4> Reference{};
        for(u32 Run=0;Run<2;++Run) {
            Frames(R,Run?7:3);
            FCaptureRequest Q;Q.OutputDir=Scratch.Directory.wstring();
            Q.Label=Run?"scheduler_b":"scheduler_a";Q.WarmupFrames=8;
            Q.Preset=ECapturePreset::Gameplay;Q.ResetHistory=true;Q.PinTimeOfDayHours=16;
            Require(R.RequestCapture(Q),"DDGI scheduler capture refused");
            for(u32 I=0;I<4;++I) {
                Frames(R,1);const auto Schedule=FRendererIdentityTestAccess::DdgiCaptureSchedule(R);
                Require(Schedule[0]==I+1 && Schedule[3]==1,"DDGI capture update timeline did not restart");
                if(!Run) Reference[I]=Schedule;
                else Require(Schedule==Reference[I],"DDGI capture schedule depends on prior gameplay");
            }
            FFrameCapture::FResult Out;bool Finished=false;
            for(u32 I=0;I<32&&!Finished;++I){Frames(R,1);Finished=R.ConsumeCaptureResult(Out);}
            Require(Finished&&Out.Success,"DDGI scheduler capture failed");Frames(R,1);
        }
    }
    FRendererIdentityTestAccess::CheckOrderedSelectionFixture(R);
    FRendererIdentityTestAccess::CheckStreamedBlas(R);
    FRendererIdentityTestAccess::CheckCameraGeometryStreaming(R, Argv[1]);
    R.Shutdown();
    std::cout << "PASS: renderer lifecycle, pending pick, slot reuse, visibility, reload e A/B "
                 "do picking bindless\n";
    return 0;
} catch (const std::exception& Error) {
    std::cerr << "FAIL: " << Error.what() << '\n';
    return 1;
}
