"""Inspect same-frame, untone-mapped NRD IO. This diagnoses; it never promotes image gates."""
import csv
import importlib.util
import itertools
import hashlib
import json
import sys
from pathlib import Path
import numpy as np

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("production", Path(__file__).with_name("compare-gpu-driven-phase7-production.py"))
production = importlib.util.module_from_spec(spec)
spec.loader.exec_module(production)
require = production.require
FORMATS = {"mv": (34, "<f2", 2), "normal_roughness": (24, "<u4", 1),
           "viewz": (41, "<f4", 1), "diffuse_in": (10, "<f2", 4), "specular_in": (10, "<f2", 4),
           "diffuse_out": (10, "<f2", 4), "specular_out": (10, "<f2", 4)}
INPUTS = tuple(FORMATS)[:5]
OUTPUTS = tuple(FORMATS)[5:7]
PRODUCERS = {"gi_reservoir0": (2, "<f4", 4), "gi_reservoir1": (3, "<u4", 4),
             "gi_raw": (10, "<f2", 4), "reflection_trace": (10, "<f2", 4),
             "reflection_raydata": (10, "<f2", 4), "reflection_raw": (10, "<f2", 4)}


HIT_TERMS = {"reflection_direct": (2,"<f4",4), "reflection_fallback": (2,"<f4",4),
             "reflection_terminal": (2,"<f4",4)}


def hit_terms(textures):
    direct=textures["reflection_direct"][1]
    fallback=textures["reflection_fallback"][1]
    terminal=textures["reflection_terminal"][1]
    raw=textures["reflection_trace"][1][...,:3]
    tags=direct[...,3]
    require(np.isfinite(tags).all() and np.all((tags>=0)&(tags<=6)&(tags==np.floor(tags))), "invalid hit source tag")
    terminal_only=np.isin(tags,[0,4,6])
    require(np.all(direct[...,:3][terminal_only]==0) and np.all(fallback[...,:3][terminal_only]==0),
            "terminal source also claims explicit direct/fallback lighting")
    require(np.all(terminal[...,:3][tags==6]==0), "inactive trace has terminal radiance")
    total=direct[...,:3]+fallback[...,:3]+terminal[...,:3]
    require(np.isfinite(total).all() and np.isfinite(raw).all(), "nonfinite hit term reconstruction")
    # Terms remain float32; the actual trace result was stored as float16. Permit its rounding.
    require(np.all(np.abs(total-raw)<=np.abs(raw)*0.001+0.000001), "hit terms do not reconstruct trace radiance")
    return {"reconstructsTraceWithinFp16Rounding": True,
            "sourcePixels": {str(i):int(np.sum(tags==i)) for i in range(7)}}


def compare_hit_terms(a, b):
    tags_a=a["reflection_direct"][1][...,3]
    tags_b=b["reflection_direct"][1][...,3]
    result={"sourceChangedPixelsPercent":float(np.mean(tags_a!=tags_b)*100),"stableSource":{}}
    for source,name in enumerate(("cache","ddgi","environment","zero","sky","killed","inactive")):
        mask=(tags_a==source)&(tags_b==source)
        count=int(mask.sum())
        terms={}
        for role in HIT_TERMS:
            raw_a,va=a[role];raw_b,vb=b[role]
            changed=np.any(raw_a[...,:12]!=raw_b[...,:12],axis=-1)
            delta=np.abs(va[...,:3]-vb[...,:3])
            terms[role]={"rgbChangedPixelsPercent":float(changed[mask].mean()*100) if count else None,
                         "meanAbsRgb":float(delta[mask].mean()) if count else None}
        result["stableSource"][name]={"pixels":count,"terms":terms}
    return result


def load_signals(manifest_path, expected_build):
    m = json.loads(manifest_path.read_text(encoding="utf8"))
    require(m["build"] == expected_build and m["indirectDenoiserEffective"] == "NRD", "wrong NRD capture build/backend")
    p = m["nrdIndirectSignals"]
    require(p["schema"] in (1, 2, 3) and p["profile"] == "indirect" and p["endianness"] == "little", "unknown NRD signal schema/profile")
    require(p["sourceFrame"] == m["frameIndex"] and p["temporalSample"] == m["temporalSampleIndex"],
            "NRD IO and PNG do not identify the same frame")
    c = p["common"]
    require(c["frameIndex"] == p["temporalSample"] and (c["width"], c["height"]) == (m["renderWidth"], m["renderHeight"]),
            "NRD common settings identify another sample or resolution")
    require(len(c["values"]) == 72 and np.isfinite(c["values"]).all() and abs(c["values"][71] - 1000 / 60) < 0.0001,
            "NRD common settings have invalid layout or capture timestep")
    formats = FORMATS | PRODUCERS if p["schema"] >= 2 else FORMATS
    if p["schema"] == 3: formats |= HIT_TERMS
    require(len(p["signals"]) == len(formats) and {s["name"] for s in p["signals"]} == set(formats),
            "missing/duplicate NRD signal")
    signals = {}
    for s in p["signals"]:
        name = s["name"]
        fmt, dtype, channels = formats[name]
        w, h = s["width"], s["height"]
        half = name in ("reflection_trace", "reflection_raydata", *HIT_TERMS) or (
            name in ("gi_reservoir0", "gi_reservoir1") and m["restirGIHalfResEffective"])
        expected_extent = ((c["width"] + 1) // 2, (c["height"] + 1) // 2) if half else (c["width"], c["height"])
        require((w, h) == expected_extent and s["format"] == fmt, "wrong NRD signal format or extent")
        row_bytes = w * np.dtype(dtype).itemsize * channels
        require(s["rowBytes"] == row_bytes and s["bytes"] == row_bytes * h, "NRD signal is not tightly packed")
        require(Path(s["file"]).name == s["file"], "NRD sidecar name must be local to its manifest")
        payload = (manifest_path.parent / s["file"]).read_bytes()
        require(len(payload) == s["bytes"], "truncated or padded NRD sidecar")
        raw = np.frombuffer(payload, dtype=np.uint8).reshape(h, w, row_bytes // w)
        values = np.frombuffer(payload, dtype=dtype).reshape(h, w, channels)
        if fmt == 24:
            bits = values[..., 0]
            values = np.stack([(bits & 1023) / 1023, ((bits >> 10) & 1023) / 1023,
                               ((bits >> 20) & 1023) / 1023, (bits >> 30) / 3], axis=-1)
        values = values.astype(np.float64)
        signals[s["name"]] = (raw, values)
    return m, p, signals


def difference(a, b):
    raw_a, values_a = a
    raw_b, values_b = b
    require(raw_a.shape == raw_b.shape, "NRD signal shapes differ")
    changed = np.any(raw_a != raw_b, axis=-1)
    finite = np.isfinite(values_a) & np.isfinite(values_b)
    delta = np.abs(values_a[finite] - values_b[finite])
    result = {"bitIdentical": bool(not changed.any()), "changedPixelsPercent": float(changed.mean() * 100),
            "meanAbsFinite": float(delta.mean()) if delta.size else None,
            "p99AbsFinite": float(np.percentile(delta, 99)) if delta.size else None,
            "maxAbsFinite": float(delta.max()) if delta.size else None,
            "nonFiniteValuesA": int((~np.isfinite(values_a)).sum()),
            "nonFiniteValuesB": int((~np.isfinite(values_b)).sum()),
            "numericComponentChangedPixelsPercent": [float(np.mean(values_a[..., i] != values_b[..., i]) * 100)
                                                     for i in range(values_a.shape[-1])]}
    if raw_a.shape[-1] == 8 and values_a.shape[-1] == 4:
        rgb_finite = finite[..., :3]
        rgb_delta = np.abs(values_a[..., :3][rgb_finite] - values_b[..., :3][rgb_finite])
        result["rgbChangedPixelsPercent"] = float(np.any(raw_a[..., :6] != raw_b[..., :6], axis=-1).mean() * 100)
        result["alphaChangedPixelsPercent"] = float(np.any(raw_a[..., 6:] != raw_b[..., 6:], axis=-1).mean() * 100)
        result["meanAbsRgbFinite"] = float(rgb_delta.mean()) if rgb_delta.size else None
        result["maxAbsRgbFinite"] = float(rgb_delta.max()) if rgb_delta.size else None
    return result


def main(path):
    r = json.loads(path.read_text(encoding="utf8"))
    require(type(r.get("functionalOnly",False)) is bool,"invalid functional-only regime")
    require(r["passed"] is True and r["experiment"] == "same-path-cpu-nrd-signals" and r["controlRepeats"] == 3,
            "expected a complete predeclared three-block CPU NRD probe")
    result = {"schema": 1, "functionalOnly": r.get("functionalOnly",False), "timingsEligible": not r.get("functionalOnly",False), "build": r["build"], "diagnosticOnly": True,
              "analysisScriptSha256": hashlib.sha256(Path(__file__).read_bytes()).hexdigest(), "scenes": {}}
    result["timingsEligible"]=production.timing_eligibility(r,path)
    if "hostObservations" in r:result["hostObservations"]=r["hostObservations"]
    for s in r["scenes"]:
        d = Path(s["dir"])
        require(json.loads((d / "metadata.json").read_text())["nrdIndirectDiagnostics"] is True, "NRD probe not declared")
        baseline = production.analyze_scene(d, r["build"])
        captures = list(csv.DictReader((d / "captures.csv").open(encoding="utf8")))
        require(len(captures) == 4 and {c["arm"] for c in captures} == {"cpu_a", "cpu_b", "cpu_c", "cpu_d"}, "wrong probe arms")
        data = {c["arm"]: load_signals(Path(c["manifest"]), r["build"]) for c in captures}
        comparisons = {}
        for a, b in itertools.combinations(sorted(data), 2):
            ma, pa, sa = data[a]
            mb, pb, sb = data[b]
            require(sa.keys() == sb.keys(), "probe schema differs between arms")
            metrics = {name: difference(sa[name], sb[name]) for name in sa}
            common_equal = pa["common"] == pb["common"]
            inputs_equal = all(metrics[n]["bitIdentical"] for n in INPUTS)
            outputs_equal = all(metrics[n]["bitIdentical"] for n in OUTPUTS)
            comparisons[a + "/" + b] = {"commonSettingsIdentical": common_equal,
                "allPackedInputsIdentical": inputs_equal, "allOutputsIdentical": outputs_equal,
                "inputDifferenceAlreadyPresent": not inputs_equal,
                "identicalInputsDifferentOutputs": inputs_equal and not outputs_equal,
                "signals": metrics}
            if pa["schema"] >= 2:
                comparisons[a + "/" + b]["producerDifferenceAlreadyPresent"] = any(
                    not metrics[name]["bitIdentical"] for name in PRODUCERS)
            if pa["schema"] == 3:
                comparisons[a + "/" + b]["hitTerms"] = compare_hit_terms(sa,sb)
            print(s["key"], a, b, "common", common_equal, "inputs", inputs_equal, "outputs", outputs_equal)
        packing = {}
        for arm, (_, probe, textures) in data.items():
            if probe["schema"] < 2:
                continue
            packing[arm] = {}
            for raw, packed in (("gi_raw", "diffuse_in"), ("reflection_raw", "specular_in")):
                # Observe equality; do not transcribe the SDK sanitizer or declare equivalence
                # where it clips/sanitizes. Numeric comparison treats +/- zero alike.
                a, b = textures[raw][1], textures[packed][1]
                packing[arm][raw] = {"rgbNumericallyEqualToPacked": bool(np.array_equal(a[..., :3], b[..., :3])),
                    "alphaNumericallyEqualToPacked": bool(np.array_equal(a[..., 3], b[..., 3]))}
        result["scenes"][s["key"]] = {"imageGatePassed": baseline["imageGatePassed"], "pairs": comparisons,
                                     "rawVersusPacked": packing,
                                     "hitTerms": {arm:hit_terms(textures) for arm,(_,probe,textures) in data.items()
                                                  if probe["schema"] == 3}}
    destination = path.with_name("nrd-signals-compared.json")
    destination.write_text(json.dumps(result, indent=2), encoding="utf8")
    print(destination)
    return 0


if __name__ == "__main__":
    require(len(sys.argv) == 2, "usage: compare-gpu-driven-phase7-nrd-signals.py <native run.json>")
    sys.exit(main(Path(sys.argv[1]).resolve()))
