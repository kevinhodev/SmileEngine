#include "../Scene/GpuSceneTables.hlsli"
#include "HzbCullBounds.hlsli"

cbuffer TemporalDepthCB : register(b0) {
    row_major float4x4 HzbViewProjection;
    uint4 Params; // outputs, bounds capacity, phase, current occlusion enabled
    float4 Screen;
};
StructuredBuffer<GpuInstanceBounds> Bounds : register(t0);
Texture2D<float> HZB : register(t1);
StructuredBuffer<GpuInstanceMeta> Meta : register(t2);
RWStructuredBuffer<uint> Slots : register(u0);
RWStructuredBuffer<uint2> Partition : register(u1); // original frustum result, deferred bit

static const uint Defer = 1u, Recover = 2u;
static const uint Occluded = 0xFFFFFFFDu; // policy sentinel shared by classify and scatter

bool OccludedByHzb(uint Slot) {
    float3 C = Bounds[Slot].Center.xyz;
    float3 E = Bounds[Slot].Extent.xyz;
    if (!all(isfinite(C)) || !all(isfinite(E)) || any(E < 0.0) || all(E == 0.0)) return false;
    float3 Lo = 1e30, Hi = -1e30;
    [unroll] for (uint K = 0; K < 8; ++K) {
        float3 P = C + E * (float3(K & 1, (K >> 1) & 1, (K >> 2) & 1) * 2.0 - 1.0);
        float4 Q = mul(float4(P, 1.0), HzbViewProjection);
        if (!all(isfinite(Q)) || Q.w <= 1e-4 || Q.z >= Q.w) return false;
        Lo = min(Lo, Q.xyz / Q.w);
        Hi = max(Hi, Q.xyz / Q.w);
    }
    return GpuHzbOccluded(HZB, Screen, Lo, Hi);
}

[numthreads(64, 1, 1)]
void main(uint3 Tid : SV_DispatchThreadID) {
    uint I = Tid.x;
    if (I >= Params.x) return;
    if (Params.z == Defer) {
        uint Slot = Slots[I];
        bool Deferred = false;
        if (Slot < Params.y) {
            uint Moving = SMILE_INSTANCE_FLAG_DYNAMIC | SMILE_INSTANCE_FLAG_TRANSFORM_CHANGED;
            if ((Meta[Slot].Flags & Moving) == 0) Deferred = OccludedByHzb(Slot);
        }
        Partition[I] = uint2(Slot, Deferred ? 1u : 0u);
        if (Deferred) Slots[I] = Occluded;
        return;
    }

    uint2 Saved = Partition[I];
    // Preserve the original frustum policy sentinels and invalid-slot canaries.
    if (Saved.x >= Params.y) { Slots[I] = Saved.x; return; }
    // Recovery draws only the deferred survivors. The G-buffer stream restores BOTH groups.
    if (Params.z == Recover && Saved.y == 0) { Slots[I] = Occluded; return; }
    Slots[I] = Params.w != 0u && OccludedByHzb(Saved.x) ? Occluded : Saved.x;
}
