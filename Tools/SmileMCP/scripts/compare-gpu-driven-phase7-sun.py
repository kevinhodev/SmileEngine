import importlib.util
import json
import sys
from pathlib import Path
import numpy as np

def load(name):
    spec=importlib.util.spec_from_file_location("compare_helper",Path(__file__).with_name(name))
    mod=importlib.util.module_from_spec(spec);spec.loader.exec_module(mod);return mod

base=load("compare-gpu-driven-phase5.py")
base.main()
source=Path(sys.argv[1]).resolve()
dest=source.with_name(source.stem+"-compared.json")
report=json.loads(dest.read_text(encoding="utf-8"))
common=base.load_common()
for scene in report["scenes"]:
    images={c["label"]:common.load_rgb(Path(c["pngPath"])) for c in scene["captures"]}
    floor=report["imageComparison"][scene["key"]]["offA_vs_offB"]
    cached=base.metrics(images["on_cached"],images["on"])
    negative=base.metrics(images["sun_off"],(images["off_a"].astype(np.float32)+images["off_b"].astype(np.float32))*0.5)
    assert cached["meanAbs"]<=max(0.75,floor["meanAbs"]*1.5),("cache differs",cached,floor)
    assert negative["meanAbs"]>max(0.25,floor["meanAbs"]*1.5),("CSM off did not change pixels",negative,floor)
    report["imageComparison"][scene["key"]].update(cachedVsUncached=cached,sunOffVsMeanOff=negative)
dest.write_text(json.dumps(report,indent=2),encoding="utf-8")
print("CSM indirect parity, static cache and shadow-off control passed")
