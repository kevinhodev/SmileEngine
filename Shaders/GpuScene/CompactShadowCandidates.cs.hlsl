// Policy rejection ran for this view: sphere for points, sphere + planes for spots,
// five planes + mobility + size for CSM. Invalid sentinels must still reach validation;
// raw expand canaries additionally suppress every view that shares their source.
cbuffer CompactCB : register(b0) {
    uint4 Params;
#ifdef SUN_PASS_MASKS
    uint4 MaskOptions;
#endif
};
#ifdef SUN_PASS_MASKS
// Shares the expand CB: its second row's y is reserved for this view bit. Expand ignores it.
StructuredBuffer<uint> PassMasks : register(t1);
#endif
StructuredBuffer<uint> Slots : register(t0);
RWStructuredBuffer<uint> CompactSlots : register(u0);
RWStructuredBuffer<uint> Count : register(u1);
[numthreads(64, 1, 1)]
void main(uint3 Tid : SV_DispatchThreadID) {
    // Keep tail lanes active through the wave operations. Reserve once per wave, not one
    // global atomic for every rejected object in a million-instance light broad phase.
    bool Active = Tid.x < Params.x;
    uint Slot = 0xFFFFFFFEu;
    if (Active) Slot = Slots[Tid.x];
#ifdef SUN_PASS_MASKS
    bool Keep = false;
    if(Active) Keep = (PassMasks[Tid.x] & MaskOptions.y) != 0u;
#else
    bool Keep = Active && Slot != 0xFFFFFFFEu && Slot != 0xFFFFFFFCu && Slot != 0xFFFFFFFBu;
#endif
    uint Kept = WaveActiveCountBits(Keep);
    uint Rejected = WaveActiveCountBits(Active && !Keep);
    uint Base = 0u;
    if (WaveIsFirstLane()) {
        if (Kept != 0u) InterlockedAdd(Count[0], Kept, Base);
        if (Rejected != 0u) InterlockedAdd(Count[1], Rejected);
    }
    Base = WaveReadLaneFirst(Base);
    uint Position = Base + WavePrefixCountBits(Keep);
    // Each input contributes at most once; output capacity is the full input capacity.
    if (Keep && Position < Params.x) CompactSlots[Position] = Slot;
}
