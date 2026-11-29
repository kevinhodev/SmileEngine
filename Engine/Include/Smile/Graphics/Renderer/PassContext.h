#pragma once

#include <d3d12.h>
#include <span>
#include <vector>
#include "Smile/Core/Types.h"
#include "Smile/Math/Math.h"
#include "Smile/Graphics/Renderer/FrameContext.h"
#include "Smile/Graphics/Scene/GpuRasterFallback.h"
#include "Smile/Graphics/GI/IndirectPolicy.h"

// O QUE UMA FASE DE GRAVACAO RECEBE.
//
// O FrameContext.h resolveu "qual e o estado do frame" (modos, camera, luz, ambiente). Isto aqui
// resolve o problema irmao e distinto: "o que uma fase precisa TER EM MAOS para gravar". Sao os
// ~10 locais de nivel 0 do RenderFrame com vida longa — medidos, nao chutados: o CommandList vive
// por 2009 linhas, o Viewport por 1745, o Scissor por 1715, o DSV por 1456, o ObjectCBBase por
// 913 e a lista de visiveis por 859. Enquanto eles forem locais, nenhuma fase pode virar metodo.
//
// O que NAO entra aqui e tao importante quanto o que entra. Ficaram de fora ~20 locais de vida
// curta (as 6 planos do frustum, os jobs de sombra local, os flags do visualizador de debug, o
// PostInput do resolve): eles pertencem a UMA fase e viajam com ela. Inchar o contexto com esses
// transformaria o God object em God struct — que e exatamente a armadilha que fez a Smile recusar
// o RDG (ver a nota de desenho no RenderPass.h).
namespace Smile {

    class FTextureSRVHeap;
    class FGpuProfiler;
    class FMaterial;
    class FGpuMesh;
    struct FRenderable;
    struct FSceneTargets;

    // Um renderavel aceito para este frame: passou pelos filtros baratos (visivel, malha valida,
    // nao e so-RT) e ja tem o ObjectConstants escrito no slot. SEM culling de camera — e a lista
    // que os casters de sombra e o mapa de oclusao de chuva percorrem, porque o que esta fora da
    // tela ainda projeta sombra e ainda tapa a chuva.
    struct FDrawItem {
        const FRenderable* R          = nullptr;
        FMaterial*         Mat        = nullptr;
        u32                Slot       = 0; // indice no ObjectCB deste frame em voo
        u32                SceneIndex = 0; // indice em Scene.Renderables()
        u32                MaterialRow = ~0u;
        u8                 MainReason = GpuRasterMissingInstance;
        u8                 ShadowReason = GpuRasterMissingInstance;
        bool               ShadowCaster = false;
        bool               DynamicCaster = false;
    };

    // O subconjunto que a CAMERA ve: frustum + oclusao HZB aplicados, ordenado front-to-back.
    // E a lista do z-prepass, do G-buffer e dos translucidos.
    struct FVisibleItem {
        const FRenderable* R          = nullptr;
        FMaterial*         Mat        = nullptr;
        f32                Dist       = 0.0f; // AO QUADRADO — so serve para ordenar
        u32                Slot       = 0;
        u32                SceneIndex = 0;
    };

    // The selected mesh and its current published transform, for the post-process outline.
    struct FSelectionDraw {
        static constexpr u32 kNoSlot = 0xFFFFFFFFu;
        u32             Slot       = kNoSlot;
        const FGpuMesh* Mesh       = nullptr;
        FMaterial*      Mat        = nullptr;
        Mat44           Model      = Mat44::Identity();
        int             Renderable = -1;    // indice em Scene.Renderables(); -1 = nada
    };

    // A imagem que o pos-processamento consome. Sai do resolve (TAA, upscaler ou nada) e pode
    // ainda ser trocada pelo heatmap de flicker. NAO entra no FPassContext: nasce e morre entre
    // duas fases vizinhas, e o criterio deste header e vida longa.
    struct FPostInput {
        ID3D12Resource* Texture = nullptr;
        u32             SRVSlot = 0;
    };

    // Montado uma vez por frame e passado a cada fase. Os ponteiros para o estado resolvido sao
    // nao-donos e apontam para locais do RenderFrame, que sobrevivem a fase inteira.
    //
    // BuildDrawLists attaches the raster lists after binding. Full and shadow lists borrow
    // either the scene cache or this frame's scratch. Camera-sorted items are frame-owned.
    struct FPassContext {
        // --- Gravacao ------------------------------------------------------------------
        ID3D12GraphicsCommandList* Cmd      = nullptr;
        ID3D12Device*              Device   = nullptr;
        FTextureSRVHeap*           SRVHeap  = nullptr;
        FGpuProfiler*              Profiler = nullptr;

        // --- Frame ----------------------------------------------------------------------
        u32 FrameSlot    = 0;
        u32 RenderWidth  = 0;
        u32 RenderHeight = 0;
        u32 OutputWidth  = 0;
        u32 OutputHeight = 0;

        // --- Estado resolvido (FrameContext.h) -------------------------------------------
        const FFrameModes*    Modes   = nullptr;
        const FFrameView*     View    = nullptr;
        const FFrameLighting* Light   = nullptr;
        const FFrameAmbient*  Ambient = nullptr;
        // Politica do indireto deste frame (IndirectPolicy.h). Viaja pelo contexto em vez de ser
        // reperguntada por call site: a invariante (2)+(3) e "resolver UMA vez e distribuir o
        // mesmo valor", e um call site que chamasse `DDGISurfaceAvailable()` de novo poderia
        // responder outra coisa se algum insumo mudasse no meio do frame — e a captura sairia
        // descrevendo uma politica diferente da que rendeu a imagem.
        const FEffectiveIndirectPolicy* Policy = nullptr;

        // --- Alvos e binding -------------------------------------------------------------
        FSceneTargets*              Targets      = nullptr;
        D3D12_GPU_VIRTUAL_ADDRESS   FrameCB      = 0; // FrameConstants deste slot
        D3D12_GPU_VIRTUAL_ADDRESS   ObjectCBBase = 0; // base do ObjectCB; somar Slot * stride
        D3D12_CPU_DESCRIPTOR_HANDLE DSV{};
        D3D12_VIEWPORT              Viewport{};       // res de render CHEIA — os passes que
        D3D12_RECT                  Scissor{};        // mudam (meia-res) restauram daqui
        // A cadeia expand/classify/scatter/finalize foi gravada e os passes deste frame devem
        // consumir os opacos elegiveis por ExecuteIndirect. Falso = caminho CPU inteiro.
        bool                        GpuIndirectMainView = false;
        bool                        GpuCulling = false;
        bool                        GpuTemporalDepth = false;
        bool                        GpuIndirectSun = false;
        bool                        GpuIndirectLocal = false;

        // Fence da fila de COMPUTE assincrona. 0 = o DDGI rodou na fila direta neste frame (async
        // desligado, ou relocacao de sondas pedindo ordem estrita). Diferente do resto do
        // contexto, este campo e ESCRITO por uma fase e lido por outras duas — quem submete o
        // DDGI, quem espera por ele antes de consumir o atlas, e o fim do frame, que decide se a
        // janela de stats mostra a linha de compute. RebuiltTlas acompanha a gravacao
        // ate EndFrame para so aposentar BLAS apos submeter a TLAS substituta.
        u64 AsyncGIFence = 0;
        bool RebuiltTlas = false;

        // --- Listas de draw (2a etapa: BuildDrawLists) ------------------------------------
        std::span<const FDrawItem> All;        // sem cull de camera
        std::vector<FDrawItem>    AllScratch;  // source for the classic path
        std::vector<FVisibleItem> Visible;     // frustum + HZB, front-to-back
        // Quando o main view indireto esta ativo, contem somente o complemento que a GPU nao
        // emite. E montada junto do culling: os passes CPU ficam proporcionais as excecoes, sem
        // uma segunda varredura sobre todos os visiveis apenas para descobrir o que devem pular.
        std::vector<FVisibleItem> CpuFallback;
        // Shadow complement. A rejected indirect chain can still consume All.
        std::span<const FDrawItem> ShadowCpuFallback;
        std::vector<FDrawItem> ShadowFallbackScratch;
        u32 SunIndirectStatic = 0, SunIndirectDynamic = 0;
        u32 LocalIndirectCandidates = 0;
        FSelectionDraw            Selection;

        // Endereco do ObjectConstants de um item. O `* 256` do ObjectConstants e o stride real;
        // recebe-lo evita este header ter de conhecer o layout.
        D3D12_GPU_VIRTUAL_ADDRESS ObjectCB(u32 Slot, u64 Stride) const {
            return ObjectCBBase + static_cast<u64>(Slot) * Stride;
        }
    };
}
