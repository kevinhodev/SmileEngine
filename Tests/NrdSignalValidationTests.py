"""CPU-only validation of the binary capture boundary (requires numpy, as the analyzer does)."""
import importlib.util
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("signals", Path(__file__).resolve().parents[1] /
    "Tools/SmileMCP/scripts/compare-gpu-driven-phase7-nrd-signals.py")
signals = importlib.util.module_from_spec(spec)
spec.loader.exec_module(signals)


class NrdSignalValidation(unittest.TestCase):
    def fixture(self, directory, schema=2, half=False):
        # Literal wire ABI, independent of the reader's format/dimension tables.
        roles = [("mv",34,4), ("normal_roughness",24,4), ("viewz",41,4),
                 ("diffuse_in",10,8), ("specular_in",10,8), ("diffuse_out",10,8), ("specular_out",10,8)]
        if schema >= 2:
            roles += [("gi_reservoir0",2,16), ("gi_reservoir1",3,16), ("gi_raw",10,8),
                      ("reflection_trace",10,8), ("reflection_raydata",10,8), ("reflection_raw",10,8)]
        if schema == 3:
            roles += [("reflection_direct",2,16),("reflection_fallback",2,16),("reflection_terminal",2,16)]
        common = dict(frameIndex=9,width=5,height=3,accumulationMode=0,worldSpaceMotion=False,
                      values=[0]*71+[1000/60])
        payloads = []
        for name, fmt, bpp in roles:
            small = name in ("reflection_trace","reflection_raydata","reflection_direct","reflection_fallback","reflection_terminal") or (half and name.startswith("gi_reservoir"))
            w,h = (3,2) if small else (5,3)
            file = name+".bin"
            (directory/file).write_bytes(bytes(w*h*bpp))
            payloads.append(dict(name=name,file=file,format=fmt,width=w,height=h,rowBytes=w*bpp,bytes=w*h*bpp))
        return dict(build="fixture",indirectDenoiserEffective="NRD",frameIndex=83,temporalSampleIndex=9,
                    renderWidth=5,renderHeight=3,restirGIHalfResEffective=half,
                    nrdIndirectSignals=dict(schema=schema,profile="indirect",endianness="little",
                        sourceFrame=83,temporalSample=9,common=common,signals=payloads))

    def load(self, directory, manifest):
        path=directory/"capture.json"
        path.write_text(json.dumps(manifest),encoding="utf8")
        return signals.load_signals(path,"fixture")

    def test_valid_schemas_and_odd_dimensions(self):
        for schema,half,count in [(1,False,7),(2,False,13),(2,True,13),(3,False,16),(3,True,16)]:
            with self.subTest(schema=schema,half=half), tempfile.TemporaryDirectory() as temp:
                directory=Path(temp)
                loaded=self.load(directory,self.fixture(directory,schema,half))
                self.assertEqual(len(loaded[2]),count)

    def test_float32_reservoir_components_remain_separate(self):
        import numpy as np
        a=np.zeros((1,2,4),dtype="<f4");b=a.copy();b[0,1,3]=2
        wrap=lambda x:(x.view(np.uint8).reshape(1,2,16),x.astype(np.float64))
        result=signals.difference(wrap(a),wrap(b))
        self.assertEqual(result["numericComponentChangedPixelsPercent"],[0,0,0,50])
        self.assertEqual(result["changedPixelsPercent"],50)

    def test_hit_term_reconstruction_and_source_tags(self):
        import numpy as np
        tex={name:(None,np.zeros((2,3,4))) for name in
             ("reflection_direct","reflection_fallback","reflection_terminal","reflection_trace")}
        tex["reflection_direct"][1][...,3]=1
        tex["reflection_direct"][1][...,:3]=0.25
        tex["reflection_fallback"][1][...,:3]=0.125
        tex["reflection_terminal"][1][...,:3]=0.5
        tex["reflection_trace"][1][...,:3]=0.875
        self.assertTrue(signals.hit_terms(tex)["reconstructsTraceWithinFp16Rounding"])
        other={name:(raw,values.copy()) for name,(raw,values) in tex.items()}
        # Supply byte views to exercise the same conditional pair analysis as real payloads.
        def encoded(items):
            return {name:(v.astype("<f4").view(np.uint8).reshape(2,3,16),v)
                    for name,(_,v) in items.items()}
        other["reflection_direct"][1][0,0,3]=0
        pair=signals.compare_hit_terms(encoded(tex),encoded(other))
        self.assertAlmostEqual(pair["sourceChangedPixelsPercent"],100/6)
        self.assertEqual(pair["stableSource"]["ddgi"]["pixels"],5)
        self.assertEqual(pair["stableSource"]["cache"]["pixels"],0)
        self.assertEqual(pair["stableSource"]["ddgi"]["terms"]["reflection_direct"]["rgbChangedPixelsPercent"],0)
        tex["reflection_direct"][1][...,3]=0
        with self.assertRaisesRegex(RuntimeError,"terminal source"):signals.hit_terms(tex)
        tex["reflection_direct"][1][...,3]=99
        with self.assertRaisesRegex(RuntimeError,"source tag"):signals.hit_terms(tex)
        tex["reflection_direct"][1][...,3]=1
        tex["reflection_direct"][1][...,:3]=0
        with self.assertRaisesRegex(RuntimeError,"reconstruct"):signals.hit_terms(tex)

    def test_invalid_producer_contract(self):
        for mutation in ("schema","missing","uint-format","gi-extent","reflection-extent","truncated","frame"):
            with self.subTest(mutation=mutation), tempfile.TemporaryDirectory() as temp:
                directory=Path(temp);m=self.fixture(directory,half=True);p=m["nrdIndirectSignals"]
                byname={s["name"]:s for s in p["signals"]}
                if mutation=="schema":p["schema"]=4
                elif mutation=="missing":p["signals"].pop()
                elif mutation=="uint-format":byname["gi_reservoir1"]["format"]=2
                elif mutation=="gi-extent":m["restirGIHalfResEffective"]=False
                elif mutation=="reflection-extent":byname["reflection_trace"]["width"]=5
                elif mutation=="truncated":(directory/"gi_reservoir0.bin").write_bytes(b"bad")
                elif mutation=="frame":p["sourceFrame"]+=1
                with self.assertRaises(RuntimeError):self.load(directory,m)


if __name__=="__main__":
    unittest.main()
