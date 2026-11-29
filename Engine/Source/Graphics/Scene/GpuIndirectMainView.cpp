#include "Smile/Graphics/Scene/GpuIndirectMainView.h"

#include "Smile/Core/HResultCheck.h"
#include "Smile/Graphics/Backend/D3D12/Barriers.h"
#include "Smile/Graphics/Backend/D3D12/TextureSRVHeap.h"
#include "Smile/Scene/Scene.h"

#include <algorithm>
#include <cstring>
#include <cmath>
#include <numeric>
#include <limits>
#include <new>
#include <stdexcept>

namespace Smile {
    namespace {
        constexpr u32 kInvalidSlot = 0xFFFFFFFFu;

        // VramTracker retains these pointers: labels must have static lifetime, including
        // snapshots read after the owner has released its resources. Never concatenate a prefix.
        struct FResourceLabels {
            const char *Candidates, *Ranges, *RangeBases, *Regions, *ExpandedSlots, *ExpandCounters,
                       *BatchCounts, *ClassifyCounters, *IndirectArgs, *BatchCursors, *ScatterCounters,
                       *DrawCounts, *Status;
        };
        constexpr FResourceLabels kMainLabels{
            "GpuMainViewCandidates", "GpuMainViewRanges", "GpuMainViewRangeBases", "GpuMainViewRegions",
            "GpuMainViewExpandedSlots", "GpuMainViewExpandCounters", "GpuMainViewBatchCounts",
            "GpuMainViewClassifyCounters", "GpuMainViewIndirectArgs", "GpuMainViewBatchCursors",
            "GpuMainViewScatterCounters", "GpuMainViewDrawCounts", "GpuMainViewStatus"};
        constexpr FResourceLabels kSunLabels{
            "GpuSunCandidates", "GpuSunRanges", "GpuSunRangeBases", "GpuSunRegions",
            "GpuSunExpandedSlots", "GpuSunExpandCounters", "GpuSunBatchCounts",
            "GpuSunClassifyCounters", "GpuSunIndirectArgs", "GpuSunBatchCursors",
            "GpuSunScatterCounters", "GpuSunDrawCounts", "GpuSunStatus"};
        constexpr FResourceLabels kLocalLabels{
            "GpuLocalCandidates", "GpuLocalRanges", "GpuLocalRangeBases", "GpuLocalRegions",
            "GpuLocalExpandedSlots", "GpuLocalExpandCounters", "GpuLocalBatchCounts",
            "GpuLocalClassifyCounters", "GpuLocalIndirectArgs", "GpuLocalBatchCursors",
            "GpuLocalScatterCounters", "GpuLocalDrawCounts", "GpuLocalStatus"};

        // A tabela de descritores de UM banco de passe/frame slot: os passos em sequencia, com SRVs e
        // depois as UAVs, na ordem dos registradores do shader.
        //
        //   expand:   t0 ranges  t1 prefixos  t2 candidatos  t3 meta                       u0 saidas  u1 contadores
        //   classify: t0 saidas  t1 meta  t2 materiais  t3 malhas                          u0 lotes   u1 contadores
        //   scatter:  t0 saidas  t1-t3 tabelas  t4 regioes  t5 lotes                        u0 args  u1 cursores  u2 contadores
        //   final:    t0 lotes  t1 regioes  t2 cont. scatter  t3 cursores  t4 cont. classify  t5 cont. expand
        //                                                                                    u0 DrawCounts  u1 status
        struct FPasso {
            u32 Srv;
            u32 NumSrv;
            u32 Uav;
            u32 NumUav;
        };
        constexpr FPasso kExpand   { 0u, 4u, 4u, 2u };
        constexpr FPasso kClassify { 6u, 4u, 10u, 2u };
        constexpr FPasso kScatter  { 12u, 6u, 18u, 3u };
        constexpr FPasso kFinalize { 21u, 6u, 27u, 2u };
        constexpr FPasso kCull     { 29u, 4u, 33u, 1u };
        constexpr FPasso kCompact  { 34u, 1u, 35u, 2u };
        constexpr FPasso kPrepareCompact { 37u, 2u, 39u, 3u };
        constexpr u32 kDescriptorsPerSlot = 42u;
        // Main view has no compact-shadow dispatch. Use its unused descriptor slots.
        constexpr FPasso kTemporalDepth { 34u, 3u, 37u, 2u };
        static_assert(kTemporalDepth.Uav + kTemporalDepth.NumUav <= kDescriptorsPerSlot);
        constexpr FPasso kSunCull { 42u, 4u, 46u, 1u };
        constexpr FPasso kSunMaskCompact { 47u, 2u, 49u, 2u };
        constexpr FPasso kSunMask { 51u, 3u, 54u, 1u };
        constexpr u32 kSunDescriptorsPerSlot = 55u;
        constexpr FPasso kLocalMask { 42u, 3u, 45u, 1u };
        constexpr FPasso kApplyLocalMask { 46u, 2u, 48u, 1u };
        constexpr FPasso kLocalSourceCull { 49u, 4u, 53u, 1u };
        constexpr FPasso kLocalExpand { kExpand.Srv, kExpand.NumSrv, 54u, 2u };
        constexpr u32 kLocalDescriptorsPerSlot = 56u;
        static_assert(kLocalMask.Srv == kDescriptorsPerSlot &&
            kLocalMask.Uav == kLocalMask.Srv + kLocalMask.NumSrv &&
            kApplyLocalMask.Srv == kLocalMask.Uav + kLocalMask.NumUav &&
            kApplyLocalMask.Uav == kApplyLocalMask.Srv + kApplyLocalMask.NumSrv &&
            kLocalSourceCull.Srv == kApplyLocalMask.Uav + kApplyLocalMask.NumUav &&
            kLocalSourceCull.Uav == kLocalSourceCull.Srv + kLocalSourceCull.NumSrv &&
            kLocalSourceCull.NumSrv == kCull.NumSrv && kLocalSourceCull.NumUav == kCull.NumUav &&
            kLocalExpand.Uav == kLocalSourceCull.Uav + kLocalSourceCull.NumUav &&
            kLocalExpand.NumUav == kExpand.NumUav &&
            kLocalDescriptorsPerSlot == kLocalExpand.Uav + kLocalExpand.NumUav);
        static_assert(kExpand.Uav == kExpand.Srv + kExpand.NumSrv &&
                      kClassify.Srv == kExpand.Uav + kExpand.NumUav &&
                      kClassify.Uav == kClassify.Srv + kClassify.NumSrv &&
                      kScatter.Srv == kClassify.Uav + kClassify.NumUav &&
                      kScatter.Uav == kScatter.Srv + kScatter.NumSrv &&
                      kFinalize.Srv == kScatter.Uav + kScatter.NumUav &&
                      kFinalize.Uav == kFinalize.Srv + kFinalize.NumSrv &&
                      kCull.Srv == kFinalize.Uav + kFinalize.NumUav &&
                      kCompact.Srv == kCull.Uav + kCull.NumUav &&
                      kPrepareCompact.Srv == kCompact.Uav + kCompact.NumUav &&
                      kDescriptorsPerSlot == kPrepareCompact.Uav + kPrepareCompact.NumUav,
                      "as tabelas dos passos sao contiguas e cobrem o banco inteiro");
        static_assert(kSunCull.Srv == kDescriptorsPerSlot &&
                      kSunCull.NumSrv == kCull.NumSrv && kSunCull.NumUav == kCull.NumUav &&
                      kSunMaskCompact.Srv == kSunCull.Uav + kSunCull.NumUav &&
                      kSunMaskCompact.Uav == kSunMaskCompact.Srv + kSunMaskCompact.NumSrv &&
                      kSunMask.Srv == kSunMaskCompact.Uav + kSunMaskCompact.NumUav &&
                      kSunMask.Uav == kSunMask.Srv + kSunMask.NumSrv &&
                      kSunDescriptorsPerSlot == kSunMask.Uav + kSunMask.NumUav);

        constexpr u32 kCbExpand = 0u, kCbClassify = 1u, kCbScatter = 2u, kCbFinalize = 3u;
        constexpr u32 kCbCull = 4u;
        constexpr u32 kCbSourceCull = 5u;
        constexpr u32 kCbsPerSlot = 6u;
        constexpr u32 kCompactCbStride = D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT;
        constexpr u32 kCompactCbBytes = 4u * kCompactCbStride;
        // Os dois `uint4` de cada cbuffer.
        constexpr u32 kCbBytes = 32u;
        struct FCullConstants {
            Mat44 ViewProjection;
            u32 Outputs, BoundsCapacity, Frustum, Occlusion;
            f32 Width, Height, Mips, Bias;
            std::array<Vec4, 6> Planes;
            u32 Shadow, PlaneCount, Mobility, ForcedDynamicSlot;
            f32 MinCasterExtent, SphereEnabled, Pad[2];
            Vec4 LightSphere;
        };
        static_assert(sizeof(FCullConstants) == 240 && offsetof(FCullConstants, Outputs) == 64 &&
                      offsetof(FCullConstants, Width) == 80 && offsetof(FCullConstants, Planes) == 96 &&
                      offsetof(FCullConstants, Shadow) == 192 && offsetof(FCullConstants, MinCasterExtent) == 208 &&
                      offsetof(FCullConstants, LightSphere) == 224);
        struct FTemporalDepthConstants {
            Mat44 ViewProjection;
            u32 Outputs, BoundsCapacity, Phase, Occlusion;
            f32 Width, Height, Mips, Bias;
        };
        static_assert(sizeof(FTemporalDepthConstants) == 96 &&
                      offsetof(FTemporalDepthConstants, Width) == 80);

        constexpr u64 kStatusBytes   = 2u * sizeof(u32);
        constexpr u64 kExpandBytes   = GpuExpandCounterCount * sizeof(u32);
        constexpr u64 kClassifyBytes = GpuClassifyOutcomeCount * sizeof(u32);
        constexpr u64 kScatterBytes  = GpuScatterCounterCount * sizeof(u32);

        // O readback de um slot: status e os contadores dos tres passos por candidato.
        constexpr u64 kReadStatus      = 0u;
        constexpr u64 kReadExpand      = kReadStatus + kStatusBytes;
        constexpr u64 kReadClassify    = kReadExpand + kExpandBytes;
        constexpr u64 kReadScatter     = kReadClassify + kClassifyBytes;
        constexpr u64 kReadbackPerSlot = kReadScatter + kScatterBytes;

        // Os estados de repouso que a cadeia deixa SEM barreira final: ela termina com os tres lendo em
        // compute. Se um repouso mudar, a barreira que falta aparece aqui, e nao na camada de debug.
        static_assert(FGpuIndirectMainView::kExpandedRestState ==
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        static_assert(FGpuIndirectMainView::kBatchRestState ==
                      D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    const char* GpuMainViewReason(u32 _Reason) {
        switch (_Reason) {
        case GpuMainViewOk:                 return "cadeia gravada";
        case GpuMainViewNotBuilt:           return "sem Setup completo";
        case GpuMainViewNoCommandList:      return "sem command list";
        case GpuMainViewNotPrepared:        return "sem preparacao valida para a lista";
        case GpuMainViewCandidatesOverflow: return "a lista de candidatos nao coube";
        case GpuMainViewTooManyRanges:      return "ranges demais";
        case GpuMainViewTooManyOutputs:     return "saidas da expansao alem da capacidade";
        case GpuMainViewDispatchTooLarge:   return "saidas alem de um dispatch";
        case GpuMainViewBadPoolViews:       return "view de pool invalida";
        case GpuMainViewUploadRefused:      return "copia recusada pelo staging";
        case GpuMainViewLayoutRefused:      return "layout de regioes recusado";
        case GpuMainViewSmallBatchBuffers:  return "lotes alem dos buffers por lote";
        case GpuMainViewRegionsRefused:     return "tabela de regioes recusada";
        case GpuMainViewClassifyRefused:    return "classificacao recusada";
        case GpuMainViewRecordRefused:      return "gravacao dos draws recusada";
        case GpuMainViewMissingClassConsumer: return "classe elegivel sem consumidor";
        default:                            return "motivo desconhecido";
        }
    }

    void FGpuIndirectMainView::Initialize(ID3D12Device* _Device, u32 _PassCapacity, EResources _Resources,
                                         u32 _PipelineClasses) {
        if (Built_ || _PassCapacity < 2 || _PassCapacity > kMaxPasses)
            throw std::invalid_argument("indirect pass capacity must be [2,64], before Setup");
        if ((GpuIndirectClassMask(_PipelineClasses) & ~kGpuIndirectRasterClasses) != 0u)
            throw std::invalid_argument("unsupported indirect pipeline classes (blend stays CPU)");
        PipelineClasses_ = GpuIndirectClassMask(_PipelineClasses);
        PassCapacity_ = _PassCapacity;
        Resources_ = _Resources;
        Initialized_ = false;
        ExpandPipeline_.Initialize(_Device, "ExpandInstanceRanges.cs_6_0.cso", kExpand.NumSrv,
                                   kExpand.NumUav);
        CullPipeline_.Initialize(_Device, "CullCandidates.cs_6_0.cso", kCull.NumSrv, kCull.NumUav);
        if (_Resources == EResources::MainView && _PassCapacity >= 3)
            TemporalDepthPipeline_.Initialize(_Device, "TemporalDepthCandidates.cs_6_0.cso",
                                              kTemporalDepth.NumSrv, kTemporalDepth.NumUav);
        ClassifyPipeline_.Initialize(_Device, "ClassifyCandidates.cs_6_0.cso", kClassify.NumSrv,
                                     kClassify.NumUav);
        ScatterPipeline_.Initialize(_Device, "ScatterIndirectArgs.cs_6_0.cso", kScatter.NumSrv,
                                    kScatter.NumUav);
        FinalizePipeline_.Initialize(_Device, "FinalizeDrawCounts.cs_6_0.cso", kFinalize.NumSrv,
                                     kFinalize.NumUav);
        if (_Resources != EResources::MainView) {
            CompactPipeline_.Initialize(_Device, "CompactShadowCandidates.cs_6_0.cso", 1, 2);
            PrepareCompactPipeline_.Initialize(_Device, "PrepareCompactShadowView.cs_6_0.cso", 2, 3);
            D3D12_INDIRECT_ARGUMENT_DESC Arg{};
            Arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
            const D3D12_COMMAND_SIGNATURE_DESC Desc{sizeof(D3D12_DISPATCH_ARGUMENTS), 1, &Arg, 0};
            SMILE_HR(_Device->CreateCommandSignature(&Desc, nullptr, IID_PPV_ARGS(&DispatchSignature_)));
        }
        if (_Resources == EResources::Sun) {
            SunMaskPipeline_.Initialize(_Device,"BuildSunPassMasks.cs_6_0.cso",kSunMask.NumSrv,kSunMask.NumUav);
            SunMaskCompactPipeline_.Initialize(_Device,"CompactSunPassMasks.cs_6_0.cso",
                kSunMaskCompact.NumSrv,kSunMaskCompact.NumUav);
        }
        if (_Resources == EResources::Local) {
            LocalMaskPipeline_.Initialize(_Device, "BuildLocalPassMasks.cs_6_0.cso",
                kLocalMask.NumSrv, kLocalMask.NumUav);
            ApplyLocalMaskPipeline_.Initialize(_Device, "ApplyLocalPassMask.cs_6_0.cso",
                kApplyLocalMask.NumSrv, kApplyLocalMask.NumUav);
        }
        Device_      = _Device;
        Initialized_ = true;
    }

    void FGpuIndirectMainView::Setup(ID3D12Device* _Device, FTextureSRVHeap& _SRVHeap,
                                     u32 _SlotCapacity, u32 _PoolCount) {
        // FAIL-CLOSED, como os Setup das tabelas: pronto so na ultima linha, e quem lanca sai LIBERADO. O
        // anterior sai ANTES de o novo ser criado — o pico e so o novo, como no FGpuTableStorage::Create.
        Release(_SRVHeap);
        try {
            if (!Initialized_ || Device_.Get() != _Device)
                throw std::logic_error("FGpuIndirectMainView::Setup sem Initialize neste device");

            const u32 Slots = std::max(_SlotCapacity, 1u);
            // Sem pool, ou pools demais para a tabela de lotes, nao ha lote: os buffers por lote nascem com
            // uma linha (recurso de zero bytes e ilegal), e a recontagem do layout recusa o frame.
            u32 Lotes = 0;
            if (GpuClassifyBatchBufferSlots(_PoolCount, Lotes) != GpuClassifyPreflightOk) Lotes = 0;
            const u32 LinhasDeLote = std::max(Lotes, 1u);

            const auto& Names = Resources_ == EResources::Local ? kLocalLabels :
                                Resources_ == EResources::Sun ? kSunLabels : kMainLabels;
            CandidateStorage_.Create(_Device, _SRVHeap, sizeof(FGpuCandidateId), Slots,
                                     Names.Candidates);
            // The median tree and appended tree can each have a partial leaf.
            const u32 RangeCapacity = Resources_ == EResources::MainView
                ? (Slots - 1u) / (kSpatialCellSize / 2) + 2u : 1u;
            RangeStorage_.Create(_Device, _SRVHeap, sizeof(FInstanceRange), RangeCapacity, Names.Ranges);
            BaseStorage_.Create(_Device, _SRVHeap, sizeof(u32), RangeCapacity, Names.RangeBases);
            RegionStorage_.Create(_Device, _SRVHeap, sizeof(FGpuIndirectRegion), LinhasDeLote,
                                  Names.Regions);

            // Cada um NASCE no seu estado de repouso: a primeira barreira da primeira cadeia parte dele.
            auto Uav = [&](u64 _Bytes, D3D12_RESOURCE_STATES _Repouso, const char* _Rotulo) {
                return GpuResources::CreateBuffer(_Device, _Bytes,
                                                  D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, _Repouso,
                                                  EVramCategory::Misc, _Rotulo);
            };
            const u64 BytesDeLote = static_cast<u64>(LinhasDeLote) * sizeof(u32);
            ExpandedSlots_    = Uav(static_cast<u64>(Slots) * sizeof(u32), kExpandedRestState,
                                    Names.ExpandedSlots);
            ExpandCounters_   = Uav(kExpandBytes, kCountersRestState, Names.ExpandCounters);
            BatchCounts_      = Uav(BytesDeLote, kBatchRestState, Names.BatchCounts);
            ClassifyCounters_ = Uav(kClassifyBytes, kCountersRestState, Names.ClassifyCounters);
            IndirectArgs_     = Uav(GpuScatterArgsBytes(Slots), kArgsRestState, Names.IndirectArgs);
            BatchCursors_     = Uav(BytesDeLote, kBatchRestState, Names.BatchCursors);
            ScatterCounters_  = Uav(kScatterBytes, kCountersRestState, Names.ScatterCounters);
            DrawCounts_       = Uav(BytesDeLote, kDrawCountsRestState, Names.DrawCounts);
            Status_           = Uav(kStatusBytes, kCountersRestState, Names.Status);
            if (Resources_ != EResources::MainView) {
                const bool Sun = Resources_ == EResources::Sun;
                CompactSlots_ = Uav(static_cast<u64>(Slots) * sizeof(u32), kExpandedRestState,
                    Sun ? "GpuSunCompactSlots" : "GpuLocalCompactSlots");
                CompactCount_ = Uav(2u * sizeof(u32), kExpandedRestState,
                    Sun ? "GpuSunCompactCount" : "GpuLocalCompactCount");
                BroadCounters_ = Uav(kExpandBytes, kExpandedRestState,
                    Sun ? "GpuSunBroadCounters" : "GpuLocalBroadCounters");
                CompactConstants_ = Uav(kCompactCbBytes, D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER,
                    Sun ? "GpuSunCompactConstants" : "GpuLocalCompactConstants");
                CompactDispatch_ = Uav(sizeof(D3D12_DISPATCH_ARGUMENTS), kArgsRestState,
                    Sun ? "GpuSunCompactDispatch" : "GpuLocalCompactDispatch");
                ShadowExpandedSource_ = GpuResources::CreateBuffer(_Device,
                    static_cast<u64>(Slots) * sizeof(u32), Sun ? D3D12_RESOURCE_FLAG_NONE :
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, kExpandedRestState,
                    EVramCategory::Misc, Sun ? "GpuSunExpandedSource" : "GpuLocalExpandedSource");
                if (Sun) {
                    SunPassMasks_ = Uav(static_cast<u64>(Slots)*sizeof(u32),kExpandedRestState,"GpuSunPassMasks");
                    SunMaskConstants_ = GpuResources::CreateUploadBuffer(_Device,sizeof(FGpuSunMaskConstants),kFrameSlots,true);
                } else {
                    LocalPassMasks_ = Uav(static_cast<u64>(Slots)*sizeof(u32), kExpandedRestState,
                        "GpuLocalPassMasks");
                    // The first face of each light writes its own bank once. Later lights must
                    // not overwrite an upload CB referenced by an earlier light's queued work.
                    LocalMaskConstants_ = GpuResources::CreateUploadBuffer(_Device,
                        sizeof(FGpuLocalMaskConstants), kFrameSlots * PassCapacity_, true);
                }
            }

            // Zeros do tamanho do maior acumulador: o reset copia daqui. Conteudo imutavel, entao um so
            // serve os dois frame slots.
            const u64 BytesDeZero = std::max(BytesDeLote, kClassifyBytes);
            Zeros_ = GpuResources::CreateUploadBuffer(_Device, BytesDeZero, 1, /*ForConstantBuffer=*/false);
            std::memset(Zeros_.Mapped, 0, static_cast<size_t>(BytesDeZero));

            ConstantBuffers_ = GpuResources::CreateUploadBuffer(_Device, sizeof(FCullConstants),
                                                                kCbsPerSlot * kFrameSlots * PassCapacity_, true);
            std::memset(ConstantBuffers_.Mapped, 0,
                        static_cast<size_t>(ConstantBuffers_.SliceBytes * ConstantBuffers_.SliceCount));

            Readback_ = GpuResources::CreateReadbackBuffer(_Device, kReadbackPerSlot * kFrameSlots * PassCapacity_);
            u8* Mapeado = nullptr;
            SMILE_HR(Readback_->Map(0, nullptr, reinterpret_cast<void**>(&Mapeado)));
            ReadbackMapped_ = Mapeado;

            // As views dos buffers da cadeia, escritas UMA vez por slot. As das tabelas canonicas e dos
            // buffers que sobem sao copiadas a cada gravacao (ver `Record`).
            auto Srv = [&](ID3D12Resource* _R, u32 _Elementos, u32 _Stride, u32 _Indice) {
                const D3D12_SHADER_RESOURCE_VIEW_DESC D =
                    GpuResources::SrvStructuredBuffer(_Elementos, _Stride);
                _Device->CreateShaderResourceView(_R, &D, _SRVHeap.CpuHandle(_Indice));
            };
            auto UavView = [&](ID3D12Resource* _R, u32 _Elementos, u32 _Stride, u32 _Indice) {
                const D3D12_UNORDERED_ACCESS_VIEW_DESC D =
                    GpuResources::UavStructuredBuffer(_Elementos, _Stride);
                _Device->CreateUnorderedAccessView(_R, nullptr, &D, _SRVHeap.CpuHandle(_Indice));
            };
            const u32 Dword = sizeof(u32);
            for (u32 Bank = 0; Bank < kFrameSlots * PassCapacity_; ++Bank) {
                u32& Base = DescriptorBase_[Bank];
                Base = _SRVHeap.Allocate(Resources_ == EResources::Sun ? kSunDescriptorsPerSlot :
                    Resources_ == EResources::Local ? kLocalDescriptorsPerSlot : kDescriptorsPerSlot);
                UavView(ExpandedSlots_.Get(), Slots, Dword, Base + kExpand.Uav + 0u);
                UavView(ExpandCounters_.Get(), GpuExpandCounterCount, Dword, Base + kExpand.Uav + 1u);

                Srv(ExpandedSlots_.Get(), Slots, Dword, Base + kClassify.Srv + 0u);
                UavView(BatchCounts_.Get(), LinhasDeLote, Dword, Base + kClassify.Uav + 0u);
                UavView(ClassifyCounters_.Get(), GpuClassifyOutcomeCount, Dword, Base + kClassify.Uav + 1u);

                Srv(ExpandedSlots_.Get(), Slots, Dword, Base + kScatter.Srv + 0u);
                Srv(BatchCounts_.Get(), LinhasDeLote, Dword, Base + kScatter.Srv + 5u);
                UavView(IndirectArgs_.Get(), Slots, sizeof(FGpuIndirectDrawArgs), Base + kScatter.Uav + 0u);
                UavView(BatchCursors_.Get(), LinhasDeLote, Dword, Base + kScatter.Uav + 1u);
                UavView(ScatterCounters_.Get(), GpuScatterCounterCount, Dword, Base + kScatter.Uav + 2u);

                Srv(BatchCounts_.Get(), LinhasDeLote, Dword, Base + kFinalize.Srv + 0u);
                Srv(ScatterCounters_.Get(), GpuScatterCounterCount, Dword, Base + kFinalize.Srv + 2u);
                Srv(BatchCursors_.Get(), LinhasDeLote, Dword, Base + kFinalize.Srv + 3u);
                Srv(ClassifyCounters_.Get(), GpuClassifyOutcomeCount, Dword, Base + kFinalize.Srv + 4u);
                Srv(ExpandCounters_.Get(), GpuExpandCounterCount, Dword, Base + kFinalize.Srv + 5u);
                UavView(DrawCounts_.Get(), LinhasDeLote, Dword, Base + kFinalize.Uav + 0u);
                UavView(Status_.Get(), 2u, Dword, Base + kFinalize.Uav + 1u);
                UavView(ExpandedSlots_.Get(), Slots, Dword, Base + kCull.Uav);
                Srv(CompactSlots_.Get(), Slots, Dword, Base + kCull.Srv + 3);
                if (Resources_ != EResources::MainView) {
                    Srv(ExpandedSlots_.Get(), Slots, Dword, Base + kCompact.Srv);
                    UavView(CompactSlots_.Get(), Slots, Dword, Base + kCompact.Uav);
                    UavView(CompactCount_.Get(), 2, Dword, Base + kCompact.Uav + 1);
                    Srv(CompactCount_.Get(), 2, Dword, Base + kPrepareCompact.Srv);
                    Srv(BroadCounters_.Get(), GpuExpandCounterCount, Dword, Base + kPrepareCompact.Srv + 1);
                    UavView(CompactConstants_.Get(), kCompactCbBytes / Dword, Dword, Base + kPrepareCompact.Uav);
                    UavView(CompactDispatch_.Get(), 3, Dword, Base + kPrepareCompact.Uav + 1);
                    UavView(ExpandCounters_.Get(), GpuExpandCounterCount, Dword, Base + kPrepareCompact.Uav + 2);
                }
                if (Resources_ == EResources::Sun) {
                    Srv(ShadowExpandedSource_.Get(), Slots, Dword, Base + kSunCull.Srv + 3);
                    UavView(ExpandedSlots_.Get(), Slots, Dword, Base + kSunCull.Uav);
                    Srv(ShadowExpandedSource_.Get(), Slots, Dword, Base + kSunMaskCompact.Srv);
                    Srv(SunPassMasks_.Get(), Slots, Dword, Base + kSunMaskCompact.Srv+1);
                    UavView(CompactSlots_.Get(), Slots, Dword, Base + kSunMaskCompact.Uav);
                    UavView(CompactCount_.Get(),2,Dword,Base+kSunMaskCompact.Uav+1);
                    Srv(ShadowExpandedSource_.Get(), Slots, Dword, Base + kSunMask.Srv);
                    UavView(SunPassMasks_.Get(), Slots, Dword, Base + kSunMask.Uav);
                }
                if (Resources_ == EResources::Local) {
                    UavView(ShadowExpandedSource_.Get(), Slots, Dword, Base + kLocalExpand.Uav);
                    UavView(ExpandCounters_.Get(), GpuExpandCounterCount, Dword, Base + kLocalExpand.Uav + 1);
                    Srv(ShadowExpandedSource_.Get(), Slots, Dword, Base + kLocalSourceCull.Srv + 3);
                    UavView(ExpandedSlots_.Get(), Slots, Dword, Base + kLocalSourceCull.Uav);
                    Srv(CompactSlots_.Get(), Slots, Dword, Base + kLocalMask.Srv);
                    Srv(CompactCount_.Get(), 2, Dword, Base + kLocalMask.Srv + 2);
                    UavView(LocalPassMasks_.Get(), Slots, Dword, Base + kLocalMask.Uav);
                    Srv(CompactSlots_.Get(), Slots, Dword, Base + kApplyLocalMask.Srv);
                    Srv(LocalPassMasks_.Get(), Slots, Dword, Base + kApplyLocalMask.Srv + 1);
                    UavView(ExpandedSlots_.Get(), Slots, Dword, Base + kApplyLocalMask.Uav);
                }
                // Valid null texture for frustum-only dispatches; no HZB read occurs there.
                D3D12_SHADER_RESOURCE_VIEW_DESC NullHzb{};
                NullHzb.Format = DXGI_FORMAT_R32_FLOAT;
                NullHzb.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
                NullHzb.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
                NullHzb.Texture2D.MipLevels = 1;
                _Device->CreateShaderResourceView(nullptr, &NullHzb, _SRVHeap.CpuHandle(Base + kCull.Srv + 1));
                if (Resources_ == EResources::Sun)
                    _Device->CreateShaderResourceView(nullptr, &NullHzb, _SRVHeap.CpuHandle(Base + kSunCull.Srv + 1));
                if (Resources_ == EResources::Local)
                    _Device->CreateShaderResourceView(nullptr, &NullHzb, _SRVHeap.CpuHandle(Base + kLocalSourceCull.Srv + 1));
            }

            AllRegionRows_.resize(LinhasDeLote);
            std::iota(AllRegionRows_.begin(), AllRegionRows_.end(), 0u);

            // A lista e montada sob o teto dos buffers; mudar o teto a invalida.
            Candidates_.SetCapacity(Slots);
            LayoutState_.Reserve(_PoolCount);

            SlotCapacity_  = Slots;
            BatchCapacity_ = Lotes;
            BatchRows_     = LinhasDeLote;
        } catch (...) {
            Release(_SRVHeap);
            throw;
        }

        // O conteudo dos buffers novos e indefinido: a primeira preparacao sobe a lista inteira e a tabela
        // de regioes da primeira versao.
        CandidateFullDiffPending_      = true;
        UploadedRegionsVersion_ = 0;
        Built_                  = true;
    }

    bool FGpuIndirectMainView::EnsureTemporalDepth(FTextureSRVHeap& _SRVHeap) noexcept {
        if (TemporalDepthPartition_) return true;
        if (!Built_ || Resources_ != EResources::MainView || PassCapacity_ < 3 ||
            TemporalDepthAllocationFailed_) return false;

        constexpr u32 Stride = 2u * sizeof(u32);
        try {
            TemporalDepthPartition_ = GpuResources::CreateBuffer(Device_.Get(),
                static_cast<u64>(SlotCapacity_) * Stride, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COMMON, EVramCategory::Misc, "GpuMainViewTemporalDepthPartition");
        } catch (...) {
            TemporalDepthAllocationFailed_ = true;
            return false;
        }
        // These descriptor ranges have never been used by submitted lists. Baseline culling
        // and shadow owners have separate ranges. The scene-drain contract owns release.
        const auto SlotsUav = GpuResources::UavStructuredBuffer(SlotCapacity_, sizeof(u32));
        const auto PartitionUav = GpuResources::UavStructuredBuffer(SlotCapacity_, Stride);
        for (u32 Bank = 0; Bank < kFrameSlots * PassCapacity_; ++Bank) {
            const u32 Base = DescriptorBase_[Bank] + kTemporalDepth.Uav;
            Device_->CreateUnorderedAccessView(ExpandedSlots_.Get(), nullptr, &SlotsUav, _SRVHeap.CpuHandle(Base));
            Device_->CreateUnorderedAccessView(TemporalDepthPartition_.Get(), nullptr, &PartitionUav,
                _SRVHeap.CpuHandle(Base + 1u));
        }
        return true;
    }

    void FGpuIndirectMainView::Release(FTextureSRVHeap& _SRVHeap) noexcept {
        Built_        = false;
        Prepared_     = false;
        PreparedList_ = nullptr;
        LateList_ = nullptr;
        NextTemporalDepth_ = ETemporalDepthPhase::None;
        for (u32& Base : DescriptorBase_) _SRVHeap.Release(Base,
            Resources_ == EResources::Sun ? kSunDescriptorsPerSlot :
            Resources_ == EResources::Local ? kLocalDescriptorsPerSlot : kDescriptorsPerSlot);
        CandidateStorage_.Release(_SRVHeap);
        RangeStorage_.Release(_SRVHeap);
        BaseStorage_.Release(_SRVHeap);
        RegionStorage_.Release(_SRVHeap);
        ExpandedSlots_.Reset();
        TemporalDepthPartition_.Reset();
        TemporalDepthAllocationFailed_ = false;
        ExpandCounters_.Reset();
        BatchCounts_.Reset();
        ClassifyCounters_.Reset();
        IndirectArgs_.Reset();
        BatchCursors_.Reset();
        ScatterCounters_.Reset();
        DrawCounts_.Reset();
        Status_.Reset();
        CompactSlots_.Reset();
        CompactCount_.Reset();
        BroadCounters_.Reset();
        CompactConstants_.Reset();
        CompactDispatch_.Reset();
        ShadowExpandedSource_.Reset();
        SunPassMasks_.Reset();
        SunMaskConstants_ = {};
        LocalPassMasks_.Reset();
        LocalMaskConstants_ = {};
        LocalMasksReady_ = false;
        SunMasksReady_ = false;
        ShadowSourceReady_ = false;
        PreparedScene_ = nullptr;
        PreparedFrameTicket_ = ~0ull;
        ShadowSourceInstances_ = nullptr;
        SharedSphereGroup_ = kInvalidSlot;
        Zeros_           = {};
        ConstantBuffers_ = {};
        Readback_.Reset();
        ReadbackMapped_ = nullptr;
        ReadbackPending_.fill(false);
        LastGpuCounters_ = {};
        ViewCounters_ = {};
        ViewsPrepared_ = false;
        RecordedViews_ = 0;
        // O teto sai junto: a lista da cena descrevia buffers que nao existem mais. A fonte de versoes do
        // layout NAO: ela vive pela vida do objeto, para nenhuma tabela antiga coincidir com um layout novo.
        Spatial_ = {};
        SpatialRanges_ = {};
        SpatialDirtyIds_ = {};
        SpatialInstances_ = nullptr;
        SpatialIndexTable_ = nullptr;
        Candidates_.Reset();
        Candidates_.SetCapacity(0u);
        PoolViews_.clear();
        BaseRows_.clear();
        CandidateShadow_.clear();
        RangeShadow_.clear();
        BaseShadow_.clear();
        CandidateChanged_.clear();
        RangeChanged_.clear();
        BaseChanged_.clear();
        AllRegionRows_.clear();
        SlotCapacity_           = 0;
        BatchCapacity_          = 0;
        BatchRows_              = 0;
        UploadedRegionsVersion_ = 0;
        PreparedOutputs_        = 0;
        PreparedPools_          = 0;
        CandidateFullDiffPending_      = false;
    }

    u32 FGpuIndirectMainView::Refuse(u32 _Reason, u32 _Detail) noexcept {
        if (_Reason < GpuMainViewReasonCount) ++Stats_.Refusals[_Reason];
        Stats_.LastReason = _Reason;
        Stats_.LastDetail = _Detail;
        return _Reason;
    }

    bool FGpuIndirectMainView::PrepareSpatial(const FGpuSceneInstanceTable& Instances,
                                             const FGpuMainViewCull& Cull) {
        const auto Bounds = Instances.PreparedBounds();
        const auto Meta = Instances.PreparedMeta();
        constexpr u32 kActiveFlags = GpuSceneInstanceVisible | GpuSceneInstanceRasterGeometry;
        constexpr u32 kMembershipFlags = kActiveFlags | GpuSceneInstanceRaytracingOnly;
        const auto MakeInstance = [&](u32 Slot) {
            const auto& Row = Bounds[Slot];
            const auto& MetaRow = Meta[Slot];
            const Vec3 Center = Row.Center.XYZ();
            const Vec3 Extent = Row.Extent.XYZ();
            const bool Active = (MetaRow.Flags & kMembershipFlags) == kActiveFlags;
            const FGpuCandidateId Id{ Slot, MetaRow.Generation };
            if (Extent.X < 0 || Extent.Y < 0 || Extent.Z < 0 ||
                (Extent.X == 0 && Extent.Y == 0 && Extent.Z == 0)) {
                // The fine culler keeps degenerate bounds.
                return FSpatialInstance{ Id, Vec3(std::numeric_limits<float>::quiet_NaN()), {}, Active };
            }
            return FSpatialInstance{ Id, Center - Extent, Center + Extent, Active };
        };
        try {
            if (!Spatial_.IsBuilt() || SpatialIndexTable_ != &Instances ||
                SpatialBoundsVersion_ != Instances.PublishedBoundsVersion() ||
                SpatialRasterVersion_ != Instances.RasterInputsVersion()) {
                // The prepared diffs cover only the next publication. Rebuild if
                // the index missed one, for example while the spatial source was disabled.
                const auto Residents = Instances.PreparedLiveSlots();
                if (Residents.size() > SlotCapacity_) return false;
                std::vector<FSpatialInstance> Input;
                Input.reserve(Residents.size());
                for (u32 Slot : Residents)
                    Input.push_back(MakeInstance(Slot));
                CandidateFullDiffPending_ = true;
                SpatialDirtyIds_.clear();
                if (!Spatial_.Build(Input, SlotCapacity_, kSpatialCellSize)) return false;
                ++Stats_.SpatialBuilds;
                SpatialIndexTable_ = &Instances;
            } else {
                const auto BoundsChanged = Instances.PreparedBoundsChanges();
                const auto MetaChanged = Instances.PreparedMetaChanges();
                const auto Published = Instances.PublishedMeta();
                const auto Before = [&](u32 Slot) {
                    return Slot < Published.size() ? Published[Slot] : FGpuSceneInstanceMeta{};
                };
                const auto Track = [&](const FSpatialUpdateStats& Stats) {
                    SpatialRefits_ += Stats.NodesRefitted != 0;
                    SpatialMembershipEdits_ += Stats.MembershipChanged;
                    if (!CandidateFullDiffPending_)
                        SpatialDirtyIds_.insert(SpatialDirtyIds_.end(), Stats.ChangedIdRows.begin(),
                                               Stats.ChangedIdRows.begin() + Stats.ChangedIdCount);
                };
                const auto Update = [&](u32 Slot) {
                    FSpatialUpdateStats Stats;
                    if (!Spatial_.Update(MakeInstance(Slot), Stats)) return false;
                    Track(Stats);
                    return true;
                };
                // Free all withdrawn residents before admitting new ones. A publication
                // can retire and replace the same slot, or move a full index between slots.
                for (u32 Slot : MetaChanged) {
                    const u32 Generation = Before(Slot).Generation;
                    if (!Generation || Generation == Meta[Slot].Generation) continue;
                    FSpatialUpdateStats Stats;
                    if (!Spatial_.Remove({ Slot, Generation }, Stats)) return false;
                    ++SpatialResidentsRemoved_;
                    Track(Stats);
                }
                for (u32 Slot : MetaChanged) {
                    const auto& After = Meta[Slot];
                    if (!After.Generation) continue;
                    const auto Previous = Before(Slot);
                    if (Previous.Generation != After.Generation) {
                        FSpatialUpdateStats Stats;
                        if (!Spatial_.Insert(MakeInstance(Slot), Stats)) return false;
                        ++SpatialResidentsAdded_;
                        Track(Stats);
                    } else if (((Previous.Flags ^ After.Flags) & kMembershipFlags) != 0u &&
                               !std::binary_search(BoundsChanged.begin(), BoundsChanged.end(), Slot) && !Update(Slot)) {
                        return false;
                    }
                }
                for (u32 Slot : BoundsChanged) {
                    const u32 Generation = Meta[Slot].Generation;
                    if (Generation && Before(Slot).Generation == Generation && !Update(Slot)) return false;
                }
            }
            SpatialBoundsVersion_ = Instances.PreparedBoundsVersion();
            SpatialRasterVersion_ = Instances.PreparedRasterInputsVersion();
            SpatialCull_ = Cull;

            // Clip inequalities for the same jittered VP used by depth and late culling.
            // Enlarge the lateral planes by a pixel, matching the GPU on positive W.
            const auto Column = [&](u32 J) {
                return Vec4{ Cull.ViewProjection.M[0][J], Cull.ViewProjection.M[1][J],
                             Cull.ViewProjection.M[2][J], Cull.ViewProjection.M[3][J] };
            };
            const Vec4 X = Column(0), Y = Column(1), Z = Column(2), W = Column(3);
            const Vec4 WideX = W * (1.0f + 2.0f / static_cast<float>(Cull.Width));
            const Vec4 WideY = W * (1.0f + 2.0f / static_cast<float>(Cull.Height));
            const Vec4 Planes[]{ WideX + X, WideX - X, WideY + Y, WideY - Y, Z, W - Z };
            return Spatial_.Query(Planes, SpatialRanges_, SpatialQuery_);
        } catch (const std::bad_alloc&) {
            Spatial_ = {};
            SpatialIndexTable_ = nullptr;
            return false;
        }
    }

    u32 FGpuIndirectMainView::Prepare(const FScene& _Scene, const FGpuMeshTable& _Meshes,
                                      ID3D12GraphicsCommandList* _CommandList, u64 _FrameTicket,
                                      const FGpuSceneInstanceTable* _SpatialInstances,
                                      const FGpuMainViewCull* _SpatialCull) {
        Prepared_     = false;
        PreparedList_ = nullptr;
        LateList_     = nullptr;
        ViewsPrepared_ = false;
        RecordedViews_ = 0;
        SharedSphereGroup_ = kInvalidSlot;
        ShadowSourceReady_ = false;
        PreparedScene_ = nullptr;
        PreparedFrameTicket_ = ~0ull;
        ShadowSourceInstances_ = nullptr;
        SunMasksReady_ = false;
        if (!Built_) return Refuse(GpuMainViewNotBuilt);
        LocalMasksReady_ = false;
        if (!_CommandList) return Refuse(GpuMainViewNoCommandList);

        const bool WasSpatial = SpatialInstances_ != nullptr;
        SpatialInstances_ = nullptr;
        SpatialRefits_ = 0;
        SpatialMembershipEdits_ = 0;
        SpatialResidentsAdded_ = 0;
        SpatialResidentsRemoved_ = 0;
        Stats_.CandidateRowsCompared = 0;
        Stats_.CandidateRowsUploaded = 0;
        if (Resources_ == EResources::MainView && _SpatialInstances && _SpatialCull &&
            _SpatialCull->Frustum && !_SpatialCull->PlaneCount && _SpatialCull->Width &&
            _SpatialCull->Height && _SpatialInstances->IsPreparedFor(_CommandList)) {
            if (PrepareSpatial(*_SpatialInstances, *_SpatialCull) &&
                SpatialRanges_.size() <= RangeStorage_.Capacity())
                SpatialInstances_ = _SpatialInstances;
            else
                SpatialIndexTable_ = nullptr;
        }
        if (!SpatialInstances_) {
            // The flat producer is idle while the spatial one owns this view.
            // Rebuild it on the first flat frame, including if spatial preparation failed.
            if (WasSpatial) {
                Candidates_.Rebuild(_Scene);
                CandidateFullDiffPending_ = true;
            } else if (Candidates_.RefreshIfStale(_Scene)) {
                CandidateFullDiffPending_ = true;
            }
            if (!Candidates_.IsUsable()) return Refuse(GpuMainViewCandidatesOverflow);
        } else if (!WasSpatial) {
            CandidateFullDiffPending_ = true;
        }

        const auto Ranges = SourceRanges();
        if (Ranges.size() > RangeStorage_.Capacity()) return Refuse(GpuMainViewTooManyRanges);
        const u32 Saidas = BuildRangeOutputBases(Ranges, BaseRows_);
        if (Saidas > SlotCapacity_) return Refuse(GpuMainViewTooManyOutputs);
        if (Saidas > kMaxOutputs) return Refuse(GpuMainViewDispatchTooLarge);

        // Refeitas a cada frame, a partir dos RECURSOS: e barato (unidades de pools), e um recurso novo no
        // mesmo endereco nao reaproveita a view do antigo.
        const std::span<const FGpuGeometryPool> Pools = _Meshes.GeometryPools();
        if (const u32 Motivo = GpuPoolViewsFor(Pools, PoolViews_); Motivo != GpuPoolViewsOk)
            return Refuse(GpuMainViewBadPoolViews, Motivo);

        // Os diffs dos tres buffers que sobem com a lista, sem avancar shadow nenhum — o commit e da
        // gravacao, depois da copia gravada. A reserva e daqui, para o commit nao alocar.
        const auto Ids = SourceIds();
        CandidateShadow_.reserve(SpatialInstances_ ? SlotCapacity_ : Ids.size());
        if (CandidateFullDiffPending_) {
            FindChangedRows<FGpuCandidateId>(Ids, CandidateShadow_, CandidateChanged_);
            Stats_.CandidateRowsCompared = static_cast<u32>(Ids.size());
        } else if (SpatialInstances_ && !SpatialDirtyIds_.empty()) {
            std::sort(SpatialDirtyIds_.begin(), SpatialDirtyIds_.end());
            SpatialDirtyIds_.erase(std::unique(SpatialDirtyIds_.begin(), SpatialDirtyIds_.end()),
                                   SpatialDirtyIds_.end());
            FindChangedRowsAt<FGpuCandidateId>(Ids, SpatialDirtyIds_, CandidateShadow_, CandidateChanged_,
                                               Stats_.CandidateRowsCompared);
        } else {
            CandidateChanged_.clear();
        }
        FindChangedRows<FInstanceRange>(Ranges, RangeShadow_, RangeChanged_);
        FindChangedRows<u32>(BaseRows_, BaseShadow_, BaseChanged_);
        RangeShadow_.reserve(Ranges.size());
        BaseShadow_.reserve(BaseRows_.size());
        if (!CandidateStorage_.AcceptsUpload(_CommandList, Ids.data(), CandidateChanged_) ||
            !RangeStorage_.AcceptsUpload(_CommandList, Ranges.data(), RangeChanged_) ||
            !BaseStorage_.AcceptsUpload(_CommandList, BaseRows_.data(), BaseChanged_))
            return Refuse(GpuMainViewUploadRefused);

        const u32 NumPools = static_cast<u32>(Pools.size());
        LayoutState_.Reserve(NumPools);

        PreparedOutputs_ = Saidas;
        PreparedPools_   = NumPools;
        PreparedList_    = _CommandList;
        PreparedScene_   = &_Scene;
        PreparedFrameTicket_ = _FrameTicket;
        Prepared_        = true;
        ViewsPrepared_   = true;
        return GpuMainViewOk;
    }

    bool FGpuIndirectMainView::CanImportShadowSource(const FGpuIndirectMainView& S,
        const FGpuSceneInstanceTable& Instances, ID3D12GraphicsCommandList* List, u32 Slot) const noexcept {
        // A frame slot/list address alone repeats. The explicit ticket prevents importing the
        // previous use of that slot when CSM is disabled or its static cache schedules no work.
        // Candidate versions are comparable only for the same scene and deterministic producer.
        return &S != this && !SpatialInstances_ && !S.SpatialInstances_ && S.Built_ && S.ShadowSourceReady_ && S.ShadowExpandedSource_ && S.BroadCounters_ &&
            PreparedFrameTicket_ != ~0ull && S.PreparedFrameTicket_ == PreparedFrameTicket_ &&
            PreparedScene_ && S.PreparedScene_ == PreparedScene_ && S.PreparedList_ == List &&
            S.ShadowSourceFrameSlot_ == Slot && S.ShadowSourceInstances_ == &Instances &&
            S.ShadowSourceLayoutVersion_ == Instances.LayoutInputsVersion() &&
            S.ShadowSourcePublicationBytes_ == Instances.TotalBytesUploaded() &&
            S.PreparedOutputs_ == PreparedOutputs_ && S.SlotCapacity_ >= PreparedOutputs_ &&
            S.Candidates_.BuiltStructureVersion() == Candidates_.BuiltStructureVersion() &&
            S.Candidates_.BuiltStaticCastersVersion() == Candidates_.BuiltStaticCastersVersion();
    }

    void FGpuIndirectMainView::CollectGpuCounters(u32 _Slot) noexcept {
        if (!ReadbackPending_[_Slot] || !ReadbackMapped_) return;
        const u8* P = ReadbackMapped_ + static_cast<size_t>(_Slot) * kReadbackPerSlot;
        FGpuMainViewGpuCounters C;
        C.Valid = true;
        std::memcpy(&C.Status, P + kReadStatus, sizeof(u32));
        std::memcpy(&C.Reason, P + kReadStatus + sizeof(u32), sizeof(u32));
        std::memcpy(C.Expand.data(), P + kReadExpand, kExpandBytes);
        std::memcpy(C.Classify.data(), P + kReadClassify, kClassifyBytes);
        std::memcpy(C.Scatter.data(), P + kReadScatter, kScatterBytes);
        LastGpuCounters_         = C;
        ViewCounters_[_Slot / kFrameSlots] = C;
        ReadbackPending_[_Slot] = false;
    }

    u32 FGpuIndirectMainView::Record(ID3D12GraphicsCommandList* _CommandList, u32 _FrameSlot,
                                     FTextureSRVHeap& _SRVHeap, const FGpuMaterialTable& _Materials,
                                     const FGpuMeshTable& _Meshes,
                                     const FGpuSceneInstanceTable& _Instances,
                                     std::span<const FGpuIndirectPassSignature> _Passes,
                                     const FGpuMainViewCull* _Cull, bool _Late) noexcept {
        if (RecordedViews_ != 0) return Refuse(GpuMainViewNotPrepared);
        ViewsPrepared_ = false;
        const bool Recovery = _Cull && _Cull->TemporalDepth == ETemporalDepthPhase::Recover;
        return RecordImpl(_CommandList, _FrameSlot, _SRVHeap, _Materials, _Meshes, _Instances,
                          _Passes, _Cull, _Late, Recovery ? 2u : _Late ? 1u : 0u);
    }

    void FGpuIndirectMainView::CollectFrame(u32 _FrameSlot) noexcept {
        for (u32 View = 0; View < PassCapacity_; ++View)
            CollectGpuCounters((_FrameSlot % kFrameSlots) + View * kFrameSlots);
    }

    u32 FGpuIndirectMainView::RecordView(ID3D12GraphicsCommandList* _List, u32 _Slot, u32 _View,
        FTextureSRVHeap& _Heap, const FGpuMaterialTable& _Materials, const FGpuMeshTable& _Meshes,
        const FGpuSceneInstanceTable& _Instances, std::span<const FGpuIndirectPassSignature> _Passes,
        const FGpuMainViewCull& _Cull) noexcept {
        if (_Cull.TemporalDepth != ETemporalDepthPhase::None ||
            !ViewsPrepared_ || _View >= PassCapacity_ || !_List || _List != PreparedList_ ||
            (RecordedViews_ & (1ull << _View)) != 0 ||
            (RecordedViews_ != 0 && ViewsFrameSlot_ != _Slot % kFrameSlots))
            return Refuse(GpuMainViewNotPrepared);
        Prepared_ = true;
        const u32 Result = RecordImpl(_List, _Slot, _Heap, _Materials, _Meshes, _Instances,
                                      _Passes, &_Cull, false, _View);
        if (Result == GpuMainViewOk) {
            RecordedViews_ |= 1ull << _View;
            ViewsFrameSlot_ = _Slot % kFrameSlots;
        }
        return Result;
    }

    u32 FGpuIndirectMainView::RecordImpl(ID3D12GraphicsCommandList* _CommandList, u32 _FrameSlot,
        FTextureSRVHeap& _SRVHeap, const FGpuMaterialTable& _Materials, const FGpuMeshTable& _Meshes,
        const FGpuSceneInstanceTable& _Instances, std::span<const FGpuIndirectPassSignature> _Passes,
        const FGpuMainViewCull* _Cull, bool _Late, u32 _View) noexcept {
        if (_View >= PassCapacity_) return Refuse(GpuMainViewNotPrepared);
        const u32 Slot = _FrameSlot % kFrameSlots;
        const u32 Bank = Slot + _View * kFrameSlots;
        // O uso anterior deste slot ja executou — o BeginFrame esperou a fence dele —, entao o readback
        // que ele gravou esta completo. Telemetria: nada abaixo o consulta.
        CollectGpuCounters(Bank);

        if (!Built_) return Refuse(GpuMainViewNotBuilt);
        const bool Preparada = (_Late ? LateList_ == _CommandList && LateFrameSlot_ == Slot :
                                        Prepared_ && PreparedList_ == _CommandList) && _CommandList != nullptr &&
                               _Meshes.GeometryPools().size() == PreparedPools_;
        if (!_Late) {
            Prepared_ = false;
            LateList_ = nullptr;
            NextTemporalDepth_ = ETemporalDepthPhase::None;
        }
        if (!Preparada) return Refuse(GpuMainViewNotPrepared);
        if (SpatialInstances_ && (SpatialInstances_ != &_Instances ||
            SpatialBoundsVersion_ != _Instances.PublishedBoundsVersion() ||
            SpatialRasterVersion_ != _Instances.RasterInputsVersion() ||
            !_Cull || !_Cull->Frustum || _Cull->Width != SpatialCull_.Width ||
            _Cull->Height != SpatialCull_.Height ||
            std::memcmp(&_Cull->ViewProjection, &SpatialCull_.ViewProjection, sizeof(Mat44)) != 0))
            return Refuse(GpuMainViewNotPrepared);
        if (_Cull && (_Instances.BoundsSrv() == kInvalidSlot ||
            (_Cull->Occlusion && (_Cull->HzbSrv == kInvalidSlot || !_Cull->Mips || !_Cull->Width || !_Cull->Height))))
            return Refuse(GpuMainViewNotBuilt);
        using enum ETemporalDepthPhase;
        const auto TemporalPhase = _Cull ? _Cull->TemporalDepth : None;
        if (TemporalPhase != None) {
            if (!TemporalDepthPartition_ || !_Cull->Frustum || _Cull->PlaneCount ||
                _Cull->HzbSrv == kInvalidSlot || !_Cull->Mips || !_Cull->Width || !_Cull->Height)
                return Refuse(GpuMainViewNotPrepared);
            if (TemporalPhase == Defer ? (_Late || _Cull->Occlusion) :
                (!_Late || (TemporalPhase != NextTemporalDepth_ &&
                    !(TemporalPhase == GBuffer && !_Cull->Occlusion && NextTemporalDepth_ == Recover))))
                return Refuse(GpuMainViewNotPrepared);
        } else if (_Late && NextTemporalDepth_ != None) {
            return Refuse(GpuMainViewNotPrepared);
        }
        if (_Cull && (_Cull->PlaneCount > 6 || _Cull->Mobility > 2 ||
            (_Cull->Mobility != 0 && _Cull->PlaneCount == 0)))
            return Refuse(GpuMainViewNotPrepared);
        if (_Cull && _Cull->SphereEnabled && (!_Cull->PlaneCount ||
            !std::isfinite(_Cull->LightSphere.X) || !std::isfinite(_Cull->LightSphere.Y) ||
            !std::isfinite(_Cull->LightSphere.Z) || !std::isfinite(_Cull->LightSphere.W) ||
            _Cull->LightSphere.W < 0.0f)) return Refuse(GpuMainViewNotPrepared);
        const bool SharedSphere = _Cull && _Cull->SharedSphereGroup != kInvalidSlot;
        const bool SunCompact = _Cull && _Cull->CompactSunView;
        const bool SunMasks = _Cull && _Cull->SunPassMasks;
        const bool LocalMasks = _Cull && _Cull->LocalPassMasks;
        const bool Compact = SharedSphere || SunCompact;
        if (SunMasks) {
            const auto& Plan = *_Cull->SunPassMasks;
            if (!SunCompact || _View>=8 || (Plan.ActiveViews & ~0xFFu)!=0 ||
                (Plan.ActiveViews & (1u<<_View))==0 || !SunPassMasks_ || !SunMaskConstants_.Get())
                return Refuse(GpuMainViewNotPrepared);
            const auto& Volume = Plan.Cascades[_View/2];
            if (_Cull->Mobility!=1u+(_View%2) || _Cull->ForcedDynamicSlot!=Plan.ForcedDynamicSlot ||
                _Cull->MinCasterExtent!=Volume.MinExtent ||
                std::memcmp(_Cull->Planes.data(),Volume.Planes.data(),5*sizeof(Vec4))!=0)
                return Refuse(GpuMainViewNotPrepared);
            // The upload slice can be written once in this fenced frame slot. Never rewrite it
            // for a changed plan after an earlier view recorded a GPU read of that same slice.
            if (SunMasksReady_ && (!SameSunPassMaskPlan(SunMaskPlan_,Plan) ||
                SunMaskLayoutVersion_!=_Instances.LayoutInputsVersion() ||
                SunMaskPublicationBytes_!=_Instances.TotalBytesUploaded()))
                return Refuse(GpuMainViewNotPrepared);
        }
        if (_Cull && _Cull->CompactSingleView && !SharedSphere)
            return Refuse(GpuMainViewNotPrepared);
        if (SharedSphere && (Resources_ != EResources::Local || _Late ||
            !_Cull->SphereEnabled || _Cull->PlaneCount != 6 || _Cull->Mobility != 0 ||
            _Cull->Occlusion || !CompactSlots_ || !DispatchSignature_))
            return Refuse(GpuMainViewNotPrepared);
        if (SunCompact && (Resources_ != EResources::Sun || _Late || SharedSphere ||
            _Cull->CompactSingleView || _Cull->SphereEnabled || _Cull->Occlusion ||
            _Cull->PlaneCount != 5 || _Cull->Mobility == 0 ||
            !ShadowExpandedSource_ || !CompactSlots_ || !DispatchSignature_))
            return Refuse(GpuMainViewNotPrepared);
        // A changed sphere with the same key is a new broad phase, never stale light data.
        const bool ReuseSphere = SharedSphere && !_Cull->CompactSingleView &&
            SharedSphereGroup_ == _Cull->SharedSphereGroup &&
            std::memcmp(&SharedSphere_, &_Cull->LightSphere, sizeof(Vec4)) == 0;
        // All compact shadow views share the pristine slots and their RAW expand counters.
        // Different lights must never inherit a source already filtered by another light.
        const bool ReuseSource = Compact && ShadowSourceReady_;
        const auto* Source = _Cull ? _Cull->ShadowSource : nullptr;
        const bool ImportSource = Compact && !ReuseSource && Source &&
            CanImportShadowSource(*Source, _Instances, _CommandList, Slot);
        if (Compact && (!ShadowExpandedSource_ || (ReuseSource &&
            (ShadowSourceLayoutVersion_ != _Instances.LayoutInputsVersion() ||
             ShadowSourcePublicationBytes_ != _Instances.TotalBytesUploaded()))))
            return Refuse(GpuMainViewNotPrepared);
        if (LocalMasks) {
            const auto& Plan = *_Cull->LocalPassMasks;
            if (!SharedSphere || SunCompact || _Cull->CompactSingleView ||
                _Cull->MinCasterExtent != 0.0f || !LocalPassMasks_ || !LocalMaskConstants_.Get() ||
                PassCapacity_ < 6 || Plan.BaseView > PassCapacity_ - 6 ||
                _View < Plan.BaseView || _View - Plan.BaseView >= 6 ||
                std::memcmp(&Plan.LightSphere, &_Cull->LightSphere, sizeof(Vec4)) != 0 ||
                std::memcmp(Plan.Planes[_View - Plan.BaseView].data(), _Cull->Planes.data(),
                    6 * sizeof(Vec4)) != 0)
                return Refuse(GpuMainViewNotPrepared);
            if (ReuseSphere && LocalMasksReady_ &&
                (!SameLocalPassMaskPlan(LocalMaskPlan_, Plan) ||
                 LocalMaskLayoutVersion_ != _Instances.LayoutInputsVersion() ||
                 LocalMaskPublicationBytes_ != _Instances.TotalBytesUploaded()))
                return Refuse(GpuMainViewNotPrepared);
        }

        // ---- PORTAS: todas antes do primeiro comando da cadeia ----

        // O layout, sobre as linhas que a gravacao da publicacao acabou de avancar: as mesmas que o
        // classify deste frame le. A reserva veio da preparacao; sem ela, recusa em vez de alocar.
        const u32 Pools = PreparedPools_;
        const FGpuLayoutInputs Entradas{
            _Instances.PublishedMeta(), _Materials.PublishedRows(), _Meshes.PublishedRows(), Pools,
            _Instances.LayoutInputsVersion(), _Materials.LayoutInputsVersion(),
            _Meshes.LayoutInputsVersion(), PipelineClasses_
        };
        if (const u32 M = LayoutState_.Refresh(Entradas); M != GpuLayoutRefreshOk)
            return Refuse(GpuMainViewLayoutRefused, M);
        const FGpuIndirectLayout&                 Layout  = LayoutState_.Layout();
        const std::span<const FGpuIndirectRegion> Regioes = Layout.Regions();
        const u32                                 Lotes   = static_cast<u32>(Regioes.size());

        if (Lotes > BatchCapacity_) return Refuse(GpuMainViewSmallBatchBuffers);
        // `TotalCommands <= capacidade ALOCADA`: a capacidade que a porta recebe e a do recurso, e nao a do
        // layout. E a mesma que o scatter recebe no cbuffer.
        if (const u32 M = GpuRegionPreflight(Regioes, Layout.Version(), Lotes, SlotCapacity_);
            M != GpuRegionPreflightOk)
            return Refuse(GpuMainViewRegionsRefused, M);
        if (const u32 M = GpuClassifyPreflightFor(PreparedOutputs_, Entradas.Meta, Entradas.Materials,
                                                  Entradas.Meshes, Pools, BatchCapacity_);
            M != GpuClassifyPreflightOk)
            return Refuse(GpuMainViewClassifyRefused, M);
        u32 Consumers = 0;
        for (const FGpuIndirectPassSignature& Passe : _Passes) {
            const FGpuIndirectDrawTargets Alvos{ Passe.Signature, IndirectArgs_.Get(), DrawCounts_.Get() };
            if (const u32 M = GpuIndirectRecordPreflight(Layout, Passe.PipelineClass, PoolViews_, Alvos);
                M != GpuIndirectRecordOk)
                return Refuse(GpuMainViewRecordRefused, M);
            Consumers |= 1u << Passe.PipelineClass;
        }
        if (!_Passes.empty() && (Consumers & PipelineClasses_) != PipelineClasses_)
            return Refuse(GpuMainViewMissingClassConsumer);
        const u32 MetaSrv = _Instances.MetaSrv(), MaterialSrv = _Materials.Srv(), MeshSrv = _Meshes.Srv();
        if (MetaSrv == kInvalidSlot || MaterialSrv == kInvalidSlot || MeshSrv == kInvalidSlot)
            return Refuse(GpuMainViewNotBuilt);
        // A tabela de regioes sobe inteira quando a versao do layout muda. O DEFAULT e um so: a copia
        // gravada neste frame executa antes do scatter dele, e antes da cadeia do frame seguinte.
        const bool                 SobemRegioes = Layout.Version() != UploadedRegionsVersion_;
        const std::span<const u32> LinhasDeRegiao(AllRegionRows_.data(), Lotes);
        if (SobemRegioes && !RegionStorage_.AcceptsUpload(_CommandList, Regioes.data(), LinhasDeRegiao))
            return Refuse(GpuMainViewUploadRefused);

        // ---- daqui em diante nada recusa, nada aloca e nada lanca ----

        ID3D12DescriptorHeap* Heaps[] = { _SRVHeap.Native() };
        _CommandList->SetDescriptorHeaps(1, Heaps);

        // Os uploads. O shadow so anda depois da copia gravada; uma cadeia recusada deixa tudo pendente.
        const auto Ids = SourceIds();
        const auto Ranges = SourceRanges();
        if (CandidateFullDiffPending_ || (SpatialInstances_ && !SpatialDirtyIds_.empty())) {
            CandidateStorage_.RecordUpload(_CommandList, Slot, Ids.data(), CandidateChanged_);
            CommitChangedRows<FGpuCandidateId>(Ids, CandidateChanged_, CandidateShadow_);
            Stats_.CandidateRowsUploaded += static_cast<u32>(CandidateChanged_.size());
            CandidateFullDiffPending_ = false;
            SpatialDirtyIds_.clear();
        }
        RangeStorage_.RecordUpload(_CommandList, Slot, Ranges.data(), RangeChanged_);
        BaseStorage_.RecordUpload(_CommandList, Slot, BaseRows_.data(), BaseChanged_);
        CommitChangedRows<FInstanceRange>(Ranges, RangeChanged_, RangeShadow_);
        CommitChangedRows<u32>(BaseRows_, BaseChanged_, BaseShadow_);
        RangeChanged_.clear();
        BaseChanged_.clear();
        if (SobemRegioes) {
            RegionStorage_.RecordUpload(_CommandList, Slot, Regioes.data(), LinhasDeRegiao);
            UploadedRegionsVersion_ = Layout.Version();
            ++Stats_.RegionUploads;
        }

        // Os cbuffers DESTE slot, escritos do zero. A versao do scatter sai do MESMO layout cujas regioes
        // subiram e cujos offsets os passes vao gravar.
        const u32 Saidas       = PreparedOutputs_;
        const u32 LinhasMeta   = static_cast<u32>(Entradas.Meta.size());
        const u32 LinhasMat    = static_cast<u32>(Entradas.Materials.size());
        const u32 LinhasMalha  = static_cast<u32>(Entradas.Meshes.size());
        const u32 ExpandCb[8]   { Saidas, static_cast<u32>(Ranges.size()), SlotCapacity_, LinhasMeta,
                                  static_cast<u32>(Ids.size()), SunMasks ? (1u<<_View) : 0u, 0u, 0u };
        const u32 ClassifyCb[8] { Saidas, LinhasMeta, LinhasMat, LinhasMalha, Pools, BatchCapacity_, PipelineClasses_,
            LocalMasks ? 1u << (_View - _Cull->LocalPassMasks->BaseView) : 0u };
        const u32 ScatterCb[8]  { Saidas, LinhasMeta, LinhasMat, LinhasMalha, Pools, SlotCapacity_,
                                  Layout.Version(), PipelineClasses_ };
        const u32 FinalizeCb[8] { Lotes, Saidas, 0u, 0u, 0u, 0u, 0u, 0u };
        const u32 CbBase = Bank * kCbsPerSlot;
        std::memcpy(ConstantBuffers_.Slice(CbBase + kCbExpand), ExpandCb, kCbBytes);
        std::memcpy(ConstantBuffers_.Slice(CbBase + kCbClassify), ClassifyCb, kCbBytes);
        std::memcpy(ConstantBuffers_.Slice(CbBase + kCbScatter), ScatterCb, kCbBytes);
        std::memcpy(ConstantBuffers_.Slice(CbBase + kCbFinalize), FinalizeCb, kCbBytes);

        // As views que moram em slots de OUTROS donos, copiadas para a tabela deste frame slot: o
        // `FGpuTableStorage::Create` reescreve a origem quando o recurso muda, e a copia do slot so e
        // reescrita depois da espera dele.
        const u32 Base = DescriptorBase_[Bank];
        auto Copiar = [&](u32 _Destino, u32 _Origem) {
            Device_->CopyDescriptorsSimple(1, _SRVHeap.CpuHandle(Base + _Destino),
                                           _SRVHeap.CpuHandleStaging(_Origem),
                                           D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        };
        Copiar(kExpand.Srv + 0u, RangeStorage_.Srv());
        Copiar(kExpand.Srv + 1u, BaseStorage_.Srv());
        Copiar(kExpand.Srv + 2u, CandidateStorage_.Srv());
        Copiar(kExpand.Srv + 3u, MetaSrv);
        Copiar(kClassify.Srv + 1u, MetaSrv);
        Copiar(kClassify.Srv + 2u, MaterialSrv);
        Copiar(kClassify.Srv + 3u, MeshSrv);
        Copiar(kScatter.Srv + 1u, MetaSrv);
        Copiar(kScatter.Srv + 2u, MaterialSrv);
        Copiar(kScatter.Srv + 3u, MeshSrv);
        Copiar(kScatter.Srv + 4u, RegionStorage_.Srv());
        Copiar(kFinalize.Srv + 1u, RegionStorage_.Srv());
        if (_Cull) {
            const FCullConstants C{ _Cull->ViewProjection, Saidas, _Instances.Capacity(),
                _Cull->Frustum ? 1u : 0u, _Cull->Occlusion ? 1u : 0u,
                static_cast<f32>(_Cull->Width), static_cast<f32>(_Cull->Height),
                static_cast<f32>(_Cull->Mips), 1e-5f, _Cull->Planes,
                _Cull->PlaneCount ? 1u : 0u, _Cull->PlaneCount, _Cull->Mobility,
                _Cull->ForcedDynamicSlot, _Cull->MinCasterExtent, _Cull->SphereEnabled ? 1.0f : 0.0f,
                {}, _Cull->LightSphere };
            std::memcpy(ConstantBuffers_.Slice(CbBase + kCbCull), &C, sizeof(C));
            if (Compact) {
                FCullConstants Source = C;
                Source.Pad[0] = 1; // every light starts from the pristine shared expansion
                if (!SunCompact && !_Cull->CompactSingleView) {
                    Source.PlaneCount = 0;
                    Source.MinCasterExtent = 0;
                }
                std::memcpy(ConstantBuffers_.Slice(CbBase + kCbSourceCull), &Source, sizeof(Source));
                FCullConstants Face = C;
                Face.SphereEnabled = 0;
                Face.Pad[0] = 1; // read the immutable compact list, write this face's slots
                Face.Pad[1] = (SunCompact || _Cull->CompactSingleView) ? 1.0f : 0.0f; // already culled; copy only
                std::memcpy(ConstantBuffers_.Slice(CbBase + kCbCull), &Face, sizeof(Face));
            }
            Copiar(kCull.Srv, _Instances.BoundsSrv());
            Copiar(kCull.Srv + 2u, MetaSrv);
            if (SunCompact) {
                Copiar(kSunCull.Srv, _Instances.BoundsSrv());
                Copiar(kSunCull.Srv + 2u, MetaSrv);
            }
            if (SharedSphere) {
                Copiar(kLocalSourceCull.Srv, _Instances.BoundsSrv());
                Copiar(kLocalSourceCull.Srv + 2u, MetaSrv);
            }
            if (SunMasks) {
                Copiar(kSunMask.Srv+1u,_Instances.BoundsSrv());
                Copiar(kSunMask.Srv+2u,MetaSrv);
            }
            if (LocalMasks) Copiar(kLocalMask.Srv + 1u, _Instances.BoundsSrv());
            if (_Cull->Occlusion) Copiar(kCull.Srv + 1u, _Cull->HzbSrv);
            if (TemporalPhase != None) {
                const FTemporalDepthConstants Temporal{
                    TemporalPhase == Defer ? _Cull->PreviousHzbViewProjection : _Cull->ViewProjection,
                    Saidas, _Instances.Capacity(), static_cast<u32>(TemporalPhase), _Cull->Occlusion ? 1u : 0u,
                    static_cast<f32>(_Cull->Width), static_cast<f32>(_Cull->Height),
                    static_cast<f32>(_Cull->Mips), 1e-5f
                };
                std::memcpy(ConstantBuffers_.Slice(CbBase + kCbSourceCull), &Temporal, sizeof(Temporal));
                Copiar(kTemporalDepth.Srv, _Instances.BoundsSrv());
                Copiar(kTemporalDepth.Srv + 1u, _Cull->HzbSrv);
                Copiar(kTemporalDepth.Srv + 2u, MetaSrv);
            }
        }

        auto Amarrar = [&](const FComputePipeline& _Pipeline, u32 _Cb, const FPasso& _Passo) {
            _Pipeline.Bind(_CommandList);
            // Source culling and expand use CPU-counted templates. Face work uses the count patched
            // by the GPU; its dispatch size and its CB limit come from the same count.
            const bool Dynamic = Compact && _Cb != kCbSourceCull && _Cb != kCbExpand;
            const u32 DynamicSlice = _Cb == kCbCull ? 3u : _Cb - kCbClassify;
            _CommandList->SetComputeRootConstantBufferView(0, Dynamic ?
                CompactConstants_->GetGPUVirtualAddress() + DynamicSlice * kCompactCbStride :
                ConstantBuffers_.Address(CbBase + _Cb));
            _CommandList->SetComputeRootDescriptorTable(1, _SRVHeap.GpuHandle(Base + _Passo.Srv));
            _CommandList->SetComputeRootDescriptorTable(2, _SRVHeap.GpuHandle(Base + _Passo.Uav));
        };
        const auto SRV  = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        const auto UAV  = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        const auto DEST = D3D12_RESOURCE_STATE_COPY_DEST;
        const auto SOURCE = D3D12_RESOURCE_STATE_COPY_SOURCE;
        const auto CB = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
        const UINT Grupos = (Saidas + kThreadGroupSize - 1u) / kThreadGroupSize;
        const u64  BytesDeLote = static_cast<u64>(BatchRows_) * sizeof(u32);

        // 0. RESET: cinco acumuladores no depth; late preserva expand/Slots do mesmo frame e reinicia
        // os quatro acumuladores de classify/scatter. Um frame novo nunca herda contagens do anterior.
        {
            FBarrierBatch B;
            if (!_Late) B.Transition(ExpandCounters_.Get(), kCountersRestState, DEST);
            B.Transition(ClassifyCounters_.Get(), kCountersRestState, DEST);
            B.Transition(ScatterCounters_.Get(), kCountersRestState, DEST);
            B.Transition(BatchCounts_.Get(), kBatchRestState, DEST);
            B.Transition(BatchCursors_.Get(), kBatchRestState, DEST);
            B.Flush(_CommandList);
        }
        if (!_Late) _CommandList->CopyBufferRegion(ExpandCounters_.Get(), 0, Zeros_.Get(), 0, kExpandBytes);
        _CommandList->CopyBufferRegion(ClassifyCounters_.Get(), 0, Zeros_.Get(), 0, kClassifyBytes);
        _CommandList->CopyBufferRegion(ScatterCounters_.Get(), 0, Zeros_.Get(), 0, kScatterBytes);
        _CommandList->CopyBufferRegion(BatchCounts_.Get(), 0, Zeros_.Get(), 0, BytesDeLote);
        _CommandList->CopyBufferRegion(BatchCursors_.Get(), 0, Zeros_.Get(), 0, BytesDeLote);

        // 1. Expand no depth; late reutiliza seus slots (inclusive rejeitados pelo frustum). O frame
        // vazio pula dispatches, mas nao barreiras nem finalizacao, e termina nos mesmos estados.
        {
            FBarrierBatch B;
            B.Transition(ExpandedSlots_.Get(), kExpandedRestState, UAV);
            if (SharedSphere && !ReuseSource && !ImportSource) B.Transition(ShadowExpandedSource_.Get(), SRV, UAV);
            if (!_Late) B.Transition(ExpandCounters_.Get(), DEST, UAV);
            B.Flush(_CommandList);
        }
        if (!_Late && !ReuseSphere && !ReuseSource && !ImportSource) {
            Amarrar(ExpandPipeline_, kCbExpand, SharedSphere ? kLocalExpand : kExpand);
            if (Grupos > 0) _CommandList->Dispatch(Grupos, 1, 1);
        }

        if (Compact) {
            if (!ReuseSphere) {
                LocalMasksReady_ = false; // the next light replaces the compact source
                FBarrierBatch B;
                if (!ReuseSource) {
                    if (ImportSource) {
                        // Read the immutable RAW source, not ExpandedSlots (already culled) or
                        // the per-view expand counters patched by PrepareCompact. Restore both
                        // owners' resting states before any downstream view is recorded.
                        B.Transition(Source->ShadowExpandedSource_.Get(), SRV, SOURCE);
                        B.Transition(Source->BroadCounters_.Get(), SRV, SOURCE);
                        B.Transition(ShadowExpandedSource_.Get(), SRV, DEST);
                        B.Transition(BroadCounters_.Get(), SRV, DEST); B.Flush(_CommandList);
                        if (Saidas) _CommandList->CopyBufferRegion(ShadowExpandedSource_.Get(), 0,
                            Source->ShadowExpandedSource_.Get(), 0, static_cast<u64>(Saidas) * sizeof(u32));
                        _CommandList->CopyBufferRegion(BroadCounters_.Get(), 0, Source->BroadCounters_.Get(), 0, kExpandBytes);
                        B.Transition(Source->ShadowExpandedSource_.Get(), SOURCE, SRV);
                        B.Transition(Source->BroadCounters_.Get(), SOURCE, SRV);
                        B.Transition(ShadowExpandedSource_.Get(), DEST, SRV);
                        B.Transition(BroadCounters_.Get(), DEST, SRV); B.Flush(_CommandList);
                        ++Stats_.ShadowSourceImports;
                    } else {
                        // Local independent expand writes the pristine source directly.
                        if (SharedSphere) B.Transition(ShadowExpandedSource_.Get(), UAV, SRV);
                        else {
                            B.Transition(ExpandedSlots_.Get(), UAV, SOURCE);
                            B.Transition(ShadowExpandedSource_.Get(), SRV, DEST);
                        }
                        B.Transition(ExpandCounters_.Get(), UAV, SOURCE);
                        B.Transition(BroadCounters_.Get(), SRV, DEST); B.Flush(_CommandList);
                        if (!SharedSphere && Saidas) _CommandList->CopyBufferRegion(ShadowExpandedSource_.Get(), 0,
                            ExpandedSlots_.Get(), 0, static_cast<u64>(Saidas) * sizeof(u32));
                        _CommandList->CopyBufferRegion(BroadCounters_.Get(), 0, ExpandCounters_.Get(), 0, kExpandBytes);
                        if (!SharedSphere) {
                            B.Transition(ExpandedSlots_.Get(), SOURCE, UAV);
                            B.Transition(ShadowExpandedSource_.Get(), DEST, SRV);
                        }
                        B.Transition(ExpandCounters_.Get(), SOURCE, UAV);
                        B.Transition(BroadCounters_.Get(), DEST, SRV); B.Flush(_CommandList);
                        if (SunCompact) ++Stats_.SunSourceExpansions;
                        else ++Stats_.LocalSourceExpansions;
                    }
                    ShadowSourceReady_ = true;
                    ShadowSourceLayoutVersion_ = _Instances.LayoutInputsVersion();
                    ShadowSourcePublicationBytes_ = _Instances.TotalBytesUploaded();
                    ShadowSourceInstances_ = &_Instances;
                    ShadowSourceFrameSlot_ = Slot;
                }
                if (SunMasks) {
                    if (!SunMasksReady_) {
                        const auto& Plan=*_Cull->SunPassMasks;
                        FGpuSunMaskConstants Constants{};
                        Constants.Outputs=Saidas; Constants.BoundsCapacity=_Instances.Capacity();
                        Constants.ActiveViews=Plan.ActiveViews; Constants.ForcedDynamicSlot=Plan.ForcedDynamicSlot;
                        Constants.Cascades=Plan.Cascades;
                        std::memcpy(SunMaskConstants_.Slice(Slot),&Constants,sizeof(Constants));
                        B.Transition(SunPassMasks_.Get(),SRV,UAV); B.Flush(_CommandList);
                        SunMaskPipeline_.Bind(_CommandList);
                        _CommandList->SetComputeRootConstantBufferView(0,SunMaskConstants_.Address(Slot));
                        _CommandList->SetComputeRootDescriptorTable(1,_SRVHeap.GpuHandle(Base+kSunMask.Srv));
                        _CommandList->SetComputeRootDescriptorTable(2,_SRVHeap.GpuHandle(Base+kSunMask.Uav));
                        if(Grupos>0) _CommandList->Dispatch(Grupos,1,1);
                        B.Transition(SunPassMasks_.Get(),UAV,SRV); B.Flush(_CommandList);
                        SunMaskPlan_=Plan;
                        SunMaskLayoutVersion_=_Instances.LayoutInputsVersion();
                        SunMaskPublicationBytes_=_Instances.TotalBytesUploaded();
                        SunMasksReady_=true; ++Stats_.SunMaskBuilds;
                    }
                } else {
                    B.UAV(ExpandedSlots_.Get()); B.Flush(_CommandList);
                    Amarrar(CullPipeline_, kCbSourceCull, SunCompact ? kSunCull : kLocalSourceCull);
                    if (Grupos > 0) _CommandList->Dispatch(Grupos, 1, 1);
                    B.Transition(ExpandedSlots_.Get(), UAV, SRV);
                }
                B.Transition(CompactSlots_.Get(), SRV, UAV);
                B.Transition(CompactCount_.Get(), SRV, DEST);
                B.Flush(_CommandList);
                _CommandList->CopyBufferRegion(CompactCount_.Get(), 0, Zeros_.Get(), 0, 2u * sizeof(u32));
                B.Transition(CompactCount_.Get(), DEST, UAV); B.Flush(_CommandList);
                Amarrar(SunMasks ? SunMaskCompactPipeline_ : CompactPipeline_, kCbExpand,
                    SunMasks ? kSunMaskCompact : kCompact);
                if (Grupos > 0) _CommandList->Dispatch(Grupos, 1, 1);
                if (SunCompact) ++Stats_.SunViewsCompacted;
                else ++Stats_.SphereCompactions;
                B.Transition(CompactSlots_.Get(), UAV, SRV);
                B.Transition(CompactCount_.Get(), UAV, SRV); B.Flush(_CommandList);
            }
            // Face culling reads the immutable compact SRV and writes its own slots. No
            // full-scene slot copy between faces: only compact dispatch threads touch slots.
            FBarrierBatch B;
            B.Transition(ExpandedSlots_.Get(), (ReuseSphere || SunMasks) ? UAV : SRV, UAV);
            B.Transition(CompactConstants_.Get(), CB, DEST); B.Flush(_CommandList);
            const u32 Templates[]{kCbClassify, kCbScatter, kCbFinalize, kCbCull};
            for (u32 I = 0; I < 4; ++I)
                _CommandList->CopyBufferRegion(CompactConstants_.Get(), I * kCompactCbStride,
                    ConstantBuffers_.Get(), static_cast<u64>(CbBase + Templates[I]) * ConstantBuffers_.SliceBytes,
                    I == 3 ? sizeof(FCullConstants) : kCbBytes);
            B.Transition(CompactConstants_.Get(), DEST, UAV);
            B.Transition(CompactDispatch_.Get(), kArgsRestState, UAV);
            B.UAV(ExpandCounters_.Get()); B.Flush(_CommandList);
            Amarrar(PrepareCompactPipeline_, kCbExpand, kPrepareCompact);
            _CommandList->Dispatch(1, 1, 1);
            B.Transition(CompactConstants_.Get(), UAV, CB);
            B.Transition(CompactDispatch_.Get(), UAV, kArgsRestState); B.Flush(_CommandList);
            if (LocalMasks && !LocalMasksReady_) {
                const auto& Plan = *_Cull->LocalPassMasks;
                FGpuLocalMaskConstants Constants{};
                Constants.BoundsCapacity = _Instances.Capacity();
                Constants.Planes = Plan.Planes;
                std::memcpy(LocalMaskConstants_.Slice(Bank), &Constants, sizeof(Constants));
                B.Transition(LocalPassMasks_.Get(), SRV, UAV); B.Flush(_CommandList);
                LocalMaskPipeline_.Bind(_CommandList);
                _CommandList->SetComputeRootConstantBufferView(0, LocalMaskConstants_.Address(Bank));
                _CommandList->SetComputeRootDescriptorTable(1, _SRVHeap.GpuHandle(Base + kLocalMask.Srv));
                _CommandList->SetComputeRootDescriptorTable(2, _SRVHeap.GpuHandle(Base + kLocalMask.Uav));
                _CommandList->ExecuteIndirect(DispatchSignature_.Get(), 1, CompactDispatch_.Get(), 0, nullptr, 0);
                B.Transition(LocalPassMasks_.Get(), UAV, SRV); B.Flush(_CommandList);
                LocalMaskPlan_ = Plan;
                LocalMaskLayoutVersion_ = _Instances.LayoutInputsVersion();
                LocalMaskPublicationBytes_ = _Instances.TotalBytesUploaded();
                LocalMasksReady_ = true;
                ++Stats_.LocalMaskBuilds;
            }
            SharedSphereGroup_ = (SunCompact || _Cull->CompactSingleView) ? kInvalidSlot : _Cull->SharedSphereGroup;
            SharedSphere_ = _Cull->LightSphere;
            if (!SunCompact) ++Stats_.SharedSphereViews;
        } else {
            // Another view may overwrite the source expand counters; reuse is consecutive only.
            SharedSphereGroup_ = kInvalidSlot;
            LocalMasksReady_ = false;
        }
        auto DispatchCandidates = [&] {
            if (Compact) _CommandList->ExecuteIndirect(DispatchSignature_.Get(), 1,
                CompactDispatch_.Get(), 0, nullptr, 0);
            else if (Grupos > 0) _CommandList->Dispatch(Grupos, 1, 1);
        };

        if (_Cull && (TemporalPhase == None || TemporalPhase == Defer)) {
            // Expand and cull both write Slots. Explicit UAV ordering before the in-place update.
            FBarrierBatch B;
            B.UAV(ExpandedSlots_.Get());
            B.Flush(_CommandList);
            Amarrar(LocalMasks ? ApplyLocalMaskPipeline_ : CullPipeline_,
                LocalMasks ? kCbClassify : kCbCull, LocalMasks ? kApplyLocalMask : kCull);
            DispatchCandidates();
        }
        if (TemporalPhase != None) {
            FBarrierBatch B;
            B.UAV(ExpandedSlots_.Get());
            B.UAV(TemporalDepthPartition_.Get());
            B.Flush(_CommandList);
            Amarrar(TemporalDepthPipeline_, kCbSourceCull, kTemporalDepth);
            DispatchCandidates();
        }

        // 2. classify. A saida do expand vira leitura: a barreira e o ponto de sincronizacao da secao 6.4.
        {
            FBarrierBatch B;
            B.Transition(ExpandedSlots_.Get(), UAV, SRV);
            B.Transition(BatchCounts_.Get(), DEST, UAV);
            B.Transition(ClassifyCounters_.Get(), DEST, UAV);
            B.Flush(_CommandList);
        }
        Amarrar(ClassifyPipeline_, kCbClassify, kClassify);
        DispatchCandidates();

        // 3. scatter
        {
            FBarrierBatch B;
            B.Transition(BatchCounts_.Get(), UAV, SRV);
            B.Transition(IndirectArgs_.Get(), kArgsRestState, UAV);
            B.Transition(BatchCursors_.Get(), DEST, UAV);
            B.Transition(ScatterCounters_.Get(), DEST, UAV);
            B.Flush(_CommandList);
        }
        Amarrar(ScatterPipeline_, kCbScatter, kScatter);
        DispatchCandidates();

        // 4. finalizacao, SEMPRE: e ela que escreve TODO o `DrawCounts`. Pulada no frame vazio, o count
        // buffer do frame cheio anterior continuaria no ar. Le os contadores dos TRES passos por candidato:
        // um canario em qualquer um deles zera o frame.
        {
            FBarrierBatch B;
            B.Transition(ScatterCounters_.Get(), UAV, SRV);
            B.Transition(BatchCursors_.Get(), UAV, SRV);
            B.Transition(ClassifyCounters_.Get(), UAV, SRV);
            B.Transition(ExpandCounters_.Get(), _Late ? kCountersRestState : UAV, SRV);
            B.Transition(DrawCounts_.Get(), kDrawCountsRestState, UAV);
            B.Transition(Status_.Get(), kCountersRestState, UAV);
            B.Flush(_CommandList);
        }
        Amarrar(FinalizePipeline_, kCbFinalize, kFinalize);
        _CommandList->Dispatch(1, 1, 1);

        // 5. De volta ao repouso, e a telemetria no readback deste slot. `ExpandedSlots`, `BatchCounts` e
        // `BatchCursors` ja terminaram lendo em compute, que e o repouso deles.
        {
            FBarrierBatch B;
            B.Transition(IndirectArgs_.Get(), UAV, kArgsRestState);
            B.Transition(DrawCounts_.Get(), UAV, kDrawCountsRestState);
            B.Transition(Status_.Get(), UAV, kCountersRestState);
            B.Transition(ExpandCounters_.Get(), SRV, kCountersRestState);
            B.Transition(ClassifyCounters_.Get(), SRV, kCountersRestState);
            B.Transition(ScatterCounters_.Get(), SRV, kCountersRestState);
            B.Flush(_CommandList);
        }
        const u64 Leitura = static_cast<u64>(Bank) * kReadbackPerSlot;
        _CommandList->CopyBufferRegion(Readback_.Get(), Leitura + kReadStatus, Status_.Get(), 0, kStatusBytes);
        _CommandList->CopyBufferRegion(Readback_.Get(), Leitura + kReadExpand, ExpandCounters_.Get(), 0,
                                       kExpandBytes);
        _CommandList->CopyBufferRegion(Readback_.Get(), Leitura + kReadClassify, ClassifyCounters_.Get(), 0,
                                       kClassifyBytes);
        _CommandList->CopyBufferRegion(Readback_.Get(), Leitura + kReadScatter, ScatterCounters_.Get(), 0,
                                       kScatterBytes);
        ReadbackPending_[Bank] = true;
        NextTemporalDepth_ = TemporalPhase == Defer ? Recover :
                             TemporalPhase == Recover ? GBuffer : None;
        LateList_ = !_Late || NextTemporalDepth_ == GBuffer ? _CommandList : nullptr;
        LateFrameSlot_ = Slot;

        ++Stats_.ChainsRecorded;
        Stats_.LastReason        = GpuMainViewOk;
        Stats_.LastDetail        = 0;
        Stats_.Outputs           = Saidas;
        Stats_.SpatialActive = SpatialInstances_ != nullptr;
        Stats_.SpatialRanges = Stats_.SpatialActive ? static_cast<u32>(Ranges.size()) : 0;
        Stats_.SpatialNodesVisited = Stats_.SpatialActive ? SpatialQuery_.NodesVisited : 0;
        Stats_.SpatialRefits = Stats_.SpatialActive ? SpatialRefits_ : 0;
        Stats_.SpatialMembershipEdits = Stats_.SpatialActive ? SpatialMembershipEdits_ : 0;
        Stats_.SpatialResidentsAdded = Stats_.SpatialActive ? SpatialResidentsAdded_ : 0;
        Stats_.SpatialResidentsRemoved = Stats_.SpatialActive ? SpatialResidentsRemoved_ : 0;
        Stats_.OutputsHighWater  = std::max(Stats_.OutputsHighWater, Saidas);
        Stats_.Commands          = Layout.TotalCommands();
        Stats_.CommandsHighWater = std::max(Stats_.CommandsHighWater, Layout.TotalCommands());
        return GpuMainViewOk;
    }

    u64 FGpuIndirectMainView::ResidentBytes() const {
        if (!Built_) return 0;
        const u64 Slots = SlotCapacity_;
        const u64 Lote  = BatchRows_;
        return CandidateStorage_.ResidentBytes() + RangeStorage_.ResidentBytes() +
               BaseStorage_.ResidentBytes() + RegionStorage_.ResidentBytes() +
               Slots * sizeof(u32) + GpuScatterArgsBytes(SlotCapacity_) + 3u * Lote * sizeof(u32) +
               kExpandBytes + kClassifyBytes + kScatterBytes + kStatusBytes +
               (TemporalDepthPartition_ ? Slots * 2u * sizeof(u32) : 0u) +
               (Resources_ != EResources::MainView ? Slots * sizeof(u32) + 2u * sizeof(u32) +
                    kExpandBytes + kCompactCbBytes + sizeof(D3D12_DISPATCH_ARGUMENTS) : 0u) +
               (Resources_ == EResources::Sun ? Slots * 2u * sizeof(u32) : 0u) +
               (Resources_ == EResources::Local ? Slots * 2u * sizeof(u32) : 0u);
    }

    u64 FGpuIndirectMainView::StagingBytes() const {
        return CandidateStorage_.StagingBytes() + RangeStorage_.StagingBytes() +
               BaseStorage_.StagingBytes() + RegionStorage_.StagingBytes();
    }

    u64 FGpuIndirectMainView::UploadBytes() const {
        return Zeros_.SliceBytes * Zeros_.SliceCount +
               ConstantBuffers_.SliceBytes * ConstantBuffers_.SliceCount +
               SunMaskConstants_.SliceBytes * SunMaskConstants_.SliceCount +
               LocalMaskConstants_.SliceBytes * LocalMaskConstants_.SliceCount;
    }

    u64 FGpuIndirectMainView::ReadbackBytes() const {
        return Readback_ ? kReadbackPerSlot * kFrameSlots * PassCapacity_ : 0u;
    }

    u32 FGpuIndirectMainView::DescriptorCount() const {
        // Os quatro SRVs dos buffers que sobem, e a tabela de cada frame slot.
        return Built_ ? 4u + (Resources_ == EResources::Sun ? kSunDescriptorsPerSlot :
            Resources_ == EResources::Local ? kLocalDescriptorsPerSlot : kDescriptorsPerSlot) *
            kFrameSlots * PassCapacity_ : 0u;
    }
}
