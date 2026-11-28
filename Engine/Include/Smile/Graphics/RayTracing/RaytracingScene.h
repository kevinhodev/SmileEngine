#pragma once

#include "Smile/Core/Types.h"
#include "Smile/Math/Math.h"
#include "Smile/Graphics/Backend/D3D12/GpuResources.h"
#include "Smile/Scene/GpuSceneHandle.h"
#include <d3d12.h>
#include <wrl/client.h>
#include <list>
#include <optional>
#include <span>
#include <vector>
#include <unordered_map>

namespace Smile {
    class FD3D12Device;
    class FCommandQueue;
    class FGpuProfiler;
    class FTextureSRVHeap;
    class FScene;
    class FGpuMesh;
    class FGpuMaterialTable;
    class FGpuMeshTable;
    struct FOpacityMicromapData;
    struct FRendererIdentityTestAccess;

    enum class EStreamedBlasBuild : u8 {
        Submitted, AlreadyTracked, Busy, Budget, InvalidGeometry, AllocationFailed
    };
    enum class EStreamedBlasState : u8 { Unknown, Building, Ready, Retiring };

    struct FStreamedBlasStats {
        u64 ResultBytes = 0; // Includes results waiting for TLAS replacement or readers.
        u64 ScratchBytes = 0;
    };

    class FRaytracingScene {
        friend struct FRendererIdentityTestAccess;
    public:
        // A tabela de materiais entra como PARAMETRO, e nao como membro: o RT e consumidor dela,
        // nao dono (decisao D12 do GPU-DRIVEN-PLAN). O que ele guarda do material passou a ser
        // um par {descritor da tabela, linha} por instancia.
        void Build(FD3D12Device& Device, FCommandQueue& Queue, FTextureSRVHeap& SRVHeap,
                   const FScene& Scene, const FGpuMaterialTable& Materials,
                   const FGpuMeshTable& Meshes, const Vec3& CameraPosition, u32 MinimumCapacity = 0,
                   bool CacheStreamingInstances = false);

        // Rebuild SO da TLAS (BLAS/pool intactos) na command list do FRAME — p/ transform de
        // renderable mudado no editor (gizmo). Rebuild em vez de update (recomendacao
        // NVIDIA/UE p/ TLAS); in-place: mesmo buffer/VA, o SRV segue valido. Retorna false
        // se nao ha TLAS ou se ha mais instancias que a capacidade do load (ai so o Build
        // completo resolve — NAO pode ser chamado mid-frame).
        static constexpr const char* kTlasBuildGpuScope = "TLAS build";
        bool RecordTlasRebuild(ID3D12GraphicsCommandList4* CL, FGpuProfiler& Profiler, const FScene& Scene,
                               const FGpuMaterialTable& Materials, const FGpuMeshTable& Meshes,
                               const Vec3& TlasOrigin, u32 FrameSlot, bool MaterialStateChanged);
        u32 LastTlasSceneRowsScanned() const { return LastTlasSceneRowsScanned_; }
        u32 LastTlasUploadRowsWritten() const { return LastTlasUploadRowsWritten_; }

        // Garante que exista BLAS para cada par {malha, micro-map} EXIGIDO agora, construindo o
        // que faltar. Micro-map nulo pede a variante opaca.
        //
        // Uma chamada so cobre as tres transicoes que uma edicao de material produz: micro-map
        // rebakeado (par novo), alpha test desligado (passa a exigir o BLAS opaco, que pode nunca
        // ter sido construido para aquela malha) e alpha test ligado (o inverso).
        //
        // O BLAS novo vai para um recurso PROPRIO, e nao para o BlasPool: o tamanho depende do
        // micro-map, entao ele nao cabe no offset do antigo. O espaco antigo fica orfao no pool
        // ate a proxima carga — memoria parada, medida em OrphanedBlasBytes(). Compactar o pool
        // moveria TODOS os BLAS de endereco e obrigaria a refazer a TLAS inteira, que e mais risco
        // do que o desperdicio justifica.
        //
        // ⚠️ CONTRATO: grava e submete numa command list propria, e espera a fila. O chamador ja
        // drenou (e edicao manual de material). Devolve quantos BLAS foram construidos.
        //
        // TRANSACIONAL: nada e publicado — nem endereco no BlasByMesh, nem recurso, nem contador —
        // antes de a fila sincronizar. Publicar dentro do laco deixava um endereco registrado cuja
        // command list nunca chegou a ser executada quando um par seguinte lancava, e o filtro do
        // proximo EnsureBlasFor considerava aquele par pronto: a TLAS passaria a apontar para
        // memoria de AS nunca construida. Ou tudo entra, ou nada entra e a excecao sobe.
        u32 EnsureBlasFor(FD3D12Device& Device, FCommandQueue& Queue,
                          const std::vector<std::pair<const FGpuMesh*,
                                                      const FOpacityMicromapData*>>& Required);

        // Um par {malha, micro-map} que ninguem mais usa. Some do mapa para o ponteiro do
        // micro-map morto nao virar chave pendurada, e o recurso vai para a lista de APOSENTADOS
        // — nao e solto aqui, ver ReclaimRetiredBlas.
        void ForgetBlas(const FGpuMesh* Mesh, const FOpacityMicromapData* Omm);

        // Solta os recursos aposentados pelo ForgetBlas e devolve quantos bytes voltaram.
        //
        // O tempo de vida nao termina no ForgetBlas: a TLAS do frame anterior ainda guarda o
        // endereco do BLAS antigo, e ela so deixa de guardar quando e REFEITA. O dreno do chamador
        // garante que nada esta em voo; o que falta e a garantia de que nada FUTURO referencia o
        // recurso, e essa e a TLAS ja reconstruida. Por isso quem chama tem de conferir que o
        // pedido de rebuild da TLAS foi consumido — caso contrario a reclamacao espera mais uma
        // rodada, que e o lado seguro de errar.
        u64 ReclaimRetiredBlas();

        // Takes a completed geometry upload on the render thread before recording
        // the frame. Builds one opaque BLAS at a time on the direct queue. A mesh
        // can enter the scene after StreamedOpaqueBlasState reports Ready.
        EStreamedBlasBuild TryBuildStreamedOpaqueBlas(ID3D12Device5& Device, FCommandQueue& Queue,
                                                      const FGpuMesh& Mesh, u64 BudgetBytes);
        EStreamedBlasState StreamedOpaqueBlasState(const FGpuMesh& Mesh) const;
        FStreamedBlasStats StreamedBlasStats() const { return StreamedBlasStats_; }

        // Detach all instances before retiring. The caller keeps the mesh and
        // its descriptors alive until the state becomes Unknown, since the
        // previous TLAS and InstanceGeo can still reference them.
        bool RetireStreamedOpaqueBlas(const FGpuMesh& Mesh) noexcept;
        bool NeedsStreamedTlasReplacement() const { return !StreamedAwaitingTlas_.empty(); }
        void NotifyStreamedTlasSubmitted(const FGpuFenceSet& Submitted) noexcept;
        void CollectStreamedBlas(const FGpuFenceSet& Completed) noexcept;

        void Release(FTextureSRVHeap& SRVHeap);

        // Upload de instancias versionado por frame em voo (CPU escreve enquanto a GPU
        // ainda le o slice do frame anterior).
        static constexpr u32 kInstanceSlots = 2; // == FCommandQueue::kFramesInFlight (assert no .cpp)

        bool IsBuilt()        const { return Built; }
        u32  TlasSRVSlot()    const { return TlasSRVSlot_; }
        u32  InstanceCount()  const { return InstanceCount_; }
        u32  BlasCount()      const { return BlasCount_; }
        Vec3 DesiredTlasOrigin(const Vec3& CameraPosition) const;
        const Vec3& TlasOrigin() const { return TlasOrigin_; }
        bool IsTlasOriginCurrent(const Vec3& Origin) const {
            return TlasOrigin_.X == Origin.X && TlasOrigin_.Y == Origin.Y &&
                   TlasOrigin_.Z == Origin.Z;
        }

        // === Snapshot InstanceGeo =========================================================
        // Material + geometria por instancia, indexado pelo InstanceID da TLAS: o que TODO hit
        // de RT le para saber em que superficie bateu (VB/IB bindless, albedo, MR, emissivo,
        // alpha cutoff, two-sided). Consumido por DDGI, ReSTIR GI/DI, reflexoes, mesh lights,
        // temporal motion, BvhDebug e — a partir da serie SHaRC — pelo updater do radiance cache.
        //
        // Morava no FDDGI, e isso obrigava sete consumidores que nao tocam em sonda nenhuma a
        // esperar o VOLUME existir para receber um descritor valido. Aqui ele fica ao lado do que
        // ja descreve a mesma cena de RT: a TLAS enderecada pelo mesmo InstanceID e o conjunto
        // de malhas geometricas. Uma malha pode ter varios BLAS por causa dos OMM por material.
        u32  InstanceGeoSRV()      const { return InstanceGeoSRVSlot_; }
        u32  InstanceGeoCapacity() const { return InstanceGeoCount; }

        // O snapshot e posicional: uma remocao suja o sufixo desde a primeira linha movida.
        // Propriedades de material continuam na tabela canonica, sem tocar aqui.
        void MarkInstanceGeoDirty(u32 First = 0);
        bool HasDirtyInstanceGeo() const { return InstanceGeoDirty_ != 0xFFFFFFFFu; }
        // One completed page admission or retirement. First is its earliest
        // changed scene index. Intervening edits force descriptor recollection.
        void MarkPageInstancesDirty(const FScene& Scene, u32 First);
        // Teto de instancias que os rebuilds por frame conseguem endereçar: TLAS, scratch e
        // uploads foram dimensionados para ele no Build. Passar disso exige Build de novo —
        // quem cria objeto com a cena carregada precisa consultar (Renderer::OnSceneStructureChanged).
        u32  InstanceCapacity() const { return InstanceCapacity_; }

        // A TLAS descreve a GEOMETRIA: TRIANGLE_CULL_DISABLE sai apenas nas instancias que sao
        // mesmo two-sided (FMaterial::IsTwoSidedForRT). Nao ha mais chave global — quem decide se
        // culla e cada PASSE, pela ray flag, como no Lumen. Antes isto era um toggle, e ligar ou
        // desligar mexia em TODOS os passes de uma vez: eixo errado.

    private:
        D3D12_GPU_VIRTUAL_ADDRESS FindBlasAddress(const FGpuMesh* Mesh,
                                                   const FOpacityMicromapData* Omm) const;
        void AppendInstances(const FScene& Scene, u32 First, const Vec3& TlasOrigin,
                             std::vector<D3D12_RAYTRACING_INSTANCE_DESC>& Out,
                             bool TrackStreamed = false);
        void WriteInstanceUpload(u32 Slot, const Vec3& Origin,
                                 std::span<const D3D12_RAYTRACING_INSTANCE_DESC> WorldInstances);
        struct FTlasSceneVersions {
            explicit FTlasSceneVersions(const FScene& Scene);
            u64 Structure, Transforms, StaticCasters;
            bool operator==(const FTlasSceneVersions&) const = default;
        };
        void FillInstanceGeo(const FScene& Scene, const FGpuMaterialTable& Materials,
                             const FGpuMeshTable& Meshes, u8* Mapped, u32 First, u32 Count) const;
        void CopyInstanceGeo(ID3D12GraphicsCommandList* CL, u32 Slot, u32 First, u32 End) const;
        // Gravado junto da TLAS, apos BeginFrame liberar o staging do slot. A espera GPU-side
        // do DDGI no frame anterior protege o destino compartilhado contra leitores da compute.
        void RecordInstanceGeoUpload(ID3D12GraphicsCommandList* CL, u32 FrameSlot,
                                     const FScene& Scene, const FGpuMaterialTable& Materials,
                                     const FGpuMeshTable& Meshes);

        bool   Built          = false;
        u32    TlasSRVSlot_    = 0xFFFFFFFFu;
        u32    InstanceCount_  = 0;
        u32    BlasCount_      = 0;

        // OMM e propriedade do par mesh/material. A mesma FGpuMesh pode, portanto, possuir um
        // BLAS opaco e outros BLAS ligados a micro-maps diferentes.
        Microsoft::WRL::ComPtr<ID3D12Resource> BlasPool;
        std::unordered_map<const FGpuMesh*,
            std::unordered_map<const FOpacityMicromapData*, D3D12_GPU_VIRTUAL_ADDRESS>> BlasByMesh;
        // O OMM Array e uma acceleration structure referenciada pelo BLAS e precisa viver pelo
        // mesmo tempo. ArrayData/desc/index sao apenas inputs de build e nao ficam persistentes.
        std::vector<Microsoft::WRL::ComPtr<ID3D12Resource>> OmmArrays;
        Microsoft::WRL::ComPtr<ID3D12Resource>                         Tlas;

        // Infra persistente do rebuild de TLAS por frame: uploads de instancias + scratch
        // dimensionado no load p/ a capacidade maxima (todos os renderables).
        Microsoft::WRL::ComPtr<ID3D12Resource> InstanceUpload[kInstanceSlots];
        u8*                                    InstanceMapped[kInstanceSlots] = {};
        Microsoft::WRL::ComPtr<ID3D12Resource> TlasScratch;
        u32                                    InstanceCapacity_ = 0;
        // Origem do espaco descrito pelas matrizes da TLAS. O mundo autoral fica intacto; os
        // shaders convertem RayDesc para este espaco e somam a origem ao reconstruir hits.
        Vec3                                   TlasOrigin_{};
        // The opt-in streaming scene owns compact descriptors in world space.
        // Each existing upload slice separately tracks its valid prefix and origin.
        bool CacheStreamingInstances_ = false;
        std::vector<D3D12_RAYTRACING_INSTANCE_DESC> WorldInstances_;
        std::optional<FTlasSceneVersions> AccountedTlasVersions_;
        u32 DirtyTlasSceneFirst_ = 0xFFFFFFFFu;
        u32 InstanceUploadPrefix_[kInstanceSlots]{};
        Vec3 InstanceUploadOrigin_[kInstanceSlots]{};
        u32 LastTlasSceneRowsScanned_ = 0;
        u32 LastTlasUploadRowsWritten_ = 0;

        Microsoft::WRL::ComPtr<ID3D12Resource> InstanceGeoBuf;
        GpuResources::FUploadBuffer            InstanceGeoStaging;
        u32                                    InstanceGeoCount    = 0; // capacidade
        u32                                    InstanceGeoRows_    = 0; // ultima imagem gravada
        u32                                    InstanceGeoDirty_   = 0xFFFFFFFFu;
        u32                                    InstanceGeoSRVSlot_ = 0xFFFFFFFFu;
        // Um BLAS reconstruido fora do pool pelo EnsureBlasFor, com tudo o que precisa viver junto
        // dele: o BlasByMesh guarda GPUVA, que nao segura nada, e o OMM Array e uma acceleration
        // structure referenciada pelo BLAS, com exatamente o mesmo tempo de vida.
        //
        // Guardado POR PAR, e nao num vetor plano, para o ForgetBlas conseguir achar o recurso do
        // par que morreu. Com o vetor plano nao havia caminho de volta do par para o recurso, e
        // toda edicao acrescentava um BLAS e um OMM Array que so sumiam no proximo load.
        struct FRebuiltBlas {
            const FGpuMesh*                        Mesh = nullptr;
            const FOpacityMicromapData*            Omm  = nullptr;
            Microsoft::WRL::ComPtr<ID3D12Resource> Blas;
            Microsoft::WRL::ComPtr<ID3D12Resource> OmmArray; // nulo no par opaco
            u64                                    Bytes = 0; // BLAS + OMM Array
        };
        struct FStreamedBlas {
            const FGpuMesh* Mesh = nullptr;
            Microsoft::WRL::ComPtr<ID3D12Resource> Result;
            Microsoft::WRL::ComPtr<ID3D12Resource> Scratch;
            Microsoft::WRL::ComPtr<ID3D12Resource> BuildVertices, BuildIndices;
            FGpuFenceSet Readers{};
            D3D12_GPU_VIRTUAL_ADDRESS Address = 0;
            u64 ResultBytes = 0;
            // Conservative lower bound for any cached reference to this BLAS.
            u32 FirstCachedSceneIndex = 0xFFFFFFFFu;
            EStreamedBlasState State = EStreamedBlasState::Building;
        };
        std::list<FStreamedBlas> StreamedActive_;
        std::list<FStreamedBlas> StreamedAwaitingTlas_;
        std::list<FStreamedBlas> StreamedRetired_;
        std::unordered_map<const FGpuMesh*, std::list<FStreamedBlas>::iterator> StreamedByMesh_;
        Microsoft::WRL::ComPtr<ID3D12CommandAllocator> StreamedBuildAllocator_;
        Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList4> StreamedBuildList_;
        FStreamedBlas* StreamedBuildInFlight_ = nullptr;
        u64 StreamedBuildFence_ = 0;
        FStreamedBlasStats StreamedBlasStats_{};

        std::vector<FRebuiltBlas> RebuiltBlas;
        // Pares que sairam do BlasByMesh e cujo recurso ainda nao pode ser solto. Ver
        // ReclaimRetiredBlas: eles continuam custando VRAM ate la, e por isso entram na conta.
        std::vector<FRebuiltBlas> RetiredBlas_;
        u64 RebuiltBlasBytes_ = 0;
        u64 RetiredBlasBytes_ = 0;

        // Os SRVs bindless de geometria por malha unica ([VB][IB][RTTri]) e a enumeracao das
        // malhas unicas saíram daqui na Fase 2 e vivem na FGpuMeshTable. Ver a nota no Build.
    public:
        // VRAM que os rebakes acrescentaram: os BLAS construidos FORA do pool E os OMM Arrays que
        // eles referenciam. Os dois, porque os dois sao acceleration structures alocadas por
        // rebake — contar so o BLAS subestimava justamente a metade que cresce com folhagem, que e
        // onde micro-map existe.
        //
        // Soma o que ja saiu do BlasByMesh mas ainda nao foi reclamado: aposentado nao e liberado,
        // e enquanto o recurso existe ele ocupa VRAM. Esta e a grandeza que cresce, e nao o espaco
        // que sobra orfao dentro do pool — o pool ja estava alocado no tamanho dele, entao tornar
        // um pedaco inalcancavel nao custa um byte a mais. Publicado porque o modo de falha e
        // crescimento silencioso.
        u64 RebuiltBlasBytes() const { return RebuiltBlasBytes_ + RetiredBlasBytes_; }
        u32 RebuiltBlasCount() const {
            return static_cast<u32>(RebuiltBlas.size() + RetiredBlas_.size());
        }
    };
}
