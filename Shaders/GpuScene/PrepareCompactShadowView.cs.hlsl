// Patch the four CB templates and dispatch size entirely on the GPU. CPU never reads the
// compact count to route work. Broad-phase faults propagate into each face's finalization.
#include "GpuBatchCounters.hlsli"
cbuffer PrepareCB : register(b0) { uint4 Params; };
StructuredBuffer<uint> Count : register(t0);
StructuredBuffer<uint> BroadCounters : register(t1);
RWStructuredBuffer<uint> Constants : register(u0);
RWStructuredBuffer<uint> DispatchArgs : register(u1);
RWStructuredBuffer<uint> ExpandCounters : register(u2);
[numthreads(1, 1, 1)]
void main() {
    uint Total = 0u;
    bool Bad = false;
    for (uint K = 0u; K < SMILE_EXPAND_COUNTER_COUNT; ++K) {
        uint V = BroadCounters[K];
        if (V > Params.x || Total > Params.x - V) Bad = true;
        else Total += V;
    }
    Bad = Bad || Total != Params.x || Count[0] > Params.x || Count[1] > Params.x ||
        (Count[0] <= Params.x && Count[1] != Params.x - Count[0]) ||
        BroadCounters[SMILE_EXPAND_COUNTER_INVALID_SLOT] != 0u ||
        BroadCounters[SMILE_EXPAND_COUNTER_RT_ONLY] != 0u ||
        BroadCounters[SMILE_EXPAND_COUNTER_OVERFLOW] != 0u;
    uint N = Bad ? 0u : Count[0];
    // 256-byte CB slices: classify, scatter, finalization, cull.
    Constants[0] = N;
    Constants[64] = N;
    Constants[129] = N;
    Constants[208] = N;
    DispatchArgs[0] = (N + 63u) / 64u;
    DispatchArgs[1] = 1u;
    DispatchArgs[2] = 1u;
    for (uint E = 0u; E < SMILE_EXPAND_COUNTER_COUNT; ++E) ExpandCounters[E] = 0u;
    ExpandCounters[SMILE_EXPAND_COUNTER_EXPANDED] = N;
    if (Bad) ExpandCounters[SMILE_EXPAND_COUNTER_OVERFLOW] = 1u;
}
