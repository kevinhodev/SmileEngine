RaytracingAccelerationStructure Scene : register(t0);
RWStructuredBuffer<uint> Hit : register(u0);

cbuffer Probe : register(b0) {
    float3 Origin;
};

[numthreads(1, 1, 1)]
void main() {
    RayDesc Ray;
    Ray.Origin = Origin;
    Ray.Direction = float3(0, 0, 1);
    Ray.TMin = 0.0;
    Ray.TMax = 32.0;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> Query;
    Query.TraceRayInline(Scene, RAY_FLAG_NONE, 0xff, Ray);
    while (Query.Proceed()) {}
    Hit[0] = Query.CommittedStatus() == COMMITTED_TRIANGLE_HIT
        ? Query.CommittedInstanceID() + 1u : 0u;
}
