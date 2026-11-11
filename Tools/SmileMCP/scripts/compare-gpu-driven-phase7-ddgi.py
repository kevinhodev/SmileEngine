"""Exact DDGI selected-set history and volume comparison; diagnostic, never a draw/gate input."""
import csv
import hashlib
import importlib.util
import itertools
import json
from pathlib import Path
import struct
import sys
import numpy as np
sys.dont_write_bytecode=True
spec=importlib.util.spec_from_file_location("production",Path(__file__).with_name("compare-gpu-driven-phase7-production.py"))
production=importlib.util.module_from_spec(spec);spec.loader.exec_module(production)
require=production.require
ROLES=("irradiance","distance","probe_data","ray_counts")


def load_volume(manifest,expected_build):
    m=json.loads(manifest.read_text(encoding="utf8"))
    require(m["build"]==expected_build,"DDGI probe build differs")
    require("ddgiVolumeDiagnostics" in m,"capture predates DDGI volume observation")
    d=m["ddgiVolumeDiagnostics"]
    require(d["schema"] in (1,2) and Path(d["file"]).name==d["file"],"unknown/nonlocal DDGI probe")
    payload=(manifest.parent/d["file"]).read_bytes();offset=0
    def take(n):
        nonlocal offset
        require(n>=0 and n<=len(payload)-offset,"truncated DDGI probe")
        v=memoryview(payload)[offset:offset+n];offset+=n;return v
    header=struct.unpack("<8s8I",take(40))
    magic,version,frames,capacity,counters,cb_bytes,volumes,final_frame,final_sample=header
    require(magic==(b"SMDDGI1\0" if version==1 else b"SMDDGI2\0") and version==d["schema"] and version in (1,2) and volumes==4,"unknown DDGI binary ABI")
    require(frames==d["frames"]==m["warmupFrames"]+1 and frames>0 and capacity>0 and counters==7 and cb_bytes==640,
            "wrong DDGI timeline layout")
    require((final_frame,final_sample)==(m["frameIndex"],m["temporalSampleIndex"]),"DDGI and PNG frames differ")
    descriptions=[]
    for i,(fmt,bpp) in enumerate(((10,8),(34,4),(2,16),(42,4))):
        f,dimension,w,h,row_bytes,byte_count=struct.unpack("<IIQIQQ",take(36))
        require(f==fmt and dimension==(3 if i<2 else 1) and w>0 and h>0,"wrong DDGI volume descriptor")
        require(row_bytes==(w*bpp if i<2 else w) and byte_count==row_bytes*h,"padded DDGI volume payload")
        if i>=2:require(h==1 and w==capacity*bpp,"DDGI buffer capacity differs from selection")
        descriptions.append((fmt,w,h,byte_count))
    timeline=[]
    for i in range(frames):
        frame,sample,compacted=struct.unpack("<III",take(12))
        require(compacted in ((0,1) if version==1 else (0,1,2)),"unknown DDGI selection mode")
        if i:require(frame==timeline[-1]["frame"]+1 and sample==timeline[-1]["sample"]+1,"DDGI timeline skipped/repeated a frame")
        all_ids=np.frombuffer(take(capacity*4),dtype="<u4")
        counts=np.frombuffer(take(counters*4),dtype="<u4")
        constants=take(cb_bytes)
        values=np.frombuffer(constants,dtype="<f4")
        require(np.isfinite(values).all() and values[20]==np.float32(sample),"DDGI constants identify another sample")
        require(values[148] in (0,1) and bool(values[148])==bool(compacted),"DDGI mode differs from bound constants")
        if compacted:
            count=int(counts[0]);require(count<=capacity and sum(map(int,counts[2:]))==count,"invalid DDGI selection counters")
            ids=np.sort(all_ids[:count]) # unused capacity is deliberately ignored
        else:
            # No list is consumed in this mode: DDGITrace/Update derive the window directly.
            candidates,start,count=map(int,(values[98],values[149],values[150]))
            require(0<candidates<=capacity and 0<=start<candidates and 0<count<=candidates,
                    "invalid implicit DDGI window")
            ids=np.sort((np.arange(count,dtype=np.uint64)+start)%candidates).astype("<u4")
        require(not count or (ids[-1]<capacity and np.all(ids[1:]!=ids[:-1])),"invalid/duplicate selected DDGI probe")
        timeline.append(dict(frame=frame,sample=sample,ids=ids,counts=counts,compacted=compacted,constants=bytes(constants)))
    require((timeline[-1]["frame"],timeline[-1]["sample"])==(final_frame,final_sample),"DDGI binary end differs from header")
    snapshots={}
    for role,(fmt,w,h,n) in zip(ROLES,descriptions):
        raw=np.frombuffer(take(n),dtype=np.uint8)
        dtype,channels={10:("<f2",4),34:("<f2",2),2:("<f4",4),42:("<u4",1)}[fmt]
        values=raw.view(dtype).reshape(-1,channels)
        snapshots[role]=(raw.reshape(-1,np.dtype(dtype).itemsize*channels),values)
    require(offset==len(payload),"trailing DDGI probe bytes")
    return dict(timeline=timeline,volume=snapshots,build=m["build"])


def compare(a,b):
    require(len(a["timeline"])==len(b["timeline"]),"DDGI history lengths differ")
    history=[]
    for x,y in zip(a["timeline"],b["timeline"]):
        require(x["sample"]==y["sample"],"DDGI histories refer to different samples")
        delta=np.setxor1d(x["ids"],y["ids"],assume_unique=True)
        ca=np.frombuffer(x["constants"],dtype="<u4");cb=np.frombuffer(y["constants"],dtype="<u4")
        history.append(dict(sample=x["sample"],countsA=x["counts"].tolist(),countsB=y["counts"].tolist(),
            modeA=x["compacted"],modeB=y["compacted"],selectedSetsIdentical=bool(delta.size==0),symmetricDifference=int(delta.size),
            constantsIdentical=bool(np.array_equal(ca,cb)),differentConstantByteOffsets=(np.flatnonzero(ca!=cb)*4).tolist()))
    volume={}
    for role in ROLES:
        ra,va=a["volume"][role];rb,vb=b["volume"][role]
        require(ra.shape==rb.shape,"DDGI volume extents differ")
        finite=np.isfinite(va)&np.isfinite(vb)
        difference=np.abs(va[finite].astype(np.float64)-vb[finite].astype(np.float64))
        volume[role]=dict(bitIdentical=bool(np.array_equal(ra,rb)),
            changedElementsPercent=float(np.mean(np.any(ra!=rb,axis=-1))*100),
            meanAbsFinite=float(difference.mean()) if difference.size else None,
            nonFiniteA=int(np.count_nonzero(~np.isfinite(va))),nonFiniteB=int(np.count_nonzero(~np.isfinite(vb))))
    changed=[h["sample"] for h in history if not h["selectedSetsIdentical"]]
    return dict(firstSelectedSetDifference=changed[0] if changed else None,
                differentSelectionFrames=len(changed),history=history,volume=volume)


def main(path):
    r=json.loads(path.read_text(encoding="utf8"))
    require(type(r.get("functionalOnly",False)) is bool,"invalid functional-only regime")
    require(r["passed"] and r["experiment"]=="same-path-cpu-nrd-signals" and r["controlRepeats"]==3,"expected complete CPU diagnostic cohort")
    result=dict(schema=1,functionalOnly=r.get("functionalOnly",False),timingsEligible=not r.get("functionalOnly",False),build=r["build"],diagnosticOnly=True,orderedSelectionRequired=False,orderedSelectionPassed=None,analysisScriptSha256=hashlib.sha256(Path(__file__).read_bytes()).hexdigest(),scenes={})
    result["timingsEligible"]=production.timing_eligibility(r,path)
    if "hostObservations" in r:result["hostObservations"]=r["hostObservations"]
    for scene in r["scenes"]:
        directory=Path(scene["dir"])
        baseline=production.analyze_scene(directory,r["build"])
        captures=list(csv.DictReader((directory/"captures.csv").open(encoding="utf8")))
        require(len(captures)==4 and {c["arm"] for c in captures}=={"cpu_a","cpu_b","cpu_c","cpu_d"},"wrong DDGI control arms")
        data={c["arm"]:load_volume(Path(c["manifest"]),r["build"]) for c in captures}
        pairs={}
        for a,b in itertools.combinations(sorted(data),2):
            pairs[a+"/"+b]=compare(data[a],data[b])
            print(scene["key"],a,b,"first different set",pairs[a+"/"+b]["firstSelectedSetDifference"],flush=True)
        contract=json.loads((directory/"metadata.json").read_text())["captureResetContract"]
        if contract>=3:
            result["orderedSelectionRequired"]=True
            if result["orderedSelectionPassed"] is None:result["orderedSelectionPassed"]=True
            modes_ok=all(f["compacted"] in (0,2) for capture in data.values() for f in capture["timeline"])
            result["orderedSelectionPassed"] &= modes_ok and all(p["differentSelectionFrames"]==0 for p in pairs.values())
        result["scenes"][scene["key"]]=dict(imageGatePassed=baseline["imageGatePassed"],pairs=pairs)
    target=path.with_name("ddgi-volume-compared.json")
    target.write_text(json.dumps(result,indent=2),encoding="utf8");print(target)
    return 1 if result["orderedSelectionPassed"] is False else 0


if __name__=="__main__":
    require(len(sys.argv)==2,"usage: compare-gpu-driven-phase7-ddgi.py <run.json>")
    sys.exit(main(Path(sys.argv[1]).resolve()))
