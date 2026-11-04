// The GPU-patched classify CB supplies the compact count. Its reserved final word carries
// this face's bit; classify ignores it. No bounds/meta fetch is repeated per face.
cbuffer ApplyMaskCB : register(b0) { uint4 Params; uint4 Options; };
StructuredBuffer<uint> Slots : register(t0);
StructuredBuffer<uint> Masks : register(t1);
RWStructuredBuffer<uint> ExpandedSlots : register(u0);
[numthreads(64, 1, 1)]
void main(uint3 Tid : SV_DispatchThreadID) {
    if (Tid.x >= Params.x) return;
    ExpandedSlots[Tid.x] = (Masks[Tid.x] & Options.w) != 0u ? Slots[Tid.x] : 0xFFFFFFFEu;
}
