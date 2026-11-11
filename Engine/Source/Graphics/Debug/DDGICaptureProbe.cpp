#include "Smile/Graphics/Debug/DDGICaptureProbe.h"
#include "Smile/Graphics/Backend/D3D12/GpuResources.h"
#include <fstream>
#include <bit>
#include <limits>

namespace Smile {
    static_assert(std::endian::native==std::endian::little,"DDGI capture wire format is little endian");
    namespace {
        void ToCopy(ID3D12GraphicsCommandList* CL,ID3D12Resource* R,D3D12_RESOURCE_STATES State,bool Back) {
            if(State&D3D12_RESOURCE_STATE_COPY_SOURCE)return;
            D3D12_RESOURCE_BARRIER B{};B.Type=D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            B.Transition={R,D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                Back?D3D12_RESOURCE_STATE_COPY_SOURCE:State,Back?State:D3D12_RESOURCE_STATE_COPY_SOURCE};
            CL->ResourceBarrier(1,&B);
        }
        bool Buffer(ID3D12Resource* R) {return R&&R->GetDesc().Dimension==D3D12_RESOURCE_DIMENSION_BUFFER;}
        struct FMap {
            ID3D12Resource* R;void* Data=nullptr;
            FMap(ID3D12Resource* Resource,u64 Bytes):R(Resource){const D3D12_RANGE Range{0,static_cast<SIZE_T>(Bytes)};
                if(FAILED(R->Map(0,&Range,&Data)))Data=nullptr;}
            ~FMap(){if(Data){const D3D12_RANGE Empty{};R->Unmap(0,&Empty);}}
        };
    }
    bool FDDGICaptureProbe::Prepare(ID3D12Device* Device,const FSources& S,u32 Warmup) {
        if(!Device||HasResources()||!Buffer(S.Indices)||!Buffer(S.Counters)||!Buffer(S.Constants))return false;
        constexpr u64 Budget=512ull*1024*1024;
        const u64 Frames=static_cast<u64>(Warmup)+1;
        const u64 IB=S.Indices->GetDesc().Width,CB=S.Counters->GetDesc().Width;
        if(!IB||IB%4||IB/4>std::numeric_limits<u32>::max()||CB!=28||!S.ConstantBytes||
           S.ConstantBytes>65536||S.ConstantBytes%4)return false;
        const u64 RecordBytes=IB+CB+S.ConstantBytes;
        if(RecordBytes>Budget||Frames>Budget/RecordBytes||Frames>std::numeric_limits<u32>::max())return false;
        std::array<FSnapshot,4> Prepared;
        u64 Total=Frames*RecordBytes;
        try {
            for(u32 I=0;I<4;++I) {
                auto& V=Prepared[I];V.Source=S.Volume[I];if(!V.Source)return false;
                const auto D=V.Source->GetDesc();V.Width=D.Width;V.Height=D.Height;
                V.Dimension=static_cast<u32>(D.Dimension);
                if(I<2) {
                    if(D.Dimension!=D3D12_RESOURCE_DIMENSION_TEXTURE2D||D.MipLevels!=1||D.DepthOrArraySize!=1||
                       D.SampleDesc.Count!=1||!D.Width||!D.Height)return false;
                    if(D.Format!=(I==0?DXGI_FORMAT_R16G16B16A16_FLOAT:DXGI_FORMAT_R16G16_FLOAT))return false;
                    V.Format=static_cast<u32>(D.Format);
                    u32 Rows;Device->GetCopyableFootprints(&D,0,1,0,&V.Layout,&Rows,&V.RowBytes,&V.Bytes);
                    if(Rows!=D.Height)return false;
                } else {
                    if(D.Dimension!=D3D12_RESOURCE_DIMENSION_BUFFER||D.Width!=(I==2?IB*4:IB))return false;
                    V.Format=I==2?DXGI_FORMAT_R32G32B32A32_FLOAT:DXGI_FORMAT_R32_UINT;
                    V.RowBytes=V.Bytes=D.Width;
                }
                if(V.Bytes>Budget-Total)return false;Total+=V.Bytes;
                V.Readback=GpuResources::CreateReadbackBuffer(Device,V.Bytes);
            }
            auto T=GpuResources::CreateReadbackBuffer(Device,Frames*RecordBytes);
            std::vector<FStamp> F(static_cast<size_t>(Frames));
            Volume=std::move(Prepared);Timeline=std::move(T);Stamps=std::move(F);
        } catch(...){return false;}
        IndexSource=S.Indices;CounterSource=S.Counters;ConstantSource=S.Constants;
        IndexBytes=IB;CounterBytes=CB;CbBytes=S.ConstantBytes;Stride=RecordBytes;
        Recorded=0;Invalid=Shot=Pending=false;FenceTicket=0;return true;
    }
    void FDDGICaptureProbe::Record(ID3D12GraphicsCommandList* CL,const FSources& S,
                                  u32 Frame,u32 Sample,bool Shoot) {
        if(!CL||!Timeline||Recorded>=Stamps.size()||
           S.Indices!=IndexSource||S.Counters!=CounterSource||S.Constants!=ConstantSource||
           S.ConstantBytes!=CbBytes||S.ConstantOffset>ConstantSource->GetDesc().Width||
           CbBytes>ConstantSource->GetDesc().Width-S.ConstantOffset||
           Shoot!=(Recorded+1==Stamps.size())){Invalid=true;return;}
        for(u32 I=0;I<4;++I)if(S.Volume[I]!=Volume[I].Source){Invalid=true;return;}
        if(Recorded&&(Frame!=Stamps[Recorded-1].Frame+1||Sample!=Stamps[Recorded-1].Sample+1)){Invalid=true;return;}
        const u64 Offset=static_cast<u64>(Recorded)*Stride;
        auto Copy=[&](ID3D12Resource* R,D3D12_RESOURCE_STATES State,u64 From,u64 To,u64 Bytes) {
            ToCopy(CL,R,State,false);CL->CopyBufferRegion(Timeline.Get(),To,R,From,Bytes);ToCopy(CL,R,State,true);
        };
        Copy(S.Indices,S.IndexState,0,Offset,IndexBytes);
        Copy(S.Counters,S.CounterState,0,Offset+IndexBytes,CounterBytes);
        Copy(S.Constants,D3D12_RESOURCE_STATE_GENERIC_READ,S.ConstantOffset,Offset+IndexBytes+CounterBytes,CbBytes);
        Stamps[Recorded++]={Frame,Sample,S.Compacted?(S.Ordered?2u:1u):0u};Pending=true;
        if(!Shoot)return;
        for(u32 I=0;I<4;++I) {
            auto& V=Volume[I];ToCopy(CL,V.Source,S.States[I],false);
            if(I>=2)CL->CopyBufferRegion(V.Readback.Get(),0,V.Source,0,V.Bytes);
            else {
                D3D12_TEXTURE_COPY_LOCATION From{},To{};From.pResource=V.Source;
                From.Type=D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
                To.pResource=V.Readback.Get();To.Type=D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;To.PlacedFootprint=V.Layout;
                CL->CopyTextureRegion(&To,0,0,0,&From,nullptr);
            }
            ToCopy(CL,V.Source,S.States[I],true);
        }
        Shot=true;
    }
    bool FDDGICaptureProbe::Complete(u32 Frame,u32 Sample) const {
        return Timeline&&!Pending&&FenceTicket&&!Invalid&&Shot&&Recorded==Stamps.size()&&Recorded&&
               Stamps.back().Frame==Frame&&Stamps.back().Sample==Sample;
    }
    bool FDDGICaptureProbe::Write(const std::filesystem::path& Path) const {
        if(!Recorded||!Complete(Stamps.back().Frame,Stamps.back().Sample))return false;
        try {
            std::ofstream F(Path,std::ios::binary);if(!F)return false;
            auto U32=[&](u32 V){F.write(reinterpret_cast<const char*>(&V),4);};
            auto U64=[&](u64 V){F.write(reinterpret_cast<const char*>(&V),8);};
            F.write("SMDDGI2\0",8);U32(2);U32(Recorded);U32(static_cast<u32>(IndexBytes/4));
            U32(static_cast<u32>(CounterBytes/4));U32(CbBytes);U32(4);
            U32(Stamps.back().Frame);U32(Stamps.back().Sample);
            for(const auto& V:Volume) {
                U32(V.Format);U32(V.Dimension);U64(V.Width);U32(V.Height);
                U64(V.RowBytes);U64(V.RowBytes*V.Height);
            }
            {
                FMap T(Timeline.Get(),Stride*Recorded);if(!T.Data)return false;
                for(u32 I=0;I<Recorded;++I) {
                    U32(Stamps[I].Frame);U32(Stamps[I].Sample);U32(Stamps[I].Compacted);
                    F.write(static_cast<const char*>(T.Data)+static_cast<u64>(I)*Stride,Stride);
                }
            }
            for(const auto& V:Volume) {
                FMap M(V.Readback.Get(),V.Bytes);if(!M.Data)return false;
                for(u32 Y=0;Y<V.Height;++Y) {
                    const u64 Offset=V.Dimension==D3D12_RESOURCE_DIMENSION_BUFFER?0:
                        V.Layout.Offset+static_cast<u64>(Y)*V.Layout.Footprint.RowPitch;
                    F.write(static_cast<const char*>(M.Data)+Offset,V.RowBytes);
                }
            }
            F.close();return static_cast<bool>(F);
        }catch(...){return false;}
    }
    void FDDGICaptureProbe::Release(){*this={};}
}
