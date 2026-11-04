#include "../Scene/GpuSceneTables.hlsli"

struct CascadeVolume { float4 Planes[5]; float4 Limits; };
cbuffer SunMaskCB : register(b0) {
    uint4 Params; // outputs, bounds/meta capacity, active half-views, dragged slot
    CascadeVolume Cascades[4];
};
StructuredBuffer<uint> Slots : register(t0);
StructuredBuffer<GpuInstanceBounds> Bounds : register(t1);
StructuredBuffer<GpuInstanceMeta> Meta : register(t2);
RWStructuredBuffer<uint> Masks : register(u0);

[numthreads(64,1,1)]
void main(uint3 Tid : SV_DispatchThreadID) {
    if(Tid.x>=Params.x) return;
    uint Slot=Slots[Tid.x];
    // Invalid source slots remain in every active view, where classify/finalize report them.
    // Raw expand canaries are retained independently, including overflow without a sentinel.
    if(Slot>=Params.y) { Masks[Tid.x]=Params.z; return; }
    bool Dynamic=(Meta[Slot].Flags & SMILE_INSTANCE_FLAG_DYNAMIC)!=0u || Slot==Params.w;
    // A dynamic-only cache update should not fetch bounds for the static population.
    if((Params.z & (Dynamic?0xAAu:0x55u))==0u) { Masks[Tid.x]=0u; return; }
    float3 C=Bounds[Slot].Center.xyz, E=Bounds[Slot].Extent.xyz;
    bool Valid=all(isfinite(C)) && all(isfinite(E)) && all(E>=0.0) && any(E!=0.0);
    uint Mask=0u;
    [unroll] for(uint Cascade=0;Cascade<4;++Cascade) {
        uint Bit=1u << (Cascade*2u+(Dynamic?1u:0u));
        if((Params.z & Bit)==0u) continue;
        bool Keep=true;
        if(Valid) {
            Keep=!(max(max(E.x,E.y),E.z)*2.0<Cascades[Cascade].Limits.x);
            for(uint P=0;P<5 && Keep;++P) {
                float4 Plane=Cascades[Cascade].Planes[P];
                float3 Positive=C+float3(Plane.x>=0.0?E.x:-E.x,
                    Plane.y>=0.0?E.y:-E.y,Plane.z>=0.0?E.z:-E.z);
                const float Roundoff=8.0*1.192092896e-7*
                    (dot(abs(Plane.xyz),abs(C)+E)+abs(Plane.w)+1.0);
                Keep=!(dot(Plane.xyz,Positive)+Plane.w<-Roundoff);
            }
        }
        // Same conservative invalid-bounds policy as CullCandidates; mobility still applies.
        if(Keep) Mask|=Bit;
    }
    Masks[Tid.x]=Mask; // write zero too: stale masks must never survive a new Prepare
}
