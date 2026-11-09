"""Validate the same-executable source-sharing A/B and summarize RAW direct-queue timings."""
import importlib.util
import json
import sys
from pathlib import Path
import numpy as np

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("phase5_compare", Path(__file__).with_name("compare-gpu-driven-phase5.py"))
base = importlib.util.module_from_spec(spec)
spec.loader.exec_module(base)
require = base.require

def stats(values):
    return {"samples":len(values), "medianMs":float(np.median(values)),
            "p95Ms":float(np.percentile(values,95)), "minMs":float(min(values)), "maxMs":float(max(values))}

def raw(sample, name):
    rows=[r for r in sample["direct"] if r["name"]==name]
    require(len(rows)==1,f"missing/duplicate GPU scope {name}")
    v=rows[0].get("rawMilliseconds")
    require(isinstance(v,(int,float)) and not isinstance(v,bool) and np.isfinite(v) and v>0,
            f"raw timestamp required for {name}; smoothed milliseconds are not a substitute")
    return v

def analyze(path):
    report=json.loads(path.read_text(encoding="utf-8"))
    require(report.get("passed") is True and report.get("mode")=="same-executable-sharing-ab", "runtime A/B did not pass")
    common=base.load_common()
    output={}
    keys="schema build buildDate scene bookmarkSlot preset warmupFrames historyReset temporalSampleIndex outputWidth outputHeight renderWidth renderHeight renderScale upscaler upscalerQuality denoiser indirectDenoiserEffective directDenoiserEffective taa bindlessMaterials bindlessTransforms gpuIndirectMainView gpuCulling gpuIndirectSun gpuIndirectLocal derivedTemporalTransforms useSunShadows shadowCascadeCache useGI restirGI restirDI indirectPrimaryEffective indirectFallbackEffective cameraX cameraY cameraZ pitchDeg yawDeg fovYDeg sunX sunY sunZ timeOfDayHours timeOfDayEnabled pinnedTimeOfDayRequested pinnedTimeOfDayApplied".split()
    for scene in report["scenes"]:
        arms={a["label"]:a["profile"] for a in scene["arms"]}
        require(set(arms)=={"off_a","on","off_b","on_b"},"four repeated A/B arms required")
        captures={c["label"]:c for c in scene["captures"]}
        require(set(captures)==set(arms),"one capture per arm required")
        commit=scene["editorStatus"]["buildCommit"]
        require(commit and "dirty" not in commit,"clean executable provenance required")
        reference_settings=None; reference_manifest=None; footprint=None
        expected_gpu=arms["off_a"]["gpu"]
        expected_size=None
        timings={}; images={}; per_arm={}
        csm_pooled={k:[] for k in ("parent","stream","raster","other")}
        raster_shares=[]; cascade2_shares=[]
        for label,p in arms.items():
            require(p["gpu"]==expected_gpu,"GPU device changed between arms")
            enabled=label in ("on","on_b")
            samples=p["samples"]
            require(len(samples)==24,"24 samples per arm required")
            require(len({s["cpu"]["sourceFrameIndex"] for s in samples})==24,"CPU frames repeated")
            require(len({s["directGpuSourceFrameIndex"] for s in samples})==24 and
                    all(isinstance(s["directGpuSourceFrameIndex"],int) for s in samples),"direct GPU frames repeated/missing")
            local=[]; sun=[]; frame=[]; build=[]; submit=[]
            for i,s in enumerate(samples):
                size=tuple(s[k] for k in ("outputWidth","outputHeight","renderWidth","renderHeight"))
                if expected_size is None:expected_size=size
                require(size==expected_size,"profile resolution changed between samples")
                settings=s["settings"].copy()
                require(settings.pop("gpuShadowSourceSharing",None) is enabled,"source-sharing sample policy differs")
                require(settings.get("gpuIndirectSun") is True and settings.get("gpuIndirectLocal") is True and
                        settings.get("sunShadows") is True and settings.get("shadowCascadeCache") is False,
                        "both shadow owners must remain indirect with CSM cache disabled")
                if reference_settings is None:reference_settings=settings
                require(settings==reference_settings,"settings other than source sharing changed")
                c=s["cpu"];x=c["localIndirect"];y=c["sunIndirect"]
                require(x["active"] and x["viewsRecorded"]==7 and x["gpuReason"]==0 and x["lastReason"]==0 and
                        x["fullListBuilds"]==0 and x["spotJobs"]==1 and x["cubeJobs"]==1 and
                        y["active"] and y["gpuReason"]==0 and y["staticRefreshMask"]==15,"invalid shadow stream or fixture")
                mem={k:x[k] for k in ("residentBytes","stagingBytes","uploadBytes","readbackBytes")}
                if footprint is None:footprint=mem
                require(mem==footprint,"Local footprint changed between A/B arms")
                if i:
                    prev=samples[i-1]["cpu"];n=c["sourceFrameIndex"]-prev["sourceFrameIndex"]
                    require(x["sourceImports"]-prev["localIndirect"]["sourceImports"]==(n if enabled else 0) and
                            x["sourceExpansions"]-prev["localIndirect"]["sourceExpansions"]==(0 if enabled else n),
                            "source counter deltas do not prove the selected A/B path")
                local.append(raw(s,"Sombras — locais"));sun.append(raw(s,"Sombras — sol (CSM)"));frame.append(raw(s,"Frame (GPU)"))
                build.append(c["timingsMs"]["buildDrawLists"]);submit.append(c["timingsMs"]["submit"])
            timings[label]={"local":local,"sunPlusLocal":[a+b for a,b in zip(local,sun)],"frame":frame}
            per_arm[label]={"localRawGpu":stats(local),"sunRawGpu":stats(sun),
                "sunPlusLocalRawGpu":stats(timings[label]["sunPlusLocal"]),"frameRawGpu":stats(frame),
                "buildDrawListsCpu":stats(build),"submitCpu":stats(submit)}
            if report.get("csmBreakdown"):
                stages={stage:[] for stage in ("stream","raster","other")}
                cascades={str(c):{stage:[] for stage in ("stream","raster")} for c in range(4)}
                for s in samples:
                    parts=[r for r in s["direct"] if r["name"].startswith(("CSM stream ","CSM raster "))]
                    require(len(parts)==8,"static fixture requires exactly eight CSM parts")
                    totals={stage:0.0 for stage in ("stream","raster")}
                    for c in range(4):
                        for stage in totals:
                            v=raw(s,f"CSM {stage} S{c}")
                            totals[stage]+=v;cascades[str(c)][stage].append(v)
                    parent=raw(s,"Sombras — sol (CSM)")
                    rest=parent-sum(totals.values())
                    require(rest>=-0.001,"disjoint CSM parts exceed parent duration")
                    for stage,v in totals.items():stages[stage].append(v)
                    stages["other"].append(max(0.0,rest))
                    for stage,v in dict(parent=parent,other=max(0.0,rest),**totals).items():
                        csm_pooled[stage].append(v)
                    raster_shares.append(totals["raster"]/parent*100)
                    cascade2_shares.append(raw(s,"CSM raster S2")/parent*100)
                per_arm[label]["csmBreakdown"]={"totals":{k:stats(v) for k,v in stages.items()},
                    "cascades":{c:{k:stats(v) for k,v in rows.items()} for c,rows in cascades.items()}}
            m=json.loads(Path(captures[label]["manifestPath"]).read_text(encoding="utf-8"))
            require(m.get("build")==commit and m.get("gpuShadowSourceSharing") is enabled,"capture build/policy differs")
            require(all(k in m for k in keys),"capture manifest missing invariant fields")
            invariant={k:m[k] for k in keys}
            if reference_manifest is None:reference_manifest=invariant
            require(invariant==reference_manifest,"capture camera/render/lighting/temporal provenance changed")
            images[label]=common.load_rgb(Path(captures[label]["pngPath"]))
        require(len({v.shape for v in images.values()})==1,"capture dimensions differ")
        floor=base.metrics(images["off_a"],images["off_b"])
        mean=(images["off_a"].astype(np.float32)+images["off_b"].astype(np.float32))*0.5
        visual={"offA_vs_offB":floor}
        for label in ("on","on_b"):
            v=base.metrics(images[label],mean)
            require(v["meanAbs"]<=max(0.75,floor["meanAbs"]*1.25) and
                    v["pixelsOver5Percent"]<=max(0.05,floor["pixelsOver5Percent"]*1.25),f"{label}: pixels exceed OFF noise floor")
            visual[label+"_vs_meanOff"]=v
        pooled={}
        for metric in ("local","sunPlusLocal","frame"):
            off=timings["off_a"][metric]+timings["off_b"][metric]
            on=timings["on"][metric]+timings["on_b"][metric]
            a,b=stats(off),stats(on);gain=a["medianMs"]-b["medianMs"]
            pooled[metric]={"independentRawGpu":a,"sharedRawGpu":b,"medianGainMs":gain,
                "medianGainPercent":gain/a["medianMs"]*100,
                "offRepeatMedianDriftMs":abs(float(np.median(timings["off_a"][metric])-np.median(timings["off_b"][metric]))),
                "onRepeatMedianDriftMs":abs(float(np.median(timings["on"][metric])-np.median(timings["on_b"][metric])))}
        output[scene["key"]]={"arms":per_arm,"pooled":pooled,"localContentFootprint":footprint,"imageComparison":visual}
        if report.get("csmBreakdown"):
            breakdown={"totals":{k:stats(v) for k,v in csm_pooled.items()},
                "rasterSharePercent":{"median":float(np.median(raster_shares)),"p95":float(np.percentile(raster_shares,95))},
                "cascade2RasterSharePercent":{"median":float(np.median(cascade2_shares)),"p95":float(np.percentile(cascade2_shares,95))}}
            output[scene["key"]]["csmBreakdownPooled"]=breakdown
            print(scene["key"],"CSM breakdown",json.dumps(breakdown))
        print(scene["key"],json.dumps({"local":pooled["local"],"shadowSum":pooled["sunPlusLocal"],"images":visual},ensure_ascii=True))
    report["comparison"]={"timingSource":"rawMilliseconds, direct queue; medians and linear-interpolated p95", "scenes":output}
    dest=path.with_name(path.stem+"-compared.json")
    dest.write_text(json.dumps(report,indent=2),encoding="utf-8")
    print(dest)

if __name__=="__main__":
    require(len(sys.argv)==2,"usage: compare-gpu-driven-phase7-cross-owner.py <report.json>")
    analyze(Path(sys.argv[1]).resolve())
