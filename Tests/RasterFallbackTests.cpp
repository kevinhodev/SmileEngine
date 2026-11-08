#include "Smile/Graphics/Scene/GpuSceneTables.h"
#include "Smile/Graphics/Scene/GpuIndirectMainView.h"
#include <iostream>
#include <numeric>
#include <vector>
#include <string_view>
using namespace Smile;
int main() {
    int Errors = 0;
    auto Check = [&](bool B, const char* Label) { if (!B) { ++Errors; std::cerr << "FAIL: " << Label << '\n'; } };
    std::vector<FGpuMaterialRecord> Materials(1);
    std::vector<FGpuMeshRecord> Meshes(1);
    auto Reason = [&](u32 Classes = kGpuIndirectRasterClasses) {
        return GpuRasterFallbackFor(true, 0, 0, Materials, Meshes, Classes);
    };
    Check(Reason() == GpuRasterEligible, "opaque is eligible");
    Meshes[0].Flags = GpuMeshOffsetsUnrepresentable | GpuMeshIndexCountUnusable;
    Check(Reason() == GpuRasterMeshOffsets, "offset has precedence when both mesh flags are set");
    Meshes[0].Flags = GpuMeshIndexCountUnusable;
    Check(Reason() == GpuRasterMeshIndexCount, "index count has its own reason");
    Materials[0].PipelineClass = GpuPipelineClassBlend;
    Check(Reason() == GpuRasterBlend, "blend precedes mesh policy");
    Materials[0].PipelineClass = GpuPipelineClassMasked;
    Check(Reason(kGpuIndirectOpaqueClasses) == GpuRasterUnsupportedClass, "unsupported class precedes mesh flags");
    Check(GpuRasterFallbackFor(false, 0xFFFFFFFF, 0xFFFFFFFF, {}, {}, 0) == GpuRasterMissingInstance,
        "missing instance precedes all table reads");
    Check(GpuRasterFallbackFor(true, 0xFFFFFFFF, 0, Materials, Meshes, kGpuIndirectRasterClasses) == GpuRasterInvalidMaterial,
        "invalid material is not default material");
    Check(GpuRasterFallbackFor(true, 0, 0xFFFFFFFF, Materials, Meshes, kGpuIndirectRasterClasses) == GpuRasterInvalidMesh,
        "invalid mesh is distinct from policy");
    for (u32 C = 0; C < 7; ++C) for (u32 F = 0; F < 8; ++F)
        for (u32 Classes : {kGpuIndirectOpaqueClasses, kGpuIndirectRasterClasses}) {
            Materials[0].PipelineClass = C; Meshes[0].Flags = F;
            Check((Reason(Classes) == GpuRasterEligible) == GpuIndirectEligible(C, F, Classes),
                "reason gate and production eligibility agree");
        }
    FGpuRasterFallbackStats S; S.Enabled = true;
    std::vector<u32> Counts(12);
    const u32 Expected[]{2,4,4,6,1,8,3,7,5,10,9,0};
    for (u32 R = 0; R < 12; ++R) for (u32 I = 0; I < Expected[R]; ++I) S.Count(GpuRasterBlend, R, Counts);
    for (u32 I = 0; I < 20; ++I) S.Count(GpuRasterEligible, 0, Counts);
    S.Count(GpuRasterInvalidMaterial, 0xFFFFFFFF, Counts);
    S.Finish(Counts);
    Check(S.Considered == 80 && S.Reasons[GpuRasterEligible] == 20 && S.Reasons[GpuRasterInvalidMaterial] == 1,
        "partition counts each item exactly once");
    Check(std::accumulate(S.Reasons.begin(), S.Reasons.end(), 0u) == S.Considered, "reasons sum to considered");
    const u32 Rows[]{9,10,5,7,3,8,1,2};
    Check(S.TopCount == 8, "top list is bounded");
    for (u32 I = 0; I < 8; ++I) Check(S.TopMaterials[I].MaterialRow == Rows[I] && S.TopMaterials[I].Items == Expected[Rows[I]],
        "top materials are exact, descending and stable on ties");
    FGpuRasterFallbackStats Off;
    Off.Count(GpuRasterBlend, 0, Counts); Off.Finish(Counts);
    Check(Off.Considered == 0 && Off.TopCount == 0 && Counts[0] == 2, "disabled partition does not claim CPU fallback");
    S.Finish({}); Check(S.TopCount == 0 && S.TopMaterials[0].Items == 0, "empty top does not retain old offenders");
    for (u32 R = 0; R < GpuRasterReasonCount; ++R) Check(std::string_view(GpuRasterFallbackKey(R)) != "unknown", "all reasons have keys");
    for (u32 R = 1; R < GpuMainViewReasonCount; ++R) Check(std::string_view(GpuMainViewReasonKey(R)) != "unknown", "all refusal reasons have keys");
    const std::pair<u32, std::string_view> Labels[]{{GpuRasterEligible,"eligible"}, {GpuRasterBlend,"blend"},
        {GpuRasterUnsupportedClass,"unsupportedClass"}, {GpuRasterMeshOffsets,"meshOffsets"},
        {GpuRasterMeshIndexCount,"meshIndexCount"}, {GpuRasterMissingInstance,"missingInstance"},
        {GpuRasterInvalidMaterial,"invalidMaterial"}, {GpuRasterInvalidMesh,"invalidMesh"}};
    for (const auto& [Reason, Label] : Labels) Check(GpuRasterFallbackKey(Reason) == Label, "reason label preserves its meaning");
    Check(std::string_view(GpuMainViewReasonKey(GpuMainViewSmallBatchBuffers)) == "smallBatchBuffers" &&
        std::string_view(GpuMainViewReasonKey(GpuMainViewRecordRefused)) == "recordRefused", "owner refusal labels preserve meaning");
    FGpuIndirectMainView Owner;
    Owner.ReportConsumerRefusal(GpuIndirectRecordOk);
    Check(Owner.Stats().Refusals[GpuMainViewRecordRefused] == 0, "successful consumers are not refusals");
    Owner.ReportConsumerRefusal(7); Owner.ReportConsumerRefusal(9);
    Check(Owner.Stats().Refusals[GpuMainViewRecordRefused] == 2 && Owner.Stats().LastDetail == 9,
        "consumer refusals join owner totals at their source");
    return Errors ? 1 : 0;
}
