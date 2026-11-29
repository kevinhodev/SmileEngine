#include "Smile/Graphics/Debug/GpuProfiler.h"
#include "Smile/Graphics/Backend/D3D12/GpuResources.h"
#include "Smile/Core/HResultCheck.h"
#include "Smile/Core/Logger.h"

namespace Smile {
    void FGpuProfiler::Initialize(ID3D12Device* _Device, ID3D12CommandQueue* _Queue,
                                  u32 _FramesInFlight) {
        FramesInFlight_ = _FramesInFlight;
        QueriesPerFrame = kMaxScopes * 2;

        if (FAILED(_Queue->GetTimestampFrequency(&TimestampFrequency)) ||
            TimestampFrequency == 0) {
            LogWarning("[GPU] Timestamp frequency indisponivel; profiler de GPU desativado");
            return;
        }

        D3D12_QUERY_HEAP_DESC HeapDesc{};
        HeapDesc.Type  = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
        HeapDesc.Count = QueriesPerFrame * FramesInFlight_;
        SMILE_HR(_Device->CreateQueryHeap(&HeapDesc, IID_PPV_ARGS(&QueryHeap)));

        const u64 ReadbackBytes =
            static_cast<u64>(QueriesPerFrame) * FramesInFlight_ * sizeof(u64);
        Readback = GpuResources::CreateReadbackBuffer(_Device, ReadbackBytes);

        // Map persistente: heap READBACK aceita; a leitura por slot so acontece depois do
        // wait de fence do frame (feito pelo CommandQueue.BeginFrame). Range de leitura
        // COMPLETO aqui — ao contrario do upload, a CPU e quem le.
        void* Ptr = nullptr;
        const D3D12_RANGE All{ 0, static_cast<SIZE_T>(ReadbackBytes) };
        SMILE_HR(Readback->Map(0, &All, &Ptr));
        ReadbackMapped = reinterpret_cast<const u64*>(Ptr);

        PendingScopes.resize(FramesInFlight_);
        PendingFrameIndex.assign(FramesInFlight_, 0);
        CurrentScopes.reserve(kMaxScopes);
        OpenStack.reserve(8);
        LogDebug("[GPU] Profiler de timestamps inicializado (" +
                std::to_string(kMaxScopes) + " escopos/frame)");
    }

    void FGpuProfiler::EnablePipelineStatistics(ID3D12Device* _Device, const char* _ScopeName) {
        if (PipelineQueryHeap) return;

        D3D12_QUERY_HEAP_DESC Desc{};
        Desc.Type = D3D12_QUERY_HEAP_TYPE_PIPELINE_STATISTICS;
        Desc.Count = FramesInFlight_;
        ComPtr<ID3D12QueryHeap> Heap;
        SMILE_HR(_Device->CreateQueryHeap(&Desc, IID_PPV_ARGS(&Heap)));
        const auto Bytes = FramesInFlight_ * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS);
        auto Buffer = GpuResources::CreateReadbackBuffer(_Device, Bytes);
        PipelineScopeName = _ScopeName;
        void* Ptr = nullptr;
        const D3D12_RANGE Range{0, Bytes};
        SMILE_HR(Buffer->Map(0, &Range, &Ptr));
        PipelineMapped = static_cast<const D3D12_QUERY_DATA_PIPELINE_STATISTICS*>(Ptr);
        PipelineReadback = std::move(Buffer);
        PipelineQueryHeap = std::move(Heap);
    }

    void FGpuProfiler::BeginFrame(u32 _FrameSlot, u64 _SourceFrameIndex) {
        if (!IsInitialized()) return;
        FrameSlot_ = _FrameSlot;

        // Le o que este slot gravou ha kFramesInFlight frames — o fence do slot ja foi
        // esperado pelo BeginFrame da fila, entao os ticks estao completos no readback.
        const auto& Old = PendingScopes[FrameSlot_];
        if (!Old.empty()) {
            const u64* Base = ReadbackMapped +
                static_cast<size_t>(FrameSlot_) * QueriesPerFrame;
            const f64 TicksToMs = 1000.0 / static_cast<f64>(TimestampFrequency);

            LastResults.clear();
            LastResults.reserve(Old.size());
            LastPipelineStatistics.reset();
            // Identidade do frame que GRAVOU este slot, nao a do frame corrente.
            LastResultsFrameIndex = PendingFrameIndex[FrameSlot_];
            for (const FScopeRec& S : Old) {
                if (S.CountPipeline) LastPipelineStatistics = PipelineMapped[FrameSlot_];
                const u64 T0 = Base[S.BeginQuery];
                const u64 T1 = Base[S.EndQuery];
                const f64 Ms = (T1 > T0) ? static_cast<f64>(T1 - T0) * TicksToMs : 0.0;

                auto [It, Inserted] = Smoothed.try_emplace(S.Name, Ms);
                if (!Inserted) It->second += (Ms - It->second) * 0.1; // EMA
                LastResults.push_back({ S.Name, It->second, S.Depth, Ms });
            }
        }

        CurrentScopes.clear();
        OpenStack.clear();
        NextQuery = 0;
        DroppedScopeDepth = 0;
        ResolvePipeline = false;
        // Registrado ANTES de gravar: o Resolve copia CurrentScopes para o slot, e este indice
        // e o do frame que esta comecando agora a preencher esse mesmo slot.
        PendingFrameIndex[FrameSlot_] = _SourceFrameIndex;
    }

    void FGpuProfiler::Begin(ID3D12GraphicsCommandList* _List, const char* _Name) {
        if (!IsInitialized()) return;
        if (DroppedScopeDepth != 0 || CurrentScopes.size() >= kMaxScopes ||
            NextQuery + 2 > QueriesPerFrame) {
            ++DroppedScopeDepth;
            return;
        }

        FScopeRec Rec;
        Rec.Name       = _Name;
        Rec.BeginQuery = NextQuery++;
        Rec.EndQuery   = NextQuery++; // reservado ja; o End so grava
        Rec.Depth      = static_cast<u32>(OpenStack.size());
        Rec.CountPipeline = PipelineQueryHeap && _Name == PipelineScopeName;
        if (Rec.CountPipeline)
            _List->BeginQuery(PipelineQueryHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, FrameSlot_);
        _List->EndQuery(QueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                        FrameSlot_ * QueriesPerFrame + Rec.BeginQuery);
        OpenStack.push_back(static_cast<u32>(CurrentScopes.size()));
        CurrentScopes.push_back(Rec);
    }

    void FGpuProfiler::End(ID3D12GraphicsCommandList* _List) {
        if (!IsInitialized()) return;
        if (DroppedScopeDepth != 0) {
            --DroppedScopeDepth;
            return;
        }
        if (OpenStack.empty()) return;
        const FScopeRec& Rec = CurrentScopes[OpenStack.back()];
        OpenStack.pop_back();
        _List->EndQuery(QueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                        FrameSlot_ * QueriesPerFrame + Rec.EndQuery);
        if (Rec.CountPipeline) {
            _List->EndQuery(PipelineQueryHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS, FrameSlot_);
            ResolvePipeline = true;
        }
    }

    void FGpuProfiler::Resolve(ID3D12GraphicsCommandList* _List) {
        if (!IsInitialized()) return;
        if (NextQuery > 0) {
            _List->ResolveQueryData(
                QueryHeap.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                FrameSlot_ * QueriesPerFrame, NextQuery, Readback.Get(),
                static_cast<UINT64>(FrameSlot_) * QueriesPerFrame * sizeof(u64));
        }
        if (ResolvePipeline)
            _List->ResolveQueryData(PipelineQueryHeap.Get(), D3D12_QUERY_TYPE_PIPELINE_STATISTICS,
                                    FrameSlot_, 1, PipelineReadback.Get(),
                                    static_cast<u64>(FrameSlot_) * sizeof(D3D12_QUERY_DATA_PIPELINE_STATISTICS));
        PendingScopes[FrameSlot_] = CurrentScopes;
    }
}
