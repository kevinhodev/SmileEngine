#pragma once

#include "Smile/Core/Types.h"
#include "Smile/Math/Math.h"
#include <array>
#include <cstddef>
#include <cstring>

namespace Smile {
    // One bit per CSM half-view: cascade*2 + (dynamic ? 1 : 0). Five planes deliberately
    // exclude light near: pancaking still admits casters behind it.
    struct alignas(16) FGpuSunMaskCascade {
        std::array<Vec4,5> Planes{};
        f32 MinExtent = 0;
        u32 Padding[3]{};
    };
    struct FGpuSunPassMaskPlan {
        std::array<FGpuSunMaskCascade,4> Cascades{};
        u32 ActiveViews = 0;
        u32 ForcedDynamicSlot = 0xFFFFFFFFu;
    };
    struct alignas(16) FGpuSunMaskConstants {
        u32 Outputs = 0, BoundsCapacity = 0, ActiveViews = 0, ForcedDynamicSlot = 0xFFFFFFFFu;
        std::array<FGpuSunMaskCascade,4> Cascades{};
    };
    static_assert(sizeof(FGpuSunMaskCascade)==96 && offsetof(FGpuSunMaskCascade,MinExtent)==80);
    static_assert(sizeof(FGpuSunMaskConstants)==400 && offsetof(FGpuSunMaskConstants,Cascades)==16);

    inline bool SameSunPassMaskPlan(const FGpuSunPassMaskPlan& A,const FGpuSunPassMaskPlan& B) {
        if(A.ActiveViews!=B.ActiveViews || A.ForcedDynamicSlot!=B.ForcedDynamicSlot) return false;
        for(u32 C=0;C<4;++C)
            if(A.Cascades[C].MinExtent!=B.Cascades[C].MinExtent ||
                std::memcmp(A.Cascades[C].Planes.data(),B.Cascades[C].Planes.data(),5*sizeof(Vec4))!=0)
                return false;
        return true;
    }
}
