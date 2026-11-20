#pragma once
#include "Smile/Core/Types.h"
#include <array>
#include <span>

namespace Smile {
    enum EGpuRasterFallback : u32 {
        GpuRasterEligible, GpuRasterBlend, GpuRasterUnsupportedClass,
        GpuRasterMeshOffsets, GpuRasterMeshIndexCount,
        GpuRasterMissingInstance, GpuRasterInvalidMaterial, GpuRasterInvalidMesh,
        GpuRasterReasonCount
    };
    inline const char* GpuRasterFallbackKey(u32 Reason) {
        constexpr const char* Keys[]{"eligible", "blend", "unsupportedClass", "meshOffsets",
            "meshIndexCount", "missingInstance", "invalidMaterial", "invalidMesh"};
        static_assert(std::size(Keys) == GpuRasterReasonCount);
        return Reason < GpuRasterReasonCount ? Keys[Reason] : "unknown";
    }
    struct FGpuRasterOffender { u32 MaterialRow = 0, Items = 0; };
    struct FGpuRasterFallbackStats {
        static constexpr u32 kTopCount = 8;
        bool Enabled = false;
        u32 Considered = 0;
        std::array<u32, GpuRasterReasonCount> Reasons{};
        std::array<FGpuRasterOffender, kTopCount> TopMaterials{};
        u32 TopCount = 0;
        // Unique scene items BEFORE camera/light culling, never draws or per-view counts.
        void Count(u32 Reason, u32 MaterialRow, std::span<u32> MaterialCounts) {
            if (!Enabled) return;
            ++Considered; ++Reasons[Reason];
            if (Reason != GpuRasterEligible && MaterialRow < MaterialCounts.size()) ++MaterialCounts[MaterialRow];
        }
        void Remove(u32 Reason, u32 MaterialRow, std::span<u32> MaterialCounts) {
            if (!Enabled) return;
            --Considered;
            --Reasons[Reason];
            if (Reason != GpuRasterEligible && MaterialRow < MaterialCounts.size()) --MaterialCounts[MaterialRow];
        }
        void Finish(std::span<const u32> MaterialCounts) {
            TopMaterials = {}; TopCount = 0;
            if (!Enabled) return;
            for (u32 Row = 0; Row < MaterialCounts.size(); ++Row) {
                const u32 N = MaterialCounts[Row];
                if (!N) continue;
                u32 At = 0;
                while (At < TopCount && TopMaterials[At].Items >= N) ++At;
                if (At == kTopCount) continue;
                for (u32 J = kTopCount - 1; J > At; --J) TopMaterials[J] = TopMaterials[J - 1];
                TopMaterials[At] = {Row, N};
                if (TopCount < kTopCount) ++TopCount;
            }
        }
    };
}
