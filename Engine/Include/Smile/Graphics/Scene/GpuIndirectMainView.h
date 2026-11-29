#pragma once

// O main view INDIRETO (Fase 5 do GPU-DRIVEN-PLAN): o dono dos buffers da cadeia, e quem a grava.
//
//     candidatos -> expand -> classify -> scatter -> finalizacao -> ExecuteIndirect dos passes
//
// Os quatro shaders, os contratos de regiao, versao, reset e contabilidade e a gravacao dos
// `ExecuteIndirect` ja existem (GpuSceneCandidates.h, GpuClassify.h, GpuIndirectRecord.h). Aqui eles
// ganham um dono de producao: UM conjunto de buffers DEFAULT, staging, cbuffers, tabelas de descritores e
// readbacks por frame slot, e a gravacao da cadeia inteira na lista da fila direta.
//
// Os dois ramos do z-prepass e o G-buffer consomem a saida. Na Fase 7 o renderer escolhe as tres
// classes raster; Blend e linhas de malha bloqueadas continuam no fallback CPU. Os dois bracos
// usam `GpuIndirectEligible` com a mesma mascara sobre a mesma imagem publicada das tabelas.
//
// ==============================================================================================
// DUAS FASES, como a publicacao das tabelas
// ==============================================================================================
//
// `Prepare` roda ANTES do BeginFrame, depois de `GpuScenePreparePublication` aceitar o frame: tudo o
// que aloca ou pode lancar — a lista de candidatos, os diffs do upload, as views dos pools e a reserva do
// layout. `Record` roda DEPOIS de `GpuSceneRecordPublication`, com a lista aberta, e nao aloca nem lanca:
// reconta o layout sobre as linhas que acabaram de ser publicadas, confere TODAS as portas e so entao
// grava. Uma excecao ali deixaria a lista aberta com parte da cadeia gravada — e com o shadow de algum
// upload a frente de uma copia que a GPU nunca executa.
//
// RECUSA NAO E FALHA DE FRAME. Qualquer porta reprovada — em qualquer das duas fases — tira o frame
// inteiro do caminho indireto ANTES de qualquer comando da cadeia ser gravado, e o frame segue pelo
// caminho classico (decisao D9). Nada e desfeito, porque nada foi gravado: os uploads recusados ficam
// pendentes para o frame seguinte. Nenhuma recusa depende do que a GPU escreveu (regra 7).
//
// ==============================================================================================
// ESTADOS DE REPOUSO, e nao estado rastreado entre frames
// ==============================================================================================
//
// Cada recurso tem UM estado entre duas cadeias, e toda cadeia gravada parte dele e termina nele. Com
// isso a reutilizacao entre frames nao depende de um rastreador acertar o que a lista anterior deixou:
// o `StateBefore` da primeira barreira e sempre o repouso, e os recursos nascem nele. Uma cadeia recusada
// nao grava barreira nenhuma, e o repouso continua valendo.
//
// Os `ExecuteIndirect` dos passes leem `IndirectArgs` e `DrawCounts` no repouso deles, sem barreira.
//
// ⚠️ Nenhum repouso e UAV. O D3D12 cria buffer efetivamente em COMMON e ignora o InitialState (a camada de
// debug avisa), e de COMMON um buffer so promove implicitamente para estados de LEITURA e de copia. Os tres
// repousos daqui — leitura em compute, origem de copia, argumento indireto — sao alcancaveis assim; um
// repouso em UAV faria a primeira barreira de todo recurso partir de um estado que ele nunca teve.
//
// ==============================================================================================
// POR FRAME SLOT, e por que
// ==============================================================================================
//
//   - staging dos quatro buffers que sobem (candidatos, ranges, prefixos, regioes): a CPU escreve o slice
//     deste frame enquanto a GPU ainda pode estar copiando o do anterior;
//   - cbuffers: o frame anterior, ainda em voo, le os seus;
//   - tabelas de descritores: reescrever um descritor que uma lista ja gravada referencia e comportamento
//     indefinido. As views dos buffers da cadeia sao escritas no Setup; as das tabelas canonicas e dos
//     buffers que sobem sao COPIADAS a cada gravacao, porque o `FGpuTableStorage::Create` reescreve o slot
//     de origem quando o recurso muda;
//   - readbacks dos contadores e do status: TELEMETRIA, lida no uso seguinte do mesmo slot, depois da
//     espera do BeginFrame. Nunca decide draw.
//
// Os buffers DEFAULT sao um conjunto so: a fila direta executa as listas na ordem gravada, entao a cadeia
// do frame seguinte so escreve depois de os draws do anterior lerem.
//
// Fase 7: um segundo owner usa RecordView para as oito metades do CSM. DEFAULT continua unico por
// owner, consumido antes de gravar a proxima view; CBs, descritores e readbacks sao por view/frame slot.
// Nao misturar RecordView com o par depth/late de Record na mesma preparacao. CollectFrame so pode
// ler o slot cuja fence o BeginFrame acabou de esperar, inclusive quando o cache nao despacha nada.

#include "Smile/Core/Types.h"
#include "Smile/Graphics/Backend/D3D12/ComputePipeline.h"
#include "Smile/Graphics/Backend/D3D12/GpuResources.h"
#include "Smile/Graphics/Scene/GpuClassify.h"
#include "Smile/Graphics/Scene/GpuIndirectLayoutState.h"
#include "Smile/Graphics/Scene/GpuIndirectRecord.h"
#include "Smile/Graphics/Scene/GpuSceneCandidates.h"
#include "Smile/Scene/SpatialCells.h"
#include "Smile/Graphics/Scene/GpuSceneTables.h"
#include "Smile/Graphics/Scene/GpuSunPassMask.h"
#include "Smile/Graphics/Scene/GpuLocalPassMask.h"

#include <array>
#include <span>
#include <vector>
#include <d3d12.h>
#include <wrl/client.h>

namespace Smile {
    class FScene;
    class FTextureSRVHeap;
    class FGpuIndirectMainView;

    enum class ETemporalDepthPhase : u32 { None, Defer, Recover, GBuffer };

    struct FGpuMainViewCull {
        Mat44 ViewProjection = Mat44::Identity();
        bool Frustum = false;
        bool Occlusion = false;
        u32 Width = 1, Height = 1, Mips = 0;
        u32 HzbSrv = 0xFFFFFFFFu;
        // Shadow mode uses world-space planes, without inferring a near plane from the matrix.
        std::array<Vec4, 6> Planes{};
        u32 PlaneCount = 0;
        u32 Mobility = 0; // 0 all, 1 static, 2 dynamic
        u32 ForcedDynamicSlot = 0xFFFFFFFFu;
        f32 MinCasterExtent = 0.0f;
        bool SphereEnabled = false;
        Vec4 LightSphere{}; // xyz center, w radius; local shadows retain the perspective near plane
        // Local point faces sharing this key reuse one GPU sphere-compacted list. The owner
        // caches only the consecutive group, within this Prepare; face planes remain independent.
        u32 SharedSphereGroup = 0xFFFFFFFFu;
        // One-view lights can apply all planes before compaction. No other view may reuse
        // that filtered source; the compact face step only copies its surviving slots.
        bool CompactSingleView = false;
        // CSM views share one pristine expansion per Prepare, then filter/compact their
        // own five planes, mobility and size. No near plane, including cached static views.
        bool CompactSunView = false;
        // Optional pristine source recorded earlier on this direct command list. Import is
        // a GPU copy into this owner's scratch, never a borrowed descriptor or CPU readback.
        // An absent/incompatible source keeps the independent expansion reference path.
        const FGpuIndirectMainView* ShadowSource = nullptr;
        // Complete immutable plan for all active CSM half-views in this Prepare. Null keeps
        // the independent per-view cull as a reference path.
        const FGpuSunPassMaskPlan* SunPassMasks = nullptr;
        // Optional six-face plan for a point light; null retains independent face culling.
        const FGpuLocalPassMaskPlan* LocalPassMasks = nullptr;
        ETemporalDepthPhase TemporalDepth = ETemporalDepthPhase::None;
        Mat44 PreviousHzbViewProjection = Mat44::Identity();
    };

    // Um passe que vai gravar `ExecuteIndirect` com a saida da cadeia: a command signature dele, criada
    // contra a root signature do passe, e a classe de pipeline que ele desenha. A porta da GRAVACAO dos
    // draws (`GpuIndirectRecordPreflight`) roda para cada um ANTES da cadeia: recusada no passe, a cadeia
    // nao roda, porque um dispatch ja gravado nao se desfaz.
    struct FGpuIndirectPassSignature {
        ID3D12CommandSignature* Signature     = nullptr;
        u32                     PipelineClass = GpuPipelineClassOpaqueOneSided;
    };

    // Por que a cadeia do frame NAO roda. Toda recusa manda o frame inteiro para o caminho classico.
    enum EGpuMainView : u32 {
        GpuMainViewOk = 0,
        // Sem Setup completo, ou liberado.
        GpuMainViewNotBuilt = 1,
        // `Prepare` sem command list: a cadeia sempre grava.
        GpuMainViewNoCommandList = 2,
        // `Record` sem uma preparacao valida para ESTA lista e para estes pools.
        GpuMainViewNotPrepared = 3,
        // A lista de candidatos nao coube na capacidade (`FGpuSceneCandidates::IsUsable`). Nunca ha lista
        // parcial: geometria sumindo e o que a regra 6 proibe.
        GpuMainViewCandidatesOverflow = 4,
        // Mais ranges que a capacidade do owner.
        GpuMainViewTooManyRanges = 5,
        // Mais saidas da expansao que linhas de `ExpandedSlots`.
        GpuMainViewTooManyOutputs = 6,
        // Mais saidas do que um dispatch de uma dimensao alcanca (`kMaxOutputs`).
        GpuMainViewDispatchTooLarge = 7,
        // Um pool nao virou view (`GpuPoolViewsFor`); o detalhe e o `EGpuPoolViews`.
        GpuMainViewBadPoolViews = 8,
        // O staging recusou a copia (linha alem da capacidade).
        GpuMainViewUploadRefused = 9,
        // A recontagem do layout recusou; o detalhe e o `EGpuLayoutRefresh`.
        GpuMainViewLayoutRefused = 10,
        // O layout tem mais lotes do que os buffers por lote (pools cresceram sem Setup).
        GpuMainViewSmallBatchBuffers = 11,
        // `GpuRegionPreflight` recusou com a capacidade ALOCADA de `IndirectArgs`; o detalhe e o
        // `EGpuRegionPreflight`. E aqui que `TotalCommands <= capacidade` e garantido antes do dispatch.
        GpuMainViewRegionsRefused = 12,
        // `GpuClassifyPreflightFor` recusou; o detalhe e o `EGpuClassifyPreflight`.
        GpuMainViewClassifyRefused = 13,
        // A porta da gravacao dos draws recusou para algum passe; o detalhe e o `EGpuIndirectRecord`.
        GpuMainViewRecordRefused = 14,
        GpuMainViewMissingClassConsumer = 15,
        GpuMainViewReasonCount = 16,
    };

    const char* GpuMainViewReason(u32 Reason);
    inline const char* GpuMainViewReasonKey(u32 Reason) {
        constexpr const char* Keys[]{"ok", "notBuilt", "noCommandList", "notPrepared", "candidatesOverflow",
            "tooManyRanges", "tooManyOutputs", "dispatchTooLarge", "badPoolViews", "uploadRefused",
            "layoutRefused", "smallBatchBuffers", "regionsRefused", "classifyRefused", "recordRefused", "missingClassConsumer"};
        static_assert(std::size(Keys) == GpuMainViewReasonCount);
        return Reason < GpuMainViewReasonCount ? Keys[Reason] : "unknown";
    }

    // Contadores da GPU de UMA cadeia executada, lidos de volta no uso seguinte do mesmo slot. So
    // telemetria.
    struct FGpuMainViewGpuCounters {
        bool Valid  = false; // houve cadeia gravada no uso anterior do slot
        u32  Status = 0;     // 1 = frame fechou; 0 = a finalizacao zerou o `DrawCounts`
        u32  Reason = 0;     // bits `EGpuFinalizeReason`
        std::array<u32, GpuExpandCounterCount>   Expand{};
        std::array<u32, GpuClassifyOutcomeCount> Classify{};
        std::array<u32, GpuScatterCounterCount>  Scatter{};
    };

    // Telemetria CPU. Os maximos existem porque a instantanea esconde o pico entre dois frames olhados
    // (regra 5 do plano).
    struct FGpuMainViewStats {
        u64 ChainsRecorded = 0;
        u64 SphereCompactions = 0;
        u64 SharedSphereViews = 0;
        u64 SunSourceExpansions = 0;
        u64 SunViewsCompacted = 0;
        u64 SunMaskBuilds = 0;
        u64 LocalMaskBuilds = 0;
        u64 LocalSourceExpansions = 0;
        u64 ShadowSourceImports = 0;
        std::array<u64, GpuMainViewReasonCount> Refusals{}; // por motivo; o indice Ok nao e usado
        u32 LastReason        = GpuMainViewNotBuilt;
        u32 LastDetail        = 0;
        u32 Outputs           = 0; // saidas da expansao na ultima cadeia gravada
        u32 OutputsHighWater  = 0;
        u32 Commands          = 0; // `TotalCommands` do layout da ultima cadeia gravada
        u32 CommandsHighWater = 0;
        u32 CandidateRowsCompared = 0;
        u32 CandidateRowsUploaded = 0; // candidate rows copied across the prepared frame's chains
        u64 RegionUploads         = 0; // tabelas de regiao copiadas (uma por versao de layout nova)
        bool SpatialActive = false;
        u32 SpatialRanges = 0;
        u32 SpatialNodesVisited = 0;
        u32 SpatialRefits = 0;
        u32 SpatialMembershipEdits = 0;
        u32 SpatialResidentsAdded = 0;
        u32 SpatialResidentsRemoved = 0;
        u64 SpatialBuilds = 0;
    };

    class FGpuIndirectMainView {
    public:
        enum class EResources { MainView, Sun, Local };
        static constexpr u32 kMaxPasses = 64;
        FGpuIndirectMainView() { DescriptorBase_.fill(0xFFFFFFFFu); }
        static constexpr u32 kFrameSlots = FGpuTableStorage::kFrameSlots;
        static_assert(kFrameSlots == 2, "DescriptorBase_ e inicializado para dois frame slots");
        static constexpr u32 kSpatialCellSize = 64;
        // `[numthreads(64, 1, 1)]` dos tres shaders por candidato.
        static constexpr u32 kThreadGroupSize = 64;
        static constexpr u32 kMaxOutputs =
            kThreadGroupSize * D3D12_CS_DISPATCH_MAX_THREAD_GROUPS_PER_DIMENSION;

        static constexpr D3D12_RESOURCE_STATES kArgsRestState       = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        static constexpr D3D12_RESOURCE_STATES kDrawCountsRestState = D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT;
        static constexpr D3D12_RESOURCE_STATES kExpandedRestState   = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        // `BatchCounts` e `BatchCursors`.
        static constexpr D3D12_RESOURCE_STATES kBatchRestState      = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        // Os tres buffers de contadores e o `Status`: terminam a cadeia copiados para o readback.
        static constexpr D3D12_RESOURCE_STATES kCountersRestState   = D3D12_RESOURCE_STATE_COPY_SOURCE;

        // Root signatures e PSOs da cadeia, incluindo o culling opcional. Lanca se faltar shader.
        void Initialize(ID3D12Device* Device, u32 PassCapacity = 2, EResources Resources = EResources::MainView,
                        u32 PipelineClasses = kGpuIndirectOpaqueClasses);
        u32 PipelineClasses() const { return PipelineClasses_; }

        // Os buffers da cadeia para uma cena de ate `SlotCapacity` slots de instancia e `PoolCount` pools.
        // A capacidade vem da TABELA de instancias — candidatos, saidas da expansao e comandos sao todos
        // limitados por ela —, e a troca de classe redistribui as regioes dentro dela.
        //
        // Mesmo contrato de dreno e mesma forma fail-closed dos Setup das tabelas: substitui recursos que a
        // fila pode estar lendo, e lancou, sai LIBERADO.
        void Setup(ID3D12Device* Device, FTextureSRVHeap& SRVHeap, u32 SlotCapacity, u32 PoolCount);
        void Release(FTextureSRVHeap& SRVHeap) noexcept;
        // Before BeginFrame, on first use. No temporal scratch is reserved on the default path.
        bool EnsureTemporalDepth(FTextureSRVHeap& SRVHeap) noexcept;

        // FASE 1, antes do BeginFrame e depois de a publicacao das tabelas ser aceita. Devolve o motivo;
        // recusada, `Record` recusa tambem.
        // FrameTicket identifies the direct-queue frame across owners, not the rotating fence
        // slot. Leaving it unspecified disables cross-owner imports, never independent work.
        u32 Prepare(const FScene& Scene, const FGpuMeshTable& Meshes,
                    ID3D12GraphicsCommandList* CommandList, u64 FrameTicket = ~0ull,
                    const FGpuSceneInstanceTable* SpatialInstances = nullptr,
                    const FGpuMainViewCull* SpatialCull = nullptr);

        // FASE 2, depois de `GpuSceneRecordPublication`, com a MESMA lista. Nao aloca nem lanca. Grava a
        // cadeia inteira ou nada. `Passes` sao os consumidores dos draws deste frame (pode ser vazio).
        u32 Record(ID3D12GraphicsCommandList* CommandList, u32 FrameSlot, FTextureSRVHeap& SRVHeap,
                   const FGpuMaterialTable& Materials, const FGpuMeshTable& Meshes,
                   const FGpuSceneInstanceTable& Instances,
                   std::span<const FGpuIndirectPassSignature> Passes,
                   const FGpuMainViewCull* Cull = nullptr, bool Late = false) noexcept;

        // Independent views share DEFAULT args/counts in direct-queue order. Each view can be
        // recorded once per Prepare, and has its own CB/descriptors/readback in each frame slot.
        // Do not mix this API with the depth/late Record pair in the same preparation.
        u32 RecordView(ID3D12GraphicsCommandList* CommandList, u32 FrameSlot, u32 ViewIndex,
                       FTextureSRVHeap& SRVHeap, const FGpuMaterialTable& Materials,
                       const FGpuMeshTable& Meshes, const FGpuSceneInstanceTable& Instances,
                       std::span<const FGpuIndirectPassSignature> Passes,
                       const FGpuMainViewCull& Cull) noexcept;
        void CollectFrame(u32 FrameSlot) noexcept;
        const FGpuMainViewGpuCounters& ViewCounters(u32 View) const { return ViewCounters_[View]; }

        // Late=true pode ser usado uma vez depois do depth Record aceito, na mesma lista/slot,
        // sem Prepare extra. Recursos DEFAULT sao reutilizados apos os draws de depth; CBs,
        // descritores e readbacks tem bancos separados para depth e late em cada frame slot.

        bool IsBuilt() const { return Built_; }
        u32  SlotCapacity() const { return SlotCapacity_; }
        u32  BatchCapacity() const { return BatchCapacity_; }

        // O layout e as views da ULTIMA gravacao aceita: os mesmos que os `ExecuteIndirect` dos passes
        // tem de usar.
        const FGpuIndirectLayout&      Layout() const { return LayoutState_.Layout(); }
        u32                            LastLayoutReason() const { return LayoutState_.LastReason(); }
        u64                            LayoutRebuildAttempts() const { return LayoutState_.RebuildAttempts(); }
        std::span<const FGpuPoolViews> PoolViews() const { return PoolViews_; }
        const FGpuSceneCandidates&     Candidates() const { return Candidates_; }
        std::span<const FGpuCandidateId> SourceIds() const {
            return SpatialInstances_ ? Spatial_.InstanceIds() : Candidates_.InstanceIds();
        }
        std::span<const FInstanceRange> SourceRanges() const {
            return SpatialInstances_ ? std::span<const FInstanceRange>(SpatialRanges_) : Candidates_.Ranges();
        }

        // Os recursos, para os passes e para leitura de conferencia. Cada um no seu estado de repouso.
        ID3D12Resource* IndirectArgs() const { return IndirectArgs_.Get(); }
        ID3D12Resource* DrawCounts() const { return DrawCounts_.Get(); }
        ID3D12Resource* BatchCounts() const { return BatchCounts_.Get(); }
        ID3D12Resource* BatchCursors() const { return BatchCursors_.Get(); }
        ID3D12Resource* ExpandedSlots() const { return ExpandedSlots_.Get(); }
        ID3D12Resource* CandidateResource() const { return CandidateStorage_.Resource(); }
        ID3D12Resource* ExpandCounters() const { return ExpandCounters_.Get(); }
        ID3D12Resource* ClassifyCounters() const { return ClassifyCounters_.Get(); }
        ID3D12Resource* ScatterCounters() const { return ScatterCounters_.Get(); }
        ID3D12Resource* StatusBuffer() const { return Status_.Get(); }
        // Diagnostic readback only; pass masks never return to CPU draw routing.
        ID3D12Resource* SunPassMasksResource() const { return SunPassMasks_.Get(); }
        ID3D12Resource* LocalPassMasksResource() const { return LocalPassMasks_.Get(); }
        ID3D12Resource* ShadowExpandedSourceResource() const { return ShadowExpandedSource_.Get(); }

        const FGpuMainViewStats&       Stats() const { return Stats_; }
        void ReportConsumerRefusal(u32 Detail) noexcept {
            if (Detail != GpuIndirectRecordOk) Refuse(GpuMainViewRecordRefused, Detail);
        }
        const FGpuMainViewGpuCounters& LastGpuCounters() const { return LastGpuCounters_; }

        // Bytes de CONTEUDO por orcamento, como no FGpuTableFootprint: VRAM, staging do host, upload dos
        // cbuffers e dos zeros do reset, e readback.
        u64 ResidentBytes() const;
        u64 StagingBytes() const;
        u64 UploadBytes() const;
        u64 ReadbackBytes() const;
        u32 DescriptorCount() const;

    private:
        bool PrepareSpatial(const FGpuSceneInstanceTable& Instances, const FGpuMainViewCull& Cull);
        u32 RecordImpl(ID3D12GraphicsCommandList*, u32, FTextureSRVHeap&,
                       const FGpuMaterialTable&, const FGpuMeshTable&,
                       const FGpuSceneInstanceTable&, std::span<const FGpuIndirectPassSignature>,
                       const FGpuMainViewCull*, bool Late, u32 ViewIndex) noexcept;
        u32  Refuse(u32 Reason, u32 Detail = 0) noexcept;
        bool CanImportShadowSource(const FGpuIndirectMainView& Source,
            const FGpuSceneInstanceTable& Instances, ID3D12GraphicsCommandList* List, u32 Slot) const noexcept;
        void CollectGpuCounters(u32 Slot) noexcept;

        Microsoft::WRL::ComPtr<ID3D12Device> Device_;
        FComputePipeline ExpandPipeline_;
        FComputePipeline CullPipeline_;
        FComputePipeline TemporalDepthPipeline_;
        FComputePipeline ClassifyPipeline_;
        FComputePipeline ScatterPipeline_;
        FComputePipeline FinalizePipeline_;
        FComputePipeline CompactPipeline_, PrepareCompactPipeline_;
        FComputePipeline SunMaskPipeline_, SunMaskCompactPipeline_;
        Microsoft::WRL::ComPtr<ID3D12CommandSignature> DispatchSignature_;
        bool Initialized_ = false;

        // Os quatro que SOBEM: DEFAULT + staging por frame slot + SRV, e o diff contra o shadow.
        FGpuTableStorage CandidateStorage_;
        FGpuTableStorage RangeStorage_;
        FGpuTableStorage BaseStorage_;
        FGpuTableStorage RegionStorage_;

        // Os que a GPU escreve.
        Microsoft::WRL::ComPtr<ID3D12Resource> ExpandedSlots_;
        Microsoft::WRL::ComPtr<ID3D12Resource> TemporalDepthPartition_;
        bool TemporalDepthAllocationFailed_ = false;
        Microsoft::WRL::ComPtr<ID3D12Resource> ExpandCounters_;
        Microsoft::WRL::ComPtr<ID3D12Resource> BatchCounts_;
        Microsoft::WRL::ComPtr<ID3D12Resource> ClassifyCounters_;
        Microsoft::WRL::ComPtr<ID3D12Resource> IndirectArgs_;
        Microsoft::WRL::ComPtr<ID3D12Resource> BatchCursors_;
        Microsoft::WRL::ComPtr<ID3D12Resource> ScatterCounters_;
        Microsoft::WRL::ComPtr<ID3D12Resource> DrawCounts_;
        Microsoft::WRL::ComPtr<ID3D12Resource> Status_;
        // Direct-queue scratch, reused sequentially between lights/faces. No per-face scene copy.
        Microsoft::WRL::ComPtr<ID3D12Resource> CompactSlots_, CompactCount_, BroadCounters_;
        Microsoft::WRL::ComPtr<ID3D12Resource> CompactConstants_, CompactDispatch_;
        // Raw slots and BroadCounters stay immutable across all compact views in a Prepare.
        // CompactSlots is narrower: it belongs only to the current light/sphere group.
        Microsoft::WRL::ComPtr<ID3D12Resource> ShadowExpandedSource_;
        Microsoft::WRL::ComPtr<ID3D12Resource> SunPassMasks_;
        GpuResources::FUploadBuffer SunMaskConstants_;
        FGpuSunPassMaskPlan SunMaskPlan_{};
        FComputePipeline LocalMaskPipeline_, ApplyLocalMaskPipeline_;
        Microsoft::WRL::ComPtr<ID3D12Resource> LocalPassMasks_;
        GpuResources::FUploadBuffer LocalMaskConstants_;
        FGpuLocalPassMaskPlan LocalMaskPlan_{};
        u64 LocalMaskLayoutVersion_ = 0, LocalMaskPublicationBytes_ = 0;
        bool LocalMasksReady_ = false;
        u64 SunMaskLayoutVersion_ = 0, SunMaskPublicationBytes_ = 0;
        bool SunMasksReady_ = false;
        bool ShadowSourceReady_ = false;
        u64 ShadowSourceLayoutVersion_ = 0, ShadowSourcePublicationBytes_ = 0;
        const FScene* PreparedScene_ = nullptr;
        u64 PreparedFrameTicket_ = ~0ull;
        const FGpuSceneInstanceTable* ShadowSourceInstances_ = nullptr;
        u32 ShadowSourceFrameSlot_ = 0;
        u32 SharedSphereGroup_ = 0xFFFFFFFFu;
        Vec4 SharedSphere_{};

        GpuResources::FUploadBuffer            Zeros_;
        GpuResources::FUploadBuffer            ConstantBuffers_; // 4 por frame slot
        Microsoft::WRL::ComPtr<ID3D12Resource> Readback_;
        const u8*                              ReadbackMapped_ = nullptr;
        std::array<bool, kFrameSlots * kMaxPasses> ReadbackPending_{};
        // A tabela de descritores de cada frame slot; invalida ate o Setup.
        std::array<u32, kFrameSlots * kMaxPasses> DescriptorBase_{};
        std::array<FGpuMainViewGpuCounters, kMaxPasses> ViewCounters_{};
        u32 PassCapacity_ = 2;
        EResources Resources_ = EResources::MainView;
        u32 PipelineClasses_ = kGpuIndirectOpaqueClasses;
        bool ViewsPrepared_ = false;
        u64 RecordedViews_ = 0;
        u32 ViewsFrameSlot_ = 0;

        FGpuSceneCandidates     Candidates_;
        FSpatialCells Spatial_;
        std::vector<FInstanceRange> SpatialRanges_;
        const FGpuSceneInstanceTable* SpatialInstances_ = nullptr;
        const FGpuSceneInstanceTable* SpatialIndexTable_ = nullptr;
        u64 SpatialBoundsVersion_ = 0;
        u64 SpatialRasterVersion_ = 0;
        std::vector<u32> SpatialDirtyIds_;
        FGpuMainViewCull SpatialCull_{};
        FSpatialQueryStats SpatialQuery_{};
        u32 SpatialRefits_ = 0;
        u32 SpatialMembershipEdits_ = 0;
        u32 SpatialResidentsAdded_ = 0;
        u32 SpatialResidentsRemoved_ = 0;
        FGpuIndirectLayoutState LayoutState_;
        std::vector<FGpuPoolViews> PoolViews_;

        std::vector<u32>             BaseRows_;
        std::vector<FGpuCandidateId> CandidateShadow_;
        std::vector<FInstanceRange>  RangeShadow_;
        std::vector<u32>             BaseShadow_;
        std::vector<u32>             CandidateChanged_;
        std::vector<u32>             RangeChanged_;
        std::vector<u32>             BaseChanged_;
        // [0, BatchCapacity): a tabela de regioes sobe inteira quando a versao do layout muda.
        std::vector<u32>             AllRegionRows_;

        FGpuMainViewStats       Stats_;
        FGpuMainViewGpuCounters LastGpuCounters_;

        u32  SlotCapacity_          = 0;
        u32  BatchCapacity_         = 0; // lotes enderecaveis: 0 sem pool
        u32  BatchRows_             = 0; // linhas dos buffers por lote: pelo menos uma
        u32  UploadedRegionsVersion_ = 0; // versao do layout cuja tabela o DEFAULT tem (0 = nenhuma)
        u32  PreparedOutputs_       = 0;
        u32  PreparedPools_         = 0;
        bool CandidateFullDiffPending_     = false;
        bool Built_                 = false;
        bool Prepared_              = false;
        ID3D12GraphicsCommandList* PreparedList_ = nullptr;
        ID3D12GraphicsCommandList* LateList_ = nullptr;
        u32 LateFrameSlot_ = 0;
        ETemporalDepthPhase NextTemporalDepth_ = ETemporalDepthPhase::None;
    };
}
