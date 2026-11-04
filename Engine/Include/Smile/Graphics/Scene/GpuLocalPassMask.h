#pragma once

#include "Smile/Core/Types.h"
#include "Smile/Math/Math.h"
#include <array>
#include <cstddef>
#include <cstring>

namespace Smile {
    // One point light, six perspective frusta. Near planes are retained, unlike CSM.
    // The sphere-compacted source and its masks are shared only by consecutive faces.
    struct FGpuLocalPassMaskPlan {
        std::array<std::array<Vec4, 6>, 6> Planes{};
        Vec4 LightSphere{};
        u32 BaseView = 0;
    };
    struct alignas(16) FGpuLocalMaskConstants {
        u32 BoundsCapacity = 0;
        u32 Padding[3]{};
        std::array<std::array<Vec4, 6>, 6> Planes{};
    };
    static_assert(sizeof(FGpuLocalMaskConstants) == 592);
    static_assert(offsetof(FGpuLocalMaskConstants, Planes) == 16);

    inline bool SameLocalPassMaskPlan(const FGpuLocalPassMaskPlan& A,
                                     const FGpuLocalPassMaskPlan& B) {
        return A.BaseView == B.BaseView &&
            std::memcmp(&A.LightSphere, &B.LightSphere, sizeof(Vec4)) == 0 &&
            std::memcmp(A.Planes.data(), B.Planes.data(), sizeof(A.Planes)) == 0;
    }
}
