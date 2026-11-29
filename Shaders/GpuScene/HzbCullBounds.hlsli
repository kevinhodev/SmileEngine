#ifndef SMILE_HZB_CULL_BOUNDS_HLSLI
#define SMILE_HZB_CULL_BOUNDS_HLSLI

// Screen contains the size of the source depth, the mip count, and the reverse-Z bias.
bool GpuHzbOccluded(Texture2D<float> Hzb, float4 Screen, float3 Lo, float3 Hi) {
    if (Hi.x < -1.0 || Lo.x > 1.0 || Hi.y < -1.0 || Lo.y > 1.0 || Hi.z <= 0.0) return false;
    float2 MinUV = saturate(float2(Lo.x, -Hi.y) * 0.5 + 0.5);
    float2 MaxUV = saturate(float2(Hi.x, -Lo.y) * 0.5 + 0.5);
    // Outward rounding plus a pixel, using the same jittered projection that wrote depth.
    int2 First = max(int2(floor(MinUV * Screen.xy)) - 1, 0);
    int2 Last = min(int2(ceil(MaxUV * Screen.xy)) + 1, int2(Screen.xy) - 1);
    if (any(Last < First)) return false;
    First >>= 1; Last >>= 1; // Mip 0 is half resolution, power-of-two padded.
    uint Mip = 0;
    while (any((Last >> Mip) - (First >> Mip) > 3) && Mip + 1 < uint(Screen.z)) ++Mip;
    First >>= Mip; Last >>= Mip;
    float Farthest = 1.0;
    for (int Y = First.y; Y <= Last.y; ++Y)
        for (int X = First.x; X <= Last.x; ++X)
            Farthest = min(Farthest, Hzb.Load(int3(X, Y, Mip)));
    return Hi.z + Screen.w < Farthest;
}

#endif
