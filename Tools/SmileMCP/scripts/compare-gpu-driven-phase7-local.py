import importlib.util
import json
import sys
from pathlib import Path
import numpy as np

spec = importlib.util.spec_from_file_location("compare_base", Path(__file__).with_name("compare-gpu-driven-phase5.py"))
base = importlib.util.module_from_spec(spec)
spec.loader.exec_module(base)
base.main()
source = Path(sys.argv[1]).resolve()
dest = source.with_name(source.stem + "-compared.json")
report = json.loads(dest.read_text(encoding="utf-8"))
common = base.load_common()
for scene in report["scenes"]:
    images = {c["label"]: common.load_rgb(Path(c["pngPath"])) for c in scene["captures"]}
    floor = report["imageComparison"][scene["key"]]["offA_vs_offB"]
    negative = base.metrics(images["no_shadows"], (images["off_a"].astype(np.float32) + images["off_b"].astype(np.float32)) / 2)
    base.require(negative["meanAbs"] > max(0.25, floor["meanAbs"] * 1.5),
                 f"{scene['key']}: castShadows false did not change local raster pixels: {negative}")
    report["imageComparison"][scene["key"]]["noShadowsVsMeanOff"] = negative
dest.write_text(json.dumps(report, indent=2), encoding="utf-8")
print("Local spot/cube raster parity and castShadows:false control passed")
