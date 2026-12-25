#include "Smile/Graphics/Lighting/ReSTIRDI.h"
#include "Smile/Graphics/Backend/D3D12/GpuResources.h"
#include "Smile/Graphics/Debug/GpuProfiler.h"
#include "Smile/Graphics/Backend/D3D12/TextureSRVHeap.h"
#include "Smile/Core/HResultCheck.h"
#include <cstring>
#include <algorithm>
#include <iterator>

using Microsoft::WRL::ComPtr;

namespace Smile {
    namespace {
        constexpr DXGI_FORMAT kOutputFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
        constexpr DXGI_FORMAT kBrdfRatioFormat = DXGI_FORMAT_R16G16_FLOAT;
        // Só o W. O ponto visivel X1 morava aqui num RGBA32F inteiro e era redundante com o depth
        // (espacial) e com o historico de superficie (temporal) — ver ReSTIRDICommon.hlsli.
        constexpr DXGI_FORMAT kResWFormat   = DXGI_FORMAT_R32_FLOAT;
        // UINT, e nao mais RGBA16F: o LightIndex em fp16 era exato so ate 2048 e o M dividia canal
        // com a idade, preso em 63. Ver o layout em ReSTIRDICommon.hlsli.
        constexpr DXGI_FORMAT kResBFormat   = DXGI_FORMAT_R32G32B32A32_UINT;
        // O Pass A traca o raio de visibilidade do Alg. 5 (TLAS + Instances para o alpha-test da
        // folhagem, o que exige root signature bindless), le o pool de mesh lights (as candidatas
        // iniciais saem do pool COMBINADO) e, desde que o X1 saiu do reservoir, tambem o historico
        // de superficie do frame anterior (t12) e o mapa de indices de luz (t13).
        constexpr u32 kInitialSRVs = 14;
        constexpr u32 kInitialUAVs = 2;
        constexpr u32 kSpatialSRVs = 19;
        constexpr u32 kSpatialUAVs = 5;

        // Posicao dos descritores de MESH LIGHT dentro de cada tabela. Existem com nome porque o
        // RefreshMeshLightDescriptors reescreve ESTES slots sem refazer a tabela inteira — e um
        // indice literal ali seria uma referencia invisivel aos arrays do SetupForResize: quem
        // inserisse um SRV antes deles deslocaria tudo e o refresh passaria a sobrescrever o
        // descritor errado, sem erro de compilacao e sem validation error. Mexer na ordem dos
        // arrays exige mexer aqui.
        constexpr u32 kInitialMeshLightIdx = 10; // t10 do InitialSlots
        constexpr u32 kInitialMeshAliasIdx = 11; // t11 do InitialSlots
        constexpr u32 kSpatialMeshLightIdx = 12; // t12 do SpatialSlots
        static_assert(kInitialMeshAliasIdx < kInitialSRVs && kSpatialMeshLightIdx < kSpatialSRVs,
                      "indice de mesh light fora da tabela");
        constexpr u32 kNrdPackSRVs = 8;
        constexpr u32 kNrdPackUAVs = 5;
        constexpr u32 kNrdCompositeSRVs = 7;

        ComPtr<ID3D12Resource> CreateUAVTexture(ID3D12Device* Device, u32 Width, u32 Height,
                                                DXGI_FORMAT Format) {
            return GpuResources::CreateTex2D(
                Device, Width, Height, Format, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_COMMON, EVramCategory::RenderTargets, nullptr,
                1, 1, "ReSTIR DI");
        }
    }

    void FReSTIRDI::Initialize(ID3D12Device* Device) {
        InitialTemporalPSO.Initialize(Device, "ReSTIRDIInitialTemporal.cs_6_9.cso",
                                      kInitialSRVs, kInitialUAVs, true);
        SpatialDerivedPSO.Initialize(Device, "ReSTIRDISpatialDerived.cs_6_9.cso",
                                     kSpatialSRVs, kSpatialUAVs, true);
        NrdPackPSO.Initialize(Device, "ReSTIRDINrdPack.cs_6_6.cso",
                              kNrdPackSRVs, kNrdPackUAVs, false);
        NrdCompositePSO.Initialize(Device, "ReSTIRDINrdComposite.cs_6_6.cso",
                                   kNrdCompositeSRVs, 1, false);
        CreateConstantBuffer(Device);
        Initialized = true;
    }

    void FReSTIRDI::RecreatePSO(ID3D12Device* Device) {
        if (!Initialized) return;
        InitialTemporalPSO.Initialize(Device, "ReSTIRDIInitialTemporal.cs_6_9.cso",
                                      kInitialSRVs, kInitialUAVs, true);
        SpatialDerivedPSO.Initialize(Device, "ReSTIRDISpatialDerived.cs_6_9.cso",
                                     kSpatialSRVs, kSpatialUAVs, true);
        NrdPackPSO.Initialize(Device, "ReSTIRDINrdPack.cs_6_6.cso",
                              kNrdPackSRVs, kNrdPackUAVs, false);
        NrdCompositePSO.Initialize(Device, "ReSTIRDINrdComposite.cs_6_6.cso",
                                   kNrdCompositeSRVs, 1, false);
    }

    void FReSTIRDI::CreateConstantBuffer(ID3D12Device* Device) {
        // O sizeof ja e travado em 512 no header; aqui o que importa e o passo ser
        // 256-alinhado, que e o que o root CBV exige do endereco de cada slot.
        static_assert(sizeof(ReSTIRDIConstants) % 256 == 0,
                      "o CBAddr indexa por sizeof(); root CBV exige 256-alinhado");

        const GpuResources::FUploadBuffer Upload = GpuResources::CreateUploadBuffer(
            Device, sizeof(ReSTIRDIConstants), FCommandQueue::kFramesInFlight);
        CB       = Upload.Resource;
        MappedCB = Upload.Mapped;

        // Lido como StructuredBuffer<uint>, nao como CB: o passo por frame tem de ser exatamente
        // kMaxRemapLights elementos, que e o FirstElement do SRV de cada fatia.
        const GpuResources::FUploadBuffer Remap = GpuResources::CreateUploadBuffer(
            Device, static_cast<u64>(kMaxRemapLights) * sizeof(u32),
            FCommandQueue::kFramesInFlight, false);
        LightRemap       = Remap.Resource;
        MappedLightRemap = Remap.Mapped;
        // Antes do primeiro SetFrameLightIds nao ha historico a traduzir, mas o descritor ja
        // existe: melhor ele apontar para "nenhuma luz sobreviveu" do que para lixo de heap.
        if (MappedLightRemap)
            std::memset(MappedLightRemap, 0xFF, static_cast<size_t>(kMaxRemapLights) *
                        sizeof(u32) * FCommandQueue::kFramesInFlight);
    }

    void FReSTIRDI::SetFrameLightIds(u32 NewFrameSlot, const u64* Ids, u32 Count) {
        Count = std::min(Count, kMaxRemapLights);
        HistoryLightCount = std::min(static_cast<u32>(HistoryLightIds.size()), kMaxRemapLights);

        if (MappedLightRemap && NewFrameSlot < FCommandQueue::kFramesInFlight) {
            u32* Dst = reinterpret_cast<u32*>(
                MappedLightRemap + static_cast<size_t>(NewFrameSlot) * kMaxRemapLights * sizeof(u32));
            // As duas listas saem da MESMA ordem de cena, entao a luz procurada quase sempre e a
            // seguinte a ultima encontrada: a busca parte dali e da a volta. O(N) no caso comum;
            // o pior caso (cena reordenada) e N^2 com N <= 256, sem alocacao por frame.
            u32 Cursor = 0;
            for (u32 p = 0; p < HistoryLightCount; ++p) {
                u32 Mapped = 0xFFFFFFFFu;
                for (u32 n = 0; n < Count; ++n) {
                    const u32 c = (Cursor + n) % Count;
                    if (Ids[c] == HistoryLightIds[p]) { Mapped = c; Cursor = c + 1u; break; }
                }
                Dst[p] = Mapped;
            }
        }

        PendingLightIds.assign(Ids, Ids + Count);
    }

    D3D12_GPU_VIRTUAL_ADDRESS FReSTIRDI::CBAddr() const {
        return CB->GetGPUVirtualAddress() +
               static_cast<u64>(FrameSlot) * sizeof(ReSTIRDIConstants);
    }

    void FReSTIRDI::ReleaseResize(FTextureSRVHeap& SRVHeap) {
        auto Free = [&](u32& Slot, u32 Count) {
            if (Slot != kInvalidSlot) { SRVHeap.Free(Slot, Count); Slot = kInvalidSlot; }
        };
        Free(OutSRV, 1); Free(OutUAV, 1);
        Free(RawDiffuseSRV, 1); Free(RawDiffuseUAV, 1);
        Free(RawSpecularSRV, 1); Free(RawSpecularUAV, 1);
        Free(BrdfRatioSRV, 1); Free(BrdfRatioUAV, 1);
        Free(ShadowMotionSRV, 1); Free(ShadowMotionUAV, 1);
        Free(SpatialUAVTable, kSpatialUAVs);
        Free(NrdPackSrvTable, kNrdPackSRVs);
        Free(NrdPackUavTable, kNrdPackUAVs);
        Free(NrdCompositeSrvTable, kNrdCompositeSRVs);
        Free(NrdOutDiffuseSRV, 1); Free(NrdOutSpecularSRV, 1);
        for (u32& Slot : LightRemapSRV) Free(Slot, 1);
        for (u32 p = 0; p < kParityCount; ++p) {
            Free(ResWSRV[p], 1); Free(ResBSRV[p], 1);
            Free(ResWUAV[p], 1); Free(ResBUAV[p], 1);
            Free(InitialUAVTable[p], kInitialUAVs);
            for (u32 f = 0; f < FCommandQueue::kFramesInFlight; ++f) {
                Free(InitialTable[p][f], kInitialSRVs);
                Free(SpatialTable[p][f], kSpatialSRVs);
            }
            ResW[p].Reset(); ResB[p].Reset();
            ResWState[p] = ResBState[p] = D3D12_RESOURCE_STATE_COMMON;
        }
        Output.Reset(); RawDiffuse.Reset(); RawSpecular.Reset(); BrdfRatio.Reset();
        ShadowMotion.Reset();
        OutputState = RawDiffuseState = RawSpecularState = BrdfRatioState = ShadowMotionState =
            D3D12_RESOURCE_STATE_COMMON;
        NrdReady = false;
        Ready = false;
    }

    void FReSTIRDI::SetupForResize(ID3D12Device* Device, FTextureSRVHeap& SRVHeap,
                                   u32 NewWidth, u32 NewHeight,
                                   u32 GBufferASlot, u32 GBufferBSlot, u32 GBufferCSlot,
                                   u32 DepthSlot, u32 VelocitySlot, u32 TlasSlot, u32 InstanceSlot,
                                   u32 MeshLightSlot, u32 MeshAliasSlot,
                                   const u32 LightSlots[FCommandQueue::kFramesInFlight],
                                   const u32 TransformSlots[FCommandQueue::kFramesInFlight],
                                   const u32 SurfaceSlots[FCommandQueue::kFramesInFlight],
                                   const u32 IdentitySlots[FCommandQueue::kFramesInFlight],
                                   u32 RemapSlot, u32 InstanceMetaSlot,
                                   u32 InstanceTransformSlot, u32 InstancePrevTransformSlot) {
        if (!Initialized) return;
        ReleaseResize(SRVHeap);
        if (!LightRemap) return;
        if (NewWidth == 0 || NewHeight == 0 ||
            GBufferASlot == kInvalidSlot || GBufferBSlot == kInvalidSlot ||
            GBufferCSlot == kInvalidSlot || DepthSlot == kInvalidSlot ||
            VelocitySlot == kInvalidSlot || TlasSlot == kInvalidSlot ||
            InstanceSlot == kInvalidSlot || MeshLightSlot == kInvalidSlot ||
            MeshAliasSlot == kInvalidSlot || InstanceMetaSlot == kInvalidSlot ||
            InstanceTransformSlot == kInvalidSlot ||
            InstancePrevTransformSlot == kInvalidSlot) return;
        for (u32 f = 0; f < FCommandQueue::kFramesInFlight; ++f)
            if (LightSlots[f] == kInvalidSlot || TransformSlots[f] == kInvalidSlot ||
                SurfaceSlots[f] == kInvalidSlot || IdentitySlots[f] == kInvalidSlot || RemapSlot == kInvalidSlot) return;

        Width = NewWidth; Height = NewHeight;
        Output = CreateUAVTexture(Device, Width, Height, kOutputFormat);
        RawDiffuse = CreateUAVTexture(Device, Width, Height, kOutputFormat);
        RawSpecular = CreateUAVTexture(Device, Width, Height, kOutputFormat);
        BrdfRatio = CreateUAVTexture(Device, Width, Height, kBrdfRatioFormat);
        ShadowMotion = CreateUAVTexture(Device, Width, Height, kOutputFormat);
        for (u32 p = 0; p < kParityCount; ++p) {
            ResW[p] = CreateUAVTexture(Device, Width, Height, kResWFormat);
            ResB[p] = CreateUAVTexture(Device, Width, Height, kResBFormat);
        }

        auto MakeViews = [&](ID3D12Resource* Resource, DXGI_FORMAT Format,
                             u32& SRV, u32& UAV) {
            SRV = SRVHeap.Allocate(1); UAV = SRVHeap.Allocate(1);
            D3D12_SHADER_RESOURCE_VIEW_DESC S{};
            S.Format = Format;
            S.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            S.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            S.Texture2D.MipLevels = 1;
            SRVHeap.CreateSRV(Device, Resource, S, SRV);
            D3D12_UNORDERED_ACCESS_VIEW_DESC U{};
            U.Format = Format;
            U.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            SRVHeap.CreateUAV(Device, Resource, U, UAV);
        };
        MakeViews(Output.Get(), kOutputFormat, OutSRV, OutUAV);
        MakeViews(RawDiffuse.Get(), kOutputFormat, RawDiffuseSRV, RawDiffuseUAV);
        MakeViews(RawSpecular.Get(), kOutputFormat, RawSpecularSRV, RawSpecularUAV);
        MakeViews(BrdfRatio.Get(), kBrdfRatioFormat, BrdfRatioSRV, BrdfRatioUAV);
        MakeViews(ShadowMotion.Get(), kOutputFormat, ShadowMotionSRV, ShadowMotionUAV);
        for (u32 p = 0; p < kParityCount; ++p) {
            MakeViews(ResW[p].Get(), kResWFormat, ResWSRV[p], ResWUAV[p]);
            MakeViews(ResB[p].Get(), kResBFormat, ResBSRV[p], ResBUAV[p]);
        }

        // Uma vista por frame em voo sobre o mesmo upload: FirstElement escolhe a fatia.
        for (u32 f = 0; f < FCommandQueue::kFramesInFlight; ++f) {
            LightRemapSRV[f] = SRVHeap.Allocate(1);
            D3D12_SHADER_RESOURCE_VIEW_DESC S{};
            S.Format                     = DXGI_FORMAT_UNKNOWN;
            S.Shader4ComponentMapping    = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            S.ViewDimension              = D3D12_SRV_DIMENSION_BUFFER;
            S.Buffer.FirstElement        = static_cast<UINT64>(f) * kMaxRemapLights;
            S.Buffer.NumElements         = kMaxRemapLights;
            S.Buffer.StructureByteStride = sizeof(u32);
            SRVHeap.CreateSRV(Device, LightRemap.Get(), S, LightRemapSRV[f]);
        }

        auto CopyTable = [&](u32 DstSlot, const u32* Slots, u32 Count) {
            SRVHeap.CopyTable(Device, DstSlot, std::span<const u32>(Slots, Count));
        };

        SpatialUAVTable = SRVHeap.Allocate(kSpatialUAVs);
        const u32 SpatialUAVSlots[kSpatialUAVs] = {
            OutUAV, RawDiffuseUAV, RawSpecularUAV, ShadowMotionUAV, BrdfRatioUAV };
        CopyTable(SpatialUAVTable, SpatialUAVSlots, kSpatialUAVs);

        for (u32 p = 0; p < kParityCount; ++p) {
            const u32 Prev = 1u - p;
            InitialUAVTable[p] = SRVHeap.Allocate(kInitialUAVs);
            const u32 InitialUAVSlots[kInitialUAVs] = { ResWUAV[p], ResBUAV[p] };
            CopyTable(InitialUAVTable[p], InitialUAVSlots, kInitialUAVs);

            for (u32 f = 0; f < FCommandQueue::kFramesInFlight; ++f) {
                InitialTable[p][f] = SRVHeap.Allocate(kInitialSRVs);
                const u32 InitialSlots[kInitialSRVs] = {
                    GBufferASlot, GBufferBSlot, GBufferCSlot, DepthSlot, VelocitySlot,
                    ResWSRV[Prev], ResBSRV[Prev], LightSlots[f], TlasSlot, InstanceSlot,
                    // t10/t11: pool de mesh lights + alias table. Reescritos isoladamente pelo
                    // RefreshMeshLightDescriptors — ver kInitialMeshLightIdx/kInitialMeshAliasIdx.
                    MeshLightSlot, MeshAliasSlot,
                    // t12: superficie do frame ANTERIOR — de onde sai o X1 do reuso temporal.
                    SurfaceSlots[1u - f],
                    // t13: mapa de indices de luz DESTE frame (ver SetFrameLightIds).
                    LightRemapSRV[f] };
                CopyTable(InitialTable[p][f], InitialSlots, kInitialSRVs);

                SpatialTable[p][f] = SRVHeap.Allocate(kSpatialSRVs);
                const u32 SpatialSlots[kSpatialSRVs] = {
                    GBufferASlot, GBufferBSlot, GBufferCSlot, DepthSlot, TlasSlot, InstanceSlot,
                    ResWSRV[p], ResBSRV[p], LightSlots[f], TransformSlots[f],
                    SurfaceSlots[f], SurfaceSlots[1u - f],
                    // t12: pool de mesh lights — ver kSpatialMeshLightIdx.
                    MeshLightSlot, IdentitySlots[1u - f], RemapSlot, IdentitySlots[f],
                    InstanceMetaSlot, InstanceTransformSlot, InstancePrevTransformSlot };
                CopyTable(SpatialTable[p][f], SpatialSlots, kSpatialSRVs);
            }
        }

        FrameParity = 0;
        NeedsClear = true;
        Ready = true;
    }

    // As tabelas guardam uma COPIA do descritor (CopyDescriptors), nao uma referencia ao slot de
    // origem. Quando o FMeshLights se reconstroi — Release + realocacao dos buffers e dos slots —
    // as copias daqui continuam descrevendo os buffers ANTIGOS, ja liberados. Como a alias table
    // e o pool sao lidos por TODA candidata inicial, o resultado nao e um pixel errado: sai peso
    // absurdo/NaN no reservoir e a tela inteira estoura em branco.
    //
    // Isto acontecia no caminho BARATO do OnSceneStructureChanged (duplicar objeto sem estourar a
    // folga), que reconstroi o FMeshLights e nao passa pelo SetupReflectionsForScene — o unico
    // lugar que reconstruia estas tabelas. Ligar/desligar o ReSTIR DI so limpa reservoir; nao
    // refaz descritor, e por isso o sintoma aparecia ao LIGAR o DI depois da duplicacao. Apagar os
    // duplicados costumava "consertar" porque a realocacao reaproveitava os mesmos enderecos —
    // coincidencia, nao correcao.
    //
    // Reescrever so os tres descritores em vez de chamar SetupForResize: aquele realoca todos os
    // alvos fullscreen e os reservoirs, que nao tem nada a ver com a mudanca. O CHAMADOR garante
    // as filas drenadas — sobrescrever descritor que a GPU esta lendo e o mesmo modo de falha.
    void FReSTIRDI::RefreshMeshLightDescriptors(ID3D12Device* Device, FTextureSRVHeap& SRVHeap,
                                                u32 MeshLightSlot, u32 MeshAliasSlot) {
        if (!Ready || MeshLightSlot == kInvalidSlot || MeshAliasSlot == kInvalidSlot) return;

        auto CopyOne = [&](u32 DstSlot, u32 SrcSlot) {
            D3D12_CPU_DESCRIPTOR_HANDLE Dst = SRVHeap.CpuHandle(DstSlot);
            D3D12_CPU_DESCRIPTOR_HANDLE Src = SRVHeap.CpuHandleStaging(SrcSlot);
            UINT One = 1;
            Device->CopyDescriptors(1, &Dst, &One, 1, &Src, &One,
                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        };

        // As DUAS paridades e os DOIS frames em voo: o dispatch escolhe a tabela por
        // [paridade][FrameSlot], entao deixar qualquer combinacao para tras significa que o
        // defeito volta em um frame a cada dois — que e pior de diagnosticar que voltar sempre.
        for (u32 p = 0; p < kParityCount; ++p) {
            for (u32 f = 0; f < FCommandQueue::kFramesInFlight; ++f) {
                if (InitialTable[p][f] != kInvalidSlot) {
                    CopyOne(InitialTable[p][f] + kInitialMeshLightIdx, MeshLightSlot);
                    CopyOne(InitialTable[p][f] + kInitialMeshAliasIdx, MeshAliasSlot);
                }
                if (SpatialTable[p][f] != kInvalidSlot)
                    CopyOne(SpatialTable[p][f] + kSpatialMeshLightIdx, MeshLightSlot);
            }
        }
    }

    void FReSTIRDI::SetupNrdPack(ID3D12Device* Device, FTextureSRVHeap& SRVHeap,
                                 u32 GBufferASlot, u32 GBufferBSlot, u32 GBufferCSlot,
                                 u32 DepthSlot, u32 VelocitySlot,
                                 ID3D12Resource* NrdInViewZ,
                                 ID3D12Resource* NrdInNormalRough,
                                 ID3D12Resource* NrdInMv,
                                 ID3D12Resource* NrdInDiffRadHit,
                                 ID3D12Resource* NrdInSpecRadHit,
                                 ID3D12Resource* NrdOutDiff,
                                 ID3D12Resource* NrdOutSpec) {
        NrdReady = false;
        // Idempotente: antes isto so era chamado depois de um ReleaseResize, que zerava tudo.
        // Com a alocacao do NRD sob demanda (ver Renderer::ReconcileNrdAllocation) ele passa a
        // ser chamado a cada liga/desliga do denoiser — sem devolver os slots, cada toggle
        // vazaria descritores do heap ate estourar.
        {
            auto FreeIf = [&](u32& Slot, u32 Count) {
                if (Slot != kInvalidSlot) { SRVHeap.Free(Slot, Count); Slot = kInvalidSlot; }
            };
            FreeIf(NrdPackSrvTable, kNrdPackSRVs);
            FreeIf(NrdPackUavTable, kNrdPackUAVs);
            FreeIf(NrdCompositeSrvTable, kNrdCompositeSRVs);
            FreeIf(NrdOutDiffuseSRV, 1);
            FreeIf(NrdOutSpecularSRV, 1);
        }
        if (!Ready || !NrdInViewZ || !NrdInNormalRough || !NrdInMv ||
            !NrdInDiffRadHit || !NrdInSpecRadHit || !NrdOutDiff || !NrdOutSpec ||
            GBufferASlot == kInvalidSlot || GBufferBSlot == kInvalidSlot ||
            GBufferCSlot == kInvalidSlot || DepthSlot == kInvalidSlot ||
            VelocitySlot == kInvalidSlot) return;

        auto MakeUAV = [&](ID3D12Resource* Resource, DXGI_FORMAT Format, u32& Slot) {
            Slot = SRVHeap.Allocate(1);
            D3D12_UNORDERED_ACCESS_VIEW_DESC U{};
            U.Format = Format;
            U.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            SRVHeap.CreateUAV(Device, Resource, U, Slot);
        };
        auto MakeSRV = [&](ID3D12Resource* Resource, DXGI_FORMAT Format, u32& Slot) {
            Slot = SRVHeap.Allocate(1);
            D3D12_SHADER_RESOURCE_VIEW_DESC S{};
            S.Format = Format;
            S.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            S.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            S.Texture2D.MipLevels = 1;
            SRVHeap.CreateSRV(Device, Resource, S, Slot);
        };
        auto CopyTable = [&](u32 DstSlot, const u32* Slots, u32 Count) {
            D3D12_CPU_DESCRIPTOR_HANDLE Dst = SRVHeap.CpuHandle(DstSlot);
            D3D12_CPU_DESCRIPTOR_HANDLE Src[8]{};
            UINT SrcCounts[8]{};
            for (u32 i = 0; i < Count; ++i) {
                Src[i] = SRVHeap.CpuHandleStaging(Slots[i]);
                SrcCounts[i] = 1;
            }
            UINT DstCount = Count;
            Device->CopyDescriptors(1, &Dst, &DstCount, Count, Src, SrcCounts,
                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        };

        u32 NrdInputUAV[kNrdPackUAVs]{};
        MakeUAV(NrdInViewZ,       DXGI_FORMAT_R32_FLOAT,             NrdInputUAV[0]);
        MakeUAV(NrdInNormalRough, DXGI_FORMAT_R10G10B10A2_UNORM,    NrdInputUAV[1]);
        MakeUAV(NrdInMv,          DXGI_FORMAT_R16G16_FLOAT,          NrdInputUAV[2]);
        MakeUAV(NrdInDiffRadHit,  DXGI_FORMAT_R16G16B16A16_FLOAT,   NrdInputUAV[3]);
        MakeUAV(NrdInSpecRadHit,  DXGI_FORMAT_R16G16B16A16_FLOAT,   NrdInputUAV[4]);
        MakeSRV(NrdOutDiff, DXGI_FORMAT_R16G16B16A16_FLOAT, NrdOutDiffuseSRV);
        MakeSRV(NrdOutSpec, DXGI_FORMAT_R16G16B16A16_FLOAT, NrdOutSpecularSRV);

        NrdPackSrvTable = SRVHeap.Allocate(kNrdPackSRVs);
        const u32 PackSRVs[kNrdPackSRVs] = {
            RawDiffuseSRV, RawSpecularSRV, GBufferASlot, GBufferBSlot, GBufferCSlot,
            DepthSlot, VelocitySlot, ShadowMotionSRV };
        CopyTable(NrdPackSrvTable, PackSRVs, kNrdPackSRVs);

        NrdPackUavTable = SRVHeap.Allocate(kNrdPackUAVs);
        CopyTable(NrdPackUavTable, NrdInputUAV, kNrdPackUAVs);
        for (u32& Slot : NrdInputUAV) SRVHeap.Free(Slot, 1);

        NrdCompositeSrvTable = SRVHeap.Allocate(kNrdCompositeSRVs);
        const u32 CompositeSRVs[kNrdCompositeSRVs] = {
            NrdOutDiffuseSRV, NrdOutSpecularSRV,
            GBufferASlot, GBufferBSlot, GBufferCSlot, DepthSlot, BrdfRatioSRV };
        CopyTable(NrdCompositeSrvTable, CompositeSRVs, kNrdCompositeSRVs);
        NrdReady = true;
    }

    void FReSTIRDI::UpdatePerFrame(u32 NewFrameSlot, const Mat44& InvViewProj,
                                   const Mat44& View,
                                   const Mat44& PrevViewProj,
                                   const Vec3& CameraPos, const Vec3& TlasOrigin, u32 NewWidth, u32 NewHeight,
                                   u32 FrameIndex, u32 LightCount, u32 ShadowRayMask,
                                   bool EnableTemporalPermutation,
                                   u32 TemporalInstanceCount, bool MotionHistoryValid,
                                   u32 MeshLightCount, FTemporalIdentityParams IdentityParams) {
        CPU.IdentityParams = IdentityParams;
        CPU.TlasOrigin = Vec4(TlasOrigin);
        FrameSlot = NewFrameSlot;
        if (!MappedCB || NewWidth == 0 || NewHeight == 0) return;
        CPU.InvViewProj = InvViewProj;
        CPU.CameraPos = { CameraPos.X, CameraPos.Y, CameraPos.Z,
                          static_cast<f32>(TemporalInstanceCount) };
        CPU.ScreenParams = { static_cast<f32>(NewWidth), static_cast<f32>(NewHeight),
                             1.0f / static_cast<f32>(NewWidth),
                             1.0f / static_cast<f32>(NewHeight) };
        CPU.Params = { static_cast<f32>(LightCount), static_cast<f32>(FrameIndex),
                       static_cast<f32>(ShadowRayMask), RayEps.VisRayEndMargin };
        // MCapRatio e RELATIVO, como o paper ("clamp do M do frame anterior a no maximo 20x o M do
        // reservoir do frame atual"). O shader continua tratando Sampling.y como teto ABSOLUTO, e
        // por isso a multiplicacao mora aqui: os dois passes leem o mesmo campo e nao ha como um
        // capar em 20 e o outro em 160. So passou a caber depois do ResB virar UINT (M em 16 bits).
        //
        // O teto continua saindo SO do orcamento analitico depois da separacao dos pools, e isso e
        // escolha e nao esquecimento: num sweep de candidatas de mesh, um teto que acompanhasse
        // `analiticas + mesh` mudaria de degrau em degrau, e cada ponto da curva seria medido com
        // um limite de historico diferente — ou seja, duas variaveis se movendo. Fixo, o sweep
        // isola o que ele existe para isolar.
        CPU.Sampling = { static_cast<f32>(InitialCandidates),
                         MCapRatio * static_cast<f32>(std::max(InitialCandidates, 1u)),
                         static_cast<f32>(SpatialCount), SpatialRadius };
        // MotionHistoryValid entrou na conta junto com a saida do X1 do reservoir: sem historico de
        // superficie do frame anterior nao ha como reconstruir o ponto visivel de la, e os testes
        // de posicao/plano rodariam contra uma pose velha. Perde-se um frame de acumulo, que e
        // exatamente o que ja acontecia numa disoclusao.
        CPU.Reuse = { (Temporal && !NeedsClear && MotionHistoryValid) ? 1.0f : 0.0f,
                      PosRejectScale, NormalReject, MaxAge };
        // Os gates abaixo repetem, na CPU, exatamente o que o Pass A faz com estes numeros. E
        // repeticao deliberada: e ela que produz o lado EFETIVO do manifesto sem recompor a
        // condicao em outro lugar (o mesmo criterio do ReGIR x ReGIRRequested no CollectCaptureState).
        EffMeshLightCount     = MeshLightsInPool ? MeshLightCount : 0u;
        EffAnalyticCandidates = (LightCount > 0u) ? std::max(InitialCandidates, 1u) : 0u;
        EffMeshCandidates     = (EffMeshLightCount > 0u) ? MeshCandidates : 0u;

        CPU.TemporalPolicy = { EnableTemporalPermutation ? 1.0f : 0.0f,
                               MotionHistoryValid ? 1.0f : 0.0f,
                               InitialVisibility ? 1.0f : 0.0f,
                               static_cast<f32>(EffMeshLightCount) };
        // O orcamento de mesh vai INTEIRO, sem o max(1) que o Sampling.x carrega: zero aqui e uma
        // configuracao pedida (nenhuma proposta de triangulo), enquanto zero no analitico so
        // acontece por ausencia de luz e o shader ja trata com o proprio gate de lightCount.
        // .z: quantas luzes analiticas havia no frame do historico. O Pass A precisa disso para
        // separar "analitica" de "triangulo" num indice gravado sob OUTRA contagem — o pool e
        // linear e o primeiro triangulo mora logo depois da ultima analitica.
        CPU.MeshSampling = { static_cast<f32>(MeshCandidates),
                             BrdfRatioDemodulation ? 1.0f : 0.0f,
                             static_cast<f32>(HistoryLightCount), 0.0f };
        CPU.RayEpsA = { RayEps.OriginFloorMin, RayEps.OriginFloorPerMeter,
                        RayEps.OriginAngularMax, RayEps.ShadowRayBiasMin };
        CPU.RayEpsB = { RayEps.ShadowRayTMin, RayEps.VisRayTMin,
                        RayEps.VisRayEndMargin, FRayEpsilonProfile::kOriginAngularMinRatio };
        CPU.View = View;
        CPU.PrevViewProj = PrevViewProj;
        std::memcpy(MappedCB + static_cast<size_t>(FrameSlot) * sizeof(ReSTIRDIConstants),
                    &CPU, sizeof(CPU));
    }

    void FReSTIRDI::Transition(ID3D12GraphicsCommandList* CL, ID3D12Resource* Resource,
                               D3D12_RESOURCE_STATES& State, D3D12_RESOURCE_STATES After) {
        if (State == After) return;
        D3D12_RESOURCE_BARRIER Barrier{};
        Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        Barrier.Transition.pResource = Resource;
        Barrier.Transition.StateBefore = State;
        Barrier.Transition.StateAfter = After;
        Barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        CL->ResourceBarrier(1, &Barrier);
        State = After;
    }

    void FReSTIRDI::Record(ID3D12GraphicsCommandList* CL, FTextureSRVHeap& SRVHeap,
                            FGpuProfiler* Profiler) {
        if (!Ready) return;
        const u32 P = FrameParity;
        const u32 Prev = 1u - P;
        Transition(CL, ResW[Prev].Get(), ResWState[Prev], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(CL, ResB[Prev].Get(), ResBState[Prev], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(CL, ResW[P].Get(), ResWState[P], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(CL, ResB[P].Get(), ResBState[P], D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(CL, Output.Get(), OutputState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(CL, RawDiffuse.Get(), RawDiffuseState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(CL, RawSpecular.Get(), RawSpecularState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(CL, BrdfRatio.Get(), BrdfRatioState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        Transition(CL, ShadowMotion.Get(), ShadowMotionState,
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        if (Profiler) Profiler->Begin(CL, "Amostragem + temporal");
        InitialTemporalPSO.Bind(CL);
        CL->SetComputeRootConstantBufferView(0, CBAddr());
        CL->SetComputeRootDescriptorTable(1, SRVHeap.GpuHandle(InitialTable[P][FrameSlot]));
        CL->SetComputeRootDescriptorTable(2, SRVHeap.GpuHandle(InitialUAVTable[P]));
        CL->Dispatch((Width + 7) / 8, (Height + 7) / 8, 1);
        if (Profiler) Profiler->End(CL);

        D3D12_RESOURCE_BARRIER Uav[2]{};
        for (u32 i = 0; i < 2; ++i) Uav[i].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        Uav[0].UAV.pResource = ResW[P].Get();
        Uav[1].UAV.pResource = ResB[P].Get();
        CL->ResourceBarrier(2, Uav);
        Transition(CL, ResW[P].Get(), ResWState[P], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(CL, ResB[P].Get(), ResBState[P], D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        if (Profiler) Profiler->Begin(CL, "Espacial + visibilidade");
        SpatialDerivedPSO.Bind(CL);
        CL->SetComputeRootConstantBufferView(0, CBAddr());
        CL->SetComputeRootDescriptorTable(1, SRVHeap.GpuHandle(SpatialTable[P][FrameSlot]));
        CL->SetComputeRootDescriptorTable(2, SRVHeap.GpuHandle(SpatialUAVTable));
        CL->Dispatch((Width + 7) / 8, (Height + 7) / 8, 1);
        if (Profiler) Profiler->End(CL);

        Transition(CL, Output.Get(), OutputState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Transition(CL, RawDiffuse.Get(), RawDiffuseState,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(CL, RawSpecular.Get(), RawSpecularState,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(CL, BrdfRatio.Get(), BrdfRatioState,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        Transition(CL, ShadowMotion.Get(), ShadowMotionState,
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        // O reservoir que acabou de ser escrito indexa a lista DESTE frame: e contra ela que o
        // proximo mapa tem de sair. Aqui, e nao no SetFrameLightIds, para um frame sem Record
        // nao trocar a referencia de um historico que ele nao reescreveu.
        HistoryLightIds = PendingLightIds;
        NeedsClear = false;
        FrameParity = Prev;
    }

    bool FReSTIRDI::RecordPixelDebugCopy(ID3D12GraphicsCommandList* CL,
                                          ID3D12Resource* Destination,
                                          u32 X, u32 Y, u64 OutputOffset,
                                          u64 WeightOffset, u64 ReservoirOffset) {
        if (!Ready || !CL || !Destination || Width == 0 || Height == 0) return false;

        X = std::min(X, Width - 1u);
        Y = std::min(Y, Height - 1u);
        // Record() escreve P e, ao terminar, deixa FrameParity apontando para o histórico
        // que será lido no próximo frame. Portanto o reservoir recém-produzido é 1-P.
        const u32 Current = 1u - FrameParity;
        const D3D12_RESOURCE_STATES OutputBefore = OutputState;
        const D3D12_RESOURCE_STATES WeightBefore = ResWState[Current];
        const D3D12_RESOURCE_STATES ReservoirBefore = ResBState[Current];
        Transition(CL, Output.Get(), OutputState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(CL, ResW[Current].Get(), ResWState[Current],
                   D3D12_RESOURCE_STATE_COPY_SOURCE);
        Transition(CL, ResB[Current].Get(), ResBState[Current],
                   D3D12_RESOURCE_STATE_COPY_SOURCE);

        auto CopyTexel = [&](ID3D12Resource* Resource, DXGI_FORMAT Format, u64 Offset) {
            D3D12_TEXTURE_COPY_LOCATION Src{};
            Src.pResource = Resource;
            Src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            Src.SubresourceIndex = 0;
            D3D12_TEXTURE_COPY_LOCATION Dst{};
            Dst.pResource = Destination;
            Dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            Dst.PlacedFootprint.Offset = Offset;
            Dst.PlacedFootprint.Footprint.Format = Format;
            Dst.PlacedFootprint.Footprint.Width = 1;
            Dst.PlacedFootprint.Footprint.Height = 1;
            Dst.PlacedFootprint.Footprint.Depth = 1;
            Dst.PlacedFootprint.Footprint.RowPitch = D3D12_TEXTURE_DATA_PITCH_ALIGNMENT;
            const D3D12_BOX Box{ X, Y, 0, X + 1u, Y + 1u, 1 };
            CL->CopyTextureRegion(&Dst, 0, 0, 0, &Src, &Box);
        };
        CopyTexel(Output.Get(), kOutputFormat, OutputOffset);
        CopyTexel(ResW[Current].Get(), kResWFormat, WeightOffset);
        CopyTexel(ResB[Current].Get(), kResBFormat, ReservoirOffset);

        Transition(CL, Output.Get(), OutputState, OutputBefore);
        Transition(CL, ResW[Current].Get(), ResWState[Current], WeightBefore);
        Transition(CL, ResB[Current].Get(), ResBState[Current], ReservoirBefore);
        return true;
    }

    void FReSTIRDI::RecordNrdPack(ID3D12GraphicsCommandList* CL, FTextureSRVHeap& SRVHeap) {
        if (!NrdReady) return;
        NrdPackPSO.Bind(CL);
        CL->SetComputeRootConstantBufferView(0, CBAddr());
        CL->SetComputeRootDescriptorTable(1, SRVHeap.GpuHandle(NrdPackSrvTable));
        CL->SetComputeRootDescriptorTable(2, SRVHeap.GpuHandle(NrdPackUavTable));
        CL->Dispatch((Width + 7) / 8, (Height + 7) / 8, 1);
    }

    void FReSTIRDI::RecordNrdComposite(ID3D12GraphicsCommandList* CL,
                                       FTextureSRVHeap& SRVHeap) {
        if (!NrdReady) return;
        Transition(CL, Output.Get(), OutputState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        NrdCompositePSO.Bind(CL);
        CL->SetComputeRootConstantBufferView(0, CBAddr());
        CL->SetComputeRootDescriptorTable(1, SRVHeap.GpuHandle(NrdCompositeSrvTable));
        CL->SetComputeRootDescriptorTable(2, SRVHeap.GpuHandle(OutUAV));
        CL->Dispatch((Width + 7) / 8, (Height + 7) / 8, 1);
        Transition(CL, Output.Get(), OutputState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    }

    FPassShaderStems FReSTIRDI::ShaderStems() const {
        static const char* const kStems[] = { "ReSTIRDIInitialTemporal.cs", "ReSTIRDISpatial.cs", "ReSTIRDINrdPack.cs", "ReSTIRDINrdComposite.cs" };
        return { kStems, static_cast<u32>(std::size(kStems)) };
    }

    void FReSTIRDI::OnRecreatePipelines(const FPassInitContext& _Ctx) {
        if (Ready) RecreatePSO(_Ctx.Device);
    }

}
