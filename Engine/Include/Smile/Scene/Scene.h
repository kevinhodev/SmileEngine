#pragma once

#include "Smile/Math/Math.h"
#include "Smile/Graphics/Resources/GpuMesh.h"
#include "Smile/Graphics/Resources/Material.h"
#include "Smile/Scene/GpuSceneHandle.h"
#include "Smile/Scene/Light.h"
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

namespace Smile {
    class FUploadQueue;
    struct FOpacityMicromapData;

    // Capacidade a alocar para uma cena de N renderaveis.
    //
    // Quatro grupos permanentes sao dimensionados pelo tamanho da cena: bounds/resultados do HiZ,
    // TLAS + uploads de instancia, identidade/remap temporal e o snapshot InstanceGeo da cena de
    // RT. O ObjectCB classico e um quinto grupo somente enquanto o fallback de transform esta
    // ativo. Dimensionar pelo N EXATO fazia o primeiro objeto criado no editor estourar todos de
    // uma vez e cair no re-setup completo (rebuild de BLAS + DDGI + MeshLights) a cada Ctrl+D.
    //
    // A folga tem de ser a MESMA nos consumidores desta politica: se um ficar mais apertado, ele
    // vira o gargalo e a folga dos outros nao serve para nada — o `NeedsResize` do Renderer
    // dispara pelo primeiro que estourar. Por isso a conta mora aqui, e nao replicada em cada
    // SetupForScene.
    //
    // O ObjectCB (512 B/entrada, com dois frames) e o antigo TransformBuffer temporal
    // (256 B/entrada) foram aposentados no caminho final da Fase 4. Nao os some ao footprint
    // corrente: a tabela canonica tem capacidade e telemetria proprias. A tabela historica por
    // escala e por HEAP continua em Docs/GPU-DRIVEN-PLAN.md, Fase 0.
    constexpr u32 SceneCapacityFor(u32 RenderableCount) {
        const u32 Slack = RenderableCount / 16u;
        return RenderableCount + (Slack > 64u ? Slack : 64u);
    }

    // Capacidade do remap slot -> indice do motion temporal.
    //
    // Cobre o POOL, e nao so a cena: os slots incluem os APOSENTADOS, entao aposentar e
    // realocar mantendo a mesma contagem viva faz o pool crescer sozinho. Medido: 8 vivos em
    // churn levam o pool a 88 com o remap parado em 72, e como o Collect devolve slots mas nao
    // renumera os sobreviventes, os 8 vivos ficam SEM mapeamento e assim continuam.
    //
    // Com a folga por cima, e nao colado no pool: colado, o proximo slot estoura de novo, e
    // como a reacao a isso e re-setup de cena inteira, cada edicao reconstruiria TLAS e GI.
    constexpr u32 SlotRemapCapacityFor(u32 SceneCapacity, u32 PoolCapacity) {
        return SceneCapacityFor(SceneCapacity > PoolCapacity ? SceneCapacity : PoolCapacity);
    }

    // A condicao de re-setup que a contagem de renderables NAO expressa.
    constexpr bool SlotRemapNeedsGrowth(u32 PoolCapacity, u32 RemapCapacity) {
        return RemapCapacity > 0 && PoolCapacity > RemapCapacity;
    }

    // Que TIPO de objeto um Id designa.
    //
    // O Id e unico em TODA a cena — mesh e luz saem do mesmo contador — mas as listas continuam
    // separadas e densas, que e o que o renderer percorre por frame. Este enum e a ponte entre as
    // duas coisas: o Id identifica, o Kind diz em qual lista procurar. Antes havia dois contadores
    // independentes, entao o numero 5 existia nas duas listas e um Id sozinho nao identificava
    // nada — quem quisesse guardar "este objeto" precisava carregar um par (tipo, indice) e todo
    // consumidor precisava saber tratar os dois casos.
    enum class ESceneObject : u8 { None = 0, Renderable, Light };

    // Onde uma identidade mora AGORA. O Index e cache: vale ate a lista mudar, e depois disso so
    // o Id continua valendo (e por isso que ele existe).
    struct FSceneObjectRef {
        u64          Id    = 0;
        ESceneObject Kind  = ESceneObject::None;
        u32          Index = 0;

        bool IsValid()      const { return Id != 0 && Kind != ESceneObject::None; }
        bool IsRenderable() const { return Kind == ESceneObject::Renderable; }
        bool IsLight()      const { return Kind == ESceneObject::Light; }
    };

    struct FTransform {
        Vec3 Position      = { 0.0f, 0.0f, 0.0f };
        Vec3 RotationEuler = { 0.0f, 0.0f, 0.0f };
        Vec3 Scale         = { 1.0f, 1.0f, 1.0f };

        Mat44 Matrix() const;
    };

    // Se o renderer pode assumir que este objeto estara no MESMO lugar no proximo frame.
    //
    // Nao e "ja foi movido alguma vez": um objeto arrastado no editor e depois solto volta a
    // ser estatico, e o que muda e que o cache de sombra dele precisa ser refeito uma vez. E
    // uma PROMESSA sobre o futuro, e e o que permite reaproveitar o shadow map entre frames em
    // vez de re-rasterizar a cena inteira — hoje 25% do frame na Bistro, com a camera parada.
    //
    // Estatico e o default porque cena importada e integralmente estatica; marcar o que se
    // move e a excecao. Mesma escolha da UE (Mobility, com Static default no editor) e da Flax
    // (StaticFlags, que vem todas ligadas). A Cry inverte — la a flag e
    // ERF_DYNAMIC_DISTANCESHADOWS, que EXCLUI o objeto do cache — mas o efeito e o mesmo.
    enum class EMobility : u8 { Static = 0, Dynamic };

    struct FRenderable {
        // Identidade ESTAVEL do editor (0 = ainda nao atribuida). O indice da lista continua
        // sendo endereco local de frame na TLAS/InstanceGeo/transforms; nao e identidade duravel.
        // Picking captura {GpuHandle, Id}; temporal e HiZ resolvem pelo handle daquele frame.
        u64         Id = 0;

        // Residencia GPU. Separada do Id (identidade de EDITOR) e da posicao na lista (ordem
        // AUTORAL): e a identidade que os quatro consumidores de GPU usam no lugar
        // do indice. Invalido significa "sem residencia" — a FScene ainda tem o objeto, mas
        // nada de GPU pode enderecar por ele.
        FGpuSceneHandle GpuHandle;

        std::string Name;
        FTransform  Transform;
        FGpuMesh*   Mesh     = nullptr;
        FMaterial*  Material = nullptr;
        // OMM depende do par geometria/material (UV + alpha + cutoff), nao apenas da malha.
        // shared_ptr faz instancias e duplicatas reaproveitarem o mesmo bake imutavel.
        std::shared_ptr<FOpacityMicromapData> OpacityMicromap;
        bool        Visible  = true;

        // De qual renderavel do .sscene este objeto veio (-1 = nenhum, ex.: proxy do terreno).
        // Uma COPIA herda o indice da fonte: e o que diz qual geometria recriar ao carregar.
        // Nao confundir com Id — aquele e identidade de sessao, esta e a origem no ASSET, e e o
        // unico jeito de a persistencia (.smap) falar de um objeto entre execucoes. O indice na
        // lista viva nao serve: apagar um objeto desloca todos os seguintes.
        i32         CookedIndex = -1;
        // Criado no EDITOR (duplicata), nao carregado do asset. Separa "o objeto 42 do cozido,
        // movido" de "uma copia do objeto 42", que salvam de formas diferentes.
        bool        Spawned = false;
        // So existe pro ray tracing (TLAS + tabelas de hit shading): fica FORA do raster,
        // prepass, CSM e picking. Uso: proxy do terreno (F3) — o terreno real rasteriza
        // pelo FTerrain, o proxy da o chao pro DDGI/ReSTIR/reflexoes.
        bool        RaytracingOnly = false;

        // Ver EMobility. Consumido pelo CSM; persistido no .smap quando difere do default.
        EMobility   Mobility = EMobility::Static;
        bool        FromInstancePage = false; // lifecycle belongs to the page

        // Caixa em espaco do OBJETO, como o cozido v7 a grava. E a fonte: nao muda quando o
        // objeto se move.
        Vec3        LocalAABBMin = { -1e9f, -1e9f, -1e9f };
        Vec3        LocalAABBMax = {  1e9f,  1e9f,  1e9f };

        // Caixa de MUNDO, derivada das duas de cima pelo Transform. E o que frustum culling,
        // HiZ, sombras locais e chuva leem — por isso vive como cache aqui em vez de ser
        // recalculada por frame para milhares de objetos.
        //
        // ⚠️ Quem muta o Transform TEM de chamar RefreshWorldBounds(). Antes da v7 dava para
        // remendar (o gizmo so translada, e translacao desloca a caixa exatamente), mas com
        // rotacao ou escala o remendo silenciosamente descreve outro volume.
        Vec3        AABBMin  = { -1e9f, -1e9f, -1e9f };
        Vec3        AABBMax  = {  1e9f,  1e9f,  1e9f };

        // Um ID de frame pode ter buracos: objetos ocultos/sem geometria nao entram na TLAS.
        // O mesmo predicado alimenta a tabela temporal; RaytracingOnly continua elegivel.
        FGpuSceneHandle RaytracingHandle() const {
            return Visible && Mesh && Mesh->IsValid() ? GpuHandle : FGpuSceneHandle{};
        }
        void RefreshWorldBounds();
    };

    // Logical pages refer to an authored prototype with shared resources. The
    // transform ordinal is stable across evictions, whereas resident IDs are not.
    struct FInstancePageBudget {
        u32 Pages = 0;
        u32 Instances = 0;
    };

    struct FInstancePageCameraPolicy {
        f32 CellSize = 64.0f;
        u32 LoadRadius = 1;
        u32 KeepRadius = 2;
        bool Enabled = false;
        bool AutomaticPublication = false;
        bool operator==(const FInstancePageCameraPolicy&) const = default;
    };

    struct FInstancePageCameraPlan {
        std::vector<u64> Admit;
        std::vector<u64> Evict;
        u32 CellsVisited = 0;
        u64 PagesVisited = 0;
        u32 ResidentsVisited = 0;
        bool Valid = false;
    };

    struct FInstancePageStats {
        u64 LogicalPages = 0;
        u64 LogicalInstances = 0;
        u32 ResidentPages = 0;
        u32 ResidentInstances = 0;
        u32 RetiringPages = 0;
        u32 RetiringInstances = 0;
        u64 BudgetRefusals = 0;
        u64 FenceRefusals = 0;
        u64 Evictions = 0;
        u64 CameraPlansBuilt = 0;
        u32 LastCollectVisits = 0;
        FInstancePageBudget Budget;
    };

    enum class EInstancePageResult : u8 {
        Applied, Unchanged, UnknownPage, MissingPrototype, OverBudget,
        WaitingForFences, SceneCapacity, InvalidResident, SceneUnavailable,
        RequiresExplicitPublication, GeometryPending, GeometryBudget, GeometryUnavailable
    };

    struct FInstancePageSource {
        u64 Prototype;
        u32 Instances;
        u64 Geometry;
    };

    struct FInstancePageChange {
        Vec3 Minimum;
        Vec3 Maximum;
    };

    class FScene;
    class FSceneInstancePages {
    public:
        bool Register(u64 Page, u64 Prototype, std::vector<FTransform> Transforms);
        bool SetBudget(FInstancePageBudget Budget);
        bool SetCameraPolicy(FInstancePageCameraPolicy Policy);
        // All origins in a spatial page belong to the same world cell. Explicitly
        // registered pages stay under manual control and still charge the budget.
        bool RegisterSpatial(u64 Page, u64 Prototype, std::vector<FTransform> Transforms);
        bool RegisterStreamedSpatial(u64 Page, u64 Geometry, std::vector<FTransform> Transforms);
        const FInstancePageCameraPlan& CameraPlan() const { return CameraPlan_; }
        bool AutomaticallyPublishes() const { return CameraPolicy_.Enabled && CameraPolicy_.AutomaticPublication; }
        std::optional<FInstancePageSource> Source(u64 Page) const;
        FInstancePageStats Stats() const { return Stats_; }
        std::span<const u64> ResidentIds(u64 Page) const;
        void Collect(const FGpuFenceSet& Completed) noexcept;

    private:
        friend class FScene;
        enum class EState : u8 { Logical, Resident, Retiring };

        struct FCell {
            i32 X, Y, Z;
            bool operator==(const FCell&) const = default;
        };
        struct FCellHash {
            size_t operator()(const FCell& Cell) const noexcept {
                size_t Hash = std::hash<i32>{}(Cell.X);
                for (i32 Coordinate : {Cell.Y, Cell.Z})
                    Hash ^= std::hash<i32>{}(Coordinate) + 0x9e3779b9u + (Hash << 6) + (Hash >> 2);
                return Hash;
            }
        };
        struct FPage {
            u64 Prototype = 0;
            std::vector<FTransform> Transforms;
            std::vector<u64> Residents;
            FGpuFenceSet Required;
            EState State = EState::Logical;
            std::optional<FCell> Cell;
            size_t CameraResidentIndex = 0;
            u64 Geometry = 0;
        };

        void Reset() noexcept {
            Pages_.clear();
            Retiring_.clear();
            Stats_ = {};
            CameraCells_.clear();
            CameraResidents_.clear();
            CameraResidentInstances_ = 0;
            CameraPolicy_ = {};
            CameraRevision_ = 0;
            InvalidateCameraPlan();
        }

        std::optional<FCell> CellFor(const Vec3& World) const;
        void InvalidateCameraPlan() noexcept {
            CameraPlan_.Admit.clear();
            CameraPlan_.Evict.clear();
            CameraPlan_.CellsVisited = 0;
            CameraPlan_.PagesVisited = 0;
            CameraPlan_.ResidentsVisited = 0;
            CameraPlan_.Valid = false;
        }
        const FInstancePageCameraPlan& PlanForCamera(const FScene& Scene, const Vec3& World);
        bool RegisterPage(u64 Page, u64 Prototype, u64 Geometry, std::vector<FTransform> Transforms);
        bool RegisterInCell(u64 Page, u64 Prototype, u64 Geometry, std::vector<FTransform> Transforms);
        EInstancePageResult Admit(FScene& Scene, u64 Page, FInstancePageChange& Change,
                                  const FRenderable* StreamedTemplate);
        EInstancePageResult Evict(FScene& Scene, u64 Page, const FGpuFenceSet& Required,
                                  FInstancePageChange& Change);

        std::unordered_map<u64, FPage> Pages_;
        std::vector<u64> Retiring_;
        FInstancePageStats Stats_;
        FInstancePageCameraPolicy CameraPolicy_;
        std::unordered_map<FCell, std::vector<u64>, FCellHash> CameraCells_;
        std::vector<u64> CameraResidents_;
        u32 CameraResidentInstances_ = 0;
        u64 CameraRevision_ = 0;
        u64 PlannedRevision_ = 0;
        u64 PlannedStructure_ = 0;
        FCell PlannedCell_{};
        FInstancePageCameraPlan CameraPlan_;
    };

    class FScene {
    public:
        FGpuMesh* AddMesh(ID3D12Device* Device, const FMesh& Mesh);

        std::vector<FGpuMesh*> AddMeshesBatch(ID3D12Device* Device, FUploadQueue& UploadQueue,
                                              const std::vector<FMesh>& Meshes);

        // Entra na lista com um Id novo (o Id que vier no argumento e ignorado, como no AddLight).
        FRenderable& AddRenderable(const FRenderable& Renderable);
        FSceneInstancePages& InstancePages() { return InstancePages_; }
        const FSceneInstancePages& InstancePages() const { return InstancePages_; }
        const FInstancePageCameraPlan& PlanInstancePages(const Vec3& Camera) {
            return InstancePages_.PlanForCamera(*this, Camera);
        }
        EInstancePageResult AdmitInstancePage(u64 Page, FInstancePageChange& Change,
                                              const FRenderable* StreamedTemplate = nullptr);
        EInstancePageResult EvictInstancePage(u64 Page, const FGpuFenceSet& Required, FInstancePageChange& Change);

        // Mutacao da ESTRUTURA da lista. Diferente de mexer num CAMPO de um renderavel que ja
        // existe: o indice de todos os que vem depois anda, e o indice e endereco de GPU (ver
        // FRenderable::Id). Estes metodos deixam a FScene consistente e o RENDERER desatualizado —
        // o caminho suportado com a cena carregada e Renderer::RemoveRenderable/DuplicateRenderable,
        // que fecham o ciclo do lado da GPU. A ordem dos sobreviventes e preservada.
        //
        // As fences sao EXIGIDAS, sem default. Sem elas a sincronia handle/renderavel ficaria
        // por convencao; com elas, a FScene nao consegue largar um renderavel sem aposentar o
        // handle dele. E um default {0,0} seria pior que nenhum: significaria "reusavel ja", em
        // silencio, que e exatamente o reuso cedo demais que o ticket existe para impedir.
        //
        // O valor tem de vir de uma FRONTEIRA DE SUBMISSAO (ver Renderer::CurrentFenceSet).
        bool         RemoveRenderable(u64 Id, const FGpuFenceSet& Required);
        FRenderable* DuplicateRenderable(u64 Id);

        FRenderable*       FindRenderable(u64 Id);
        const FRenderable* FindRenderable(u64 Id) const;
        int                IndexOfRenderable(u64 Id) const; // -1 = nao existe

        // Resolve uma identidade CAPTURADA NO PASSADO para a posicao de agora. Devolve -1 quando o
        // objeto nao existe mais, ou quando a residencia GPU dele ja foi para outro.
        //
        // Mora aqui, e nao no renderer, por dois motivos: e CPU pura (logo testavel sem device) e
        // e a mesma pergunta que todo consumidor com readback atrasado faz — o pick e o primeiro,
        // o HiZ vem depois.
        //
        // O ID e quem carrega o peso aqui: ele diz ONDE o objeto esta agora, e como Id nunca e
        // reciclado dentro da sessao (ver Clear), um objeto removido simplesmente nao resolve. So
        // com isso o pick ja para de trocar de objeto quando a lista anda.
        //
        // O HANDLE e guarda para o que o Id nao cobre, e vale dizer que HOJE ele e redundante NESTE
        // caminho -- removê-lo nao quebra nenhum teste de picking, porque o Id sozinho ja recusa o
        // removido. Ele existe por dois motivos concretos: consumidores SEM Id (o readback do HiZ
        // endereca por slot e nao tem identidade de editor) e um futuro caminho que aposente
        // residencia sem remover o renderavel, em que o Id resolveria para um objeto cuja
        // residencia ja e de outro.
        int ResolveCapturedIdentity(FGpuSceneHandle Handle, u64 Id) const;
        u64                IdAt(u32 Index) const;           // 0 = fora da lista

        // ATENCAO: a referencia e mutavel para o renderer editar CAMPOS (transform, Visible) sem
        // indirecao. push_back/erase por fora daqui deixa o mapa de Id podre — use os metodos
        // acima. O que ainda faz push_back direto e a lista de LUZES, que tem indice proprio.
        std::vector<FRenderable>&       Renderables()       { return RenderableList; }
        const std::vector<FRenderable>& Renderables() const { return RenderableList; }

        FLight& AddLight(const FLight& Light);

        // Malhas GPU vivas na cena. Contagem apenas: a biblioteca e privada de proposito (o dono
        // e o FScene), e a telemetria precisa do denominador, nao dos ponteiros.
        u32 MeshCount() const { return static_cast<u32>(MeshLibrary.size()); }

        std::vector<FLight>&       Lights()       { return LightList; }
        const std::vector<FLight>& Lights() const { return LightList; }

        // Proxima identidade livre, COMUM a meshes e luzes. Nunca devolve 0 (0 = "sem
        // identidade"). O editor faz push_back direto na lista de luzes, entao quem consome
        // (renderer) atribui pra quem chegou com Id 0 — nao da pra centralizar tudo no AddLight.
        u64 AllocObjectId() { return ++NextObjectId_; }

        // Resolve uma identidade sem que o chamador precise saber de que tipo ela e. Devolve um
        // ref invalido se o Id nao existe (inclusive para Id 0).
        FSceneObjectRef FindObject(u64 Id) const;

        void Clear(const FGpuFenceSet& Required);

        // Versao dos transforms dos renderables — quem muta transform (gizmo do editor)
        // bumpa; o Renderer compara por frame p/ reconstruir SO a TLAS (BLAS intactos).
        //
        // A sobrecarga com indice acrescenta a DICA de quem mudou, consumida pelo produtor da GPU
        // scene (Fase 4): com ela, um objeto arrastado reescreve uma linha da tabela canonica em
        // vez de a cena inteira ser revarrida. A versao SEM argumento continua valida e continua
        // correta — ela invalida a dica, e o produtor cai na varredura completa.
        //
        // A direcao do erro e deliberada e e o ponto do desenho: esquecer de passar o indice custa
        // trabalho a mais, nunca uma linha desatualizada. Nao ha como bumpar sem uma das duas
        // coisas acontecer.
        u64  TransformsVersion() const { return TransformsVersion_; }
        void BumpTransformsVersion()   { ++TransformsVersion_; DirtyHintComplete_ = false; }
        void BumpTransformsVersion(u32 RenderableIndex) {
            ++TransformsVersion_;
            HintRenderableDirty(RenderableIndex);
        }

        // Versao da ESTRUTURA — muda quando a lista ganha ou perde um renderavel. Separada da
        // de transforms de proposito: aquela pede rebuild da TLAS (barato, por frame), esta pede
        // que TODO cache indexado por indice seja remapeado ou descartado. Um objeto que anda
        // bumpa so a primeira; um objeto que nasce ou morre bumpa as duas.
        u64  StructureVersion() const { return StructureVersion_; }

        // Versao do conjunto ESTATICO de casters. Terceira versao porque as tres respondem a
        // perguntas diferentes e tem custos diferentes: transform pede rebuild da TLAS (barato,
        // por frame), estrutura pede remapear caches indexados por indice, e esta pede
        // RE-RASTERIZAR o shadow map cacheado — a mais cara das tres, e por isso a que menos
        // pode ser bumpada por engano.
        //
        // Bumpa quando algo que o mapa estatico contem muda: um estatico se move, aparece,
        // some, e ocultado, ou troca de mobilidade. NAO bumpa quando um DINAMICO se move, que
        // e o caso comum e justamente o que o cache tolera sem refazer nada.
        u64  StaticCastersVersion() const { return StaticCastersVersion_; }
        void BumpStaticCastersVersion()   { ++StaticCastersVersion_; DirtyHintComplete_ = false; }
        void BumpStaticCastersVersion(u32 RenderableIndex) {
            ++StaticCastersVersion_;
            HintRenderableDirty(RenderableIndex);
        }

        // === Dica de quem mudou (Fase 4 do GPU-DRIVEN-PLAN) =====================================
        //
        // As tres versoes acima dizem QUE algo mudou; esta lista diz QUEM. Sem ela o produtor da
        // tabela canonica precisa revarrer todos os renderaveis a cada bump — e num arraste de
        // gizmo isso e por frame, com a cena inteira, para reescrever uma linha.
        //
        // ⚠️ UM consumidor: FGpuSceneInstanceTable::PrepareFrame. A lista e uma caixa de correio
        // que se esvazia no PrepareFrame. O cache de draws copia os avisos antes disso
        // e os guarda ate que BuildDrawLists possa atualizar a particao.
        //
        // Edits use scene indices. Page compaction translates surviving indices
        // and drops hints for deleted rows. Page additions use object IDs so
        // several page mutations can compose before this mailbox is consumed.
        // A removed row is keyed by slot because its object ID no longer resolves.
        bool DirtyHintComplete() const { return DirtyHintComplete_; }
        std::span<const u32> DirtyRenderableHints() const { return DirtyRenderables_; }
        std::span<const u64> AddedPageRenderableIds() const { return AddedPageRenderableIds_; }
        std::span<const u32> RetiredPageSlots() const { return RetiredPageSlots_; }
        static constexpr u32 kNoChangedPageIndex = ~0u;
        u32 FirstChangedPageIndex() const { return FirstChangedPageIndex_; }
        void ConsumeDirtyRenderableHints() {
            DirtyRenderables_.clear();
            AddedPageRenderableIds_.clear();
            RetiredPageSlots_.clear();
            FirstChangedPageIndex_ = kNoChangedPageIndex;
            DirtyHintComplete_ = true;
        }

        // Residencia GPU dos renderaveis. Mora aqui, ao lado do RenderableIndexById_ e do
        // NextObjectId_, porque e a mesma familia de coisa: identidade que precisa sobreviver a
        // mudancas da lista. E persiste pelo mesmo argumento que ja esta escrito no Clear() para o
        // NextObjectId_ — reusar identidade dentro da sessao faz uma referencia velha apontar em
        // silencio para outro objeto.
        FGpuSceneSlots&       GpuSlots()       { return GpuSlots_; }
        const FGpuSceneSlots& GpuSlots() const { return GpuSlots_; }

    private:
        friend class FSceneInstancePages;
        bool AppendPageRenderables(std::span<FRenderable> Batch, std::span<u64> Ids);
        bool RemovePageRenderables(std::span<const u64> Ids, const FGpuFenceSet& Required,
                                   FInstancePageChange& Change);
        void MarkRenderableStructureChanged();
        void BumpRenderableStructureVersions();
        void RebuildRenderableIndex();

        // Teto da caixa de correio. Acima dele a dica deixa de valer a pena: varrer a cena uma vez
        // custa menos que carregar uma lista maior que ela, e um bug de marcacao repetida nao pode
        // fazer a lista crescer sem limite. Estourar cai na varredura completa, que e o desfecho
        // conservador de sempre.
        static constexpr size_t kMaxDirtyHints = 4096;

        void HintRenderableDirty(u32 RenderableIndex) {
            if (!DirtyHintComplete_) return; // ja invalidada; nao adianta acumular
            if (DirtyRenderables_.size() >= kMaxDirtyHints) {
                DirtyHintComplete_ = false;
                DirtyRenderables_.clear();
                return;
            }
            DirtyRenderables_.push_back(RenderableIndex);
        }

        std::vector<std::unique_ptr<FGpuMesh>> MeshLibrary;
        std::vector<FRenderable>               RenderableList;
        std::vector<FLight>                    LightList;
        // Id -> indice em RenderableList. Reconstruido inteiro na remocao (a lista e densa e
        // ordenada, entao remover desloca a cauda); no add so cresce. Custo O(n) so em acao de
        // editor, nunca por frame — nada no caminho de frame consulta por Id.
        std::unordered_map<u64, u32>           RenderableIndexById_;
        u64                                    TransformsVersion_ = 0;
        u64                                    StructureVersion_  = 0;
        u64                                    StaticCastersVersion_ = 0;
        // Comeca COMPLETA e vazia: uma cena recem-construida nao tem nada sujo. O primeiro
        // PrepareFrame varre assim mesmo, porque compara as versoes com ~0ull.
        std::vector<u32>                       DirtyRenderables_;
        std::vector<u64>                       AddedPageRenderableIds_;
        std::vector<u32>                       RetiredPageSlots_;
        u32                                    FirstChangedPageIndex_ = kNoChangedPageIndex;
        bool                                   DirtyHintComplete_ = true;
        // UM contador para os dois tipos. Ver ESceneObject.
        u64                                    NextObjectId_      = 0;
        // NAO e resetado no Clear, pela mesma razao do NextObjectId_. Ver o comentario la.
        FGpuSceneSlots                         GpuSlots_;
        FSceneInstancePages                    InstancePages_;
    };
}
