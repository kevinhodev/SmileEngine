"""The established OFF/ON/OFF pixel gate, plus the independently culled arm."""
import importlib.util
import json
import sys
from pathlib import Path
import numpy as np

spec=importlib.util.spec_from_file_location("base",Path(__file__).with_name("compare-gpu-driven-phase5.py"))
base=importlib.util.module_from_spec(spec)
spec.loader.exec_module(base)
base.main()
source=Path(sys.argv[1]).resolve()
dest=source.with_name(source.stem+"-compared.json")
report=json.loads(dest.read_text(encoding="utf-8"))
common=base.load_common()
failures=[]
for scene in report["scenes"]:
    images={c["label"]:common.load_rgb(Path(c["pngPath"])) for c in scene["captures"]}
    off_mean=(images["off_a"].astype(np.float32)+images["off_b"].astype(np.float32))*0.5
    floor=report["imageComparison"][scene["key"]]["offA_vs_offB"]
    culled=base.metrics(images["on_culled"],off_mean)
    report["imageComparison"][scene["key"]]["culled_vs_meanOff"]=culled
    # Identical thresholds to the existing submission gate; no separate culling allowance.
    passed=(culled["meanAbs"]<=max(0.75,floor["meanAbs"]*1.25) and
            culled["pixelsOver5Percent"]<=max(0.05,floor["pixelsOver5Percent"]*1.25))
    report["imageComparison"][scene["key"]]["culledPassed"]=passed
    if not passed: failures.append(f"{scene['key']}: culled pixels differ: {culled} vs {floor}")
dest.write_text(json.dumps(report,indent=2),encoding="utf-8")
base.require(not failures,"; ".join(failures))
print("Main raster classes and GPU culling pixel parity passed")
