#pragma once

#include <d3d12.h>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include "Smile/Core/Types.h"

namespace Smile {
    // Profiler de GPU por passe via timestamp queries: cada escopo grava EndQuery(TIMESTAMP)
    // no inicio e no fim, o frame resolve tudo pra um readback ring e o resultado e lido
    // kFramesInFlight frames depois (quando o fence do slot ja garantiu que a GPU terminou —
    // mesmo wait que o CommandQueue.BeginFrame ja faz, entao a leitura nunca bloqueia).
    // Escopos podem aninhar (pilha); ms suavizado por media movel exponencial.
    class FGpuProfiler {
    public:
        static constexpr u32 kMaxScopes = 96;

        void Initialize(ID3D12Device* Device, ID3D12CommandQueue* Queue, u32 FramesInFlight);
        bool IsInitialized() const { return QueryHeap != nullptr; }

        // Opt-in before rendering. The scope must occur at most once per frame on a direct queue.
        void EnablePipelineStatistics(ID3D12Device* Device, const char* ScopeName);
        const auto& PipelineStatistics() const { return LastPipelineStatistics; }

        // Ordem por frame: BeginFrame (le o slot antigo) -> Begin/End dos passes -> Resolve
        // (ultima coisa antes do Close). Nomes DEVEM ser literais/estaveis (guarda o ponteiro).
        // SourceFrameIndex e a identidade GLOBAL do frame que gravou os timestamps deste slot.
        // Sem ela, Results() devolve medidas de kFramesInFlight frames atras sem dizer de qual
        // frame vieram, e quem junta CPU com GPU correlaciona frames diferentes sem perceber.
        void BeginFrame(u32 FrameSlot, u64 SourceFrameIndex = 0);
        void Begin(ID3D12GraphicsCommandList* List, const char* Name);
        void End(ID3D12GraphicsCommandList* List); // fecha o escopo aberto mais recente
        void Resolve(ID3D12GraphicsCommandList* List);

        struct FScopeResult {
            const char* Name = nullptr;
            f64 Milliseconds = 0.0; // suavizado (EMA 0.1)
            u32 Depth = 0;          // 0 = raiz; filhos incrementam conforme a pilha Begin/End
            // Timestamp do frame lido, sem suavizacao. A UI continua usando Milliseconds; este
            // campo existe para capturas estatisticas nao tratarem amostras de uma EMA como se
            // fossem observacoes independentes.
            f64 RawMilliseconds = 0.0;
        };
        // Snapshot do ultimo frame lido, na ordem de gravacao ("Frame" total incluso).
        const std::vector<FScopeResult>& Results() const { return LastResults; }
        // Frame que produziu o conteudo de Results(). Fica ATRASADO em relacao ao frame corrente
        // (o slot so e legivel depois do fence), e e justamente por isso que ele existe.
        u64 ResultsFrameIndex() const { return LastResultsFrameIndex; }

    private:
        friend struct FGpuProfilerTestAccess;
        struct FScopeRec {
            const char* Name = nullptr;
            u32 BeginQuery = 0;
            u32 EndQuery   = 0;
            u32 Depth      = 0;
            bool CountPipeline = false;
        };

        ComPtr<ID3D12QueryHeap> QueryHeap;
        ComPtr<ID3D12Resource>  Readback;
        const u64* ReadbackMapped = nullptr; // mapeado persistente (heap READBACK)
        ComPtr<ID3D12QueryHeap> PipelineQueryHeap;
        ComPtr<ID3D12Resource> PipelineReadback;
        const D3D12_QUERY_DATA_PIPELINE_STATISTICS* PipelineMapped = nullptr;
        std::string PipelineScopeName;
        bool ResolvePipeline = false;
        std::optional<D3D12_QUERY_DATA_PIPELINE_STATISTICS> LastPipelineStatistics;

        u64 TimestampFrequency = 0;
        u32 FramesInFlight_    = 2;
        u32 QueriesPerFrame    = kMaxScopes * 2;
        u32 FrameSlot_         = 0;
        u32 NextQuery          = 0; // proxima query LOCAL do slot corrente
        // A rejected Begin still owns an End. Keep those pairs away from recorded parents.
        u32 DroppedScopeDepth  = 0;

        std::vector<FScopeRec>              CurrentScopes;
        std::vector<u32>                    OpenStack;
        std::vector<std::vector<FScopeRec>> PendingScopes; // por slot: o que foi gravado la
        std::unordered_map<std::string, f64> Smoothed;
        std::vector<FScopeResult>           LastResults;
        std::vector<u64>                    PendingFrameIndex; // por slot, pareado com PendingScopes
        u64                                 LastResultsFrameIndex = 0;
    };

    // Escopo RAII: FGpuScope S(Profiler, List, "Nome");
    class FGpuScope {
    public:
        FGpuScope(FGpuProfiler& _Profiler, ID3D12GraphicsCommandList* _List, const char* _Name)
            : Profiler(_Profiler), List(_List) {
            Profiler.Begin(List, _Name);
        }
        ~FGpuScope() { Profiler.End(List); }
        FGpuScope(const FGpuScope&) = delete;
        FGpuScope& operator=(const FGpuScope&) = delete;

    private:
        FGpuProfiler&              Profiler;
        ID3D12GraphicsCommandList* List;
    };
}
