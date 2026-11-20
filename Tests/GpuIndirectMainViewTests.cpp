// A cadeia do main view INDIRETO gravada pela engine (Fase 5 do GPU-DRIVEN-PLAN), sobre tabelas, cena e
// fila de verdade, executada em WARP.
//
// Cada frame segue a ordem do RendererFrame: produtor e preparacao da publicacao das tabelas, `Prepare` da
// cadeia ANTES de abrir a lista; depois, gravacao da publicacao e `Record` da cadeia — contado, porque nao
// pode alocar. No fim da lista, o teste le de volta TUDO o que a cadeia escreveu: saidas da expansao,
// contagens e cursores por lote, argumentos, count buffer, os tres conjuntos de contadores e o status. A
// imagem esperada sai das referencias CPU do GpuClassify.h, calculadas no momento da gravacao sobre as
// linhas PUBLICADAS, a lista de candidatos e o layout que a propria cadeia usou.
//
// O que so este teste enxerga, em ordem de gravidade:
//
//  1. o RESET unico incluir os contadores do expand, e a finalizacao rodar SEMPRE: um frame vazio depois
//     de um cheio publica contagens e contadores zerados, e nao os do cheio;
//  2. staging, cbuffers e tabelas de descritores POR FRAME SLOT: dois frames gravados antes de qualquer um
//     executar, com layouts diferentes, conferem cada um a sua imagem;
//  3. a tabela de regioes subir quando a versao do layout muda, e so entao;
//  4. uma cadeia recusada nao gravar NADA: a leitura do fim da lista ve a saida da cadeia anterior, e o
//     upload recusado continua pendente para a seguinte;
//  5. `TotalCommands <= capacidade alocada` antes do dispatch, e as outras portas de capacidade, cada uma
//     pelo seu motivo;
//  6. a cadeia terminar cada recurso no estado de REPOUSO. Quem prova e a leitura do fim da lista: ela
//     parte do repouso de cada um, e a camada de debug reprova a barreira quando a cadeia nao terminou
//     nele. Sozinha, entre duas listas, a camada de debug NAO compara o estado de buffer — medido: sem a
//     barreira de volta dos argumentos e sem a leitura deles, nenhum erro aparece;
//  7. a telemetria da GPU ser a da cadeia anterior do mesmo slot;
//  8. um CANARIO produzido pela propria cena — um candidato que o expand recusa — invalidar o frame
//     inteiro, com a marca do expand, enquanto o masked da cena, que e politica, deixa o frame fechar.
//
// O que ele NAO enxerga: a tabela de descritores ser POR frame slot. Os dois frames em voo copiam os
// mesmos descritores, dos mesmos recursos, e reescrever um descritor com o mesmo conteudo nao muda o que a
// GPU le — medido: com a tabela do slot 0 para os dois, fica verde. O defeito so teria efeito com a origem
// trocada entre dois frames em voo, e trocar a origem exige Setup de tabela, que drena as filas.

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <malloc.h>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include "Smile/Graphics/Backend/D3D12/TextureSRVHeap.h"
#include "Smile/Graphics/Resources/GpuMesh.h"
#include "Smile/Graphics/Resources/Material.h"
#include "Smile/Graphics/Scene/GpuIndirectMainView.h"
#include "Smile/Graphics/Debug/VramTracker.h"
#include "Smile/Scene/Scene.h"

using namespace Smile;
namespace wrl = Microsoft::WRL;

// === Contagem de alocacoes =========================================================================
//
// O `Record` roda com a lista do frame aberta. "Nao aloca" so em comentario nao se sustenta: o executavel
// troca o operator new global e conta as alocacoes da thread durante a gravacao. O D3D12 aloca pelos
// proprios heaps, fora deste operator: o que se conta e o codigo da engine.
namespace {
    thread_local bool GContarAlocacoes = false;
    thread_local u64  GAlocacoes       = 0;

    void* Alocar(std::size_t _Bytes) {
        if (GContarAlocacoes) ++GAlocacoes;
        if (void* P = std::malloc(_Bytes != 0 ? _Bytes : 1)) return P;
        throw std::bad_alloc();
    }

    void* AlocarAlinhado(std::size_t _Bytes, std::align_val_t _Alinhamento) {
        if (GContarAlocacoes) ++GAlocacoes;
        if (void* P = _aligned_malloc(_Bytes != 0 ? _Bytes : 1,
                                      static_cast<std::size_t>(_Alinhamento)))
            return P;
        throw std::bad_alloc();
    }

    struct FContagemDeAlocacoes {
        FContagemDeAlocacoes() {
            GAlocacoes       = 0;
            GContarAlocacoes = true;
        }
        ~FContagemDeAlocacoes() { GContarAlocacoes = false; }
        u64 Total() {
            GContarAlocacoes = false;
            return GAlocacoes;
        }
    };
}

void* operator new(std::size_t _Bytes) { return Alocar(_Bytes); }
void* operator new[](std::size_t _Bytes) { return Alocar(_Bytes); }
void* operator new(std::size_t _Bytes, const std::nothrow_t&) noexcept {
    try { return Alocar(_Bytes); } catch (...) { return nullptr; }
}
void* operator new[](std::size_t _Bytes, const std::nothrow_t&) noexcept {
    try { return Alocar(_Bytes); } catch (...) { return nullptr; }
}
void operator delete(void* _P) noexcept { std::free(_P); }
void operator delete[](void* _P) noexcept { std::free(_P); }
void operator delete(void* _P, std::size_t) noexcept { std::free(_P); }
void operator delete[](void* _P, std::size_t) noexcept { std::free(_P); }
void operator delete(void* _P, const std::nothrow_t&) noexcept { std::free(_P); }
void operator delete[](void* _P, const std::nothrow_t&) noexcept { std::free(_P); }
void* operator new(std::size_t _Bytes, std::align_val_t _A) { return AlocarAlinhado(_Bytes, _A); }
void* operator new[](std::size_t _Bytes, std::align_val_t _A) { return AlocarAlinhado(_Bytes, _A); }
void operator delete(void* _P, std::align_val_t) noexcept { _aligned_free(_P); }
void operator delete[](void* _P, std::align_val_t) noexcept { _aligned_free(_P); }
void operator delete(void* _P, std::size_t, std::align_val_t) noexcept { _aligned_free(_P); }
void operator delete[](void* _P, std::size_t, std::align_val_t) noexcept { _aligned_free(_P); }

// E a gravacao nao LANCA, pela assinatura.
static_assert(noexcept(std::declval<FGpuIndirectMainView&>().Record(
                  nullptr, 0u, std::declval<FTextureSRVHeap&>(),
                  std::declval<const FGpuMaterialTable&>(), std::declval<const FGpuMeshTable&>(),
                  std::declval<const FGpuSceneInstanceTable&>(),
                  std::span<const FGpuIndirectPassSignature>{})),
              "gravar a cadeia e noexcept");

namespace {
    int Failures = 0;

    void Check(bool _Condition, std::string_view _Message) {
        if (!_Condition) {
            ++Failures;
            std::cerr << "  FAIL: " << _Message << "\n";
        }
    }

    void CheckEq(u32 _Got, u32 _Want, std::string_view _Message) {
        if (_Got != _Want) {
            ++Failures;
            std::cerr << "  FAIL: " << _Message << " (obtido " << _Got << ", esperado " << _Want
                      << ")\n";
        }
    }

    void CheckEq64(u64 _Got, u64 _Want, std::string_view _Message) {
        if (_Got != _Want) {
            ++Failures;
            std::cerr << "  FAIL: " << _Message << " (obtido " << _Got << ", esperado " << _Want
                      << ")\n";
        }
    }

    void Hr(HRESULT _H, const char* _Onde) {
        if (FAILED(_H)) {
            char Buf[32];
            std::snprintf(Buf, sizeof(Buf), " falhou (0x%08X)", static_cast<unsigned>(_H));
            throw std::runtime_error(std::string(_Onde) + Buf);
        }
    }

    bool MesmoComando(const FGpuIndirectDrawArgs& A, const FGpuIndirectDrawArgs& B) {
        return std::memcmp(&A, &B, sizeof(A)) == 0;
    }

    std::vector<FGpuIndirectDrawArgs> Ordenados(const FGpuIndirectDrawArgs* _Inicio, u32 _N) {
        std::vector<FGpuIndirectDrawArgs> V(_Inicio, _Inicio + _N);
        std::sort(V.begin(), V.end(), [](const FGpuIndirectDrawArgs& A, const FGpuIndirectDrawArgs& B) {
            return std::memcmp(&A, &B, sizeof(A)) < 0;
        });
        return V;
    }

    // A expansao como a GPU a faz: POSICIONAL, com a sentinela onde o candidato nao passou, e os quatro
    // contadores. A referencia `ExpandCandidateRanges` so devolve slots, sem validar generation.
    std::vector<u32> ExpandirComoAGpu(std::span<const FInstanceRange> _Ranges,
                                      std::span<const FGpuCandidateId> _Ids,
                                      std::span<const FGpuSceneInstanceMeta> _Meta,
                                      std::array<u32, GpuExpandCounterCount>& _Contadores) {
        std::vector<u32> Saida;
        _Contadores = {};
        for (const FInstanceRange& R : _Ranges) {
            for (u32 I = 0; I < R.CandidateCount; ++I) {
                const FGpuCandidateId& C = _Ids[R.FirstCandidate + I];
                if (C.Slot >= _Meta.size() || C.Generation == 0u ||
                    _Meta[C.Slot].Generation != C.Generation) {
                    ++_Contadores[GpuExpandCounterInvalidSlot];
                    Saida.push_back(kGpuExpandNoSlot);
                } else if ((_Meta[C.Slot].Flags & GpuSceneInstanceRaytracingOnly) != 0u) {
                    ++_Contadores[GpuExpandCounterRtOnly];
                    Saida.push_back(kGpuExpandNoSlot);
                } else {
                    ++_Contadores[GpuExpandCounterExpanded];
                    Saida.push_back(C.Slot);
                }
            }
        }
        return Saida;
    }

    // A imagem que a GPU tem de ter depois de uma cadeia: calculada na GRAVACAO, pelas referencias CPU,
    // sobre as mesmas entradas que a cadeia recebeu.
    struct FEsperado {
        bool Valido = false;
        u32  Status = 0;
        u32  Reason = 0;
        u32  Lotes  = 0;
        std::vector<u32>                        Slots;
        std::vector<u32>                        Contagens, Cursores, Draw;
        std::array<u32, GpuExpandCounterCount>  Expand{};
        std::vector<u32>                        Classify, Scatter;
        std::vector<FGpuIndirectRegion>         Regioes;
        std::vector<FGpuIndirectDrawArgs>       Args;
    };

    // Um recurso da cadeia copiado para leitura no fim da lista.
    struct FLeitura {
        wrl::ComPtr<ID3D12Resource> Buffer;
        std::vector<u8>             Bytes;
    };

    struct FLeituras {
        FLeitura Draw, Contagens, Cursores, Slots, Args, Expand, Classify, Scatter, Status, Masks, Source;
        std::vector<u32> ExpectedSource;
        u32 MaskOutputs=0, ActiveMasks=0;
        u64      Ultimo = 0; // o uso da lista em que foram gravadas
    };

    struct FResultado {
        u32 Publicacao = GpuScenePublicationOk;
        u32 Preparo    = GpuMainViewOk;
        u32 Gravacao   = GpuMainViewNotBuilt;
    };

    struct FRig {
        wrl::ComPtr<ID3D12Device>              Device;
        wrl::ComPtr<ID3D12InfoQueue>           Info;
        wrl::ComPtr<ID3D12CommandQueue>        Queue;
        wrl::ComPtr<ID3D12Fence>               Fence;
        u64                                    FenceValue = 0;
        wrl::ComPtr<ID3D12CommandAllocator>    Allocator[FGpuIndirectMainView::kFrameSlots];
        wrl::ComPtr<ID3D12GraphicsCommandList> List[FGpuIndirectMainView::kFrameSlots];
        u32                                    ProximoSlot = 0;

        FTextureSRVHeap Heap;
        FScene          Scene;

        wrl::ComPtr<ID3D12Resource> PoolA, PoolB;
        FGpuMesh  MalhaA, MalhaB;
        FMaterial Opaco, Mascarado, Troca;

        FGpuMeshTable          Meshes;
        FGpuMaterialTable      Materials;
        FGpuSceneInstanceTable Instances;
        FGpuIndirectMainView   View;

        // Um passe de desenho: a command signature de PRODUCAO contra uma root signature com o bloco de
        // constantes do main view. E o que a porta da gravacao dos draws confere antes da cadeia.
        wrl::ComPtr<ID3D12RootSignature>    DrawRoot;
        wrl::ComPtr<ID3D12CommandSignature> Signature;
        std::array<FGpuIndirectPassSignature, 1> Passe{};
        std::array<FGpuIndirectPassSignature, 3> PasseRaster{};
        std::array<FGpuIndirectPassSignature, 1> PasseSemSignature{};

        FEsperado Esperado[FGpuIndirectMainView::kFrameSlots];
        FLeituras Leituras[FGpuIndirectMainView::kFrameSlots];
        // A imagem da ultima cadeia GRAVADA, na ordem de gravacao: e o que a GPU tem depois de uma cadeia
        // recusada. Invalidada por um Setup da cadeia, que troca os recursos.
        FEsperado UltimaCadeia;
        // Houve cadeia gravada no uso anterior de cada slot: e a telemetria que a proxima gravacao coleta.
        bool      CadeiaNoSlot[FGpuIndirectMainView::kFrameSlots]{};
        FEsperado TelemetriaEsperada[FGpuIndirectMainView::kFrameSlots];
        u32       TelemetriasConferidas = 0;
        u32       GravacoesContadas     = 0;

        u64 IdOpaco[3]{}, IdTroca[2]{}, IdMascarado = 0, IdOpacoB = 0;
        const FGpuMainViewCull* Cull = nullptr;
        const FGpuMainViewCull* LateCull = nullptr;
        std::vector<std::pair<u32, u32>> Rejected;
        std::vector<u32> SphereRejected; // literal sphere-only rejections, independent of face planes
        wrl::ComPtr<ID3D12QueryHeap> SecondViewQuery;
        wrl::ComPtr<ID3D12Resource> SecondViewStatistics;
        bool QueryFirstView = false;
        wrl::ComPtr<ID3D12Resource> DepthDrawReadback;
        bool Independent = false;
        u32 FirstView = 0, SecondView = 7;
        FGpuIndirectMainView SourceView;
        bool PrepareSource = false, RecordSource = false, ExpectSourceImport = false;
        u64 FrameTicket = 0, SourceTicketOffset = 0;
        u32 SourceSlotOffset = 0;
        const FScene* SourceScene = nullptr;

        void Construir(u32 PassCapacity = 2, bool Local = false, u32 Classes = kGpuIndirectOpaqueClasses) {
            wrl::ComPtr<ID3D12Debug> Debug;
            if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&Debug)))) Debug->EnableDebugLayer();
            wrl::ComPtr<IDXGIFactory4> Factory;
            Hr(CreateDXGIFactory1(IID_PPV_ARGS(&Factory)), "CreateDXGIFactory1");
            wrl::ComPtr<IDXGIAdapter> Warp;
            Hr(Factory->EnumWarpAdapter(IID_PPV_ARGS(&Warp)), "EnumWarpAdapter");
            Hr(D3D12CreateDevice(Warp.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&Device)),
               "D3D12CreateDevice");
            Device.As(&Info);
            Check(Info != nullptr, "a camada de debug esta ativa");

            D3D12_COMMAND_QUEUE_DESC QD{};
            Hr(Device->CreateCommandQueue(&QD, IID_PPV_ARGS(&Queue)), "CreateCommandQueue");
            Hr(Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&Fence)), "CreateFence");
            for (u32 S = 0; S < FGpuIndirectMainView::kFrameSlots; ++S) {
                Hr(Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                  IID_PPV_ARGS(&Allocator[S])),
                   "CreateCommandAllocator");
                Hr(Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, Allocator[S].Get(),
                                             nullptr, IID_PPV_ARGS(&List[S])),
                   "CreateCommandList");
                Hr(List[S]->Close(), "Close inicial");
            }
            Heap.Initialize(Device.Get());

            // Dois pools, uma malha em cada: o par VB/IB e a identidade do pool.
            PoolA = FGpuMesh::CreatePoolBuffer(Device.Get(), 64 * 1024);
            PoolB = FGpuMesh::CreatePoolBuffer(Device.Get(), 64 * 1024);
            MalhaA.InitFromPool(PoolA, 0, 32 * 1024, 48 * 1024, 3, 3, 1);
            MalhaB.InitFromPool(PoolB, 0, 32 * 1024, 48 * 1024, 3, 3, 1);
            if (!MalhaA.IsValid() || !MalhaB.IsValid())
                throw std::runtime_error("as malhas do aparelho precisam ser validas");
            Mascarado.Constants.AlphaTest = 1u;

            for (u64& Id : IdOpaco) Id = Adicionar(&MalhaA, &Opaco);
            for (u64& Id : IdTroca) Id = Adicionar(&MalhaB, &Troca);
            IdMascarado = Adicionar(&MalhaA, &Mascarado);
            IdOpacoB    = Adicionar(&MalhaB, &Opaco);

            Meshes.SetupForScene(Device.Get(), Heap, Scene);
            FMaterial* Lista[3]{ &Opaco, &Mascarado, &Troca };
            Materials.SetupForMaterials(Device.Get(), Heap, Lista);
            Instances.SetupForScene(Device.Get(), Heap, Scene);
            if (!Instances.IsBuilt() || Meshes.GeometryPools().size() != 2u)
                throw std::runtime_error("as tabelas do aparelho nao foram construidas");

            D3D12_ROOT_PARAMETER P{};
            P.ParameterType            = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
            P.Constants.ShaderRegister = 4;
            P.Constants.Num32BitValues = GpuDrawConstants::kCount;
            P.ShaderVisibility         = D3D12_SHADER_VISIBILITY_ALL;
            D3D12_ROOT_SIGNATURE_DESC RD{};
            RD.NumParameters = 1;
            RD.pParameters   = &P;
            RD.Flags         = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
            wrl::ComPtr<ID3DBlob> Serial, Erro;
            Hr(D3D12SerializeRootSignature(&RD, D3D_ROOT_SIGNATURE_VERSION_1, &Serial, &Erro),
               "SerializeRootSignature (passe)");
            Hr(Device->CreateRootSignature(0, Serial->GetBufferPointer(), Serial->GetBufferSize(),
                                           IID_PPV_ARGS(&DrawRoot)),
               "CreateRootSignature (passe)");
            D3D12_INDIRECT_ARGUMENT_DESC Descs[3]{};
            const D3D12_COMMAND_SIGNATURE_DESC SigDesc = MakeIndirectDrawSignatureDesc(Descs, 0u);
            Hr(Device->CreateCommandSignature(&SigDesc, DrawRoot.Get(), IID_PPV_ARGS(&Signature)),
               "CreateCommandSignature (passe)");
            Passe[0]             = { Signature.Get(), GpuPipelineClassOpaqueOneSided };
            for (u32 C = 0; C < 3; ++C) PasseRaster[C] = {Signature.Get(), C};
            PasseSemSignature[0] = { nullptr, GpuPipelineClassOpaqueOneSided };

            SunResources = PassCapacity > 2;
            LocalResources = Local;
            View.Initialize(Device.Get(), PassCapacity, Local ? FGpuIndirectMainView::EResources::Local :
                SunResources ? FGpuIndirectMainView::EResources::Sun : FGpuIndirectMainView::EResources::MainView,
                Classes);
            Drenar("construcao");
        }

        u64 Adicionar(FGpuMesh* _Malha, FMaterial* _Material) {
            FRenderable R;
            R.Mesh         = _Malha;
            R.Material     = _Material;
            R.LocalAABBMin = { -1.0f, -1.0f, -1.0f };
            R.LocalAABBMax = { 1.0f, 1.0f, 1.0f };
            R.RefreshWorldBounds();
            return Scene.AddRenderable(R).Id;
        }

        FRenderable& R(u64 _Id) { return *Scene.FindRenderable(_Id); }
        u32 Indice(u64 _Id) const { return static_cast<u32>(Scene.IndexOfRenderable(_Id)); }

        void Mostrar(u64 _Id, bool _Visivel) {
            R(_Id).Visible = _Visivel;
            Scene.BumpStaticCastersVersion(Indice(_Id));
        }

        // Um Setup da cadeia troca os recursos: o que a GPU tinha antes nao vale mais como imagem.
        bool SunResources = false;
        bool LocalResources = false;
        void Montar(u32 _Slots, u32 _Pools) {
            View.Setup(Device.Get(), Heap, _Slots, _Pools);
            // Real tracker data, after Setup returned: a temporary concatenated c_str() is
            // already dangling here. Both owners must retain distinct, stable labels.
            const auto Labels = VramTracker::LabelBreakdown();
            for (const char* Suffix : {"Candidates", "Ranges", "RangeBases", "Regions", "ExpandedSlots",
                "ExpandCounters", "BatchCounts", "ClassifyCounters", "IndirectArgs", "BatchCursors",
                "ScatterCounters", "DrawCounts", "Status"}) {
                const std::string Expected = std::string(LocalResources ? "GpuLocal" :
                    SunResources ? "GpuSun" : "GpuMainView") + Suffix;
                Check(std::any_of(Labels.begin(), Labels.end(), [&](const auto& Entry) {
                    return Expected == Entry.Label;
                }), ("tracked resource label survives Setup: " + Expected).c_str());
            }
            if(SunResources && !LocalResources) Check(std::any_of(Labels.begin(),Labels.end(),[](const auto& Entry){
                return std::string_view(Entry.Label)=="GpuSunPassMasks";
            }),"shared sun mask label survives Setup in the real VRAM tracker");
            if (LocalResources) Check(std::any_of(Labels.begin(), Labels.end(), [](const auto& Entry) {
                return std::string_view(Entry.Label) == "GpuLocalPassMasks";
            }), "shared local mask label survives Setup in the real VRAM tracker");
            if (LocalResources) Check(std::any_of(Labels.begin(), Labels.end(), [](const auto& Entry) {
                return std::string_view(Entry.Label) == "GpuLocalExpandedSource";
            }), "pristine local source label survives Setup in the real VRAM tracker");
            UltimaCadeia = {};
            for (bool& B : CadeiaNoSlot) B = false;
        }

        void Drenar(const char* _Quando) {
            if (!Info) return;
            const UINT64 N = Info->GetNumStoredMessages();
            for (UINT64 I = 0; I < N; ++I) {
                SIZE_T Bytes = 0;
                if (FAILED(Info->GetMessage(I, nullptr, &Bytes))) continue;
                std::vector<u8> Buf(Bytes);
                auto* Msg = reinterpret_cast<D3D12_MESSAGE*>(Buf.data());
                if (FAILED(Info->GetMessage(I, Msg, &Bytes))) continue;
                if (Msg->Severity > D3D12_MESSAGE_SEVERITY_WARNING) continue;
                std::cerr << "  [D3D12/" << _Quando << "] " << Msg->pDescription << "\n";
                if (Msg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) {
                    ++Failures;
                    std::cerr << "  FAIL: a camada de debug reprovou\n";
                }
            }
            Info->ClearStoredMessages();
        }

        // A imagem que a cadeia recem-gravada tem de produzir.
        FEsperado Oraculo() {
            FEsperado E;
            E.Valido = true;
            const FGpuSceneCandidates& C    = View.Candidates();
            const auto                 Meta = Instances.PublishedMeta();
            E.Slots = ExpandirComoAGpu(C.Ranges(), C.InstanceIds(), Meta, E.Expand);
            const auto* FinalCull = LateCull ? LateCull : Cull;
            if (FinalCull && (FinalCull->SharedSphereGroup != 0xFFFFFFFFu || FinalCull->CompactSunView)) {
                const bool Bad = E.Expand[GpuExpandCounterInvalidSlot] || E.Expand[GpuExpandCounterRtOnly] ||
                    E.Expand[GpuExpandCounterOverflow];
                E.Expand.fill(0);
                if (Bad) { E.Slots.clear(); E.Expand[GpuExpandCounterOverflow] = 1u; }
                else {
                    std::erase_if(E.Slots, [&](u32 Slot) {
                        return std::find(SphereRejected.begin(), SphereRejected.end(), Slot) != SphereRejected.end() ||
                            ((FinalCull->CompactSingleView || FinalCull->CompactSunView) &&
                                std::any_of(Rejected.begin(), Rejected.end(), [&](const auto& R) {
                                    return R.first == Slot && (R.second == 0xFFFFFFFEu ||
                                        (FinalCull->CompactSunView && (R.second == 0xFFFFFFFCu || R.second == 0xFFFFFFFBu)));
                                }));
                    });
                    E.Expand[GpuExpandCounterExpanded] = static_cast<u32>(E.Slots.size());
                }
            }
            for (u32& Slot : E.Slots)
                for (const auto& [Id, Outcome] : Rejected)
                    if (Slot == Id) { Slot = Outcome; break; }

            const FGpuClassifyInput In{ E.Slots, Meta, Materials.PublishedRows(), Meshes.PublishedRows(),
                                        static_cast<u32>(Meshes.GeometryPools().size()),
                                        View.BatchCapacity(), View.PipelineClasses() };
            ClassifyCandidates(In, E.Contagens, E.Classify);

            const FGpuIndirectLayout& L = View.Layout();
            E.Regioes.assign(L.Regions().begin(), L.Regions().end());
            E.Lotes = static_cast<u32>(E.Regioes.size());
            E.Cursores.assign(View.BatchCapacity(), 0u);
            E.Args.assign(View.SlotCapacity(), FGpuIndirectDrawArgs{});
            ScatterIndirectArgs(In, L.Regions(), L.Version(), E.Contagens, E.Cursores, E.Args, E.Scatter);

            E.Contagens.resize(E.Lotes);
            E.Cursores.resize(E.Lotes);
            E.Status = FinalizeDrawCounts(E.Contagens, E.Regioes, E.Scatter, E.Cursores, E.Classify,
                                          E.Expand, static_cast<u32>(E.Slots.size()), E.Draw, E.Reason);
            return E;
        }

        // Copia um recurso da cadeia para leitura, a partir do repouso dele e de volta.
        void Ler(ID3D12GraphicsCommandList* _L, FLeitura& _Lt, ID3D12Resource* _R,
                 D3D12_RESOURCE_STATES _Repouso) {
            _Lt.Bytes.clear();
            _Lt.Buffer.Reset();
            if (!_R) return;
            const u64 Bytes = _R->GetDesc().Width;
            D3D12_HEAP_PROPERTIES HP{};
            HP.Type = D3D12_HEAP_TYPE_READBACK;
            D3D12_RESOURCE_DESC RD{};
            RD.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
            RD.Width            = Bytes;
            RD.Height           = 1;
            RD.DepthOrArraySize = 1;
            RD.MipLevels        = 1;
            RD.SampleDesc.Count = 1;
            RD.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
            Hr(Device->CreateCommittedResource(&HP, D3D12_HEAP_FLAG_NONE, &RD,
                                               D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                               IID_PPV_ARGS(&_Lt.Buffer)),
               "CreateCommittedResource (leitura)");
            const bool Transita = _Repouso != D3D12_RESOURCE_STATE_COPY_SOURCE;
            D3D12_RESOURCE_BARRIER B{};
            B.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            B.Transition.pResource   = _R;
            B.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
            B.Transition.StateBefore = _Repouso;
            B.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
            if (Transita) _L->ResourceBarrier(1, &B);
            _L->CopyResource(_Lt.Buffer.Get(), _R);
            std::swap(B.Transition.StateBefore, B.Transition.StateAfter);
            if (Transita) _L->ResourceBarrier(1, &B);
        }

        // Grava um frame no slot, na ordem do RendererFrame.
        FResultado Gravar(u32 _Slot, std::span<const FGpuIndirectPassSignature> _Passes) {
            FResultado Res;
            ID3D12GraphicsCommandList* L = List[_Slot].Get();
            Instances.PrepareFrame(Scene, Meshes, Materials);
            Res.Publicacao = GpuScenePreparePublication(Materials, Meshes, Instances, L);
            if (Res.Publicacao != GpuScenePublicationOk) return Res;
            ++FrameTicket;
            Res.Preparo = View.Prepare(Scene, Meshes, L, FrameTicket);
            if (PrepareSource) CheckEq(SourceView.Prepare(SourceScene ? *SourceScene : Scene, Meshes, L,
                FrameTicket + SourceTicketOffset), GpuMainViewOk, "source owner prepares before opening the list");

            Hr(Allocator[_Slot]->Reset(), "Reset do allocator");
            Hr(L->Reset(Allocator[_Slot].Get(), nullptr), "Reset da lista");
            Check(GpuSceneRecordPublication(Materials, Meshes, Instances, L, _Slot),
                  "a publicacao preparada e gravada");

            u64 Alocacoes = 0;
            const u64 SourceBefore = View.Stats().LocalSourceExpansions;
            const u64 ImportsBefore = View.Stats().ShadowSourceImports;
            {
                FContagemDeAlocacoes Contagem;
                if (RecordSource) {
                    FGpuMainViewCull SourceCull{};
                    SourceCull.CompactSunView = true; SourceCull.PlaneCount = 5; SourceCull.Mobility = 1;
                    // Every caster is outside this cascade. Its raw expansion is nevertheless
                    // complete: importing culled slots or patched counters must fail the local oracle.
                    for (auto& P : SourceCull.Planes) P = {1,0,0,-100000};
                    CheckEq(SourceView.RecordView(L, (_Slot + SourceSlotOffset) % 2, 0, Heap, Materials,
                        Meshes, Instances, _Passes, SourceCull), GpuMainViewOk, "source CSM view records first");
                }
                if (Independent) {
                    auto MissingPlanes = *Cull;
                    MissingPlanes.PlaneCount = 0;
                    CheckEq(View.RecordView(L, _Slot, FirstView, Heap, Materials, Meshes, Instances,
                        _Passes, MissingPlanes), GpuMainViewNotPrepared,
                        "mobility selection without shadow planes refuses before recording");
                    if (Cull->CompactSingleView) {
                        auto MissingKey = *Cull; MissingKey.SharedSphereGroup = 0xFFFFFFFFu;
                        CheckEq(View.RecordView(L, _Slot, FirstView, Heap, Materials, Meshes, Instances,
                            _Passes, MissingKey), GpuMainViewNotPrepared,
                            "single-view compaction without an enabled source refuses before recording");
                    }
                    if (Cull->CompactSunView) {
                        auto NearPlane = *Cull; NearPlane.PlaneCount = 6;
                        CheckEq(View.RecordView(L, _Slot, FirstView, Heap, Materials, Meshes, Instances,
                            _Passes, NearPlane), GpuMainViewNotPrepared,"CSM source rejects a sixth plane before recording");
                        auto AllMobility = *Cull; AllMobility.Mobility = 0;
                        CheckEq(View.RecordView(L, _Slot, FirstView, Heap, Materials, Meshes, Instances,
                            _Passes, AllMobility), GpuMainViewNotPrepared,"CSM source requires an explicit mobility half");
                        if (Cull->SunPassMasks) {
                            auto Plan=*Cull->SunPassMasks;
                            auto Bad=*Cull; Bad.SunPassMasks=&Plan;
                            Plan.ActiveViews &= ~(1u<<FirstView);
                            CheckEq(View.RecordView(L,_Slot,FirstView,Heap,Materials,Meshes,Instances,_Passes,Bad),
                                GpuMainViewNotPrepared,"inactive sun-mask view refuses before recording");
                            Plan=*Cull->SunPassMasks; Plan.ActiveViews|=1u<<8;
                            CheckEq(View.RecordView(L,_Slot,FirstView,Heap,Materials,Meshes,Instances,_Passes,Bad),
                                GpuMainViewNotPrepared,"sun mask rejects bits outside eight half-views");
                            Plan=*Cull->SunPassMasks;
                            Bad.Mobility=3u-Cull->Mobility;
                            CheckEq(View.RecordView(L,_Slot,FirstView,Heap,Materials,Meshes,Instances,_Passes,Bad),
                                GpuMainViewNotPrepared,"sun-mask view and mobility must agree");
                        }
                    }
                }
                if (QueryFirstView) L->BeginQuery(SecondViewQuery.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
                Res.Gravacao = Independent
                    ? View.RecordView(L, _Slot, FirstView, Heap, Materials, Meshes, Instances, _Passes, *Cull)
                    : View.Record(L, _Slot, Heap, Materials, Meshes, Instances, _Passes, Cull);
                if (QueryFirstView) {
                    L->EndQuery(SecondViewQuery.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
                    L->ResolveQueryData(SecondViewQuery.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                        0, 1, SecondViewStatistics.Get(), 0);
                }
                if (Independent) {
                    CheckEq(View.RecordView(L, _Slot, FirstView, Heap, Materials, Meshes, Instances,
                        _Passes, *Cull), GpuMainViewNotPrepared, "a view cannot overwrite its live CB bank");
                    CheckEq(View.RecordView(L, _Slot, 64, Heap, Materials, Meshes, Instances,
                        _Passes, *Cull), GpuMainViewNotPrepared, "view index outside capacity refuses");
                    CheckEq(View.RecordView(L, _Slot + 1, 6, Heap, Materials, Meshes, Instances,
                        _Passes, *Cull), GpuMainViewNotPrepared, "views cannot use an unfenced frame slot");
                    CheckEq(View.Record(L, _Slot, Heap, Materials, Meshes, Instances, _Passes, Cull),
                        GpuMainViewNotPrepared, "main pair cannot overwrite independent view banks");
                }
                if (LateCull && DepthDrawReadback) {
                    D3D12_RESOURCE_BARRIER B{};
                    B.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
                    B.Transition = {View.DrawCounts(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                        D3D12_RESOURCE_STATE_INDIRECT_ARGUMENT, D3D12_RESOURCE_STATE_COPY_SOURCE};
                    L->ResourceBarrier(1, &B);
                    L->CopyResource(DepthDrawReadback.Get(), View.DrawCounts());
                    std::swap(B.Transition.StateBefore, B.Transition.StateAfter);
                    L->ResourceBarrier(1, &B);
                }
                if (LateCull && Res.Gravacao == GpuMainViewOk) {
                    if (Cull && Cull->LocalPassMasks &&
                        Cull->SharedSphereGroup == LateCull->SharedSphereGroup) {
                        auto Changed = *Cull->LocalPassMasks;
                        // Alter another face, keeping the second view itself consistent.
                        Changed.Planes[FirstView - Changed.BaseView][0].W = -200;
                        auto Bad = *LateCull; Bad.LocalPassMasks = &Changed;
                        CheckEq(View.RecordView(L, _Slot, SecondView, Heap, Materials, Meshes, Instances, _Passes, Bad),
                            GpuMainViewNotPrepared, "changed point plan cannot overwrite the first light's live mask");
                        Changed = *Cull->LocalPassMasks; Changed.BaseView = 0xFFFFFFFFu;
                        CheckEq(View.RecordView(L, _Slot, SecondView, Heap, Materials, Meshes, Instances, _Passes, Bad),
                            GpuMainViewNotPrepared, "point plan base cannot overflow the bank range");
                    }
                    if(Cull && Cull->SunPassMasks) {
                        auto Changed=*Cull->SunPassMasks;
                        Changed.Cascades[FirstView/2].Planes[0].W=-200;
                        auto Bad=*LateCull;Bad.SunPassMasks=&Changed;
                        CheckEq(View.RecordView(L,_Slot,SecondView,Heap,Materials,Meshes,Instances,_Passes,Bad),
                            GpuMainViewNotPrepared,"changed sun plan cannot overwrite the first view's live upload slice");
                    }
                    if (SecondViewQuery) L->BeginQuery(SecondViewQuery.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
                    Res.Gravacao = Independent
                        ? View.RecordView(L, _Slot, SecondView, Heap, Materials, Meshes, Instances, _Passes, *LateCull)
                        : View.Record(L, _Slot, Heap, Materials, Meshes, Instances, _Passes, LateCull, true);
                    if (SecondViewQuery) {
                        L->EndQuery(SecondViewQuery.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, 0);
                        L->ResolveQueryData(SecondViewQuery.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                            0, 1, SecondViewStatistics.Get(), 0);
                    }
                }
                Alocacoes    = Contagem.Total();
            }
            CheckEq64(Alocacoes, 0ull, "gravar a cadeia nao aloca");
            if (LocalResources && Cull && Cull->SharedSphereGroup != 0xFFFFFFFFu && Res.Gravacao == GpuMainViewOk)
                CheckEq64(View.Stats().LocalSourceExpansions - SourceBefore, ExpectSourceImport ? 0 : 1,
                    "local raw expansion runs only without a compatible source owner");
            CheckEq64(View.Stats().ShadowSourceImports - ImportsBefore, ExpectSourceImport ? 1 : 0,
                "compatible source is imported exactly once, otherwise independent expansion remains");
            ++GravacoesContadas;

            // A telemetria coletada no inicio da gravacao e a da cadeia ANTERIOR deste slot.
            if (CadeiaNoSlot[_Slot] && !LateCull && !Independent) {
                const FGpuMainViewGpuCounters& T = View.LastGpuCounters();
                const FEsperado&               E = TelemetriaEsperada[_Slot];
                Check(T.Valid, "telemetria: a cadeia anterior do slot foi coletada");
                CheckEq(T.Status, E.Status, "telemetria: status da cadeia anterior do slot");
                CheckEq(T.Reason, E.Reason, "telemetria: motivo da cadeia anterior do slot");
                Check(std::equal(T.Expand.begin(), T.Expand.end(), E.Expand.begin()),
                      "telemetria: contadores do expand da cadeia anterior do slot");
                Check(std::equal(T.Classify.begin(), T.Classify.end(), E.Classify.begin()),
                      "telemetria: contadores do classify da cadeia anterior do slot");
                Check(std::equal(T.Scatter.begin(), T.Scatter.end(), E.Scatter.begin()),
                      "telemetria: contadores do scatter da cadeia anterior do slot");
                ++TelemetriasConferidas;
            }

            if (Res.Gravacao == GpuMainViewOk) {
                UltimaCadeia              = Oraculo();
                CadeiaNoSlot[_Slot]       = true;
                TelemetriaEsperada[_Slot] = UltimaCadeia;
            } else {
                CadeiaNoSlot[_Slot] = false;
            }
            // Recusada, a GPU continua com a imagem da ultima cadeia gravada.
            Esperado[_Slot] = UltimaCadeia;

            FLeituras& Lt = Leituras[_Slot];
            Ler(L, Lt.Draw, View.DrawCounts(), FGpuIndirectMainView::kDrawCountsRestState);
            Ler(L, Lt.Contagens, View.BatchCounts(), FGpuIndirectMainView::kBatchRestState);
            Ler(L, Lt.Cursores, View.BatchCursors(), FGpuIndirectMainView::kBatchRestState);
            Ler(L, Lt.Slots, View.ExpandedSlots(), FGpuIndirectMainView::kExpandedRestState);
            Ler(L, Lt.Args, View.IndirectArgs(), FGpuIndirectMainView::kArgsRestState);
            Ler(L, Lt.Expand, View.ExpandCounters(), FGpuIndirectMainView::kCountersRestState);
            Ler(L, Lt.Classify, View.ClassifyCounters(), FGpuIndirectMainView::kCountersRestState);
            Ler(L, Lt.Scatter, View.ScatterCounters(), FGpuIndirectMainView::kCountersRestState);
            Ler(L, Lt.Status, View.StatusBuffer(), FGpuIndirectMainView::kCountersRestState);
            Lt.MaskOutputs=0;
            if(Cull && Cull->SunPassMasks && Res.Gravacao==GpuMainViewOk) {
                Ler(L,Lt.Masks,View.SunPassMasksResource(),FGpuIndirectMainView::kExpandedRestState);
                Lt.MaskOutputs=View.Stats().Outputs;Lt.ActiveMasks=Cull->SunPassMasks->ActiveViews;
            }
            if (Cull && Cull->LocalPassMasks && Res.Gravacao == GpuMainViewOk) {
                Ler(L, Lt.Masks, View.LocalPassMasksResource(), FGpuIndirectMainView::kExpandedRestState);
                Lt.MaskOutputs = UltimaCadeia.Expand[GpuExpandCounterExpanded]; Lt.ActiveMasks = 0x3Fu;
            }
            Lt.ExpectedSource.clear();
            if (LocalResources && Cull && Cull->SharedSphereGroup != 0xFFFFFFFFu && Res.Gravacao == GpuMainViewOk) {
                Ler(L, Lt.Source, View.ShadowExpandedSourceResource(), FGpuIndirectMainView::kExpandedRestState);
                std::array<u32, GpuExpandCounterCount> RawCounters{};
                Lt.ExpectedSource = ExpandirComoAGpu(View.Candidates().Ranges(), View.Candidates().InstanceIds(),
                    Instances.PublishedMeta(), RawCounters);
            }

            const HRESULT Fechou = L->Close();
            if (FAILED(Fechou)) Drenar("gravacao");
            Hr(Fechou, "Close");
            return Res;
        }

        // Executa a lista do slot, espera a fence e confere a imagem.
        void Executar(u32 _Slot, std::string_view _Caso) {
            ID3D12CommandList* Listas[] = { List[_Slot].Get() };
            Queue->ExecuteCommandLists(1, Listas);
            ++FenceValue;
            Hr(Queue->Signal(Fence.Get(), FenceValue), "Signal");
            if (Fence->GetCompletedValue() < FenceValue) {
                struct FEvento {
                    HANDLE Value = CreateEventW(nullptr, FALSE, FALSE, nullptr);
                    ~FEvento() { if (Value) CloseHandle(Value); }
                } Evento;
                Hr(Fence->SetEventOnCompletion(FenceValue, Evento.Value), "SetEventOnCompletion");
                if (WaitForSingleObject(Evento.Value, 30000) != WAIT_OBJECT_0)
                    throw std::runtime_error("a lista nao terminou");
            }
            Drenar("execucao");

            FLeituras& Lt = Leituras[_Slot];
            for (FLeitura* P : { &Lt.Draw, &Lt.Contagens, &Lt.Cursores, &Lt.Slots, &Lt.Args, &Lt.Expand,
                                 &Lt.Classify, &Lt.Scatter, &Lt.Status, &Lt.Masks, &Lt.Source }) {
                if (!P->Buffer) continue;
                const u64 Bytes = P->Buffer->GetDesc().Width;
                P->Bytes.resize(static_cast<size_t>(Bytes));
                u8* M = nullptr;
                Hr(P->Buffer->Map(0, nullptr, reinterpret_cast<void**>(&M)), "Map (leitura)");
                std::memcpy(P->Bytes.data(), M, static_cast<size_t>(Bytes));
                P->Buffer->Unmap(0, nullptr);
            }
            Conferir(_Slot, _Caso);
        }

        void Conferir(u32 _Slot, std::string_view _Caso) {
            const FEsperado& E  = Esperado[_Slot];
            FLeituras&       Lt = Leituras[_Slot];
            const std::string C(_Caso);
            if (!E.Valido) return; // recursos novos, sem cadeia gravada ainda: nada a comparar

            auto U32 = [](const FLeitura& _L, size_t _I) {
                u32 V = 0;
                if ((_I + 1) * 4 <= _L.Bytes.size()) std::memcpy(&V, _L.Bytes.data() + _I * 4, 4);
                return V;
            };
            CheckEq(U32(Lt.Status, 0), E.Status, C + ": status");
            Check(Lt.Source.Bytes.size() >= Lt.ExpectedSource.size() * sizeof(u32),
                C + ": pristine source readback is actually mapped");
            for (size_t I = 0; I < Lt.ExpectedSource.size(); ++I)
                CheckEq(U32(Lt.Source, I), Lt.ExpectedSource[I], C + ": pristine local source keeps every raw candidate");
            if(Lt.MaskOutputs) {
                Check(Lt.Masks.Bytes.size()>=static_cast<size_t>(Lt.MaskOutputs)*4,
                    C+": actual sun mask readback covers every source candidate");
                for(u32 I=0;I<Lt.MaskOutputs;++I)
                    CheckEq(U32(Lt.Masks,I)&~Lt.ActiveMasks,0,C+": inactive views never receive mask bits");
            }
            CheckEq(U32(Lt.Status, 1), E.Reason, C + ": motivo da finalizacao");
            for (u32 K = 0; K < GpuExpandCounterCount; ++K)
                CheckEq(U32(Lt.Expand, K), E.Expand[K],
                        C + ": contador do expand " + std::to_string(K));
            for (u32 K = 0; K < GpuClassifyOutcomeCount; ++K)
                CheckEq(U32(Lt.Classify, K), E.Classify[K],
                        C + ": contador do classify " + std::to_string(K));
            for (u32 K = 0; K < GpuScatterCounterCount; ++K)
                CheckEq(U32(Lt.Scatter, K), E.Scatter[K],
                        C + ": contador do scatter " + std::to_string(K));
            const auto* FinalCull = LateCull ? LateCull : Cull;
            if (FinalCull && (FinalCull->SharedSphereGroup != 0xFFFFFFFFu || FinalCull->CompactSunView)) {
                auto Expected = E.Slots;
                std::vector<u32> Actual(Expected.size());
                for (size_t I = 0; I < Actual.size(); ++I) Actual[I] = U32(Lt.Slots, I);
                std::sort(Expected.begin(), Expected.end()); std::sort(Actual.begin(), Actual.end());
                Check(Actual == Expected, C + ": compact face slots preserve the exact multiset");
            } else for (size_t I = 0; I < E.Slots.size(); ++I)
                CheckEq(U32(Lt.Slots, I), E.Slots[I], C + ": saida da expansao " + std::to_string(I));
            for (u32 B = 0; B < E.Lotes; ++B) {
                CheckEq(U32(Lt.Contagens, B), E.Contagens[B], C + ": contagem do lote " + std::to_string(B));
                CheckEq(U32(Lt.Cursores, B), E.Cursores[B], C + ": cursor do lote " + std::to_string(B));
                CheckEq(U32(Lt.Draw, B), E.Draw[B], C + ": count buffer do lote " + std::to_string(B));

                // Os comandos da regiao que o count buffer publica, como MULTICONJUNTO: a ordem dentro do
                // lote e a de chegada ao cursor, que nao e deterministica.
                const FGpuIndirectRegion& R = E.Regioes[B];
                const u32 N = E.Draw[B];
                const u64 Fim = (static_cast<u64>(R.Offset) + N) * sizeof(FGpuIndirectDrawArgs);
                if (N == 0u) continue;
                if (Fim > Lt.Args.Bytes.size() || R.Offset + N > E.Args.size()) {
                    Check(false, C + ": a regiao do lote cabe nos argumentos lidos");
                    continue;
                }
                std::vector<FGpuIndirectDrawArgs> Gpu(N);
                std::memcpy(Gpu.data(), Lt.Args.Bytes.data() + R.Offset * sizeof(FGpuIndirectDrawArgs),
                            N * sizeof(FGpuIndirectDrawArgs));
                const auto GpuOrd = Ordenados(Gpu.data(), N);
                const auto CpuOrd = Ordenados(E.Args.data() + R.Offset, N);
                bool Iguais = true;
                for (u32 I = 0; I < N; ++I) Iguais = Iguais && MesmoComando(GpuOrd[I], CpuOrd[I]);
                Check(Iguais, C + ": os comandos da regiao do lote " + std::to_string(B));
            }
        }

        // Um frame, gravado e executado antes do seguinte. Sem publicacao, nao ha frame e o slot nao anda.
        FResultado Frame(std::span<const FGpuIndirectPassSignature> _Passes, std::string_view _Caso) {
            const u32        Slot = ProximoSlot;
            const FResultado Res  = Gravar(Slot, _Passes);
            if (Res.Publicacao != GpuScenePublicationOk) return Res;
            ProximoSlot = (ProximoSlot + 1u) % FGpuIndirectMainView::kFrameSlots;
            Executar(Slot, _Caso);
            return Res;
        }
    };
}

int main() try {
    FRig G;
    G.Construir();
    const std::span<const FGpuIndirectPassSignature> Passes(G.Passe);

    // --- sem Setup nao ha cadeia ------------------------------------------------------------------
    {
        FGpuIndirectMainView Vazia;
        CheckEq(Vazia.Prepare(G.Scene, G.Meshes, G.List[0].Get()), GpuMainViewNotBuilt,
                "sem Setup, a preparacao recusa");
    }

    const u32 DescritoresSemCadeia = G.Heap.UsedSlots();
    G.Montar(G.Instances.Capacity(), 2u);
    Check(G.View.IsBuilt(), "o Setup monta a cadeia");
    CheckEq(G.Heap.UsedSlots(), DescritoresSemCadeia + G.View.DescriptorCount(),
            "o Setup aloca os descritores que declara");
    {
        // O custo por slot de instancia: candidato (8 B), saida da expansao (4 B) e comando (28 B).
        const u64 Slots = G.View.SlotCapacity(), Lotes = 8u;
        CheckEq(G.View.BatchCapacity(), 8u, "dois pools: oito lotes");
        // Partial leaves in the original and appended trees can require separate ranges.
        const u64 Ranges = (Slots + 31u) / 32u + 1u;
        const u64 Esperado = Slots * (8u + 4u + 28u) + Ranges * (8u + 4u) +
                             Lotes * (12u + 3u * 4u) +
                             (static_cast<u32>(GpuExpandCounterCount) + GpuClassifyOutcomeCount +
                              GpuScatterCounterCount + 2u) * 4u;
        CheckEq64(G.View.ResidentBytes(), Esperado, "os bytes residentes da cadeia");
    }
    CheckEq(G.View.Prepare(G.Scene, G.Meshes, nullptr), GpuMainViewNoCommandList,
            "sem command list, a preparacao recusa");

    // --- frame cheio, e o seguinte sem mudanca -----------------------------------------------------
    {
        FResultado R = G.Frame(Passes, "cheio");
        CheckEq(R.Gravacao, GpuMainViewOk, "cheio: a cadeia e gravada");
        CheckEq(G.View.Stats().Outputs, 7u, "cheio: sete candidatos");
        CheckEq(G.View.Stats().CandidateRowsUploaded, 7u, "cheio: a lista inteira sobe");
        CheckEq64(G.View.Stats().RegionUploads, 1ull, "cheio: a tabela de regioes sobe");
        CheckEq(G.View.Layout().TotalCommands(), 6u, "cheio: seis comandos possiveis (o mascarado fica fora)");
        // O oraculo escrito a mao, contra o calculado: os tres opacos no pool A e as duas trocas mais o
        // opaco no pool B; o mascarado sai por politica.
        CheckEq(G.UltimaCadeia.Status, 1u, "cheio: o frame fecha");
        CheckEq(G.UltimaCadeia.Draw.size() > 1 ? G.UltimaCadeia.Draw[0] : 0u, 3u, "cheio: pool A desenha 3");
        CheckEq(G.UltimaCadeia.Draw.size() > 1 ? G.UltimaCadeia.Draw[1] : 0u, 3u, "cheio: pool B desenha 3");
        CheckEq(G.UltimaCadeia.Classify[GpuClassifyNotEligible], 1u, "cheio: o mascarado e politica");

        R = G.Frame(Passes, "sem mudanca");
        CheckEq(R.Gravacao, GpuMainViewOk, "sem mudanca: a cadeia e gravada");
        CheckEq(G.View.Stats().CandidateRowsUploaded, 0u, "sem mudanca: nenhuma linha de candidato sobe");
        CheckEq64(G.View.Stats().RegionUploads, 1ull, "sem mudanca: as regioes nao sobem de novo");

        R = G.Frame(Passes, "terceiro frame");
        CheckEq(R.Gravacao, GpuMainViewOk, "terceiro frame: a cadeia e gravada");
        CheckEq(G.TelemetriasConferidas, 1u, "o terceiro frame confere a telemetria do primeiro");
    }

    // --- troca de classe: layout novo, regioes sobem ------------------------------------------------
    {
        const u32 VersaoAntes = G.View.Layout().Version();
        G.Troca.TwoSided = true;
        G.Materials.MarkDirty();
        const FResultado R = G.Frame(Passes, "classe");
        CheckEq(R.Gravacao, GpuMainViewOk, "classe: a cadeia e gravada");
        Check(G.View.Layout().Version() > VersaoAntes, "classe: o layout e remontado numa versao nova");
        CheckEq64(G.View.Stats().RegionUploads, 2ull, "classe: a tabela de regioes sobe de novo");
        CheckEq(G.UltimaCadeia.Draw[1], 1u, "classe: o pool B fica so com o opaco");
    }

    // --- dois frames em voo, com layouts diferentes -------------------------------------------------
    //
    // Os dois sao gravados antes de qualquer um executar. O primeiro sobe a tabela de regioes de uma
    // versao, o segundo a de outra, e cada um le o cbuffer, o staging e as views do SEU slot.
    {
        const u32 A = G.ProximoSlot, B = (A + 1u) % FGpuIndirectMainView::kFrameSlots;
        G.Troca.TwoSided = false;
        G.Materials.MarkDirty();
        const FResultado RA = G.Gravar(A, Passes);
        CheckEq(RA.Gravacao, GpuMainViewOk, "em voo: o primeiro frame grava a cadeia");
        const u32 VersaoA = G.View.Layout().Version();

        G.Troca.TwoSided = true;
        G.Materials.MarkDirty();
        const FResultado RB = G.Gravar(B, Passes);
        CheckEq(RB.Gravacao, GpuMainViewOk, "em voo: o segundo frame grava a cadeia");
        Check(G.View.Layout().Version() != VersaoA, "em voo: os dois frames tem layouts diferentes");

        G.Executar(A, "em voo, primeiro");
        G.Executar(B, "em voo, segundo");
        CheckEq(G.Esperado[A].Draw[1], 3u, "em voo: o primeiro desenha as trocas no pool B");
        CheckEq(G.Esperado[B].Draw[1], 1u, "em voo: o segundo nao");
        G.ProximoSlot = A;
        G.Troca.TwoSided = false;
        G.Materials.MarkDirty();
        CheckEq(G.Frame(Passes, "depois de em voo").Gravacao, GpuMainViewOk, "depois de em voo: grava");
    }

    // --- frame VAZIO depois de frame cheio ----------------------------------------------------------
    //
    // Sem candidato, os tres passos por candidato nao despacham; o reset e a finalizacao continuam. O
    // count buffer e os contadores do frame cheio anterior tem de sair zerados.
    {
        CheckEq(G.View.Stats().Outputs, 7u, "vazio: o frame anterior era cheio");
        for (u64 Id : G.IdOpaco) G.Mostrar(Id, false);
        for (u64 Id : G.IdTroca) G.Mostrar(Id, false);
        G.Mostrar(G.IdMascarado, false);
        G.Mostrar(G.IdOpacoB, false);
        const FResultado R = G.Frame(Passes, "vazio");
        CheckEq(R.Gravacao, GpuMainViewOk, "vazio: a cadeia e gravada");
        CheckEq(G.View.Stats().Outputs, 0u, "vazio: nenhum candidato");
        CheckEq(G.UltimaCadeia.Status, 1u, "vazio: o frame fecha");
        for (u32 D : G.UltimaCadeia.Draw) CheckEq(D, 0u, "vazio: o count buffer sai zerado");
        CheckEq(G.View.Layout().TotalCommands(), 6u, "vazio: esconder nao muda o layout");

        for (u64 Id : G.IdOpaco) G.Mostrar(Id, true);
        for (u64 Id : G.IdTroca) G.Mostrar(Id, true);
        G.Mostrar(G.IdMascarado, true);
        G.Mostrar(G.IdOpacoB, true);
        const FResultado R2 = G.Frame(Passes, "cheio de novo");
        CheckEq(R2.Gravacao, GpuMainViewOk, "cheio de novo: a cadeia e gravada");
        CheckEq(G.View.Stats().CandidateRowsUploaded, 7u, "cheio de novo: a lista volta inteira");
    }

    // --- cadeia RECUSADA pela porta da gravacao dos draws -------------------------------------------
    //
    // No mesmo frame, a lista de candidatos muda. A cadeia recusada nao grava nada — a leitura do fim da
    // lista ve a imagem da anterior — e o upload fica pendente: o frame seguinte sobe a lista nova, e a
    // expansao da GPU confere com a CPU.
    {
        const u64 RecusasAntes = G.View.Stats().Refusals[GpuMainViewRecordRefused];
        G.Mostrar(G.IdTroca[0], false);
        const FResultado R = G.Frame(std::span<const FGpuIndirectPassSignature>(G.PasseSemSignature),
                                     "recusada pela gravacao");
        CheckEq(R.Preparo, GpuMainViewOk, "recusada: a preparacao aceita");
        CheckEq(R.Gravacao, GpuMainViewRecordRefused, "recusada: a porta da gravacao dos draws recusa");
        CheckEq(G.View.Stats().LastDetail, GpuIndirectRecordMissingTarget, "recusada: pela signature nula");
        CheckEq64(G.View.Stats().Refusals[GpuMainViewRecordRefused], RecusasAntes + 1u,
                  "recusada: a telemetria conta a recusa");

        const FResultado R2 = G.Frame(Passes, "depois da recusa");
        CheckEq(R2.Gravacao, GpuMainViewOk, "depois da recusa: a cadeia e gravada");
        Check(G.View.Stats().CandidateRowsUploaded > 0u, "depois da recusa: a lista pendente sobe agora");
        CheckEq(G.View.Stats().Outputs, 6u, "depois da recusa: sem o escondido");
        G.Mostrar(G.IdTroca[0], true);
        CheckEq(G.Frame(Passes, "mostrado").Gravacao, GpuMainViewOk, "mostrado: a cadeia e gravada");
    }

    // --- CANARIO na cadeia de verdade: o frame e invalidado inteiro ---------------------------------
    //
    // Um objeto vira RaytracingOnly e so o transform e bumpado. A tabela de instancias republica a linha
    // — o produtor dela recompoe as colunas de quem foi tocado —, mas a lista de candidatos nao e refeita,
    // porque nem estrutura nem static casters mudaram. O candidato chega ao expand, que o recusa e deixa a
    // sentinela, e o classify conta `NoSlot`. Os outros comandos continuam contados: sem os canarios na
    // finalizacao, o frame fecharia desenhando-os, com o objeto sumido. O motivo tem as DUAS marcas, e so
    // a do expand prova que a finalizacao da engine le os contadores dele.
    {
        const u64 Id = G.IdOpaco[2];
        G.R(Id).RaytracingOnly = true;
        G.Scene.BumpTransformsVersion(G.Indice(Id));
        const FResultado R = G.Frame(Passes, "canario");
        CheckEq(R.Gravacao, GpuMainViewOk, "canario: a cadeia e gravada — nenhuma porta da CPU o ve");
        CheckEq(G.UltimaCadeia.Status, 0u, "canario: o frame e invalidado");
        CheckEq(G.UltimaCadeia.Reason, GpuFinalizeClassifyCanary | GpuFinalizeExpandCanary,
                "canario: pelo classify e pelo expand");
        CheckEq(G.UltimaCadeia.Expand[GpuExpandCounterRtOnly], 1u, "canario: o expand recusa o RaytracingOnly");
        CheckEq(G.UltimaCadeia.Classify[GpuClassifyNoSlot], 1u, "canario: o classify ve a sentinela");
        Check(!G.UltimaCadeia.Contagens.empty() && G.UltimaCadeia.Contagens[0] != 0u,
              "canario: os outros comandos continuam contados");
        for (u32 D : G.UltimaCadeia.Draw) CheckEq(D, 0u, "canario: o count buffer sai zerado");

        // Com o bump que faltou, a lista e refeita sem o objeto, e o frame fecha.
        G.Scene.BumpStaticCastersVersion(G.Indice(Id));
        const FResultado R2 = G.Frame(Passes, "canario corrigido");
        CheckEq(R2.Gravacao, GpuMainViewOk, "canario corrigido: a cadeia e gravada");
        CheckEq(G.UltimaCadeia.Status, 1u, "canario corrigido: o frame fecha");
        CheckEq(G.View.Stats().Outputs, 6u, "canario corrigido: o RaytracingOnly saiu da lista");

        G.R(Id).RaytracingOnly = false;
        G.Scene.BumpStaticCastersVersion(G.Indice(Id));
        CheckEq(G.Frame(Passes, "sem RaytracingOnly").Gravacao, GpuMainViewOk, "sem RaytracingOnly: grava");
        CheckEq(G.UltimaCadeia.Status, 1u, "sem RaytracingOnly: o frame fecha");
        CheckEq(G.View.Stats().Outputs, 7u, "sem RaytracingOnly: os sete de volta");
    }

    // --- preparada para uma lista, gravada em outra -------------------------------------------------
    {
        CheckEq(G.View.Prepare(G.Scene, G.Meshes, G.List[0].Get()), GpuMainViewOk,
                "outra lista: a preparacao aceita");
        CheckEq(G.View.Record(G.List[1].Get(), 1u, G.Heap, G.Materials, G.Meshes, G.Instances, Passes),
                GpuMainViewNotPrepared, "outra lista: a gravacao recusa");
        CheckEq(G.View.Record(G.List[0].Get(), 0u, G.Heap, G.Materials, G.Meshes, G.Instances, Passes),
                GpuMainViewNotPrepared, "a preparacao vale para UMA gravacao");
        // As duas gravacoes fora de frame ja coletaram a telemetria dos dois slots.
        for (bool& B : G.CadeiaNoSlot) B = false;
        CheckEq(G.Frame(Passes, "depois de outra lista").Gravacao, GpuMainViewOk,
                "depois de outra lista: o frame seguinte grava");
    }

    // --- capacidade ALOCADA menor que os comandos do layout -----------------------------------------
    //
    // Cinco slots, dois opacos escondidos: cinco candidatos cabem, mas o layout conta os escondidos e tem
    // seis comandos. A porta das regioes recebe a capacidade do RECURSO e recusa antes do dispatch. SEM
    // passe consumidor: a porta da gravacao dos draws tambem veria os argumentos alem do recurso, e com
    // ela no caminho este caso nao provaria a porta das regioes.
    {
        G.Mostrar(G.IdOpaco[0], false);
        G.Mostrar(G.IdOpaco[1], false);
        G.Montar(5u, 2u);
        const FResultado R = G.Frame({}, "capacidade menor");
        CheckEq(R.Preparo, GpuMainViewOk, "capacidade menor: os cinco candidatos cabem");
        CheckEq(R.Gravacao, GpuMainViewRegionsRefused, "capacidade menor: a porta das regioes recusa");
        CheckEq(G.View.Stats().LastDetail, GpuRegionPreflightSmallArgsBuffer,
                "capacidade menor: pelos argumentos alem do recurso");

        G.Mostrar(G.IdOpaco[0], true);
        G.Mostrar(G.IdOpaco[1], true);
        const FResultado R2 = G.Frame(Passes, "sete em cinco slots");
        CheckEq(R2.Preparo, GpuMainViewCandidatesOverflow, "sete em cinco slots: a lista nao cabe");
        CheckEq(R2.Gravacao, GpuMainViewNotPrepared, "sete em cinco slots: nada e gravado");

        G.Montar(G.Instances.Capacity(), 2u);
        CheckEq(G.Frame(Passes, "capacidade da tabela").Gravacao, GpuMainViewOk,
                "com a capacidade da tabela: grava");
    }

    // --- buffers por lote menores que o layout ------------------------------------------------------
    {
        G.Montar(G.Instances.Capacity(), 1u);
        const FResultado R = G.Frame(Passes, "um pool");
        CheckEq(R.Gravacao, GpuMainViewSmallBatchBuffers, "um pool: os lotes do layout nao cabem");
        G.Montar(G.Instances.Capacity(), 2u);
        CheckEq(G.Frame(Passes, "dois pools").Gravacao, GpuMainViewOk, "dois pools: grava");
    }

    // --- a cena CRESCE alem da tabela ---------------------------------------------------------------
    //
    // Sem Setup, nem a publicacao aceita. Com o Setup das tabelas e sem o da cadeia, a lista maior nao
    // cabe nos buffers dela. Com os dois, a cadeia desenha a cena maior.
    {
        u32 Acrescentados = 0;
        while (G.Scene.GpuSlots().Capacity() <= G.Instances.Capacity() && Acrescentados < 100000u) {
            G.Adicionar(&G.MalhaA, &G.Opaco);
            ++Acrescentados;
        }
        FResultado R = G.Frame(Passes, "cena maior");
        CheckEq(R.Publicacao, GpuScenePublicationSceneExceedsTable, "cena maior: sem Setup, nao ha frame");

        G.Instances.SetupForScene(G.Device.Get(), G.Heap, G.Scene);
        R = G.Frame(Passes, "cena maior, tabela refeita");
        CheckEq(R.Preparo, GpuMainViewCandidatesOverflow,
                "cena maior, so a tabela refeita: a lista nao cabe na cadeia");

        G.Montar(G.Instances.Capacity(), 2u);
        R = G.Frame(Passes, "cena maior, cadeia refeita");
        CheckEq(R.Gravacao, GpuMainViewOk, "cena maior, cadeia refeita: grava");
        CheckEq(G.View.Stats().Outputs, 7u + Acrescentados, "cena maior: todos os candidatos");
        CheckEq(G.Frame(Passes, "cena maior, segundo slot").Gravacao, GpuMainViewOk,
                "cena maior: o outro slot tambem grava");
    }

    // --- Release -----------------------------------------------------------------------------------
    G.View.Release(G.Heap);
    CheckEq(G.Heap.UsedSlots(), DescritoresSemCadeia, "o Release devolve todos os descritores da cadeia");
    CheckEq(G.View.Prepare(G.Scene, G.Meshes, G.List[0].Get()), GpuMainViewNotBuilt,
            "depois do Release, a preparacao recusa");
    CheckEq64(G.View.ResidentBytes(), 0ull, "depois do Release, nenhum byte residente");

    Check(G.GravacoesContadas >= 20u, "a contagem de alocacoes cobriu as gravacoes do teste");
    Check(G.TelemetriasConferidas >= 8u, "a telemetria foi conferida em varios frames");
    G.Drenar("fim");

    // Phase 6: literal geometric expectations, independent of the culling implementation.
    // Both chains execute in one list; the late CB/descriptors must not overwrite the depth ones.
    {
        FRig C;
        C.Construir();
        C.Montar(C.Instances.Capacity(), 2u);
        auto Place = [&](u64 Id, Vec3 P, f32 Extent = 0.05f) {
            auto& R = C.R(Id);
            R.LocalAABBMin = { -Extent, -Extent, -Extent };
            R.LocalAABBMax = { Extent, Extent, Extent };
            R.Transform.Position = P;
            R.RefreshWorldBounds();
            C.Scene.BumpTransformsVersion(C.Indice(Id));
        };
        Place(C.IdOpaco[0], {0, 0, 0.8f}); // ahead of occluder
        Place(C.IdOpaco[1], {0, 0, 0.2f}); // behind occluder
        Place(C.IdOpaco[2], {3, 0, 0.2f}); // lateral frustum rejection
        Place(C.IdTroca[0], {0, 0, 0.98f}, 0.1f); // near crossing: kept
        Place(C.IdTroca[1], {0, 0, -0.3f}); // outside far
        Place(C.IdMascarado, {0, 0, 0.8f});
        Place(C.IdOpacoB, {0, 0, 0.2f}, 1.0f); // camera/near enclosed: kept

        wrl::ComPtr<ID3D12Resource> Hzb;
        D3D12_HEAP_PROPERTIES Hp{}; Hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC Desc{};
        Desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        Desc.Width = Desc.Height = 32;
        Desc.DepthOrArraySize = 1; Desc.MipLevels = 1; Desc.SampleDesc.Count = 1;
        Desc.Format = DXGI_FORMAT_R32_FLOAT;
        Desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        const D3D12_CLEAR_VALUE Clear{DXGI_FORMAT_R32_FLOAT, {0.5f, 0.5f, 0.5f, 0.5f}};
        Hr(C.Device->CreateCommittedResource(&Hp, D3D12_HEAP_FLAG_NONE, &Desc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, &Clear, IID_PPV_ARGS(&Hzb)), "culling HZB");
        D3D12_DESCRIPTOR_HEAP_DESC Hd{}; Hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; Hd.NumDescriptors = 1;
        wrl::ComPtr<ID3D12DescriptorHeap> Rt;
        Hr(C.Device->CreateDescriptorHeap(&Hd, IID_PPV_ARGS(&Rt)), "culling RTV");
        C.Device->CreateRenderTargetView(Hzb.Get(), nullptr, Rt->GetCPUDescriptorHandleForHeapStart());
        auto* L = C.List[0].Get();
        Hr(C.Allocator[0]->Reset(), "culling reset");
        Hr(L->Reset(C.Allocator[0].Get(), nullptr), "culling reset list");
        const FLOAT Depth[4]{0.5f, 0.5f, 0.5f, 0.5f};
        L->ClearRenderTargetView(Rt->GetCPUDescriptorHandleForHeapStart(), Depth, 0, nullptr);
        D3D12_RESOURCE_BARRIER Barrier{};
        Barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        Barrier.Transition = { Hzb.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
            D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE };
        L->ResourceBarrier(1, &Barrier);
        Hr(L->Close(), "culling close");
        C.Executar(0, "HZB initialized");
        const u32 Srv = C.Heap.Allocate();
        D3D12_SHADER_RESOURCE_VIEW_DESC Sd{};
        Sd.Format = DXGI_FORMAT_R32_FLOAT; Sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        Sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        Sd.Texture2D.MipLevels = 1;
        C.Heap.CreateSRV(C.Device.Get(), Hzb.Get(), Sd, Srv);
        FGpuMainViewCull DepthCull{Mat44::Identity(), true, false, 64, 64};
        FGpuMainViewCull Late{Mat44::Identity(), true, true, 64, 64, 1, Srv};
        C.Cull = &DepthCull;
        C.Rejected = {{C.R(C.IdOpaco[2]).GpuHandle.Slot, 0xFFFFFFFEu},
                      {C.R(C.IdTroca[1]).GpuHandle.Slot, 0xFFFFFFFEu}};
        CheckEq(C.Frame(C.Passe, "GPU frustum").Gravacao, GpuMainViewOk, "frustum chain accepted");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect], 4, "four depth commands survive");
        C.LateCull = &Late;
        C.DepthDrawReadback = GpuResources::CreateReadbackBuffer(C.Device.Get(), C.View.DrawCounts()->GetDesc().Width);
        C.Rejected.emplace_back(C.R(C.IdOpaco[1]).GpuHandle.Slot, 0xFFFFFFFDu);
        CheckEq(C.Frame(C.Passe, "GPU current-frame HZB").Gravacao, GpuMainViewOk, "late chain accepted");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect], 3, "three commands survive HZB");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyOcclusionRejected], 1, "one occluded object");
        u32* DepthCounts = nullptr;
        Hr(C.DepthDrawReadback->Map(0, nullptr, reinterpret_cast<void**>(&DepthCounts)), "depth count map");
        CheckEq(DepthCounts[0] + DepthCounts[1], 4, "depth CB survives late CB recording");
        C.DepthDrawReadback->Unmap(0, nullptr);
        // Camera teleport: use a new current-frame VP, no history invalidation required.
        DepthCull.ViewProjection = Late.ViewProjection = Mat44::Translation({-3, 0, 0});
        C.Rejected.clear();
        for (const auto& R : C.Scene.Renderables())
            if (R.Id != C.IdOpaco[2]) C.Rejected.emplace_back(R.GpuHandle.Slot, 0xFFFFFFFEu);
        // Former offscreen object is behind HZB at the new position.
        C.Rejected.emplace_back(C.R(C.IdOpaco[2]).GpuHandle.Slot, 0xFFFFFFFDu);
        C.Frame(C.Passe, "teleport current frame");

        // Reverse-Z perspective, camera enclosed by B, actual near-plane crossing, jitter and
        // an odd dynamic resolution. Expectations remain literal, not a copy of the shader math.
        Place(C.IdOpaco[0], {0, 0, 0.15f}, 0.02f);
        Place(C.IdOpaco[1], {0, 0, 5});
        Place(C.IdOpaco[2], {10, 0, 5});
        Place(C.IdTroca[0], {0, 0, 0.1f}, 0.05f);
        Place(C.IdTroca[1], {0, 0, -5});
        Place(C.IdMascarado, {0, 0, 0.15f}, 0.02f);
        Place(C.IdOpacoB, {0, 0, 0}, 1.0f);
        Mat44 Projection = Mat44::PerspectiveFovReverseZLH(1.57079632679f, 1.0f, 0.1f, 100.0f);
        Projection.M[2][0] += 0.49f * 2.0f / 63.0f;
        Projection.M[2][1] -= 0.49f * 2.0f / 47.0f;
        DepthCull.ViewProjection = Late.ViewProjection = Projection;
        DepthCull.Width = Late.Width = 63; DepthCull.Height = Late.Height = 47;
        C.Rejected = {{C.R(C.IdOpaco[2]).GpuHandle.Slot, 0xFFFFFFFEu},
                      {C.R(C.IdTroca[1]).GpuHandle.Slot, 0xFFFFFFFEu},
                      {C.R(C.IdOpaco[1]).GpuHandle.Slot, 0xFFFFFFFDu}};
        C.Frame(C.Passe, "perspective jitter odd resolution camera inside near crossing");
        C.View.Release(C.Heap);
        C.Heap.Free(Srv);
        C.Drenar("culling end");
    }

    {
        FRig C;
        C.Construir(2, false, kGpuIndirectRasterClasses);
        C.Troca.TwoSided = true; C.Materials.MarkDirty();
        C.Montar(C.Instances.Capacity(), 2);
        CheckEq(C.Frame(C.PasseRaster,"three supported classes in the same stream").Gravacao,
            GpuMainViewOk,"three class consumers accepted");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],7,"four opaque, two two-sided and one masked command");
        CheckEq(C.UltimaCadeia.Contagens[0],3,"opaque pool zero count");
        CheckEq(C.UltimaCadeia.Contagens[1],1,"opaque pool one count");
        CheckEq(C.UltimaCadeia.Contagens[3],2,"two-sided commands in their own pool/class region");
        CheckEq(C.UltimaCadeia.Contagens[4],1,"masked command in its own region");
        CheckEq(C.Frame(C.Passe,"missing masked and two-sided consumers").Gravacao,
            GpuMainViewMissingClassConsumer,"missing class consumers refuse before recording");
        FGpuIndirectLayoutState Layout;
        Layout.Reserve(2);
        FGpuLayoutInputs In{C.Instances.PublishedMeta(),C.Materials.PublishedRows(),C.Meshes.PublishedRows(),
            2,C.Instances.LayoutInputsVersion(),C.Materials.LayoutInputsVersion(),C.Meshes.LayoutInputsVersion()};
        CheckEq(Layout.Refresh(In),GpuLayoutRefreshOk,"legacy class layout accepted");
        CheckEq(Layout.Layout().TotalCommands(),4,"legacy layout counts only opaque objects");
        const u32 Version = Layout.Layout().Version();
        In.PipelineClasses = kGpuIndirectRasterClasses;
        CheckEq(Layout.Refresh(In),GpuLayoutRefreshOk,"expanded class policy accepted");
        CheckEq(Layout.Layout().TotalCommands(),7,"mask alone rebuilds capacities for all classes");
        Check(Layout.Layout().Version()!=Version,"class policy belongs to the layout version key");
        C.Mascarado.Blend = true; C.Materials.MarkDirty();
        C.Frame(C.PasseRaster,"blend remains excluded even in the expanded class policy");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],6,"blend produces no command");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyNotEligible],1,"blend has one explicit policy rejection");
        C.View.Release(C.Heap);
    }

    {
        FRig C;
        C.Construir(8);
        C.Montar(C.Instances.Capacity(), 2);
        C.Independent = true;
        auto Put = [&](u64 Id, Vec3 Position, bool Dynamic, f32 Extent = 1.0f) {
            auto& R = C.R(Id);
            R.Transform.Position = Position;
            R.LocalAABBMin = {-Extent, -Extent, -Extent};
            R.LocalAABBMax = {Extent, Extent, Extent};
            R.Mobility = Dynamic ? EMobility::Dynamic : EMobility::Static;
            R.RefreshWorldBounds();
            C.Scene.BumpStaticCastersVersion(C.Indice(Id));
        };
        Put(C.IdOpaco[0], {0,0,0}, false, 0.1f); // too small
        Put(C.IdOpaco[1], {0,0,0}, true);
        Put(C.IdOpaco[2], {10,0,0}, false); // outside a side plane
        Put(C.IdTroca[0], {0,0,-100}, false); // behind light near: pancaking must retain
        Put(C.IdTroca[1], {10,0,0}, true);
        Put(C.IdOpacoB, {0,0,0}, false); // dragged static object becomes dynamic
        FGpuMainViewCull Static{};
        Static.Planes = {{{1,0,0,2}, {-1,0,0,2}, {0,1,0,2}, {0,-1,0,2}, {0,0,-1,4}, {}}};
        Static.PlaneCount = 5; Static.Mobility = 1; Static.MinCasterExtent = 0.5f;
        Static.ForcedDynamicSlot = C.R(C.IdOpacoB).GpuHandle.Slot;
        FGpuMainViewCull Dynamic = Static; Dynamic.Mobility = 2;
        C.Cull = &Static;
        C.Rejected = {{C.R(C.IdOpaco[0]).GpuHandle.Slot, 0xFFFFFFFBu},
                      {C.R(C.IdOpaco[1]).GpuHandle.Slot, 0xFFFFFFFCu},
                      {C.R(C.IdOpaco[2]).GpuHandle.Slot, 0xFFFFFFFEu},
                      {C.R(C.IdTroca[1]).GpuHandle.Slot, 0xFFFFFFFCu},
                      {C.R(C.IdOpacoB).GpuHandle.Slot, 0xFFFFFFFCu}};
        C.Frame(C.Passe, "static shadow view with no near-plane culling");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect], 1, "pancaked caster remains in static stream");
        Static.CompactSunView = Dynamic.CompactSunView = true;
        for (u32 I = 0; I < 130; ++I) {
            const u64 Id = C.Adicionar(&C.MalhaA, &C.Opaco);
            Put(Id, {100.0f + I,0,0}, (I & 1u) != 0u);
        }
        C.Instances.SetupForScene(C.Device.Get(), C.Heap, C.Scene);
        C.Montar(C.Instances.Capacity(), 2);
        D3D12_QUERY_HEAP_DESC Q{}; Q.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS; Q.Count = 1;
        const u64 Slots = C.View.SlotCapacity(), Batches = C.View.BatchCapacity();
        const u64 BaseBytes = Slots * (8u + 4u + 28u) + 12u +
            Batches * (12u + 3u * 4u) +
            (static_cast<u32>(GpuExpandCounterCount) + GpuClassifyOutcomeCount + GpuScatterCounterCount + 2u) * 4u;
        CheckEq64(C.View.ResidentBytes(), BaseBytes + Slots * 12u + 1060u,
            "CSM footprint includes pristine, compact and pass-mask arrays plus controls and four CBs");
        CheckEq64(C.View.UploadBytes(),std::max(Batches*4u,static_cast<u64>(GpuClassifyOutcomeCount)*4u)+
            6u*256u*2u*8u+2u*512u,"CSM upload footprint includes two fenced 400-byte mask CB slices");
        Hr(C.Device->CreateQueryHeap(&Q, IID_PPV_ARGS(&C.SecondViewQuery)), "sun shared expansion query");
        C.SecondViewStatistics = GpuResources::CreateReadbackBuffer(C.Device.Get(), sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
        C.LateCull = &Dynamic;
        C.DepthDrawReadback = GpuResources::CreateReadbackBuffer(C.Device.Get(), C.View.DrawCounts()->GetDesc().Width);
        C.Rejected = {{C.R(C.IdOpaco[0]).GpuHandle.Slot, 0xFFFFFFFCu},
                      {C.R(C.IdOpaco[2]).GpuHandle.Slot, 0xFFFFFFFCu},
                      {C.R(C.IdTroca[0]).GpuHandle.Slot, 0xFFFFFFFCu},
                      {C.R(C.IdTroca[1]).GpuHandle.Slot, 0xFFFFFFFEu},
                      {C.R(C.IdMascarado).GpuHandle.Slot, 0xFFFFFFFCu}};
        for (const auto& R : C.Scene.Renderables()) if (R.Transform.Position.X >= 100)
            C.Rejected.emplace_back(R.GpuHandle.Slot,
                R.Mobility == EMobility::Dynamic ? 0xFFFFFFFEu : 0xFFFFFFFCu);
        const auto WorkBefore = C.View.Stats();
        C.Frame(C.Passe, "independent static/dynamic shadow views");
        CheckEq64(C.View.Stats().SunSourceExpansions - WorkBefore.SunSourceExpansions,1,
            "two CSM views share exactly one pristine expansion");
        CheckEq64(C.View.Stats().SunViewsCompacted - WorkBefore.SunViewsCompacted,2,
            "each CSM view compacts its own planes and mobility");
        D3D12_QUERY_DATA_PIPELINE_STATISTICS* Pipeline = nullptr;
        Hr(C.SecondViewStatistics->Map(0,nullptr,reinterpret_cast<void**>(&Pipeline)), "sun compute invocations map");
        CheckEq64(Pipeline->CSInvocations, 2u * 192u + 3u * 64u + 2u,
            "second CSM view culls and compacts 137 candidates without expanding them again");
        C.SecondViewStatistics->Unmap(0,nullptr);
        u32* Counts = nullptr;
        Hr(C.DepthDrawReadback->Map(0, nullptr, reinterpret_cast<void**>(&Counts)), "shadow count map");
        CheckEq(Counts[0] + Counts[1], 1, "static view CB survives dynamic view recording");
        C.DepthDrawReadback->Unmap(0, nullptr);
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect], 2, "dynamic and dragged caster emitted exactly once");
        C.View.CollectFrame(1);
        Check(C.View.ViewCounters(0).Valid && C.View.ViewCounters(7).Valid, "idle views expose completed telemetry");
        CheckEq(C.View.ViewCounters(0).Classify[GpuClassifyIndirect], 1, "static telemetry independent of dynamic");
        CheckEq(C.View.ViewCounters(7).Classify[GpuClassifyIndirect], 2, "dynamic telemetry independent of static");
        CheckEq(C.View.ViewCounters(0).Expand[GpuExpandCounterExpanded],2,
            "static compaction retains one opaque and one masked after size/mobility/frustum");
        CheckEq(C.View.ViewCounters(0).Classify[GpuClassifySizeRejected],0,
            "static size rejection happens before classify");
        CheckEq(C.View.ViewCounters(7).Classify[GpuClassifyPassRejected],0,
            "dynamic mobility rejection happens before classify");
        FGpuSunPassMaskPlan Plan{};
        Put(C.IdTroca[0],{0,0,-100},false,0.3f); // full extent .6 passes the .5 cutoff
        Plan.ActiveViews=(1u<<0)|(1u<<7);Plan.ForcedDynamicSlot=Static.ForcedDynamicSlot;
        Dynamic.Planes[1].W=12; // distinct cascade volume: the dynamic x=10 caster now survives
        for(u32 I=0;I<5;++I) {
            Plan.Cascades[0].Planes[I]=Static.Planes[I];
            Plan.Cascades[3].Planes[I]=Dynamic.Planes[I];
        }
        Plan.Cascades[0].MinExtent=Static.MinCasterExtent;
        Plan.Cascades[3].MinExtent=Dynamic.MinCasterExtent;
        Static.SunPassMasks=Dynamic.SunPassMasks=&Plan;
        std::erase_if(C.Rejected,[&](const auto& Rejection){return Rejection.first==C.R(C.IdTroca[1]).GpuHandle.Slot;});
        const auto MaskWork=C.View.Stats();
        C.Frame(C.Passe,"shared sun pass masks with distinct cascade volumes");
        CheckEq64(C.View.Stats().SunMaskBuilds-MaskWork.SunMaskBuilds,1,"two CSM views build exactly one shared mask");
        CheckEq64(C.View.Stats().SunSourceExpansions-MaskWork.SunSourceExpansions,1,"shared masks expand the source once");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],3,"dynamic mask uses its own cascade volume and dragged bit");
        Hr(C.SecondViewStatistics->Map(0,nullptr,reinterpret_cast<void**>(&Pipeline)),"sun mask invocations map");
        CheckEq64(Pipeline->CSInvocations,192u+3u*64u+2u,
            "second CSM view only compacts masks; no expansion or bounds cull dispatch");
        C.SecondViewStatistics->Unmap(0,nullptr);
        Hr(C.DepthDrawReadback->Map(0,nullptr,reinterpret_cast<void**>(&Counts)),"sun mask first view count map");
        CheckEq(Counts[0]+Counts[1],1,"shared mask CB survives later views and rejected plan changes");
        C.DepthDrawReadback->Unmap(0,nullptr);
        // Bounds are read from the current publication; membership requires a fresh expansion.
        C.R(C.IdOpaco[1]).Transform.Position = {100,0,0}; C.R(C.IdOpaco[1]).RefreshWorldBounds();
        C.Scene.BumpTransformsVersion(C.Indice(C.IdOpaco[1]));
        C.Rejected.emplace_back(C.R(C.IdOpaco[1]).GpuHandle.Slot,0xFFFFFFFEu);
        const u64 NextPrepare = C.View.Stats().SunSourceExpansions;
        CheckEq(C.Frame(C.Passe,"new Prepare invalidates the shared sun expansion").Gravacao,
            GpuMainViewOk,"new Prepare publishes its updated mask view");
        CheckEq64(C.View.Stats().SunSourceExpansions - NextPrepare,1,"each active frame rebuilds its source once");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],2,"moving caster is removed from the dynamic view");
        C.Mostrar(C.IdOpaco[2],false);
        C.Frame(C.Passe,"candidate membership changes invalidate the cached CSM source");
        CheckEq(C.UltimaCadeia.Status,1,"changed membership publishes a valid CSM view");
        C.R(C.IdTroca[0]).RaytracingOnly = true;
        C.Scene.BumpTransformsVersion(C.Indice(C.IdTroca[0]));
        C.Frame(C.Passe,"raw expansion canary suppresses every CSM view sharing it");
        CheckEq(C.UltimaCadeia.Status,0,"CSM compaction cannot erase a source canary");
        for (u32 D : C.UltimaCadeia.Draw) CheckEq(D,0,"CSM source fault publishes zero draw counts");
        Hr(C.DepthDrawReadback->Map(0,nullptr,reinterpret_cast<void**>(&Counts)),"faulted CSM first view map");
        CheckEq(Counts[0]+Counts[1],0,"first CSM view also suppresses old valid commands on a source fault");
        C.DepthDrawReadback->Unmap(0,nullptr);
        C.View.Release(C.Heap);
        C.Drenar("shadow end");
    }

    {
        FRig C;
        C.Construir(39, true);
        C.Montar(C.Instances.Capacity(), 2);
        C.Independent = true;
        C.FirstView = 38; // final transition-cube face, not merely the first light
        auto Put = [&](u64 Id, Vec3 Position, f32 Extent = 0.1f) {
            auto& R = C.R(Id);
            R.Transform.Position = Position;
            R.LocalAABBMin = {-Extent,-Extent,-Extent}; R.LocalAABBMax = {Extent,Extent,Extent};
            R.RefreshWorldBounds(); C.Scene.BumpStaticCastersVersion(C.Indice(Id));
        };
        Put(C.IdOpaco[0], {0,0,2});
        Put(C.IdOpaco[1], {0,0,-2}); // inside sphere, behind perspective near
        Put(C.IdOpaco[2], {4,0,4}); // inside all planes, outside sphere
        Put(C.IdTroca[0], {3.5f,0,0.1f}, 0.25f); // overlaps the near plane
        Put(C.IdTroca[1], {20,0,2});
        Put(C.IdOpacoB, {0,0,4.01f}); // center outside radius; AABB still intersects
        Put(C.IdMascarado, {0,0,2});
        FGpuMainViewCull Local{};
        Local.PlaneCount = 6;
        Local.Planes = {{{1,0,0,10},{-1,0,0,10},{0,1,0,10},{0,-1,0,10},{0,0,1,-0.05f},{0,0,-1,10}}};
        Local.SphereEnabled = true; Local.LightSphere = {0,0,0,4};
        C.Cull = &Local;
        C.Rejected = {{C.R(C.IdOpaco[1]).GpuHandle.Slot,0xFFFFFFFEu},
                      {C.R(C.IdOpaco[2]).GpuHandle.Slot,0xFFFFFFFEu},
                      {C.R(C.IdTroca[1]).GpuHandle.Slot,0xFFFFFFFEu}};
        C.Frame(C.Passe, "local shadow six planes plus sphere");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],3,"local AABB/sphere intersection is conservative");
        Local.SharedSphereGroup = 4;
        C.SphereRejected = {C.R(C.IdOpaco[2]).GpuHandle.Slot, C.R(C.IdTroca[1]).GpuHandle.Slot};
        C.Frame(C.Passe, "compacted local sphere, with independent face near plane");
        CheckEq(C.UltimaCadeia.Expand[GpuExpandCounterExpanded], 5, "only sphere survivors enter face work");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],3,"compaction preserves the three literal casters");
        // Last transition spot: unlike a point, its single view can compact AFTER all planes.
        // The behind-near object is in the sphere, so only this ordering removes it pre-classify.
        C.FirstView = 8;
        Local.SharedSphereGroup = 13; Local.CompactSingleView = true;
        C.Frame(C.Passe, "spot compacts both sphere and six planes before classify");
        CheckEq(C.UltimaCadeia.Expand[GpuExpandCounterExpanded],4,"spot classify receives only spatial survivors");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyFrustumRejected],0,"spot classify does not repeat spatial rejection");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],3,"spot retains the same three literal casters");
        C.R(C.IdOpaco[1]).RaytracingOnly = true;
        C.Scene.BumpTransformsVersion(C.Indice(C.IdOpaco[1]));
        C.Frame(C.Passe, "spot compaction cannot hide a canary behind the near plane");
        CheckEq(C.UltimaCadeia.Status,0,"spot source canary suppresses the count buffer");
        for (u32 D : C.UltimaCadeia.Draw) CheckEq(D,0,"spot canary leaves no stale commands executable");
        C.R(C.IdOpaco[1]).RaytracingOnly = false;
        C.Scene.BumpStaticCastersVersion(C.Indice(C.IdOpaco[1]));
        FGpuMainViewCull SecondSpot = Local;
        SecondSpot.Planes[4] = {0,0,-1,-0.05f}; SecondSpot.Planes[5] = {0,0,1,10};
        C.SecondView = 7; C.LateCull = &SecondSpot;
        C.Rejected = {{C.R(C.IdOpaco[0]).GpuHandle.Slot,0xFFFFFFFEu},
                      {C.R(C.IdOpacoB).GpuHandle.Slot,0xFFFFFFFEu},
                      {C.R(C.IdMascarado).GpuHandle.Slot,0xFFFFFFFEu}};
        const u64 SpotsBefore = C.View.Stats().SphereCompactions;
        C.Frame(C.Passe, "two spot views cannot reuse a plane-filtered source even with the same key and sphere");
        CheckEq64(C.View.Stats().SphereCompactions - SpotsBefore,2,"each spot evaluates its own planes");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],2,"opposite spot retains its own two casters");
        FGpuMainViewCull PointView = SecondSpot; PointView.CompactSingleView = false;
        C.LateCull = &PointView;
        const u64 SpotThenPoint = C.View.Stats().SphereCompactions;
        C.Frame(C.Passe,"a point cannot reuse a preceding spot source with the same key and sphere");
        CheckEq64(C.View.Stats().SphereCompactions - SpotThenPoint,2,"spot source never seeds a point cache");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],2,"point recovers the caster excluded by the preceding spot");
        PointView.Planes = Local.Planes; C.Cull = &PointView; C.LateCull = &SecondSpot;
        const u64 PointThenSpot = C.View.Stats().SphereCompactions;
        C.Frame(C.Passe,"a spot must apply its own planes even after a point with the same key and sphere");
        CheckEq64(C.View.Stats().SphereCompactions - PointThenSpot,2,"spot never borrows a sphere-only point source");
        CheckEq(C.UltimaCadeia.Expand[GpuExpandCounterExpanded],2,"opposite spot compacts only its two survivors");
        C.Cull = &Local;
        C.LateCull = nullptr; C.FirstView = 38;
        Local.CompactSingleView = false; Local.SharedSphereGroup = 4;
        // More than two thread groups outside the sphere. Correct pixels alone cannot tell
        // DispatchIndirect(compact count) from dispatching every scene slot again.
        for (u32 I = 0; I < 130; ++I) {
            const u64 Id = C.Adicionar(&C.MalhaA, &C.Opaco);
            Put(Id, {100.0f + I, 0, 2}); C.SphereRejected.push_back(C.R(Id).GpuHandle.Slot);
        }
        C.Instances.SetupForScene(C.Device.Get(), C.Heap, C.Scene);
        C.Montar(C.Instances.Capacity(), 2);
        D3D12_QUERY_HEAP_DESC QueryDesc{};
        QueryDesc.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS; QueryDesc.Count = 1;
        Hr(C.Device->CreateQueryHeap(&QueryDesc, IID_PPV_ARGS(&C.SecondViewQuery)), "compact pipeline query");
        C.SecondViewStatistics = GpuResources::CreateReadbackBuffer(C.Device.Get(), sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
        FGpuMainViewCull Opposite = Local;
        Opposite.Planes[4] = {0,0,-1,-0.05f}; Opposite.Planes[5] = {0,0,1,10};
        C.LateCull = &Opposite; C.SecondView = 37;
        C.DepthDrawReadback = GpuResources::CreateReadbackBuffer(C.Device.Get(), C.View.DrawCounts()->GetDesc().Width);
        C.Rejected = {{C.R(C.IdOpaco[0]).GpuHandle.Slot,0xFFFFFFFEu},
                      {C.R(C.IdOpacoB).GpuHandle.Slot,0xFFFFFFFEu},
                      {C.R(C.IdMascarado).GpuHandle.Slot,0xFFFFFFFEu}};
        const u64 Before = C.View.Stats().SphereCompactions;
        C.Frame(C.Passe, "opposite faces reuse the immutable sphere list");
        CheckEq64(C.View.Stats().SphereCompactions - Before, 1, "two faces compact only once per light");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],2,"opposite face sees the caster rejected by the first face");
        D3D12_QUERY_DATA_PIPELINE_STATISTICS* Pipeline = nullptr;
        Hr(C.SecondViewStatistics->Map(0, nullptr, reinterpret_cast<void**>(&Pipeline)), "compact pipeline statistics map");
        CheckEq64(Pipeline->CSInvocations, 3u * 64u + 2u,
            "second face launches only one compact group per cull/classify/scatter, plus prepare/finalize");
        C.SecondViewStatistics->Unmap(0, nullptr);
        u32* Counts = nullptr;
        Hr(C.DepthDrawReadback->Map(0, nullptr, reinterpret_cast<void**>(&Counts)), "compact first-face count map");
        CheckEq(Counts[0] + Counts[1], 3, "first face remains independent of the opposite planes");
        C.DepthDrawReadback->Unmap(0, nullptr);

        FGpuLocalPassMaskPlan Plan{};
        Plan.BaseView = 33; Plan.LightSphere = Local.LightSphere;
        for (auto& Planes : Plan.Planes) Planes = Local.Planes;
        Plan.Planes[4] = Opposite.Planes; // views 38 and 37 exercise the final two face bits
        Local.LocalPassMasks = Opposite.LocalPassMasks = &Plan;
        const auto MaskBefore = C.View.Stats();
        const u32 MaskSlot = C.ProximoSlot;
        C.Frame(C.Passe, "shared point masks preserve both perspective faces");
        CheckEq64(C.View.Stats().LocalMaskBuilds - MaskBefore.LocalMaskBuilds, 1,
            "two point faces build exactly one shared mask");
        CheckEq64(C.View.Stats().SphereCompactions - MaskBefore.SphereCompactions, 1,
            "point masks still compact the sphere once");
        std::vector<u32> MaskValues(5);
        const auto& MaskBytes = C.Leituras[MaskSlot].Masks.Bytes;
        Check(MaskBytes.size() >= 20, "point mask readback contains every sphere survivor");
        if (MaskBytes.size() >= 20) {
            std::memcpy(MaskValues.data(), MaskBytes.data(), 20);
            std::sort(MaskValues.begin(), MaskValues.end());
            Check(MaskValues == std::vector<u32>{0x10, 0x2F, 0x2F, 0x2F, 0x3F},
                "point mask bits distinguish opposite faces and retain near-crossing bounds");
        }
        Hr(C.DepthDrawReadback->Map(0, nullptr, reinterpret_cast<void**>(&Counts)), "masked first-face count map");
        CheckEq(Counts[0] + Counts[1], 3, "point mask upload survives the second face");
        C.DepthDrawReadback->Unmap(0, nullptr);
        const u64 Slots = C.View.SlotCapacity(), Batches = C.View.BatchCapacity();
        const u64 BaseBytes = Slots * 40u + 12u + Batches * 24u +
            (static_cast<u32>(GpuExpandCounterCount) + GpuClassifyOutcomeCount + GpuScatterCounterCount + 2u) * 4u;
        CheckEq64(C.View.ResidentBytes(), BaseBytes + Slots * 12u + 1060u,
            "local footprint includes pristine source, compact slots and face masks");
        CheckEq64(C.View.UploadBytes(), std::max(Batches * 4u, static_cast<u64>(GpuClassifyOutcomeCount) * 4u) +
            6u * 256u * 2u * 39u + 768u * 2u * 39u,
            "local upload footprint includes a fenced 592-byte mask CB per bank");
        C.Frame(C.Passe, "new Prepare rebuilds point masks");
        CheckEq64(C.View.Stats().LocalMaskBuilds - MaskBefore.LocalMaskBuilds, 2,
            "point masks cannot survive a new Prepare");
        FGpuLocalPassMaskPlan OtherPlan = Plan;
        OtherPlan.BaseView = 27;
        // An unused face of light two differs too: one upload slice for all lights would
        // make light one observe light two's volume when the list finally executes.
        OtherPlan.Planes[5][4] = {0,0,-1,-0.05f};
        Opposite.LocalPassMasks = &OtherPlan;
        Opposite.SharedSphereGroup = 3; C.SecondView = 31;
        const u64 TwoLights = C.View.Stats().LocalMaskBuilds;
        C.Frame(C.Passe, "two queued point lights keep distinct mask CB banks");
        CheckEq64(C.View.Stats().LocalMaskBuilds - TwoLights, 2,
            "a different point light always rebuilds its mask");
        Hr(C.DepthDrawReadback->Map(0, nullptr, reinterpret_cast<void**>(&Counts)), "two-light first count map");
        CheckEq(Counts[0] + Counts[1], 3, "later light cannot overwrite an earlier light's mask CB");
        C.DepthDrawReadback->Unmap(0, nullptr);
        Hr(C.SecondViewStatistics->Map(0, nullptr, reinterpret_cast<void**>(&Pipeline)), "second-light pipeline map");
        CheckEq64(Pipeline->CSInvocations, 2u * 3u * 64u + 4u * 64u + 2u,
            "second point light skips the three raw expand groups");
        C.SecondViewStatistics->Unmap(0, nullptr);
        Opposite.LocalPassMasks = &Plan; Opposite.SharedSphereGroup = 4; C.SecondView = 37;
        Put(C.IdOpaco[0], {0,0,-2});
        std::erase_if(C.Rejected, [&](const auto& R) { return R.first == C.R(C.IdOpaco[0]).GpuHandle.Slot; });
        C.Frame(C.Passe, "point masks follow published bounds after movement");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect], 3,
            "moving through the near plane updates the opposite face mask");
        Put(C.IdOpaco[0], {0,0,2});
        C.Rejected.emplace_back(C.R(C.IdOpaco[0]).GpuHandle.Slot, 0xFFFFFFFEu);
        C.Frame(C.Passe, "restored point bounds publish before injecting a stale-candidate fault");
        C.R(C.IdOpaco[1]).RaytracingOnly = true;
        C.Scene.BumpTransformsVersion(C.Indice(C.IdOpaco[1]));
        Opposite.LocalPassMasks = &OtherPlan; Opposite.SharedSphereGroup = 3; C.SecondView = 31;
        C.Frame(C.Passe, "point masks cannot hide a raw broad-phase canary");
        CheckEq(C.UltimaCadeia.Status, 0, "shared point mask preserves broad-phase faults");
        for (u32 D : C.UltimaCadeia.Draw) CheckEq(D, 0, "faulted point mask publishes no draws");
        Hr(C.DepthDrawReadback->Map(0, nullptr, reinterpret_cast<void**>(&Counts)), "shared raw fault first-light map");
        CheckEq(Counts[0] + Counts[1], 0, "raw canary suppresses both different lights");
        C.DepthDrawReadback->Unmap(0, nullptr);
        C.R(C.IdOpaco[1]).RaytracingOnly = false;
        C.Scene.BumpStaticCastersVersion(C.Indice(C.IdOpaco[1]));
        Opposite.SharedSphereGroup = 4; C.SecondView = 37;
        Local.LocalPassMasks = Opposite.LocalPassMasks = nullptr;
        Opposite.LightSphere.W = 0;
        C.SphereRejected.clear(); C.Rejected.clear();
        for (const auto& R : C.Scene.Renderables()) C.SphereRejected.push_back(R.GpuHandle.Slot);
        const u64 Changed = C.View.Stats().SphereCompactions;
        C.Frame(C.Passe, "same key with a changed sphere rebuilds instead of reusing stale candidates");
        CheckEq64(C.View.Stats().SphereCompactions - Changed, 2, "changed sphere is never reused by key alone");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],0,"changed sphere excludes all distant boxes");
        C.LateCull = nullptr;
        Local.LightSphere.W = 1000;
        C.SphereRejected.clear(); C.Rejected.clear();
        for (const auto& R : C.Scene.Renderables())
            if (R.Id == C.IdOpaco[1] || R.Transform.Position.X > 10.0f)
                C.Rejected.emplace_back(R.GpuHandle.Slot,0xFFFFFFFEu);
        C.Frame(C.Passe,"compaction spans multiple waves and a partial final group");
        CheckEq(C.UltimaCadeia.Expand[GpuExpandCounterExpanded],137,"every retained wave contributes to the same compact list");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],4,"wide sphere retains the extra original caster");
        Local.LightSphere.W = 0;
        C.Rejected.clear();
        C.SphereRejected.clear();
        for (const auto& R : C.Scene.Renderables()) C.SphereRejected.push_back(R.GpuHandle.Slot);
        C.Frame(C.Passe,"zero-radius sphere is enabled, not silently disabled");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],0,"zero-radius sphere excludes distant AABBs");
        auto& Large = C.R(C.IdOpaco[0]);
        Large.Transform.Position = {100000016.0f,0,2};
        Large.LocalAABBMin = {-16,-0.1f,-0.1f}; Large.LocalAABBMax = {8,0.1f,0.1f};
        Large.RefreshWorldBounds(); C.Scene.BumpStaticCastersVersion(C.Indice(Large.Id));
        Local.LightSphere = {100000000.0f,0,2,2};
        Check(Large.AABBMin.X == Local.LightSphere.X,"large-origin fixture contains the light center");
        Local.Planes[0].W = Local.Planes[1].W = 1e9f;
        C.Rejected.clear();
        C.SphereRejected.clear();
        for(const auto& R:C.Scene.Renderables()) if(R.Id!=Large.Id)
            C.SphereRejected.push_back(R.GpuHandle.Slot);
        C.Frame(C.Passe,"sphere remains conservative after center/extent rounding at a large origin");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],1,"large-origin AABB containing the light is not rejected");
        C.R(C.IdOpaco[1]).RaytracingOnly = true;
        C.Scene.BumpTransformsVersion(C.Indice(C.IdOpaco[1])); // deliberately stale candidate list
        Opposite = Local; C.LateCull = &Opposite;
        C.Frame(C.Passe,"broad-phase canary suppresses every sharing face");
        CheckEq(C.UltimaCadeia.Status,0,"compaction cannot hide a broad-phase canary");
        for (u32 D : C.UltimaCadeia.Draw) CheckEq(D,0,"faulted compact source publishes zero draws");
        Hr(C.DepthDrawReadback->Map(0, nullptr, reinterpret_cast<void**>(&Counts)), "faulted first-face count map");
        CheckEq(Counts[0] + Counts[1],0,"first face is also suppressed by the source canary");
        C.DepthDrawReadback->Unmap(0, nullptr);
        C.View.Release(C.Heap);
        C.Drenar("local shadow end");
    }
    {
        FRig C; C.Construir(39, true); C.Montar(C.Instances.Capacity(), 2);
        C.Independent = true; C.FirstView = 32;
        FGpuMainViewCull Local{};
        Local.PlaneCount = 6; Local.SphereEnabled = true; Local.LightSphere = {0,0,0,100};
        Local.SharedSphereGroup = 0;
        Local.Planes = {{{1,0,0,10},{-1,0,0,10},{0,1,0,10},{0,-1,0,10},{0,0,1,10},{0,0,-1,10}}};
        C.Cull = &Local;
        D3D12_QUERY_HEAP_DESC Q{}; Q.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS; Q.Count = 1;
        Hr(C.Device->CreateQueryHeap(&Q, IID_PPV_ARGS(&C.SecondViewQuery)), "cross-owner pipeline query");
        C.SecondViewStatistics = GpuResources::CreateReadbackBuffer(C.Device.Get(), sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
        C.QueryFirstView = true;
        auto Invocations = [&]() {
            D3D12_QUERY_DATA_PIPELINE_STATISTICS* P = nullptr;
            Hr(C.SecondViewStatistics->Map(0, nullptr, reinterpret_cast<void**>(&P)), "cross-owner pipeline statistics map");
            const u64 N = P->CSInvocations; C.SecondViewStatistics->Unmap(0,nullptr); return N;
        };
        C.Frame(C.Passe, "cross-owner independent reference");
        const u64 IndependentWork = Invocations();
        CheckEq64(IndependentWork,6u*64u+2u,"reference query covers the six candidate dispatches and two serial steps");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],6,"reference actually contains six commands across two pools");
        const u64 Budget = C.View.ResidentBytes();
        C.SourceView.Initialize(C.Device.Get(), 8, FGpuIndirectMainView::EResources::Sun);
        C.SourceView.Setup(C.Device.Get(), C.Heap, C.Instances.Capacity(), 2);
        Local.ShadowSource = &C.SourceView;
        C.PrepareSource = true;
        C.Frame(C.Passe, "prepared source without a recorded view is not reusable");
        C.RecordSource = true; C.ExpectSourceImport = true;
        C.Frame(C.Passe, "CSM raw source feeds local lights despite an empty cascade");
        CheckEq64(IndependentWork, Invocations() + 64,
            "GPU query proves one raw expansion group removed from the local consumer");
        CheckEq(C.UltimaCadeia.Classify[GpuClassifyIndirect],6,"import preserves geometry hidden from the source cascade");
        CheckEq64(C.View.ResidentBytes(),Budget,"import uses existing scratch, without another per-slot allocation");
        C.PrepareSource = C.RecordSource = C.ExpectSourceImport = false;
        for (u32 I = 0; I < 3; ++I) C.Frame(C.Passe,"cached or disabled CSM cannot donate a previous frame");
        C.PrepareSource = C.RecordSource = true; C.SourceTicketOffset = 1;
        C.Frame(C.Passe,"different frame ticket stays independent");
        C.SourceTicketOffset = 0; C.SourceSlotOffset = 1;
        C.Frame(C.Passe,"different fenced slot stays independent");
        C.SourceSlotOffset = 0;
        FScene Other;
        for (const auto& R : C.Scene.Renderables()) Other.AddRenderable(R);
        CheckEq64(Other.StructureVersion(),C.Scene.StructureVersion(),"foreign scene deliberately has equal version numbers");
        C.SourceScene = &Other;
        C.Frame(C.Passe,"foreign scene with matching versions is not a source");
        C.SourceScene = nullptr; C.ExpectSourceImport = true;
        C.R(C.IdOpaco[1]).RaytracingOnly = true;
        C.Scene.BumpTransformsVersion(C.Indice(C.IdOpaco[1])); // stale producer, real raw canary
        C.Frame(C.Passe,"source canary survives the cross-owner copy");
        CheckEq(C.UltimaCadeia.Status,0,"imported raw canary suppresses all local commands");
        for(u32 N:C.UltimaCadeia.Draw) CheckEq(N,0,"imported canary cannot expose previous valid commands");
        C.SourceView.Release(C.Heap);
        C.ExpectSourceImport = false; C.PrepareSource = C.RecordSource = false;
        C.Frame(C.Passe,"released source stays independent");
        C.View.Release(C.Heap); C.Drenar("cross-owner end");
    }
    if (Failures == 0) std::cout << "  OK\n";
    return Failures == 0 ? 0 : 1;
} catch (const std::exception& E) {
    std::cerr << "Smile.GpuIndirectMainView: excecao -- " << E.what() << '\n';
    return 2;
}
