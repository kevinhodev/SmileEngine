#include "Smile/Graphics/Renderer/Renderer.h"
#include "Smile/Scene/CapturedIdentity.h"
#include "Smile/Graphics/Renderer/RendererCaptureState.h"
#include "Smile/Graphics/Renderer/RendererFrameState.h"
#include "Smile/Graphics/Renderer/RendererSceneState.h"
#include "Smile/Graphics/Backend/RenderBackend.h"
#include "Smile/Input/CameraInput.h"
#include "Smile/Graphics/Resources/GpuMesh.h"
#include "Smile/Graphics/Backend/D3D12/GpuResources.h"
#include "Smile/Graphics/Renderer/RenderSettings.h"
#include "Smile/Graphics/RayTracing/OpacityMicromap.h"
#include "Smile/Graphics/Water/OceanSpectrum.h"
#include "Smile/Graphics/RayTracing/RTMasks.h" // kRTMaskShadowFull: mascara dos shadow rays de direta local
#include "Smile/Graphics/Backend/D3D12/Barriers.h"
#include "Smile/Graphics/Resources/Mesh.h"
#include "Smile/Graphics/Renderer/DepthConfig.h"
#include "Smile/Graphics/RayTracing/RayEpsilons.h"
#include "Smile/Core/HResultCheck.h"
#include "Smile/Core/Logger.h"
#include <cstring>
#include <unordered_set>
#include <vector>
#include <algorithm>
#include <exception>
#include <functional>
#include <cmath>
#include <chrono>
#include <cstdlib>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

namespace Smile {
    namespace {
        // O que a reversao de entradas de bake FARA com o material, decidido sem mutar nada.
        //
        // Existe separado porque as duas metades acontecem em momentos diferentes: o conjunto de
        // BLAS exigido depende do estado FINAL do material (um que volta a opaco passa a precisar
        // do BLAS opaco), mas a mutacao so pode acontecer depois do passo falivel. A regra em si
        // mora no FOpacityMicromapData, para as duas consultas nao poderem divergir.
        bool OmmRevertKeepsAlphaTest(const FMaterial& _Material,
                                     const FOpacityMicromapData* _Existing) {
            return _Existing && _Existing->CanRestoreAlphaTestFor(_Material.Albedo);
        }
    }

    FScene& Renderer::GetScene() { return SceneState->Scene; }

    u32 Renderer::GetSceneRenderableCount() const {
        return static_cast<u32>(SceneState->Scene.Renderables().size());
    }

    void Renderer::SetDraggingRenderable(u64 _Id) {
        SceneState->DraggingRenderableId = _Id;
    }

    u64 Renderer::GetDraggingRenderable() const {
        return SceneState->DraggingRenderableId;
    }

    void Renderer::RebuildGIVolume() {
        SetupGIForScene(SceneState->BoundsMin, SceneState->BoundsMax);
    }

    Vec3 Renderer::GetCameraPos() const { return SceneState->Camera.GetPosition(); }
    f32 Renderer::GetPitch() const { return SceneState->Camera.GetPitch(); }
    f32 Renderer::GetYaw() const { return SceneState->Camera.GetYaw(); }

    Vec3 Renderer::GetCameraRight() const {
        const Mat44 View = SceneState->Camera.GetViewMatrix();
        return Vec3{ View.M[0][0], View.M[1][0], View.M[2][0] };
    }

    bool Renderer::LoadTerrain(const FTerrainDesc& _Desc) {
        return Terrain.Load(Backend->Device.Native(), Backend->UploadQueue, Backend->SRVHeap, _Desc);
    }

    bool Renderer::BeginBindlessMaterials(ID3D12GraphicsCommandList* _CommandList) const {
        if (!UseBindlessMaterials || !BindlessMaterialsReady()) return false;
        // A tabela pode nao existir ainda: cena vazia, ou o primeiro frame depois de um load em
        // que o RebuildSceneTables nao rodou. Sem ela nao ha descritor para publicar, e um
        // 0xFFFFFFFF na constante de root viraria ResourceDescriptorHeap invalido no shader.
        if (!MaterialTable.IsBuilt()) return false;

        // Uma escrita por PASSE. A linha (offset 1) e o unico estado por draw que sobra.
        _CommandList->SetGraphicsRoot32BitConstant(FPipelineState::kMaterialRootIndex,
                                                   MaterialTable.Srv(), 0);
        return true;
    }

    void Renderer::SetupTransformBinding(FDrawSubmitCache& _Submit, bool _Bindless,
                                         D3D12_GPU_VIRTUAL_ADDRESS _ObjectCBBase) {
        _Submit.TransformBindless       = _Bindless;
        _Submit.TransformRootIndex      = FPipelineState::kObjectCBRootIndex;
        _Submit.DrawConstantsRootIndex  = FPipelineState::kMaterialRootIndex;
        _Submit.ObjectCBBase            = _ObjectCBBase;
        _Submit.ObjectCBStride          = sizeof(ObjectConstants);
    }

    bool Renderer::BeginBindlessTransforms(ID3D12GraphicsCommandList* _CommandList,
                                           u32 _FrameSlot) const {
        if (!UseBindlessTransforms || !BindlessTransformsReady()) return false;
        // Sem tabela nao ha descritor, e um 0xFFFFFFFF na constante de root viraria um
        // ResourceDescriptorHeap invalido dentro do vertex shader — mesma razao do material.
        if (!InstanceTable.IsBuilt() || !ViewMatricesCB) return false;

        // Quatro escritas por PASSE. O slot da instancia (offset kRootConstInstanceSlot) e o
        // unico estado por draw que sobra no vertex shader, e quem o escreve e a submissao.
        _CommandList->SetGraphicsRoot32BitConstant(FPipelineState::kMaterialRootIndex,
                                                   InstanceTable.TransformSrv(),
                                                   FPipelineState::kRootConstTransformTable);
        _CommandList->SetGraphicsRoot32BitConstant(FPipelineState::kMaterialRootIndex,
                                                   InstanceTable.PrevTransformSrv(),
                                                   FPipelineState::kRootConstPrevTransform);
        // b2: no caminho classico este mesmo parametro carrega o ObjectCB do item; aqui ele
        // carrega as tres matrizes do passe, amarradas UMA vez.
        _CommandList->SetGraphicsRootConstantBufferView(
            FPipelineState::kObjectCBRootIndex,
            ViewMatricesCB->GetGPUVirtualAddress() +
                static_cast<u64>(_FrameSlot % FCommandQueue::kFramesInFlight) *
                    sizeof(FGpuViewMatricesSlice));
        return true;
    }

    bool Renderer::RepublishMaterialTextures(FMaterial& _Material) {
        if (!Initialized || !_Material.IsFinalized()) return false;

        // SEM DRENO — e essa e a mudanca da Fase 3.
        //
        // O descritor mora no heap SHADER-VISIBLE. Ate aqui a troca de textura o reescrevia NO
        // LUGAR, e a unica defesa possivel era drenar as duas filas antes: uma command list ja
        // submetida que referencie o slot ainda vai le-lo quando a GPU chegar la, e reescreve-lo
        // enquanto isso e modificar descritor em uso — comportamento indefinido, nao "textura
        // errada por um frame". Custava um stall completo por troca de textura.
        //
        // Agora o material PUBLICA outro range com os oito descritores e devolve o antigo, que
        // fica aposentado ate as duas filas passarem. Ninguem reescreve nada em uso; o custo vira
        // oito descritores em espera. A base nova suja a linha canonica do material (o
        // `TextureBase` faz parte dela), e o MarkMaterialRTStateDirty que o editor ja levanta
        // nesta mesma edicao a sobe no proximo frame.
        //
        // O `CurrentFenceSet` — ultimos valores SUBMETIDOS — e a captura certa porque edicao de
        // editor acontece entre frames, com a command list fechada; e a mesma fronteira que o
        // RemoveRenderable ja usa para aposentar slot de cena.
        u32 OldTable = FMaterial::kInvalidDescriptorTable;
        if (!_Material.RepublishTextureTable(Backend->Device.Native(), Backend->SRVHeap, OldTable))
            return false;
        if (OldTable != FMaterial::kInvalidDescriptorTable)
            Backend->SRVHeap.FreeDeferred(OldTable, kMaterialTextureSlots, CurrentFenceSet());
        return true;
    }

    // O build libera recursos ainda usados por ambas as filas; drene direta antes da compute
    // porque o trabalho async espera um fence da direta. Depois de reconstruir uma cena viva,
    // SetupGIForScene deve remontar as tabelas que copiam descriptors do snapshot.
    void Renderer::BuildRaytracingScene() {
        Backend->DirectQueue.Flush();
        Backend->ComputeQueue.WaitIdle();
        ResetCameraGeometryStreaming(false);
        u32 MinimumCapacity = 0;
        const auto* Streaming = SceneState->GeometryStreaming.get();
        if (Streaming && Streaming->ImportedInstanceReserve) {
            const u64 Required = SceneState->Scene.Renderables().size() + Streaming->ImportedInstanceReserve;
            if (Required > kMaxTemporalInstanceCount)
                throw std::length_error("Streaming instance reserve exceeds DXR instance IDs");
            MinimumCapacity = static_cast<u32>(Required);
            if (MaxObjects < MinimumCapacity) {
                MaxObjects = SceneCapacityFor(MinimumCapacity);
                RecreateObjectCB();
            }
        }
        // As tabelas canonicas vem ANTES do snapshot que as referencia: o InstanceGeo grava
        // descritor e linha das duas, entao construi-lo primeiro gravaria descritor invalido em
        // toda instancia. A de meshes vem antes tambem porque o Build le a lista de malhas unicas
        // dela para dimensionar os BLAS. As filas ja estao drenadas aqui, que e o contrato dos
        // Setup.
        RebuildSceneTables();
        RaytracingScene.Build(Backend->Device, Backend->DirectQueue, Backend->SRVHeap,
                              SceneState->Scene, MaterialTable, MeshTable,
                              SceneState->Camera.GetPosition(), MinimumCapacity, Streaming != nullptr);
        SceneState->TlasTransformsVersion = SceneState->Scene.TransformsVersion();
    }

    // Rebakeia todo micro-map cujas ENTRADAS mudaram, e reconstroi os BLAS que passam a ser
    // exigidos. E o que fecha o gate da Fase 2 — antes disto o editor RECUSAVA as edicoes que
    // invalidavam o micro-map, porque o runtime nao guardava com que rebakear.
    //
    // Tres transicoes, e uma so travessia cobre as tres:
    //   - material masked cujo alpha/cutoff/textura mudou -> rebake e BLAS do micro-map novo;
    //   - alpha test LIGADO num material que nao tinha micro-map -> bake do zero;
    //   - alpha test DESLIGADO -> o par passa a exigir o BLAS opaco daquela malha, que pode nunca
    //     ter sido construido, e sem ele o CollectInstances derruba a render thread.
    u32 Renderer::RebakeStaleOpacityMicromaps() {
        if (!Initialized || !RaytracingScene.IsBuilt()) return 0;

        // Pares (malha, material) que precisam de micro-map novo, e o conjunto de BLAS exigido
        // depois da edicao. Agrupado por PAR porque o micro-map e propriedade do par: N
        // renderaveis que compartilham malha e material compartilham um bake so.
        struct FPairKey {
            const FGpuMesh*  Mesh;
            FMaterial*       Material;
            bool operator==(const FPairKey& O) const {
                return Mesh == O.Mesh && Material == O.Material;
            }
        };
        struct FPairHash {
            size_t operator()(const FPairKey& K) const {
                return std::hash<const void*>{}(K.Mesh) ^
                       (std::hash<const void*>{}(K.Material) << 1);
            }
        };
        // FASES SEPARADAS, e a separacao e o conserto: levantar, bakear, garantir os BLAS e so
        // entao publicar. A versao anterior atribuia o micro-map novo ao renderavel dentro do laco
        // que ainda podia falhar num par seguinte — entao um material com duas malhas em que a
        // segunda falhasse ficava com a primeira ja publicada e o material revertido por baixo.
        std::unordered_map<FPairKey, std::shared_ptr<FOpacityMicromapData>, FPairHash> Rebaked;
        // Materiais em que ALGUM par falhou. A unidade da atomicidade e o material, e nao o par,
        // porque e o material que a reversao muda.
        std::unordered_set<FMaterial*> Failed;
        // Pares stale, na ordem em que aparecem. Nada e escrito no renderavel nesta fase.
        std::vector<std::pair<u32, FPairKey>> Stale;   // (indice do renderavel, par)
        std::vector<u32> DroppedMasked;                // renderaveis que deixaram de ser masked
        // Todo material que esta reconciliacao toca. E a lista do rollback: se a reconstrucao dos
        // BLAS falhar, TODOS voltam, e nao so os que falharam no bake.
        std::unordered_set<FMaterial*> Touched;

        auto& Renderables = SceneState->Scene.Renderables();

        // --- Fase 1: levantar o que mudou, sem mutar nada -------------------------------------
        for (u32 I = 0; I < Renderables.size(); ++I) {
            FRenderable& R = Renderables[I];
            if (!R.Mesh || !R.Mesh->IsValid()) continue;
            const bool AlphaTest = R.Material && R.Material->Constants.AlphaTest;

            if (!AlphaTest) {
                // Deixou de ser masked. So na TRANSICAO: empilhar o par opaco para todo renderavel
                // opaco da cena faria a saida antecipada nunca acontecer, e toda chamada pagaria o
                // dreno — numa cena de 1M, um milhao de pares para conferir e descartar.
                if (R.OpacityMicromap) {
                    DroppedMasked.push_back(I);
                    if (R.Material) Touched.insert(R.Material);
                }
                continue;
            }
            if (R.OpacityMicromap &&
                R.OpacityMicromap->MatchesInputs(FOmmInputKey::From(R.Mesh, R.Material)))
                continue;
            Stale.push_back({ I, FPairKey{ R.Mesh, R.Material } });
            Touched.insert(R.Material);
        }
        if (Stale.empty() && DroppedMasked.empty()) return 0;

        // --- Fase 2: bakear todos os pares, marcando o material inteiro em caso de falha -------
        //
        // O alpha e preparado UMA vez por material e compartilhado pelos pares dele: todos leem a
        // mesma textura com o mesmo alpha e cutoff. Por par, ele era 70% do rebake — um commit no
        // material 125 do Bistro decodificava a mesma textura 36 vezes (10 s parado).
        //
        // E ANTES de bakear, o bake OFFLINE: o .somm da cena pode ja ter o par com os valores de
        // AGORA — o SmileOmmBaker bakeia tambem os overrides do <cena>.materials.json, que o editor
        // aplica DEPOIS do load. Sem esta consulta, todo valor que nao fosse o cozido caia no bake
        // de runtime, com teto, e podia voltar a ter UNKNOWN (o que tambem bloqueia o 2-state do
        // GI). Cada .somm e lido uma vez por reconciliacao; arquivo ausente ou recusado fica nulo.
        std::unordered_map<std::wstring, std::unique_ptr<FOmmBakeCache>> Sidecars;
        u32 FromSidecar = 0;
        auto FromOfflineBake = [&](const FPairKey& _Key) -> std::shared_ptr<FOpacityMicromapData> {
            FOmmBakeKey Live;
            std::filesystem::path Path;
            if (!LiveOmmBakeKey(_Key.Mesh, _Key.Material, Live, Path)) return nullptr;
            auto& Cache = Sidecars[Path.wstring()];
            if (!Cache) {
                auto Loaded = std::make_unique<FOmmBakeCache>();
                std::string Why;
                if (std::filesystem::exists(Path) && Loaded->Load(Path, Why)) Cache = std::move(Loaded);
                else Cache = std::make_unique<FOmmBakeCache>(); // vazio: nenhum Hit, sem reler
            }
            std::shared_ptr<FOpacityMicromapData> Data;
            if (Cache->Lookup(Live, Data) != FOmmBakeCache::ELookup::Hit) return nullptr;
            // Carimbo das entradas, como no bake: sem ele o micro-map seria obsoleto no frame
            // seguinte e o rebake entraria em laco.
            Data->BakedInputs = FOmmInputKey::From(_Key.Mesh, _Key.Material);
            return Data;
        };

        std::unordered_map<const FMaterial*, std::shared_ptr<FOmmPreparedAlpha>> AlphaOf;
        for (const auto& [Index, Key] : Stale) {
            if (Rebaked.contains(Key) || Failed.contains(Key.Material)) continue;
            if (auto Offline = FromOfflineBake(Key)) {
                Rebaked.emplace(Key, std::move(Offline));
                ++FromSidecar;
                continue;
            }
            auto& Alpha = AlphaOf[Key.Material];
            if (!Alpha) Alpha = PrepareOmmAlphaFor(Key.Material);
            if (!Alpha) { Failed.insert(Key.Material); continue; }
            auto Novo = BakeOpacityMicromapFor(Key.Mesh, Key.Material, *Alpha);
            if (!Novo) { Failed.insert(Key.Material); continue; }
            Rebaked.emplace(Key, std::move(Novo));
        }
        AlphaOf.clear(); // solta as texturas do SDK antes da reconstrucao dos BLAS
        Sidecars.clear(); // os micro-maps achados ja estao no Rebaked (shared_ptr)
        // Um material que falhou em QUALQUER par nao publica par nenhum: os bakes que deram certo
        // sao descartados, senao ele ficaria metade novo e metade revertido.
        if (!Failed.empty())
            for (auto It = Rebaked.begin(); It != Rebaked.end();)
                It = Failed.contains(It->first.Material) ? Rebaked.erase(It) : std::next(It);

        // --- Fase 3a: o que a reversao FARA, decidido sem fazer -------------------------------
        // A decisao precisa vir antes do conjunto de BLAS, porque a reversao MUDA o que sera
        // exigido: um material revertido para opaco passa a precisar do BLAS opaco das malhas
        // dele. A MUTACAO, essa, pertence a publicacao — mutar aqui deixava o material ja
        // revertido enquanto o micro-map antigo continuava publicado no renderavel, se o
        // EnsureBlasFor lancasse. Esse e o estado hibrido que o CollectInstances aborta, e com o
        // dirty flag ja consumido ninguem tentaria de novo.
        //
        // O micro-map de referencia e o do primeiro renderavel daquele material que tenha um: os
        // renderaveis de um material compartilham as entradas de bake, entao qualquer um serve.
        auto ExistingOmmOf = [&](const FMaterial* _M) -> const FOpacityMicromapData* {
            for (const auto& [Index, Key] : Stale)
                if (Key.Material == _M && Renderables[Index].OpacityMicromap)
                    return Renderables[Index].OpacityMicromap.get();
            for (u32 I : DroppedMasked)
                if (Renderables[I].Material == _M && Renderables[I].OpacityMicromap)
                    return Renderables[I].OpacityMicromap.get();
            return nullptr;
        };
        std::unordered_set<const FMaterial*> RevertsToOpaque;
        for (FMaterial* M : Failed)
            if (!OmmRevertKeepsAlphaTest(*M, ExistingOmmOf(M))) RevertsToOpaque.insert(M);

        // --- Fase 3b: o conjunto de BLAS exigido pelo estado FINAL ----------------------------
        std::vector<std::pair<const FGpuMesh*, const FOpacityMicromapData*>> Required;
        std::vector<std::pair<const FGpuMesh*, const FOpacityMicromapData*>> Forget;
        // As referencias antigas ficam VIVAS ate o ForgetBlas. Os pares de Forget guardam ponteiro
        // cru, e a publicacao la embaixo solta o shared_ptr do renderavel: se fosse a ultima
        // referencia, o dado morreria antes de a chave ser usada para tirar a entrada do mapa.
        std::vector<std::shared_ptr<FOpacityMicromapData>> Retired;

        for (u32 I : DroppedMasked) {
            Required.push_back({ Renderables[I].Mesh, nullptr });
            Forget.push_back({ Renderables[I].Mesh, Renderables[I].OpacityMicromap.get() });
            Retired.push_back(Renderables[I].OpacityMicromap);
        }
        for (const auto& [Index, Key] : Stale) {
            FRenderable& R = Renderables[Index];
            const auto It = Rebaked.find(Key);
            if (It != Rebaked.end()) {
                Required.push_back({ Key.Mesh, It->second.get() });
                if (R.OpacityMicromap && R.OpacityMicromap != It->second) {
                    Forget.push_back({ Key.Mesh, R.OpacityMicromap.get() });
                    Retired.push_back(R.OpacityMicromap);
                }
                continue;
            }
            // Material que sera revertido. Se a reversao o deixar opaco, este renderavel larga o
            // micro-map e passa a exigir o BLAS opaco — sem isso o CollectInstances cairia em
            // "BLAS opaco ausente" no proximo rebuild, e o dirty flag ja foi consumido: ninguem
            // tentaria de novo.
            if (RevertsToOpaque.contains(R.Material) && R.OpacityMicromap) {
                Required.push_back({ R.Mesh, nullptr });
                Forget.push_back({ R.Mesh, R.OpacityMicromap.get() });
                Retired.push_back(R.OpacityMicromap);
            }
        }

        // O dreno vem aqui, e nao no topo: sem nada a refazer, a edicao nao paga stall nenhum.
        Backend->DirectQueue.Flush();
        Backend->ComputeQueue.WaitIdle();

        // Os recursos aposentados pela reconciliacao ANTERIOR voltam agora. As duas filas acabaram
        // de ser drenadas, e o flag limpo diz que a TLAS ja foi refeita desde entao — ou seja, nem
        // trabalho em voo nem trabalho futuro referencia aqueles enderecos. Sujo, espera mais uma
        // rodada: segurar VRAM por engano custa memoria, solta-la por engano custa a GPU.
        if (!SceneState->TlasFlagsDirty) RaytracingScene.ReclaimRetiredBlas();

        u32 BuiltBlas = 0;
        try {
            BuiltBlas = RaytracingScene.EnsureBlasFor(Backend->Device, Backend->DirectQueue,
                                                      Required);
        } catch (const std::exception& Erro) {
            // NADA foi publicado: o EnsureBlasFor so toca os mapas depois de a fila sincronizar.
            // O estado da GPU e o de antes da edicao, e o unico estado de material consistente com
            // ele e tambem o de antes — inclusive para os materiais cujo bake DEU CERTO, porque um
            // bake sem BLAS descreve um micro-map que nao existe.
            LogError(std::string("[OMM] Rebake: a reconstrucao dos BLAS falhou (") + Erro.what() +
                     "); a edicao inteira foi desfeita");
            for (FMaterial* M : Touched) RevertOmmInputs(*M, ExistingOmmOf(M));
            SceneState->TlasFlagsDirty = true;
            Settings().NotifyMaterialRTStateChanged();
            return 0;
        }

        // --- Fase 4: publicar. Daqui em diante nada mais pode falhar --------------------------
        // A reversao dos materiais que falharam no bake acontece AQUI, e nao na preparacao: ate a
        // linha acima o estado ainda podia voltar atras inteiro. Antes dos renderaveis, porque o
        // ExistingOmmOf le o micro-map que ainda esta publicado neles.
        for (FMaterial* M : Failed) RevertOmmInputs(*M, ExistingOmmOf(M));
        for (u32 I : DroppedMasked) Renderables[I].OpacityMicromap.reset();
        for (const auto& [Index, Key] : Stale) {
            FRenderable& R = Renderables[Index];
            const auto It = Rebaked.find(Key);
            if (It != Rebaked.end()) R.OpacityMicromap = It->second;
            else if (RevertsToOpaque.contains(R.Material)) R.OpacityMicromap.reset();
        }
        // So DEPOIS de os BLAS novos existirem: enquanto a chave antiga estiver no mapa ela
        // continua sendo um destino valido, e remove-la antes abriria uma janela em que o
        // CollectInstances nao acha BLAS nenhum para o par.
        for (const auto& [Mesh, Omm] : Forget) RaytracingScene.ForgetBlas(Mesh, Omm);

        // O snapshot por instancia nao carrega micro-map, mas a TLAS carrega: mask,
        // culling e o proprio endereco do BLAS saem daqui (opacidade e do OMM).
        SceneState->TlasFlagsDirty = true;
        // A aparencia mudou para os raios; os historicos acumulados sobre a antiga nao valem.
        Settings().NotifyMaterialRTStateChanged();

        if (!Rebaked.empty() || BuiltBlas > 0)
            LogInfo("[OMM] Rebake em runtime: " + std::to_string(Rebaked.size()) +
                    " par(es) refeito(s) (" + std::to_string(FromSidecar) +
                    " do bake offline .somm, " + std::to_string(Rebaked.size() - FromSidecar) +
                    " bakeados agora), " + std::to_string(BuiltBlas) + " BLAS reconstruido(s)");
        // O rebake do editor e de RUNTIME, com teto: pode devolver triangulos UNKNOWN numa cena
        // que estava toda coberta pelo sidecar. A guarda do 2-state tem de ver isso.
        RefreshOmmGI2State();
        return static_cast<u32>(Rebaked.size());
    }

    void Renderer::RefreshOmmGI2State() {
        // Por micro-map UNICO: as N instancias de um par (malha, material) compartilham o bake.
        std::unordered_set<const FOpacityMicromapData*> Seen;
        u64 Unknown = 0;
        if (SceneState)
            for (const FRenderable& R : SceneState->Scene.Renderables()) {
                if (!R.Material || !R.Material->Constants.AlphaTest || !R.OpacityMicromap) continue;
                if (Seen.insert(R.OpacityMicromap.get()).second)
                    Unknown += R.OpacityMicromap->Coverage.FullyUnknownTriangles;
            }
        OmmUnknownTriangles_ = Unknown;

        const bool Active = OmmGI2StateRequested_ && Unknown == 0;
        if (OmmGI2StateRequested_ && !Active)
            LogWarning("[OMM] 2-state no GI pedido, mas " + std::to_string(Unknown) +
                       " triangulos mascarados estao sem micro-map: o 2-state os tornaria opacos "
                       "solidos. Mantendo 4-state. Rode SmileOmmBaker na cena");
        // Empurrado SEMPRE, e nao so na mudanca: um setup de cena que recrie o estado de um passe
        // no default nao pode deixar a flag do passe divergindo da guarda.
        DDGI.SetOmm2State(Active);
        ReSTIRGI.SetOmm2State(Active); // o radiance cache herda daqui, no UpdatePassPerFrame
        if (Active == OmmGI2StateActive_) return;
        OmmGI2StateActive_ = Active;
        // Muda a visibilidade dos raios de GI, e com ela o Lo gravado nas sondas e no reservoir:
        // e a mesma invalidacao do FoliageShadows.
        Settings().OnGIHitSamplingChanged();
        LogInfo(std::string("[OMM] 2-state no GI ") + (Active ? "LIGADO" : "desligado"));
    }

    // Volta as ENTRADAS do bake para as que o micro-map existente descreve, quando o rebake nao
    // pode acontecer. Sem micro-map (o alpha test acabou de ser ligado), o estado consistente e
    // desliga-lo de novo: sem OMM, um material alpha-tested nao tem BLAS que o sirva.
    //
    // A textura NAO e revertida: o descritor dela ja foi reescrito no heap pelo ApplySlotTexture,
    // e desfazer isso exigiria reescreve-lo de novo, com o dreno que o acompanha, dentro do laco
    // de reconciliacao. O que se faz e desligar o alpha test — o material perde o recorte, o que
    // e VISIVEL e reversivel pelo usuario, em vez de silenciosamente errado.
    void Renderer::RevertOmmInputs(FMaterial& _Material, const FOpacityMicromapData* _Existing) {
        if (OmmRevertKeepsAlphaTest(_Material, _Existing)) {
            _Material.Constants.AlphaTest         = _Existing->BakedInputs.AlphaTest;
            _Material.Constants.AlphaCutoff       = _Existing->BakedInputs.AlphaCutoff;
            _Material.Constants.BaseColorFactor.W = _Existing->BakedInputs.BaseAlpha;
            LogWarning("[OMM] Rebake indisponivel: alpha/cutoff do material '" + _Material.Name +
                       "' revertidos para o que o micro-map atual descreve");
        } else {
            _Material.Constants.AlphaTest = 0;
            LogWarning("[OMM] Rebake indisponivel: alpha test desligado em '" + _Material.Name +
                       "' — sem micro-map valido nao ha BLAS que sirva este material");
        }
        _Material.UpdateConstants();
        // A linha canonica tem de acompanhar a reversao, senao o RT continuaria lendo o valor
        // recusado.
        MaterialTable.MarkDirty();
        // E a UI tambem: quem mexeu no slider continuaria vendo o valor que acabou de ser
        // recusado, sem nenhum sinal de que ele nao valeu. O editor compara esta versao a cada
        // frame (MaterialsBridge::Refresh) e reemite os sinais de propriedade quando ela anda.
        //
        // Um contador, e nao um sinal: o Renderer nao conhece Qt, e a ponte ja tem um tick por
        // frame ligado ao FrameReady.
        ++MaterialRevertVersion_;
    }

    bool Renderer::LiveOmmBakeKey(const FGpuMesh* _Mesh, const FMaterial* _Material,
                                  FOmmBakeKey& _Out, std::filesystem::path& _Sidecar) const {
        if (!_Mesh || !_Material) return false;
        std::wstring MeshFile;
        u32 MeshIndex = 0;
        FOmmContentHash Geometry = kOmmNoContentHash;
        if (!OmmBakeInputs.MeshSourceOf(_Mesh, MeshFile, MeshIndex, Geometry)) return false;
        const auto Material = OmmMaterialIndex_.find(_Material);
        if (Material == OmmMaterialIndex_.end()) return false;

        // Sem albedo o material usa o branco default, e o bake usou o plano branco — o mesmo
        // criterio do CollectOmmBakeJobs (textura nula = kOmmWhiteTexture).
        const FOmmContentHash Texture =
            (!_Material->Albedo || _Material->Albedo == &TexDefaultWhite)
                ? kOmmWhiteTexture
                : OmmBakeInputs.TextureHashOf(_Material->Albedo);
        if (Texture == kOmmNoContentHash) return false; // textura sem procedencia

        _Out = FOmmBakeKey{};
        _Out.MeshIndex     = MeshIndex;
        _Out.MaterialIndex = Material->second;
        _Out.Geometry      = Geometry;
        _Out.Texture       = Texture;
        const f32 BaseAlpha = _Material->Constants.BaseColorFactor.W;
        const f32 Cutoff    = _Material->Constants.AlphaCutoff;
        std::memcpy(&_Out.BaseAlphaBits, &BaseAlpha, sizeof(f32));
        std::memcpy(&_Out.CutoffBits, &Cutoff, sizeof(f32));
        _Sidecar = std::filesystem::path(MeshFile).replace_extension(L".somm");
        return true;
    }

    // O bake de UM par, a partir das entradas retidas. Devolve nulo (e diz por que) quando falta
    // alguma peca — nunca devolve um micro-map de procedencia parcial.
    std::shared_ptr<FOmmPreparedAlpha> Renderer::PrepareOmmAlphaFor(const FMaterial* _Material) {
        if (!_Material) return nullptr;
        // A textura de alpha e RELIDA do disco, com o carimbo do arquivo conferido dentro do
        // store. Guardar os pixels residentes custaria dezenas de MB de BC7 de folhagem por um
        // caminho que roda quando alguem mexe num slider.
        FTextureCPUData Alpha;
        const FTextureCPUData* AlphaPtr = nullptr;
        if (_Material->Albedo) {
            if (!OmmBakeInputs.HasTextureSource(_Material->Albedo)) {
                LogError("[OMM] Rebake impossivel: a textura de BaseColor deste material nao tem "
                         "procedencia conhecida (gerada em runtime?)");
                return nullptr;
            }
            if (!OmmBakeInputs.LoadAlphaTexture(_Material->Albedo, Alpha)) return nullptr;
            AlphaPtr = &Alpha;
        }
        try {
            // O preparado copia o que precisa para a textura do SDK; o FTextureCPUData relido
            // morre no fim desta funcao.
            return FOmmPreparedAlpha::Create(AlphaPtr, _Material->Constants.BaseColorFactor.W,
                                             _Material->Constants.AlphaCutoff);
        } catch (const std::exception& Error) {
            LogError(std::string("[OMM] Rebake falhou ao preparar o alpha: ") + Error.what());
            return nullptr;
        }
    }

    std::shared_ptr<FOpacityMicromapData> Renderer::BakeOpacityMicromapFor(
        const FGpuMesh* _Mesh, const FMaterial* _Material, const FOmmPreparedAlpha& _Alpha) {
        if (!_Mesh || !_Material) return nullptr;

        // Geometria lida do .smesh sob demanda; nada disto fica residente.
        FOmmBakeInputStore::FLoadedGeometry Loaded;
        if (!OmmBakeInputs.LoadGeometry(_Mesh, Loaded)) {
            LogError("[OMM] Rebake impossivel: nao consegui carregar a geometria de bake desta "
                     "malha (sem procedencia, ou arquivo cozido divergente)");
            return nullptr;
        }
        const FOmmGeometry Geometry = Loaded.View();
        if (!Geometry.Valid()) {
            LogError("[OMM] Rebake impossivel: a geometria carregada veio vazia");
            return nullptr;
        }

        try {
            auto Out = FOpacityMicromapBaker::Bake(Geometry, _Alpha);
            if (!Out || !Out->Valid()) {
                LogError("[OMM] Rebake devolveu micro-map invalido");
                return nullptr;
            }
            // Carimbo das entradas: sem ele o proprio micro-map recem-feito seria considerado
            // obsoleto no frame seguinte, e o rebake entraria em laco.
            Out->BakedInputs = FOmmInputKey::From(_Mesh, _Material);
            return Out;
        } catch (const std::exception& Error) {
            LogError(std::string("[OMM] Rebake falhou no baker: ") + Error.what());
            return nullptr;
        }
    }

    // (Re)cria as tabelas canonicas da cena. Chamada sempre com as duas filas drenadas — e o
    // contrato dos Setup, porque elas substituem recursos lidos pelas duas. Nao e o caminho de
    // EDICAO de material: aquele e MarkDirty + RecordUpload, sem dreno.
    void Renderer::RebuildSceneTables() {
        // TRANSACAO. A cena ja mudou quando isto roda, entao tabela nenhuma pode sobrar descrevendo
        // a anterior, nem meio montada: qualquer falha aqui — a lista, uma das tres tabelas, o bind
        // dos bounds do HiZ — libera as tres antes de a excecao seguir. O render thread captura a
        // excecao do job e continua pedindo frames; com as tabelas liberadas, a porta da publicacao
        // recusa cada um deles ate um rebuild completar.
        try {
            std::vector<FMaterial*> Raw;
            Raw.reserve(ImportedMaterials.size() + 1);
            // O material DEFAULT entra na tabela, e nao e detalhe: o `BuildDrawLists` substitui
            // material nulo ou nao finalizado por ele (`ActiveMaterial`), entao ele chega ao raster
            // como material de verdade. Sem linha propria, `RowOf` o mandaria para a linha 0 — que
            // e "renderavel SEM material", cinza 0,7 e sem tabela de textura — e o caminho bindless
            // desenharia esses objetos diferente do classico, que amarra o CBV e as texturas dele.
            //
            // Ele NAO ocupa a linha 0: aquela e reservada e tem defaults proprios, que o ray
            // tracing consome. Sao duas coisas distintas com o mesmo apelido.
            Raw.push_back(&DefaultMaterial);
            for (const auto& M : ImportedMaterials) Raw.push_back(M.get());
            const auto* Streaming = SceneState->GeometryStreaming.get();
            GpuSceneSetupTables(MaterialTable, MeshTable, InstanceTable, Backend->Device.Native(),
                                Backend->SRVHeap, Raw, SceneState->Scene,
                                Streaming ? Streaming->Config.MeshSlots : 0,
                                Streaming ? Streaming->ImportedInstanceReserve : 0);
            HiZ.SetInstanceBounds(Backend->Device.Native(), Backend->SRVHeap,
                                  InstanceTable.BoundsSrv(), InstanceTable.Capacity());
        } catch (...) {
            GpuSceneReleaseTables(MaterialTable, MeshTable, InstanceTable, Backend->SRVHeap);
            throw;
        }

        // Opcional e fail-closed: as tabelas canonicas continuam servindo ao caminho CPU se a
        // cadeia indireta nao couber. O Setup substitui recursos lidos pela fila e este metodo so
        // roda sob o dreno que protege os tres Setups acima.
        try {
            IndirectMainView.Setup(Backend->Device.Native(), Backend->SRVHeap,
                                   InstanceTable.Capacity(),
                                   static_cast<u32>(MeshTable.GeometryPools().size()));
        } catch (const std::exception& Error) {
            IndirectMainView.Release(Backend->SRVHeap);
            UseGpuIndirectMainView = false;
            LogError(std::string("GPU main view indisponivel; mantendo submissao CPU: ") +
                     Error.what());
        }
        // Shadow transient memory is opt-in; changing a scene already owns the queue drain.
        IndirectSun.Release(Backend->SRVHeap);
        if (UseGpuIndirectSun) {
            try {
                IndirectSun.Setup(Backend->Device.Native(), Backend->SRVHeap, InstanceTable.Capacity(),
                    static_cast<u32>(MeshTable.GeometryPools().size()));
            } catch (const std::exception& Error) {
                UseGpuIndirectSun = false;
                LogError(std::string("GPU sun stream unavailable: ") + Error.what());
            }
        }
        IndirectLocal.Release(Backend->SRVHeap);
        if (UseGpuIndirectLocal) {
            try {
                IndirectLocal.Setup(Backend->Device.Native(), Backend->SRVHeap, InstanceTable.Capacity(),
                    static_cast<u32>(MeshTable.GeometryPools().size()));
            } catch (const std::exception& Error) {
                UseGpuIndirectLocal = false;
                LogError(std::string("GPU local stream unavailable: ") + Error.what());
            }
        }
    }

    void Renderer::SetCameraPose(const Vec3& _Pos, f32 _PitchDeg, f32 _YawDeg,
                                 bool _NotifyCameraCut) {
        // A pose permanece imutavel durante o aquecimento de uma captura deterministica.
        if (CaptureState->Session.Busy()) {
            LogWarning("Camera travada: ha uma captura deterministica em andamento");
            return;
        }
        SceneState->Camera.SetPose(_Pos, _PitchDeg, _YawDeg);
        // Nao existe vetor de movimento valido entre poses descontínuas. Em um percurso continuo
        // automatizado, entretanto, a camera anterior e a nova formam justamente o motion vector
        // que queremos medir; o chamador declara qual dos dois contratos esta usando.
        if (_NotifyCameraCut) Settings().NotifyCameraCut();
    }

    void Renderer::SetSelectedObject(int _Index) {
        if (_Index < 0 || _Index >= static_cast<int>(SceneState->Scene.Renderables().size())) {
            ClearSelection();
            return;
        }
        SceneState->Selection = {
            SceneState->Scene.IdAt(static_cast<u32>(_Index)),
            ESceneObject::Renderable,
            static_cast<u32>(_Index)
        };
    }

    int Renderer::GetSelectedObject() const {
        return SceneState->Selection.IsRenderable() ? static_cast<int>(SceneState->Selection.Index) : -1;
    }

    u64 Renderer::GetSelectedObjectId() const {
        return SceneState->Selection.IsRenderable() ? SceneState->Selection.Id : 0ull;
    }

    // Escopadas por tipo: limpar "a selecao de mesh" quando ha uma LUZ selecionada e no-op, nao
    // limpa a luz. Preserva o significado que os call sites do editor ja tinham quando os dois
    // campos eram separados.
    void Renderer::ClearSelection() {
        if (SceneState->Selection.IsRenderable()) SceneState->Selection = {};
    }

    void Renderer::ClearLightSelection() {
        if (SceneState->Selection.IsLight()) SceneState->Selection = {};
    }

    void Renderer::SetSelectedLight(int _Index) {
        if (_Index < 0 || _Index >= static_cast<int>(SceneState->Scene.Lights().size())) {
            ClearLightSelection();
            return;
        }
        // A luz pode nao ter identidade ainda: o editor faz push_back direto e quem atribui e o
        // RenderFrame, no proximo frame. Selecionar e um bom momento para adiantar — sem isso a
        // selecao ficaria com Id 0, ou seja, invalida, ate um frame passar.
        FLight& L = SceneState->Scene.Lights()[static_cast<size_t>(_Index)];
        if (L.Id == 0) L.Id = SceneState->Scene.AllocObjectId();
        SceneState->Selection = { L.Id, ESceneObject::Light, static_cast<u32>(_Index) };
    }

    int Renderer::GetSelectedLight() const {
        return SceneState->Selection.IsLight() ? static_cast<int>(SceneState->Selection.Index) : -1;
    }

    bool Renderer::TryGetPickResult(int& _OutIndex) {
        FObjectPicker::FPickIdentity Identity;
        if (!ObjectPicker.TryResolve(Identity)) return false;

        // A logica mora na FScene (ResolveCapturedIdentity), que e CPU pura e por isso testavel
        // sem device -- e e a mesma pergunta que todo consumidor com readback atrasado faz.
        _OutIndex = SceneState->Scene.ResolveCapturedIdentity(Identity.Handle, Identity.Id);
        return true;
    }

    FGpuFenceSet Renderer::CurrentFenceSet() const {
        return FGpuFenceSet{ Backend->DirectQueue.LastSignaledValue(),
                             Backend->ComputeQueue.LastSignaledValue() };
    }

    FGpuFenceSet Renderer::CompletedFenceSet() const {
        return FGpuFenceSet{ Backend->DirectQueue.NativeFence()->GetCompletedValue(),
                             Backend->ComputeQueue.NativeFence()->GetCompletedValue() };
    }

    bool Renderer::RemoveRenderable(u64 _Id) {
        // AABB capturada ANTES da remocao: depois dela o objeto nao existe mais e nao ha de onde
        // tirar a regiao que o GI precisa reavaliar.
        const FRenderable* Doomed = SceneState->Scene.FindRenderable(_Id);
        if (!Doomed) return false;
        const Vec3 Min = Doomed->AABBMin, Max = Doomed->AABBMax;
        // A mutacao NAO espera a GPU: o slot vai para Retired agora, guardando ate onde cada
        // fila precisa chegar. O objeto some da cena CPU imediatamente e nao entra no proximo
        // frame submetido; frames ja em voo ainda podem mostra-lo, e e justamente por isso que
        // o slot espera.
        if (!SceneState->Scene.RemoveRenderable(_Id, CurrentFenceSet())) return false;
        OnSceneStructureChanged(&Min, &Max);
        return true;
    }

    u64 Renderer::DuplicateRenderable(u64 _Id) {
        const FRenderable* Added = SceneState->Scene.DuplicateRenderable(_Id);
        if (!Added) return 0;
        // Le ANTES do re-setup, que pode realocar a lista.
        const u64  NewId = Added->Id;
        const Vec3 Min = Added->AABBMin, Max = Added->AABBMax;
        OnSceneStructureChanged(&Min, &Max);
        return NewId;
    }

    EInstancePageResult Renderer::AdmitInstancePage(u64 Page) {
        if (!Initialized) return EInstancePageResult::SceneUnavailable;
        FInstancePageChange Change;
        const auto Result = SceneState->Scene.AdmitInstancePage(Page, Change);
        if (Result == EInstancePageResult::Applied)
            OnSceneStructureChanged(&Change.Minimum, &Change.Maximum);
        return Result;
    }

    EInstancePageResult Renderer::EvictInstancePage(u64 Page) {
        if (!Initialized) return EInstancePageResult::SceneUnavailable;
        if (const auto Source = SceneState->Scene.InstancePages().Source(Page); Source && Source->Geometry) {
            FInstancePageCameraPlan Plan;
            Plan.Evict.push_back(Page);
            return TryPublishCameraInstancePage(Plan);
        }
        FInstancePageChange Change;
        const auto Result = SceneState->Scene.EvictInstancePage(Page, CurrentFenceSet(), Change);
        if (Result == EInstancePageResult::Applied)
            OnSceneStructureChanged(&Change.Minimum, &Change.Maximum);
        return Result;
    }

    EInstancePageResult Renderer::ApplyCameraInstancePage() {
        if (!Initialized) return EInstancePageResult::SceneUnavailable;
        const auto& Plan = SceneState->Scene.PlanInstancePages(SceneState->Camera.GetPosition());
        if (!Plan.Evict.empty()) return EvictInstancePage(Plan.Evict.front());
        if (!Plan.Admit.empty()) return AdmitInstancePage(Plan.Admit.front());
        return EInstancePageResult::Unchanged;
    }

    EInstancePageResult Renderer::LastCameraInstancePageResult() const {
        return SceneState->LastCameraPageResult;
    }

    bool Renderer::EnableCameraGeometryStreaming(FCameraGeometryStreamingConfig Config) {
        if (!Initialized || !RaytracingScene.IsBuilt() || SceneState->GeometryStreaming ||
            !Config.MeshSlots || !Config.ReadRequests || !Config.CpuBytes ||
            !Config.StagingBytes || !Config.GeometryBytes || !Config.BlasBytes) return false;
        const auto& Heap = Backend->SRVHeap;
        const u64 Needed = static_cast<u64>(Config.MeshSlots) * FGpuMeshTable::kDescriptorsPerMesh;
        if (Needed + Heap.UsedSlots() + Heap.RetiredSlots() > Heap.CapacitySlots()) return false;

        SceneState->GeometryStreaming = std::make_unique<FCameraGeometryStreaming>(
            *Backend->Device.Native(), Backend->UploadQueue, Config);
        BuildRaytracingScene();
        SetupGIForScene(SceneState->BoundsMin, SceneState->BoundsMax);
        Settings().NotifySceneStructureChanged();
        return true;
    }

    bool Renderer::RegisterStreamedInstancePage(u64 Page, const FCookedMeshSource& Source, u64 PayloadBytes,
                                                 std::vector<FTransform> Transforms) {
        auto* Stream = SceneState->GeometryStreaming.get();
        if (!Stream || !Source.MeshFile.is_absolute() || !PayloadBytes ||
            PayloadBytes > Stream->Config.CpuBytes) return false;

        auto Key = std::make_pair(Source.MeshFile.lexically_normal(), Source.MeshIndex);
        auto Existing = Stream->CatalogIds.find(Key);
        if (Existing != Stream->CatalogIds.end()) {
            const u64 Geometry = Existing->second;
            return Stream->Catalog[Geometry - 1].Bytes == PayloadBytes &&
                SceneState->Scene.InstancePages().RegisterStreamedSpatial(Page, Geometry, std::move(Transforms));
        }

        const u64 Geometry = Stream->Catalog.size() + 1;
        Stream->Catalog.push_back({{Key.first, Key.second}, PayloadBytes});
        try {
            const auto Inserted = Stream->CatalogIds.emplace(std::move(Key), Geometry).first;
            try {
                if (SceneState->Scene.InstancePages().RegisterStreamedSpatial(Page, Geometry, std::move(Transforms)))
                    return true;
            } catch (...) {
                Stream->CatalogIds.erase(Inserted);
                throw;
            }
            Stream->CatalogIds.erase(Inserted);
        } catch (...) {
            Stream->Catalog.pop_back();
            throw;
        }
        Stream->Catalog.pop_back();
        return false;
    }

    FCameraGeometryStreamingStats Renderer::CameraGeometryStreamingStats() const {
        const auto* Stream = SceneState->GeometryStreaming.get();
        if (!Stream) return {};
        const auto Read = Stream->Reads->Stats();
        const auto Copy = Stream->Uploads.Stats();
        const auto Blas = RaytracingScene.StreamedBlasStats();
        return {Read.ReservedBytes, Copy.StagingBytes, Copy.GeometryBytes, Blas.ResultBytes,
                Blas.ScratchBytes, Read.ReadsStarted, static_cast<u32>(Stream->Assets.size())};
    }

    void Renderer::TickCameraGeometryStreaming(const FInstancePageCameraPlan* Plan,
                                                 const FGpuFenceSet& Completed) {
        auto* Stream = SceneState->GeometryStreaming.get();
        if (!Stream) return;
        MeshTable.CollectRetiredStreamedMeshes(Completed);
        Stream->Uploads.Collect(Completed);

        u64 Wanted = 0;
        if (Plan && !Plan->Admit.empty()) {
            const auto Source = SceneState->Scene.InstancePages().Source(Plan->Admit.front());
            if (Source) Wanted = Source->Geometry;
        }
        for (auto It = Stream->Assets.begin(); It != Stream->Assets.end();) {
            auto& Asset = It->second;
            if (Asset.ResidentPages || (!Asset.Retiring && It->first == Wanted)) {
                ++It;
                continue;
            }

            if (!Asset.Uploaded) {
                Stream->Reads->Discard(Asset.Ticket);
                Asset.Retiring = true;
                if (Stream->Reads->Status(Asset.Ticket) != ECookedMeshRead::Unknown) {
                    ++It;
                    continue;
                }
            } else {
                const auto* Mesh = Stream->Uploads.Ready(Asset.Ticket);
                if (Mesh) {
                    const auto State = RaytracingScene.StreamedOpaqueBlasState(Mesh->Mesh);
                    if (State != EStreamedBlasState::Unknown) {
                        RaytracingScene.RetireStreamedOpaqueBlas(Mesh->Mesh);
                        Asset.Retiring = true;
                        ++It;
                        continue;
                    }
                    // BLAS collection has proved that the old TLAS and its readers
                    // are gone. Keep the descriptor and allocation tickets paired.
                    if (Asset.Registered && !MeshTable.RetireStreamedMesh(Mesh->Mesh, Completed))
                        throw std::logic_error("Streamed mesh lost its registration before retirement");
                }
                Stream->Uploads.Discard(Asset.Ticket, Completed);
            }
            It = Stream->Assets.erase(It);
        }
    }

    EInstancePageResult Renderer::PrepareCameraStreamedGeometry(u64 Geometry, FRenderable& Prototype) {
        using Result = EInstancePageResult;
        auto* Stream = SceneState->GeometryStreaming.get();
        if (!Stream || !Geometry || Geometry > Stream->Catalog.size() || !RaytracingScene.IsBuilt())
            return Result::GeometryUnavailable;
        auto& Asset = Stream->Assets[Geometry];
        if (Asset.Retiring) return Result::GeometryPending;
        if (!Asset.Ticket) {
            const auto& Source = Stream->Catalog[Geometry - 1];
            const auto New = Stream->Reads->Request(Source.Source, Source.Bytes);
            Asset.Ticket = New.Id;
            if (New.Result == ECookedMeshRequest::ByteBudget) return Result::GeometryBudget;
            if (New.Result == ECookedMeshRequest::InvalidSource) return Result::GeometryUnavailable;
            return Result::GeometryPending;
        }
        if (!Asset.Uploaded) {
            const auto* Payload = Stream->Reads->Ready(Asset.Ticket);
            if (!Payload) return Stream->Reads->Status(Asset.Ticket) == ECookedMeshRead::Failed
                ? Result::GeometryUnavailable : Result::GeometryPending;
            const auto Queued = Stream->Uploads.TryQueue(Asset.Ticket, *Payload);
            if (Queued == ECookedMeshUpload::CopyBusy) return Result::GeometryPending;
            if (Queued == ECookedMeshUpload::StagingBudget || Queued == ECookedMeshUpload::GeometryBudget)
                return Result::GeometryBudget;
            if (Queued != ECookedMeshUpload::Submitted) return Result::GeometryUnavailable;
            Asset.Uploaded = true;
            Stream->Reads->Discard(Asset.Ticket);
            return Result::GeometryPending;
        }

        const auto* Payload = Stream->Uploads.Ready(Asset.Ticket);
        if (!Payload) return Result::GeometryPending;
        const auto State = RaytracingScene.StreamedOpaqueBlasState(Payload->Mesh);
        if (State == EStreamedBlasState::Unknown) {
            const auto Build = RaytracingScene.TryBuildStreamedOpaqueBlas(*Backend->Device.Device5(),
                Backend->DirectQueue, Payload->Mesh, Stream->Config.BlasBytes);
            if (Build == EStreamedBlasBuild::Budget) return Result::GeometryBudget;
            if (Build == EStreamedBlasBuild::InvalidGeometry || Build == EStreamedBlasBuild::AllocationFailed)
                return Result::GeometryUnavailable;
            return Result::GeometryPending;
        }
        if (State != EStreamedBlasState::Ready) return Result::GeometryPending;
        if (!Asset.Registered) {
            if (!MeshTable.TryRegisterStreamedMesh(Backend->Device.Native(), Backend->SRVHeap, *Payload))
                return Result::GeometryBudget;
            Asset.Registered = true;
        }

        const auto& Row = Payload->Entry;
        // The upload owner retains the object. FRenderable uses a mutable pointer
        // for the legacy geometry paths; streamed geometry is immutable.
        Prototype.Mesh = const_cast<FGpuMesh*>(&Payload->Mesh);
        Prototype.Material = &DefaultMaterial;
        Prototype.LocalAABBMin = {Row.AABBMin[0], Row.AABBMin[1], Row.AABBMin[2]};
        Prototype.LocalAABBMax = {Row.AABBMax[0], Row.AABBMax[1], Row.AABBMax[2]};
        return Result::Applied;
    }

    void Renderer::ResetCameraGeometryStreaming(bool ClearCatalog) {
        auto* Stream = SceneState->GeometryStreaming.get();
        if (!Stream) return;
        auto& Scene = SceneState->Scene;
        const auto Required = CurrentFenceSet();
        for (auto It = Stream->ResidentPages.begin(); It != Stream->ResidentPages.end();) {
            if (!Scene.InstancePages().ResidentIds(It->first).empty()) {
                FInstancePageChange Bounds;
                if (Scene.EvictInstancePage(It->first, Required, Bounds) != EInstancePageResult::Applied)
                    throw std::logic_error("Could not detach streamed page before rebuilding the scene");
                RaytracingScene.MarkInstanceGeoDirty();
            }
            --Stream->Assets.at(It->second).ResidentPages;
            It = Stream->ResidentPages.erase(It);
        }
        if (Stream->Uploads.Stats().TrackedMeshes) {
            Backend->UploadQueue.WaitIdle();
            // The caller has already drained direct and compute. Drop the old
            // snapshots and bindings before returning geometry to its owner.
            RaytracingScene.Release(Backend->SRVHeap);
            MeshTable.Release(Backend->SRVHeap);
        }
        for (const auto& [Geometry, Asset] : Stream->Assets) {
            if (!Asset.Uploaded) Stream->Reads->Discard(Asset.Ticket);
            else Stream->Uploads.Discard(Asset.Ticket, Required);
        }
        Stream->Uploads.Collect(CompletedFenceSet());
        Stream->Assets.clear();
        if (ClearCatalog) {
            Stream->Catalog.clear();
            Stream->CatalogIds.clear();
        }
    }

    EInstancePageResult Renderer::TryPublishCameraInstancePage(const FInstancePageCameraPlan& Plan) {
        using Result = EInstancePageResult;
        if (Plan.Evict.empty() && Plan.Admit.empty()) return Result::Unchanged;
        if (CaptureState->Session.Busy() || CaptureState->Session.HasPendingRestore())
            return Result::Unchanged;

        auto& Scene = SceneState->Scene;
        const auto& Pages = Scene.InstancePages();
        const auto& Slots = Scene.GpuSlots();
        const bool Evict = !Plan.Evict.empty();
        const u64 Page = Evict ? Plan.Evict.front() : Plan.Admit.front();
        const auto Source = Pages.Source(Page);
        if (!Source) return Result::UnknownPage;
        u64 Count = Scene.Renderables().size();
        u32 FirstChanged = static_cast<u32>(Count);
        u64 SlotCapacity = Slots.Capacity();
        FMeshLights::FSceneTotals RemovedGeometry;

        if (Evict) {
            if (Source->Geometry && (!SceneState->GeometryStreaming ||
                                     !SceneState->GeometryStreaming->ResidentPages.contains(Page)))
                return Result::GeometryUnavailable;
            const auto Residents = Pages.ResidentIds(Page);
            if (Residents.empty()) return Result::InvalidResident;
            for (const u64 Id : Residents) {
                const int Index = Scene.IndexOfRenderable(Id);
                if (Index < 0) return Result::InvalidResident;
                // Removing before a published light would change that task's InstanceGeo index.
                FirstChanged = std::min(FirstChanged, static_cast<u32>(Index));
                if (!MeshLights.CanEraseFromSceneIndex(static_cast<u32>(Index)))
                    return Result::RequiresExplicitPublication;
                RemovedGeometry.Include(Scene.Renderables()[Index]);
            }
            Count -= Residents.size();
            if (RaytracingScene.IsBuilt()) {
                // RecordTlasRebuild cannot replace a built TLAS with an empty one.
                // Residents are assigned in increasing object ID order on admission.
                const bool HasSurvivor = std::ranges::any_of(Scene.Renderables(), [&](const FRenderable& R) {
                    return Slots.IsAlive(R.RaytracingHandle()) &&
                           !std::binary_search(Residents.begin(), Residents.end(), R.Id);
                });
                if (!HasSurvivor) return Result::RequiresExplicitPublication;
            }
        } else {
            if (!Source->Geometry) {
                const auto* Prototype = Scene.FindRenderable(Source->Prototype);
                if (!Prototype || Prototype->FromInstancePage) return Result::MissingPrototype;
                if (FMeshLights::TracksRenderable(*Prototype)) return Result::RequiresExplicitPublication;
            }
            Count += Source->Instances;
            SlotCapacity = Slots.CapacityAfterAllocating(Source->Instances);
        }

        if (SceneStructureNeedsResize(Count, SlotCapacity))
            return Result::RequiresExplicitPublication;

        const u64 PreviousTransforms = Scene.TransformsVersion();
        const FGpuFenceSet Required = CurrentFenceSet();
        FInstancePageChange Change;
        Result Applied;
        if (Evict) {
            Applied = Scene.EvictInstancePage(Page, Required, Change);
            if (Applied == Result::Applied && Source->Geometry) {
                auto& Stream = *SceneState->GeometryStreaming;
                --Stream.Assets.at(Source->Geometry).ResidentPages;
                Stream.ResidentPages.erase(Page);
            }
        } else if (Source->Geometry) {
            FRenderable Prototype;
            const auto Prepared = PrepareCameraStreamedGeometry(Source->Geometry, Prototype);
            if (Prepared != Result::Applied) return Prepared;
            if (FMeshLights::TracksRenderable(Prototype)) return Result::RequiresExplicitPublication;
            auto& Stream = *SceneState->GeometryStreaming;
            auto& Asset = Stream.Assets.at(Source->Geometry);
            const auto [Inserted, NewPage] = Stream.ResidentPages.emplace(Page, Source->Geometry);
            if (!NewPage) return Result::Unchanged;
            try {
                Applied = Scene.AdmitInstancePage(Page, Change, &Prototype);
            } catch (...) {
                Stream.ResidentPages.erase(Inserted);
                throw;
            }
            if (Applied == Result::Applied) ++Asset.ResidentPages;
            else Stream.ResidentPages.erase(Inserted);
        } else {
            Applied = Scene.AdmitInstancePage(Page, Change);
        }
        if (Applied != Result::Applied) return Applied;

        RaytracingScene.MarkPageInstancesDirty(Scene, FirstChanged);

        // Admission excludes emissive objects. Eviction can only remove rows after
        // the last task, so the published task indices and transforms still apply.
        FMeshLights::FSceneTotals AddedGeometry;
        if (!Evict)
            for (const auto& R : std::span(Scene.Renderables()).subspan(FirstChanged))
                AddedGeometry.Include(R);
        MeshLights.ApplyPageTotals(AddedGeometry, RemovedGeometry);
        // Advance only over this page's bump. A pending material or transform edit
        // still needs the ordinary reconciliation at the top of a later frame.
        if (SceneState->MeshLightTransformsVersion == PreviousTransforms)
            SceneState->MeshLightTransformsVersion = Scene.TransformsVersion();
        InvalidateSceneStructureRegion(&Change.Minimum, &Change.Maximum);
        Settings().NotifySceneStructureChanged();
        return Result::Applied;
    }

    void Renderer::NotifyGIRegionChanged(const Vec3& _Min, const Vec3& _Max,
                                         EGIRegionChange _Change) {
        DDGI.InvalidateRegion(_Min, _Max, _Change);
    }

    void Renderer::InvalidateSceneStructureRegion(const Vec3* _ChangedMin, const Vec3* _ChangedMax) {
        // Regiao que o GI precisa reavaliar. Invalidacao ESPACIAL, no lugar de derrubar o atlas
        // inteiro: o dominio SceneStructure nao carrega mais DDGIAtlas justamente por isto.
        // Geometria por definicao: quem chega aqui criou, removeu ou trocou um renderavel.
        if (_ChangedMin && _ChangedMax)
            DDGI.InvalidateRegion(*_ChangedMin, *_ChangedMax, EGIRegionChange::Geometry);

        // Pick pendente e historicos de modelos sao por identidade capturada. Sobreviventes
        // preservam o historico mesmo com a cauda da lista deslocada.
        SceneState->Selection = SceneState->Scene.FindObject(SceneState->Selection.Id);
    }

    bool Renderer::SceneStructureNeedsResize(u64 Count, u64 Slots) const {
        // Instance counts and slot capacity can grow independently. Retiring and
        // replacing objects without collection grows the slot-indexed tables.
        return Count > MaxObjects
            || Count > HiZ.Capacity()
            || (RaytracingScene.IsBuilt() && Count > RaytracingScene.InstanceCapacity())
            || (TemporalMotion.InstanceCount() > 0 && Count > TemporalMotion.InstanceCount())
            || (RaytracingScene.InstanceGeoCapacity() > 0 && Count > RaytracingScene.InstanceGeoCapacity())
            || Slots > InstanceTable.Capacity()
            || SlotRemapNeedsGrowth(static_cast<u32>(Slots), TemporalMotion.SlotCapacity())
            || InstanceTable.NeedsCapacity(static_cast<u32>(Slots));
    }

    void Renderer::OnSceneStructureChanged(const Vec3* _ChangedMin, const Vec3* _ChangedMax) {
        const auto& Scene = SceneState->Scene;
        const u32 Count = static_cast<u32>(Scene.Renderables().size());
        InvalidateSceneStructureRegion(_ChangedMin, _ChangedMax);

        const bool NeedsResize = SceneStructureNeedsResize(Count, Scene.GpuSlots().Capacity());
        if (NeedsResize) {
            if (Count > MaxObjects) {
                MaxObjects = SceneCapacityFor(Count);
                RecreateObjectCB(); // ja da Flush na fila (e recria a tabela do HiZ)
            }
            HiZ.SetupObjects(Backend->Device.Native(), Backend->SRVHeap, MaxObjects);
            BuildRaytracingScene();
            SetupGIForScene(SceneState->BoundsMin, SceneState->BoundsMax);
        } else {
            RaytracingScene.MarkInstanceGeoDirty();
            // As tasks de MeshLights guardam InstanceIndex e precisam ser reconstruidas.
            RebuildMeshLights();
        }

        Settings().NotifySceneStructureChanged();
    }

    void Renderer::RebuildMeshLights() {
        // SetupForScene substitui buffers lidos pelas filas direta e compute.
        Backend->DirectQueue.Flush();
        Backend->ComputeQueue.WaitIdle();
        MeshLights.SetupForScene(Backend->Device.Native(), Backend->SRVHeap, SceneState->Scene,
                                 RaytracingScene.InstanceGeoSRV());
        SceneState->MeshLightTransformsVersion = SceneState->Scene.TransformsVersion();
        SceneState->MeshLightEmissiveDirty = false;
        // ReSTIR DI copia estes descriptors e precisa acompanhar a troca dos buffers.
        ReSTIRDI.RefreshMeshLightDescriptors(Backend->Device.Native(), Backend->SRVHeap,
                                             MeshLights.LightSRVSlot(),
                                             MeshLights.AliasSRVSlot());
        // O pool foi reextraido: o indice de triangulo guardado no reservoir passa a apontar
        // para OUTRO triangulo, e o W dele nao vale para esse. As analiticas tem o mapa de
        // indices; os triangulos nao tem identidade estavel entre extracoes, entao o historico
        // cai inteiro. Rebuild e raro (edicao de cena / emissivo sujo).
        ReSTIRDI.InvalidateHistory();
    }

    void Renderer::SetupGIForScene(const Vec3& _AABBMin, const Vec3& _AABBMax) {
        SceneState->BoundsMin = _AABBMin;
        SceneState->BoundsMax = _AABBMax;

        // Uma probe selecionada pertence ao volume anterior; nunca deixa o marcador apontar
        // para o mesmo indice numerico de uma grade recem-criada.
        SetDebugProbeIndex(-1);
        FrameState->PreviousDirectLightPositions.clear();

        if (!Backend->Device.RaytracingSupported() || !RaytracingScene.IsBuilt()) return;
        if (!Atmosphere.IsInitialized()) return;

        // O setup substitui recursos usados pelas duas filas. Drene direta antes da compute,
        // pois o update async do DDGI pode estar esperando um fence da fila direta.
        Backend->DirectQueue.Flush();
        Backend->ComputeQueue.WaitIdle();

        DDGI.SetupForScene(Backend->Device.Native(), Backend->DirectQueue, Backend->SRVHeap,
                           SceneState->Scene, _AABBMin, _AABBMax,
                           RaytracingScene.TlasSRVSlot(), Atmosphere.SkyViewSRV(),
                           RaytracingScene.InstanceGeoSRV());
        TemporalMotion.SetupForScene(Backend->Device.Native(), Backend->SRVHeap, SceneState->Scene,
                                     RaytracingScene.TlasSRVSlot(),
                                     RaytracingScene.InstanceGeoSRV(), RaytracingScene.InstanceCapacity());
        ReGIR.SetupForScene(Backend->Device.Native(), Backend->SRVHeap, _AABBMin, _AABBMax, GILightSRVSlot);
        // O cache usa hash de mundo e nao depende dos limites da cena.
        RadianceCache.SetupForScene(Backend->Device.Native(), Backend->SRVHeap);
        // A extracao usa InstanceGeo, portanto roda depois da construcao da cena de RT.
        MeshLights.SetupForScene(Backend->Device.Native(), Backend->SRVHeap, SceneState->Scene,
                                 RaytracingScene.InstanceGeoSRV());
        SceneState->MeshLightTransformsVersion = SceneState->Scene.TransformsVersion();

        SetupReflectionsForScene();

        DDGIDebugPass.SetupForScene(Backend->Device.Native(), Backend->SRVHeap, DDGI.NumProbesCount());
        DDGIDebugPass.SetupPointDiagnosticInputs(
            Backend->Device.Native(), Backend->SRVHeap, GBuffer.SRVTableStart(), DDGI);

        // DDGI/reflexoes so ganham SRV aqui (por cena), DEPOIS do registro feito em
        // RecreateInternalTargets — sem esta 2a passada eles nunca apareciam na lista.
        // Registrar de novo e barato e idempotente: a chave e o nome, entao sobrescreve.
        RegisterDebugTargets();
    }

    void Renderer::CreateIBLDescriptorTable() {
        IBLTableStart = Backend->SRVHeap.Allocate(3);

        D3D12_CPU_DESCRIPTOR_HANDLE DstStart = Backend->SRVHeap.CpuHandle(IBLTableStart);
        D3D12_CPU_DESCRIPTOR_HANDLE Sources[3] = {
            Backend->SRVHeap.CpuHandleStaging(HDREnv.IrradianceSRV()),
            Backend->SRVHeap.CpuHandleStaging(HDREnv.SpecularSRV()),
            Backend->SRVHeap.CpuHandleStaging(HDREnv.BRDFLutSRV()),
        };
        UINT DstCount = 3;
        UINT SrcCounts[3] = { 1, 1, 1 };
        Backend->Device.Native()->CopyDescriptors(1, &DstStart, &DstCount,
                                          3, Sources, SrcCounts,
                                          D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }

    bool Renderer::LoadHDREnvironment(const std::wstring& _Path) {
        if (!Initialized) return false;
        Backend->DirectQueue.Flush();
        return HDREnv.LoadFromFile(Backend->Device.Native(), Backend->DirectQueue, Backend->SRVHeap, _Path);
    }

    void Renderer::CreateDefaultMaterial() {
        auto* Dev = Backend->Device.Native();

        TexDefaultWhite  = FTexture::CreateDefault(Dev, Backend->UploadQueue, Backend->SRVHeap, EDefaultTexture::White);
        TexDefaultNormal = FTexture::CreateDefault(Dev, Backend->UploadQueue, Backend->SRVHeap, EDefaultTexture::FlatNormal);
        TexDefaultORM    = FTexture::CreateDefault(Dev, Backend->UploadQueue, Backend->SRVHeap, EDefaultTexture::ORM);
        TexDefaultBlack  = FTexture::CreateDefault(Dev, Backend->UploadQueue, Backend->SRVHeap, EDefaultTexture::Black);

        DefaultMaterial.Albedo            = &TexDefaultWhite;
        DefaultMaterial.Normal            = &TexDefaultNormal;
        DefaultMaterial.MetallicRoughness = &TexDefaultORM;
        DefaultMaterial.AO                = &TexDefaultWhite;
        DefaultMaterial.Emissive          = &TexDefaultBlack;
        DefaultMaterial.Height            = &TexDefaultWhite;
        DefaultMaterial.Metalness         = &TexDefaultWhite;
        DefaultMaterial.Roughness         = &TexDefaultWhite;

        DefaultMaterial.Constants.BaseColorFactor  = { 0.8f, 0.8f, 0.8f, 1.0f };
        DefaultMaterial.Constants.MetallicFactor   = 0.0f;
        DefaultMaterial.Constants.RoughnessFactor  = 0.5f;

        DefaultMaterial.Finalize(Dev, Backend->SRVHeap);
        ActiveMaterial = &DefaultMaterial;
    }

    void Renderer::SetMaterial(FMaterial* _Material) {
        FMaterial* Next = (_Material && _Material->IsFinalized()) ? _Material : &DefaultMaterial;
        if (Next == ActiveMaterial) return;
        ActiveMaterial = Next;
        // Instancias com material autoral nulo/nao finalizado herdam esta associacao. Sem o
        // bump, o produtor incremental manteria o MaterialId antigo mesmo com o raster usando
        // o novo, e a particao indireto/fallback passaria a consultar duas imagens distintas.
        if (SceneState) SceneState->Scene.BumpTransformsVersion();
    }

    void Renderer::SetUseWater(bool _Use) {
        if (_Use == UseWater) return;
        if (_Use)
            LogInfo("Oceano/agua ativados (FFT 256^2 + superficie)");
        UseWater = _Use;
        // FRenderSettings invalida OceanTemporal; filtros de tela tratam a disoclusao.
    }

    void Renderer::BuildDefaultScene() {
        FGpuMesh* Sphere = SceneState->Scene.AddMesh(Backend->Device.Native(), FMesh::CreateSphere());

        FRenderable Renderable;
        Renderable.Name     = "Sphere";
        Renderable.Mesh     = Sphere;
        Renderable.Material = nullptr;
        SceneState->Scene.AddRenderable(Renderable);
    }

    void Renderer::CreateConstantBuffer() {
        static_assert(sizeof(FrameConstants) % 256 == 0,
                      "o CB do frame e indexado por sizeof(); root CBV exige 256-alinhado");

        const GpuResources::FUploadBuffer Frame = GpuResources::CreateUploadBuffer(
            Backend->Device.Native(), sizeof(FrameConstants), FCommandQueue::kFramesInFlight);
        ConstantBuffer  = Frame.Resource;
        MappedFrameBase = Frame.Mapped;

        // As duas listas de luz sao lidas como StructuredBuffer (root SRV), nao como CB: o
        // passo e kMaxLights * sizeof(), e arredondar para 256 mudaria o offset por frame.
        const GpuResources::FUploadBuffer Lights = GpuResources::CreateUploadBuffer(
            Backend->Device.Native(), static_cast<u64>(kMaxLights) * sizeof(FGPULight),
            FCommandQueue::kFramesInFlight, false);
        LightBuffer     = Lights.Resource;
        MappedLightBase = Lights.Mapped;

        const GpuResources::FUploadBuffer GILights = GpuResources::CreateUploadBuffer(
            Backend->Device.Native(), static_cast<u64>(kMaxLights) * sizeof(FGPULightGI),
            FCommandQueue::kFramesInFlight, false);
        GILightBuffer     = GILights.Resource;
        MappedGILightBase = GILights.Mapped;

        for (u32 i = 0; i < FCommandQueue::kFramesInFlight; ++i) {
            GILightSRVSlot[i] = Backend->SRVHeap.Allocate(1);
            D3D12_SHADER_RESOURCE_VIEW_DESC Srv{};
            Srv.Format                     = DXGI_FORMAT_UNKNOWN;
            Srv.Shader4ComponentMapping    = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            Srv.ViewDimension              = D3D12_SRV_DIMENSION_BUFFER;
            Srv.Buffer.FirstElement        = static_cast<UINT64>(i) * kMaxLights;
            Srv.Buffer.NumElements         = kMaxLights;
            Srv.Buffer.StructureByteStride = sizeof(FGPULightGI);
            Backend->SRVHeap.CreateSRV(Backend->Device.Native(), GILightBuffer.Get(), Srv, GILightSRVSlot[i]);
        }

        // O deferred usa root SRV; ReSTIR DI usa sua propria tabela de descriptors.
        for (u32 i = 0; i < FCommandQueue::kFramesInFlight; ++i) {
            DirectLightSRVSlot[i] = Backend->SRVHeap.Allocate(1);
            D3D12_SHADER_RESOURCE_VIEW_DESC Srv{};
            Srv.Format                     = DXGI_FORMAT_UNKNOWN;
            Srv.Shader4ComponentMapping    = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            Srv.ViewDimension              = D3D12_SRV_DIMENSION_BUFFER;
            Srv.Buffer.FirstElement        = static_cast<UINT64>(i) * kMaxLights;
            Srv.Buffer.NumElements         = kMaxLights;
            Srv.Buffer.StructureByteStride = sizeof(FGPULight);
            Backend->SRVHeap.CreateSRV(Backend->Device.Native(), LightBuffer.Get(), Srv, DirectLightSRVSlot[i]);
        }

        RecreateObjectCB();
    }



    void Renderer::SetupReflectionsForScene() {
        if (!Backend->Device.RaytracingSupported()) return;
        if (!GBuffer.IsInitialized() || Targets.DepthSRVSlot == kInvalidSlot) return;

        // A direta local usa o snapshot InstanceGeo (do FRaytracingScene), mas nao usa
        // atlas/probes. Se o snapshot ainda nao existe, o passe degenera para not-ready por conta
        // propria; assim uma troca de cena nunca deixa um alvo direto antigo aparentemente valido.
        TemporalMotion.SetupForResize(Backend->Device.Native(), Backend->SRVHeap, RenderWidth(), RenderHeight(),
                                      Targets.DepthSRVSlot, Targets.VelocitySRVSlot,
                                      InstanceTable.MetaSrv(), InstanceTable.TransformSrv(),
                                      InstanceTable.PrevTransformSrv());
        const u32 ReliableVelocitySlot = TemporalMotion.IsReady()
            ? TemporalMotion.MotionSRV() : Targets.VelocitySRVSlot;
        const u32 TemporalTransformSlots[FCommandQueue::kFramesInFlight] = {
            InstanceTable.TransformSrv(), InstanceTable.TransformSrv() };
        const u32 TemporalIdentitySlots[FCommandQueue::kFramesInFlight] = {
            TemporalMotion.IdentitySRV(0), TemporalMotion.IdentitySRV(1) };
        const u32 TemporalSurfaceSlots[FCommandQueue::kFramesInFlight] = {
            TemporalMotion.SurfaceSRV(0), TemporalMotion.SurfaceSRV(1) };

        ReSTIRDI.SetupForResize(Backend->Device.Native(), Backend->SRVHeap, RenderWidth(), RenderHeight(),
            GBuffer.SRVSlot(0), GBuffer.SRVSlot(1), GBuffer.SRVSlot(2), Targets.DepthSRVSlot,
            ReliableVelocitySlot, RaytracingScene.TlasSRVSlot(), RaytracingScene.InstanceGeoSRV(),
            MeshLights.LightSRVSlot(), MeshLights.AliasSRVSlot(),
            DirectLightSRVSlot, TemporalTransformSlots, TemporalSurfaceSlots,
            TemporalIdentitySlots, TemporalMotion.RemapSRV(), InstanceTable.MetaSrv(),
            InstanceTable.TransformSrv(), InstanceTable.PrevTransformSrv());
        // A direta nao depende do volume DDGI. Ela ja vinha antes do early-out que existia aqui;
        // agora ninguem depende, e a ordem so reflete que o pack dela le o TemporalMotion acima.
        SetupNrdDirect();

        // Reflexoes e ReSTIR GI existem sem DDGI; o volume e apenas um fallback opcional.
        // As tabelas usam existencia fisica, enquanto FallbackAvailable controla a leitura.
        const FGIFallbackBindings GIFb = GIFallbackBindingsForSetup();

        Reflections.SetGIParams(DDGI.GridMin(), DDGI.Spacing(), DDGI.GridCount(),
                                DDGI.TileSizeF(), DDGI.AtlasW(), DDGI.AtlasH(), DDGI.MaxRayDistance());
        Reflections.SetupForResize(Backend->Device.Native(), Backend->SRVHeap, RenderWidth(), RenderHeight(),
            RaytracingScene.TlasSRVSlot(), Atmosphere.SkyViewSRV(),
            RaytracingScene.InstanceGeoSRV(), GIFb,
            Targets.DepthSRVSlot, GBuffer.SRVSlot(1), GBuffer.SRVSlot(2), HDREnv.BRDFLutSRV(),
            GBuffer.SRVSlot(0), // GBufferA = BaseColor (tint do metal no reflexo)
            Targets.VelocitySRVSlot,
            Targets.SceneCopyTableStart, Targets.SceneCopyTableStart + 1, Targets.SceneColorMipCount,
            Atmosphere.SkyReflectionSRV(), HDREnv.SpecularSRV(),
            TemporalTransformSlots, TemporalSurfaceSlots, TemporalIdentitySlots,
            TemporalMotion.RemapSRV(), InstanceTable.MetaSrv(), InstanceTable.TransformSrv(),
            InstanceTable.PrevTransformSrv());

        ReSTIRGI.SetGIParams(DDGI.GridMin(), DDGI.Spacing(), DDGI.GridCount(),
                             DDGI.TileSizeF(), DDGI.AtlasW(), DDGI.AtlasH(), DDGI.MaxRayDistance());
        ReSTIRGI.SetupForResize(Backend->Device.Native(), Backend->SRVHeap, RenderWidth(), RenderHeight(),
            RaytracingScene.TlasSRVSlot(), Atmosphere.SkyViewSRV(),
            RaytracingScene.InstanceGeoSRV(), GIFb,
            Targets.DepthSRVSlot, GBuffer.SRVSlot(1), ReliableVelocitySlot);

        // O update do cache possui historico de mundo e nao consome velocity nem DDGI.
        RadianceCache.SetupUpdatePass(Backend->Device.Native(), Backend->SRVHeap,
            RaytracingScene.TlasSRVSlot(), Atmosphere.SkyViewSRV(),
            RaytracingScene.InstanceGeoSRV(), GIFb,
            Targets.DepthSRVSlot, GBuffer.SRVSlot(1), RenderWidth(), RenderHeight());

        // Timers usam o domínio efetivo de cada dispatch.
        TimerGI.Initialize(Backend->Device.Native(), Backend->SRVHeap,
                           ReSTIRGI.TraceWidth(), ReSTIRGI.TraceHeight());
        TimerReflections.Initialize(Backend->Device.Native(), Backend->SRVHeap,
                                    Reflections.TraceWidth(), Reflections.TraceHeight());

        // Debug da BVH: alvo full-res + a tabela t0/t1 (TLAS + snapshot de instancias). Fica aqui
        // porque este ponto e o unico que roda nos DOIS eventos que invalidam a tabela — resize
        // da tela e reconstrucao da cena de RT (os slots mudam nos dois).
        BvhDebug.Resize(Backend->Device.Native(), Backend->SRVHeap, RenderWidth(), RenderHeight());
        BvhDebug.SetSceneSRVs(Backend->Device.Native(), Backend->SRVHeap,
                              RaytracingScene.TlasSRVSlot(), RaytracingScene.InstanceGeoSRV());

        SetupNrdIndirect();
        Reflections.ConfigureLocalDenoiserResources(
            Backend->Device.Native(), Backend->SRVHeap, NeedsLocalReflectionDenoiser());

        // Depois do NRD: o SRV do ReSTIR nasce acima e o da OUT do NRD so existe apos o
        // SetupNrdPack. Registrar antes deixava a saida do denoiser fora da lista p/ sempre.
        RegisterDebugTargets();
    }

    bool Renderer::WantNrdIndirect() const {
        // Alocacao segue o modo pedido, que muda apenas entre frames e dispara Reconcile.
        // O modo efetivo pode degradar sem setter e nao governa o lifetime dos pools.
        return Denoiser == EDenoiser::NRD && UseReSTIRGI &&
               IndirectPrimary == EIndirectPrimary::ReSTIR_SHaRC;
    }

    FGIFallbackBindings Renderer::GIFallbackBindingsForSetup() const {
        // Descriptors ficam latched no setup e seguem a existencia fisica do volume.
        // A habilitacao por frame pertence a FallbackAvailable e nao remonta tabelas.
        if (DDGI.IsReady()) {
            FGIFallbackBindings B{};
            B.IrradianceAtlasSRV = DDGI.IrradianceAtlasSRV();
            B.DistanceAtlasSRV   = DDGI.DistAtlasSRV();
            B.ProbeDataSRV       = DDGI.ProbeDataSRV();
            B.Available          = true;
            return B;
        }
        return GIFallback.Bindings();
    }

    bool Renderer::WantNrdDirect() const {
        return Denoiser == EDenoiser::NRD && UseReSTIRDI;
    }

    bool Renderer::NeedsLocalReflectionDenoiser() const {
        switch (Denoiser) {
            case EDenoiser::NRD:
                return !(WantNrdIndirect() && Nrd.IsReady() &&
                         Reflections.HasNrdSpecResources());
            case EDenoiser::DLSS_RR:
                return !(DlssRR.IsInitialized() && RRGuides.IsReady());
            case EDenoiser::None:
            default:
                return true;
        }
    }

    void Renderer::SetupNrdDirect() {
        if (!WantNrdDirect()) { NrdDirect.ReleaseResources(); return; }
        const u32 ReliableVelocitySlot = TemporalMotion.IsReady()
            ? TemporalMotion.MotionSRV() : Targets.VelocitySRVSlot;
        NrdDirect.SetupForResize(Backend->Device.Native(), RenderWidth(), RenderHeight());
        if (!NrdDirect.IsReady()) return;
        ReSTIRDI.SetupNrdPack(Backend->Device.Native(), Backend->SRVHeap,
            GBuffer.SRVSlot(0), GBuffer.SRVSlot(1), GBuffer.SRVSlot(2),
            Targets.DepthSRVSlot, ReliableVelocitySlot,
            NrdDirect.IoResource(FNrdDenoiser::IO_VIEWZ),
            NrdDirect.IoResource(FNrdDenoiser::IO_NORMAL_ROUGHNESS),
            NrdDirect.IoResource(FNrdDenoiser::IO_MV),
            NrdDirect.IoResource(FNrdDenoiser::IO_DIFF_RADIANCE_HITDIST),
            NrdDirect.IoResource(FNrdDenoiser::IO_SPEC_RADIANCE_HITDIST),
            NrdDirect.IoResource(FNrdDenoiser::IO_OUT_DIFF),
            NrdDirect.IoResource(FNrdDenoiser::IO_OUT_SPEC));
    }

    void Renderer::SetupNrdIndirect() {
        Reflections.SetupNrdSpec(
            Backend->Device.Native(), Backend->SRVHeap, nullptr, nullptr);
        if (!WantNrdIndirect()) {
            Nrd.ReleaseResources();
            return;
        }
        Nrd.SetupForResize(Backend->Device.Native(), RenderWidth(), RenderHeight());
        if (!Nrd.IsReady()) return;
        ReSTIRGI.SetupNrdPack(Backend->Device.Native(), Backend->SRVHeap,
            Nrd.IoResource(FNrdDenoiser::IO_VIEWZ),
            Nrd.IoResource(FNrdDenoiser::IO_NORMAL_ROUGHNESS),
            Nrd.IoResource(FNrdDenoiser::IO_MV),
            Nrd.IoResource(FNrdDenoiser::IO_DIFF_RADIANCE_HITDIST),
            Nrd.IoResource(FNrdDenoiser::IO_OUT_DIFF));
        Reflections.SetupNrdSpec(Backend->Device.Native(), Backend->SRVHeap,
            Nrd.IoResource(FNrdDenoiser::IO_SPEC_RADIANCE_HITDIST),
            Nrd.IoResource(FNrdDenoiser::IO_OUT_SPEC));
    }

    void Renderer::ReconcileNrdAllocation() {
        if (!Initialized || RenderWidth() == 0 || RenderHeight() == 0) return;
        const bool WantsIndirect = WantNrdIndirect();
        const bool IndirectMismatch = WantsIndirect != Nrd.IsReady() ||
            (WantsIndirect && Nrd.IsReady() && !Reflections.HasNrdSpecResources());
        const bool DirectMismatch = WantNrdDirect() != NrdDirect.IsReady();
        const bool LocalMismatch =
            NeedsLocalReflectionDenoiser() != Reflections.HasLocalDenoiserResources();
        if (!IndirectMismatch && !DirectMismatch && !LocalMismatch) return;
        // Os packs guardam descriptors dos recursos NRD; eles nao podem mudar em voo.
        Backend->DirectQueue.Flush();
        if (DirectMismatch) SetupNrdDirect();
        if (IndirectMismatch) SetupNrdIndirect();
        // Calculado depois do setup: se o NRD falhou, preserva/recria o local como fallback.
        Reflections.ConfigureLocalDenoiserResources(
            Backend->Device.Native(), Backend->SRVHeap, NeedsLocalReflectionDenoiser());
        // A OUT do NRD entra e sai da lista do visualizador junto com a alocacao.
        RegisterDebugTargets();
    }


    void Renderer::UpdateCamera(const CameraInput& _Input, f32 _DeltaTime) {
        // Durante a captura, fase de animacao e camera congelam; processos de convergencia usam
        // um delta fixo para manter o aquecimento reproduzivel.
        if (CaptureState->Session.Busy()) {
            FrameState->LastDeltaTime = FRendererCaptureState::kDeltaSeconds;
            return;
        }
        SceneState->Camera.Update(_Input, _DeltaTime);
        FrameState->ElapsedTime  += _DeltaTime;
        FrameState->LastDeltaTime = _DeltaTime;
    }

    void Renderer::SetSunDirection(const Vec3& _Direction) {
        SunDir = _Direction.NormalizedSafe(DefaultSunDirection());
    }

    void Renderer::SetSunAzimuthElevation(f32 _AzimuthDeg, f32 _ElevationDeg) {
        const f32 Az = _AzimuthDeg   * ToRad;
        const f32 El = _ElevationDeg * ToRad;
        const f32 CosEl = std::cos(El);
        SetSunDirection(Vec3{ CosEl * std::sin(Az), std::sin(El), CosEl * std::cos(Az) });
    }

    void Renderer::LoadMoonTexture(const std::wstring& _Path) {
        if (!Initialized || !Atmosphere.IsInitialized()) return;
        Atmosphere.LoadMoonTexture(Backend->Device.Native(), Backend->UploadQueue, Backend->SRVHeap, _Path);
    }

    FTexture* Renderer::ImportRuntimeTexture(const std::wstring& _Path, bool _IsNormalMap,
                                            bool _sRGB) {
        if (!Initialized) return nullptr;

        auto EndsWith = [&](const wchar_t* Ext) {
            const size_t N = wcslen(Ext);
            if (_Path.size() < N) return false;
            return _wcsnicmp(_Path.c_str() + _Path.size() - N, Ext, N) == 0;
        };

        // A decodificacao CPU sai para uma variavel: e dela que o fingerprint de procedencia e
        // tirado, sobre EXATAMENTE os bytes que sobem para a GPU. Ler o arquivo de novo so para
        // hashear reabriria a janela que o fingerprint existe para fechar — entre as duas leituras
        // o arquivo pode mudar, e o hash registrado passaria a descrever algo que nao esta na GPU.
        //
        // Nao custa leitura a mais em nenhum dos dois ramos: o LoadDDS e literalmente
        // CreateFromCPU(LoadDDSCPU(...)), so aberto aqui.
        const FTextureCPUData Cpu = EndsWith(L".dds")
            ? FTexture::LoadDDSCPU(_Path, _sRGB)
            : FTexture::LoadCPU(_Path, _IsNormalMap, _sRGB);
        // Edicao e uma transacao recuperavel. Reserva o descritor ANTES de abrir a fila de
        // upload; heap cheio devolve textura invalida em vez de lancar por dentro do callback
        // Qt com uma command list parcialmente gravada.
        FTexture Tex = FTexture::TryCreateFromCPU(Backend->Device.Native(), Backend->UploadQueue,
                                                  Backend->SRVHeap, Cpu);
        if (!Tex.IsValid()) return nullptr;

        ImportedTextures.push_back(std::make_unique<FTexture>(std::move(Tex)));
        FTexture* Out = ImportedTextures.back().get();
        // Procedencia, para o rebake de micro-map poder reler esta textura.
        //
        // Sem isto, trocar a BaseColor de um material alpha-tested — que e o caso que motivou a
        // reconstrucao — criava uma textura sem procedencia, o rebake devolvia nulo por
        // "procedencia desconhecida", o micro-map antigo continuava e o CollectInstances abortava
        // por chave desatualizada. O dado decodificado logo acima e a fonte das flags e do hash:
        // o rebake vai reler com exatamente a mesma receita.
        OmmBakeInputs.RetainTexturePath(Out, _Path, Cpu);
        return Out;
    }

    bool Renderer::DiscardUnpublishedRuntimeTexture(FTexture* _Texture) {
        if (!_Texture || !Backend) return false;
        const auto It = std::find_if(
            ImportedTextures.begin(), ImportedTextures.end(),
            [_Texture](const std::unique_ptr<FTexture>& Candidate) {
                return Candidate.get() == _Texture;
            });
        if (It == ImportedTextures.end()) return false;

        // A chamada so e valida antes de o ponteiro entrar num material. O upload avulso ja
        // esperou a fila COPY e nenhuma command list da fila direta conhece este descritor.
        OmmBakeInputs.ForgetTexture(_Texture);
        (*It)->Release(Backend->SRVHeap);
        ImportedTextures.erase(It);
        return true;
    }

    FMaterialPreview::ESubmitResult Renderer::SubmitMaterialPreview(
        FMaterial* _Material, const FMaterialPreview::FParams& _Params, u64 _RequestId) {
        if (!Initialized || !_Material) return FMaterialPreview::ESubmitResult::Failed;

        const FGpuMesh* SceneMesh = nullptr;
        Mat44 SceneModel = Mat44::Identity();
        if (_Params.Primitive == FMaterialPreview::PrimSceneMesh) {
            const auto& Rnds = SceneState->Scene.Renderables();
            const FRenderable* Pick = nullptr;
            const int Sel = GetSelectedObject();
            if (Sel >= 0 && Sel < (int)Rnds.size() &&
                Rnds[Sel].Material == _Material && !Rnds[Sel].RaytracingOnly)
                Pick = &Rnds[Sel];
            if (!Pick) {
                for (const auto& R : Rnds) {
                    if (R.Material != _Material || R.RaytracingOnly || !R.Mesh) continue;
                    Pick = &R;
                    break;
                }
            }
            if (Pick && Pick->Mesh && Pick->Mesh->IsValid()) {
                SceneMesh = Pick->Mesh;
                const Vec3 Center = (Pick->AABBMin + Pick->AABBMax) * 0.5f;
                const Vec3 Ext    = (Pick->AABBMax - Pick->AABBMin) * 0.5f;
                f32 Radius = std::sqrt(Ext.X * Ext.X + Ext.Y * Ext.Y + Ext.Z * Ext.Z);
                if (Radius < 1e-3f || Radius > 1e8f) Radius = 0.5f; // AABB ausente/degenerado
                const f32 S = 0.5f / Radius;
                SceneModel = Pick->Transform.Matrix()
                           * Mat44::Translation(-Center)
                           * Mat44::Scale({ S, S, S });
            }
        }

        return MaterialPreview.Submit(Backend->Device.Native(), Backend->DirectQueue, Backend->SRVHeap,
                                      *_Material, _Params, _RequestId, SceneMesh, SceneModel);
    }

    bool Renderer::LoadMaterialPreviewEnvironment(const std::wstring& _Path) {
        if (!Initialized) return false;
        // O HDRI e seus descritores sao compartilhados por jobs de preview. Drenar aqui e raro
        // (browse explicito) e impede sobrescrever a tabela enquanto uma list assincrona a usa.
        Backend->DirectQueue.Flush();
        return MaterialPreview.LoadEnvironment(Backend->Device.Native(), Backend->DirectQueue, Backend->SRVHeap, _Path);
    }

    void Renderer::LoadStarCatalog(const std::wstring& _Path) {
        if (!Initialized || !Atmosphere.IsInitialized()) return;
        Atmosphere.LoadStarCatalog(Backend->Device.Native(), Backend->SRVHeap, _Path);
    }

    bool Renderer::WorldToScreen(const Vec3& _W, f32& _Sx, f32& _Sy) const {
        const Mat44& M = FrameState->LastViewProj;
        const f32 cx = _W.X*M.M[0][0] + _W.Y*M.M[1][0] + _W.Z*M.M[2][0] + M.M[3][0];
        const f32 cy = _W.X*M.M[0][1] + _W.Y*M.M[1][1] + _W.Z*M.M[2][1] + M.M[3][1];
        const f32 cw = _W.X*M.M[0][3] + _W.Y*M.M[1][3] + _W.Z*M.M[2][3] + M.M[3][3];
        if (cw <= 1e-5f) return false;
        const f32 ndcx = cx / cw, ndcy = cy / cw;
        _Sx = (ndcx * 0.5f + 0.5f) * static_cast<f32>(Backend->SwapChain.GetWidth());
        _Sy = (0.5f - ndcy * 0.5f) * static_cast<f32>(Backend->SwapChain.GetHeight());
        return true;
    }

    bool Renderer::ScreenToRay(u32 _X, u32 _Y, Vec3& _O, Vec3& _D) const {
        const u32 Wd = Backend->SwapChain.GetWidth(), Ht = Backend->SwapChain.GetHeight();
        if (Wd == 0 || Ht == 0) return false;
        const f32 ndcx = ((static_cast<f32>(_X) + 0.5f) / Wd) * 2.0f - 1.0f;
        const f32 ndcy = 1.0f - ((static_cast<f32>(_Y) + 0.5f) / Ht) * 2.0f;
        const Mat44 Inv = FrameState->LastViewProj.Inverse();
        const f32 v[4] = { ndcx, ndcy, 0.5f, 1.0f };
        f32 w[4];
        for (int j = 0; j < 4; ++j)
            w[j] = v[0]*Inv.M[0][j] + v[1]*Inv.M[1][j] + v[2]*Inv.M[2][j] + v[3]*Inv.M[3][j];
        if (std::fabs(w[3]) < 1e-9f) return false;
        const Vec3 WorldPt{ w[0]/w[3], w[1]/w[3], w[2]/w[3] };
        _O = SceneState->Camera.GetPosition();
        _D = (WorldPt - _O).NormalizedSafe(Vec3::UnitZ());
        return true;
    }

}
