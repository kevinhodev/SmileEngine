#include "../Scene/GpuSceneTables.hlsli"

struct FaceVolume { float4 Planes[6]; };
cbuffer LocalMaskCB : register(b0) {
    uint4 Params; // bounds capacity; remaining words reserved
    FaceVolume Faces[6];
};
StructuredBuffer<uint> Slots : register(t0);
StructuredBuffer<GpuInstanceBounds> Bounds : register(t1);
StructuredBuffer<uint> CompactCount : register(t2);
RWStructuredBuffer<uint> Masks : register(u0);

[numthreads(64, 1, 1)]
void main(uint3 Tid : SV_DispatchThreadID) {
    if (Tid.x >= CompactCount[0]) return;
    uint Slot = Slots[Tid.x];
    // Invalid slots must survive to classify; raw broad-phase canaries also reach finalize.
    if (Slot >= Params.x) { Masks[Tid.x] = 0x3Fu; return; }
    float3 C = Bounds[Slot].Center.xyz, E = Bounds[Slot].Extent.xyz;
    bool Valid = all(isfinite(C)) && all(isfinite(E)) && all(E >= 0.0) && any(E != 0.0);
    uint Mask = 0u;
    [unroll] for (uint Face = 0; Face < 6; ++Face) {
        bool Keep = true;
        for (uint P = 0; P < 6 && Keep && Valid; ++P) {
            float4 Plane = Faces[Face].Planes[P];
            float3 Positive = C + float3(Plane.x >= 0.0 ? E.x : -E.x,
                Plane.y >= 0.0 ? E.y : -E.y, Plane.z >= 0.0 ? E.z : -E.z);
            const float Roundoff = 8.0 * 1.192092896e-7 *
                (dot(abs(Plane.xyz), abs(C) + E) + abs(Plane.w) + 1.0);
            Keep = !(dot(Plane.xyz, Positive) + Plane.w < -Roundoff);
        }
        if (Keep) Mask |= 1u << Face;
    }
    Masks[Tid.x] = Mask; // includes zero; the next light must not inherit an old face
}
