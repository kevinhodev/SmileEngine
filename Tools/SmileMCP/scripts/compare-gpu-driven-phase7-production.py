"""Validate actual per-frame inputs and CPU/GPU provenance before interpreting cost."""
import csv
import importlib.util
import json
import sys
from collections import defaultdict
from pathlib import Path
import numpy as np

sys.dont_write_bytecode=True
spec=importlib.util.spec_from_file_location("phase5",Path(__file__).with_name("compare-gpu-driven-phase5.py"))
base=importlib.util.module_from_spec(spec);spec.loader.exec_module(base)
require=base.require
ARMS=("off_a","on_a","off_b","on_b")
METRICS=("sunMs","streamMs","rasterMs","frameGpuMs","wallMs","buildMs","shadowListsMs","submitMs")
def timing_eligibility(report,path):
    """Host observations may revoke timing eligibility, never approve it."""
    eligible=not report.get("functionalOnly",False)
    host_path=path.with_name("host-observations.json")
    if host_path.exists():
        host=json.loads(host_path.read_text(encoding="utf8"))
        require(host.get("schema")==1 and host.get("timingsEligible") is False and
                isinstance(host.get("reason"),str) and bool(host["reason"].strip()),
                "invalid host timing exclusion")
        report["hostObservations"]=host
        eligible=False
    return eligible

def stats(values):
    return {"medianMs":float(np.median(values)),"p95Ms":float(np.percentile(values,95)),
            "minMs":float(min(values)),"maxMs":float(max(values)),"samples":len(values)}

def analyze_scene(directory,expected_build=None):
    require(not (directory/"INVALIDATED.txt").exists() and not (directory.parent/"INVALIDATED.txt").exists(),
            "run explicitly invalidated; use a fresh cohort")
    meta=json.loads((directory/"metadata.json").read_text(encoding="utf8"))
    smoke=meta["smoke"]
    control=meta.get("cpuControl",False)
    reset_contract=meta.get("captureResetContract",1)
    require(type(reset_contract) is int and reset_contract in (1,2,3),"unknown capture reset contract")
    cache_allowed=meta.get("radianceCacheAllowed",True)
    require(type(cache_allowed) is bool and (cache_allowed or control),"invalid radiance cache isolation")
    ddgi_off=meta.get("ddgiTerminatorOff",False)
    require(type(ddgi_off) is bool and (not ddgi_off or (control and not cache_allowed)),"invalid DDGI terminator isolation")
    nrd_allowed=meta.get("nrdAllowed",True)
    require(type(nrd_allowed) is bool and (nrd_allowed or ddgi_off),"invalid NRD isolation")
    nrd_probe=meta.get("nrdIndirectDiagnostics",False)
    require(type(nrd_probe) is bool and (not nrd_probe or (control and cache_allowed and nrd_allowed and not ddgi_off)),
            "invalid NRD signal probe regime")
    require(isinstance(control,bool) and not (control and smoke),"invalid experiment mode")
    arm_names=("cpu_a","cpu_b","cpu_c","cpu_d") if control else ARMS
    ref_a,test_a,ref_b,test_b=arm_names
    require((directory/"complete.txt").read_text().strip()==meta["build"],"benchmark did not complete")
    require(smoke or ("dirty" not in meta["build"] and meta["build"]==expected_build),"clean matching executable required")
    require((meta["width"],meta["height"],meta["simulationHz"],meta["dayLengthSeconds"])==(1300,730,60,600),"benchmark regime changed")
    require(meta["gpuShadowSourceSharing"] is False,"Local source-sharing confounds CSM comparison")
    require(1<=len(meta["movers"])<=8,"dynamic fixture missing")
    groups=defaultdict(list)
    with (directory/"samples.csv").open(newline="",encoding="utf8") as f:
        for row in csv.DictReader(f):
            key=tuple(row.pop(k) for k in ("regime","workload","arm"))
            values={k:float(v) for k,v in row.items()}
            require(all(np.isfinite(v) for v in values.values()),"non-finite sample")
            groups[key].append(values)
    cases=[("raster_gi","combined")] if control else [("isolated",c) for c in ("idle","combined")] if smoke else (
        [("isolated",c) for c in ("idle","camera","dynamic","sun","combined","uncached")]+
        [("raster_gi",c) for c in ("idle","combined")])
    require(set(groups)=={(r,c,a) for r,c in cases for a in arm_names},"missing/extra measurement arm")
    require(meta["samplesPerArm"]==(16 if smoke else 120),"unexpected sample count")
    require(meta["minimumWarmupSeconds"]==(0 if smoke else 2),"warmup regime changed")
    output={}
    for regime,case in cases:
        arms={a:groups[regime,case,a] for a in arm_names}
        poses=None
        for arm,rows in arms.items():
            require(len(rows)==meta["samplesPerArm"],"sample count mismatch")
            require([r["step"] for r in rows]==list(range(len(rows))),"repeated/missing trajectory step")
            require(all(r["cpuFrame"]==r["gpuFrame"] for r in rows),"CPU/GPU frame mismatch")
            require(all(r["warmupHours"]==16 for r in rows),"warmup time differs from declared baseline")
            require(all(b["cpuFrame"]==a["cpuFrame"]+1 for a,b in zip(rows,rows[1:])),"repeated/missing source frame")
            on=not control and arm.startswith("on")
            require(all(r["sunActive"]==int(on) for r in rows),"effective CSM path differs")
            require(all(r["wallMs"]>0 and r["frameGpuMs"]>0 and r["sunMs"]>=0 and
                        r["streamMs"]+r["rasterMs"]<=r["sunMs"]+0.001 for r in rows),"invalid timing sample")
            # Never remove a resumed/suspended frame and publish a flattering median/p95.
            # This is a steady-state benchmark after warmup, not a loading-stall audit.
            require(all(r["wallMs"]<1000 and r["frameGpuMs"]<1000 for r in rows),
                    "interrupted or non-steady benchmark frame >= 1000 ms; preserve raw data and rerun")
            require(all(r["lastReason"]==0 and r["gpuReason"]==0 and r["fullListBuilds"]==0 for r in rows)
                    if on else all(r["indirectCalls"]==0 and r["streamMs"]==0 for r in rows),"CSM refused or wrong submission path")
            actual=[tuple(r[k] for k in ("cameraX","cameraY","cameraZ","hours","sunX","sunY","sunZ","moverDisplacement")) for r in rows]
            if poses is None:poses=actual
            require(actual==poses,"CPU/GPU arms received different input trajectories")
            moving_camera=case in ("camera","combined")
            distance=np.linalg.norm(np.array(actual[-1][:3])-np.array(actual[0][:3]))
            require(distance>(0.3 if smoke else 2.0) if moving_camera else distance==0,"camera workload did not execute")
            moving_sun=case in ("sun","combined")
            hours=np.ptp([r["hours"] for r in rows])
            direction=np.linalg.norm(np.array(actual[-1][4:7])-np.array(actual[0][4:7]))
            require(hours>0.005 and direction>1e-5 if moving_sun else hours==0,"sun workload did not execute")
            objects=case in ("dynamic","combined")
            require(max(r["moverDisplacement"] for r in rows)>0.1 if objects else
                    all(r["moverDisplacement"]==0 for r in rows),"dynamic workload did not execute")
            if objects and on:
                require(all(r["dynamicCandidates"]>=len(meta["movers"]) for r in rows),"animated props were not dynamic casters")
            if objects:
                # Last GPU telemetry can be delayed; this is an activity check, not a timing join.
                require(any(r["gpuDynamicLast" if on else "cpuDynamicDraws"]>0 for r in rows),
                        "dynamic props never reached a shadow draw")
            if case=="idle":
                require(all(r["refreshMask"]==0 and r["indirectCalls"]==0 and r["directDraws"]==0 for r in rows),
                        "settled static cache still rasterizes")
            if case=="uncached":
                require(all(r["refreshMask"]==15 for r in rows),"uncached control did not redraw all cascades")
            if moving_camera or moving_sun:
                require(any(r["refreshMask"]!=0 for r in rows) and any(r["sunMs"]>0 for r in rows),
                        "moving workload never refreshed a shadow")
            if regime=="raster_gi":
                require(all(r["giMs"]>0 and r["reflectionsMs"]>0 for r in rows),"GI/reflection workload did not execute")
            else:
                require(all(r["giMs"]==0 and r["reflectionsMs"]==0 for r in rows),"isolated workload still traces GI/reflections")
        item={"arms":{},"paired":{}}
        for arm,rows in arms.items():
            item["arms"][arm]={k:stats([r[k] for r in rows]) for k in METRICS}
            item["arms"][arm]["refreshFraction"]=sum(r["refreshMask"]!=0 for r in rows)/len(rows)
        for metric in METRICS:
            off=[r[metric] for a in (ref_a,ref_b) for r in arms[a]]
            on=[r[metric] for a in (test_a,test_b) for r in arms[a]]
            drift=lambda names:abs(float(np.median([r[metric] for r in arms[names[0]]]))-
                                   float(np.median([r[metric] for r in arms[names[1]]])))
            item["paired"][metric]={"off":stats(off),"on":stats(on),
                "onMinusOffMedianMs":float(np.median(on)-np.median(off)),
                "offRepeatDriftMs":drift((ref_a,ref_b)),"onRepeatDriftMs":drift((test_a,test_b))}
            if control:
                pair=item["paired"][metric]
                item["paired"][metric]={"referencePositions":pair["off"],"repeatPositions":pair["on"],
                    "repeatMinusReferenceMedianMs":pair["onMinusOffMedianMs"],
                    "referenceRepeatDriftMs":pair["offRepeatDriftMs"],"testRepeatDriftMs":pair["onRepeatDriftMs"]}
        output[f"{regime}/{case}"]=item
    images={};image_failures=[]
    if not smoke:
        common=base.load_common()
        captures=list(csv.DictReader((directory/"captures.csv").open(encoding="utf8")))
        require(len(captures)==(4 if control else 17),"capture count differs from declared experiment")
        invariants="build preset outputWidth outputHeight renderWidth renderHeight historyReset temporalSampleIndex denoiser upscaler taa shadowCascadeCache gpuShadowSourceSharing gpuIndirectMainView gpuCulling gpuIndirectLocal bindlessMaterials bindlessTransforms useGI restirDI cameraX cameraY cameraZ pitchDeg yawDeg fovYDeg timeOfDayHours cacheUpdate cacheQuery".split()
        if reset_contract>=2:
            # CPU schedule is deterministic; selected active probes/cache insertions may still
            # depend on GPU execution. Do not confuse those counters with scheduling inputs.
            invariants += "ddgiScheduledProbeStart ddgiScheduledProbeCount ddgiEffectiveProbeBudget ddgiLastUpdatedCascadeCount ddgiUpdateRayBudget ddgiAdaptiveRays ddgiProbeCompaction ddgiInterleavedUpdates ddgiProbeWakeInterval".split()
        invariants.append("giTerminatorOff")
        image_cases=(("raster_gi","combined"),) if control else (("isolated","idle"),("isolated","combined"),("raster_gi","idle"),("raster_gi","combined"))
        for regime,case in image_cases:
            group={c["arm"]:c for c in captures if (c["regime"],c["workload"])==(regime,case)}
            expected=set(arm_names)|({"sun_off"} if (regime,case)==("isolated","idle") else set())
            require(set(group)==expected,"missing/duplicate image arm")
            manifests={a:json.loads(Path(c["manifest"]).read_text(encoding="utf8")) for a,c in group.items()}
            ref={k:manifests[ref_a][k] for k in invariants}
            require(ref["build"]==meta["build"] and ref["preset"]=="gameplay" and ref["historyReset"] and
                    ref["temporalSampleIndex"]==128 and ref["taa"] is False,"capture changed rendering regime")
            require(ref["denoiser"]==("NRD" if regime=="raster_gi" and nrd_allowed else "None") and
                    ref["useGI"]==(regime=="raster_gi") and ref["restirDI"] is False,"capture lighting differs from measured regime")
            require(ref["cacheUpdate"]==(regime=="raster_gi" and cache_allowed) and
                    ref["cacheQuery"]==(regime=="raster_gi" and cache_allowed),
                    "capture radiance cache differs from declared isolation")
            require(ref["giTerminatorOff"]==ddgi_off,"capture DDGI terminator differs from declared isolation")
            require(ref["gpuShadowSourceSharing"] is False and ref["gpuIndirectMainView"] and
                    ref["gpuCulling"] and ref["bindlessMaterials"] and ref["bindlessTransforms"] and
                    abs(ref["fovYDeg"]-60)<1e-4,"capture baseline differs from native workload")
            for a,m in manifests.items():
                require(("nrdIndirectSignals" in m)==nrd_probe,"NRD signals differ from declared probe regime")
                if reset_contract>=3 and m["useGI"] and m["ddgiProbeCompactionEffective"]:
                    require(m["ddgiOrderedSelectionEffective"] is True,"capture uses unordered DDGI selection")
                require({k:m[k] for k in invariants}==ref,"capture invariants differ")
                require(m["gpuIndirectSun"]==(not control and a.startswith("on")) and m["useSunShadows"]==(a!="sun_off"),
                        "capture submission/CSM state differs")
                last=groups[regime,case,test_b if a=="sun_off" else a][-1]
                require(all(abs(m[k]-last[k])<1e-4 for k in ("cameraX","cameraY","cameraZ")) and
                        abs(m["timeOfDayHours"]-last["hours"])<1e-4,"capture is not the measured final pose/time")
                expected_yaw=meta["camera"][4]+(3*last["step"]/60 if case=="combined" else 0)
                require(abs(m["pitchDeg"]-meta["camera"][3])<1e-4 and
                        abs((m["yawDeg"]-expected_yaw+180)%360-180)<1e-3,"capture final orientation differs")
            rgb={a:common.load_rgb(Path(c["png"])) for a,c in group.items()}
            require(len({v.shape for v in rgb.values()})==1,"image dimensions differ")
            require(float(np.std(rgb[ref_a]))>1,"blank image reference")
            floor=base.metrics(rgb[ref_a],rgb[ref_b]);average=(rgb[ref_a].astype(np.float32)+rgb[ref_b].astype(np.float32))*0.5
            result={"samePathRepeat" if control else "offRepeat":floor}
            for a in (test_a,test_b):
                v=base.metrics(rgb[a],average)
                limits={"meanAbs":max(0.75,1.25*floor["meanAbs"]),
                        "pixelsOver5Percent":max(0.05,1.25*floor["pixelsOver5Percent"])}
                for metric,limit in limits.items():
                    if v[metric]>limit:
                        image_failures.append({"workload":f"{regime}/{case}","arm":a,
                            "metric":metric,"observed":v[metric],"limit":limit})
                result[a]=v
            if "sun_off" in rgb:
                v=base.metrics(rgb["sun_off"],average)
                require(v["meanAbs"]>max(0.25,1.5*floor["meanAbs"]),"shadow-off control did not change the image")
                result["sunOff"]=v
            images[f"{regime}/{case}"]=result
    log=(directory/"renderer.log").read_text(encoding="utf8")
    require("[ERR" not in log and "DEVICE_REMOVED" not in log and "DXGI_ERROR" not in log,"renderer logged an error")
    return {"metadata":meta,"workloads":output,"images":images,
            "imageGatePassed":not image_failures,"imageFailures":image_failures}

def main(path):
    report=json.loads(path.read_text(encoding="utf8"))
    require(report.get("passed") is True,"native run did not pass")
    functional=report.get("functionalOnly",False)
    require(type(functional) is bool and (not functional or
            (report["experiment"]=="same-path-cpu-nrd-signals" and report["controlRepeats"]==3)),
            "invalid functional-only regime")
    report["timingsEligible"]=timing_eligibility(report,path)
    report["comparison"]={}
    for s in report["scenes"]:
        result=analyze_scene(Path(s["dir"]),report["build"])
        report["comparison"][s["key"]]=result
        for case,data in result["workloads"].items():
            print(s["key"],case,json.dumps({m:data["paired"][m] for m in ("sunMs","frameGpuMs","wallMs")}))
    report["runtimePassed"]=report["passed"]
    report["comparisonPassed"]=all(s["imageGatePassed"] for s in report["comparison"].values())
    report["passed"]=report["comparisonPassed"]
    dest=path.with_name("compared.json");dest.write_text(json.dumps(report,indent=2),encoding="utf8");print(dest)
    print(("IMAGE PASS: timings ineligible" if not report["timingsEligible"] else "PASS") if report["comparisonPassed"]
          else "FAIL: image difference exceeds repeat noise; timings retained, gate not promoted")
    return 0 if report["comparisonPassed"] else 1

if __name__=="__main__":
    require(len(sys.argv)==2,"usage: compare-gpu-driven-phase7-production.py <run.json>")
    sys.exit(main(Path(sys.argv[1]).resolve()))
