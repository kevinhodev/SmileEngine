"""CPU-only exact-set/ABI tests for the offline DDGI volume snapshot."""
import importlib.util
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest
import numpy as np
sys.dont_write_bytecode=True
spec=importlib.util.spec_from_file_location("ddgi",Path(__file__).resolve().parents[1]/"Tools/SmileMCP/scripts/compare-gpu-driven-phase7-ddgi.py")
ddgi=importlib.util.module_from_spec(spec);spec.loader.exec_module(ddgi)


class DDGICaptureValidation(unittest.TestCase):
    def test_host_observation_only_revokes_timing_eligibility(self):
        with tempfile.TemporaryDirectory() as temp:
            path=Path(temp)/"run.json"
            gate=ddgi.production.timing_eligibility
            self.assertTrue(gate({},path))
            self.assertFalse(gate(dict(functionalOnly=True),path))
            host=path.with_name("host-observations.json")
            observation=dict(schema=1,timingsEligible=False,reason="concurrent external build")
            host.write_text(json.dumps(observation),encoding="utf8")
            report={}
            self.assertFalse(gate(report,path))
            self.assertEqual(report["hostObservations"],observation)
            for bad in (dict(observation,timingsEligible=True),dict(observation,timingsEligible=0),
                        dict(observation,timingsEligible="false"),dict(observation,reason="")):
                host.write_text(json.dumps(bad),encoding="utf8")
                with self.assertRaises(RuntimeError):gate({},path)

    def fixture(self,d,order=(0,2,0xffffffff)):
        manifest=dict(build="fixture",warmupFrames=2,frameIndex=44,temporalSampleIndex=2,
                      ddgiVolumeDiagnostics=dict(schema=1,file="volume.bin",frames=3))
        binary=bytearray(struct.pack("<8s8I",b"SMDDGI1\0",1,3,3,7,640,4,44,2))
        descriptions=[(10,3,2,1,16,16),(34,3,2,1,8,8),(2,1,48,1,48,48),(42,1,12,1,12,12)]
        for desc in descriptions:binary+=struct.pack("<IIQIQQ",*desc)
        for i in range(3):
            constants=np.zeros(160,dtype="<f4");constants[20]=i;constants[148]=1
            binary+=struct.pack("<III3I7I",42+i,i,1,*order,2,32,0,0,0,0,2)+constants.tobytes()
        binary+=bytes(84)
        (d/"capture.json").write_text(json.dumps(manifest),encoding="utf8")
        (d/"volume.bin").write_bytes(binary)
        return manifest,binary

    def test_exact_sets_ignore_order_and_unused_capacity(self):
        with tempfile.TemporaryDirectory() as a,tempfile.TemporaryDirectory() as b:
            a,b=Path(a),Path(b);self.fixture(a);self.fixture(b,(2,0,123456))
            ra=ddgi.load_volume(a/"capture.json","fixture");rb=ddgi.load_volume(b/"capture.json","fixture")
            self.assertEqual(ddgi.compare(ra,rb)["differentSelectionFrames"],0)
            self.fixture(b,(0,1,0xffffffff));rb=ddgi.load_volume(b/"capture.json","fixture")
            result=ddgi.compare(ra,rb)
            self.assertEqual(result["firstSelectedSetDifference"],0)
            self.assertEqual(result["differentSelectionFrames"],3)
            self.assertEqual(result["history"][0]["symmetricDifference"],2)
            self.assertEqual(result["history"][0]["countsA"],result["history"][0]["countsB"])

    def test_ordered_capture_version_keeps_exact_ids(self):
        with tempfile.TemporaryDirectory() as temp:
            d=Path(temp);m,b=self.fixture(d);m["ddgiVolumeDiagnostics"]["schema"]=2
            struct.pack_into("<8sI",b,0,b"SMDDGI2\0",2)
            for i in range(3):struct.pack_into("<I",b,184+i*692+8,2)
            (d/"capture.json").write_text(json.dumps(m));(d/"volume.bin").write_bytes(b)
            data=ddgi.load_volume(d/"capture.json","fixture")
            for frame in data["timeline"]:
                self.assertEqual(frame["ids"].tolist(),[0,2]);self.assertEqual(frame["compacted"],2)

    def test_implicit_linear_window_ignores_unused_list_and_counters(self):
        with tempfile.TemporaryDirectory() as temp:
            d=Path(temp);m,b=self.fixture(d);start=184;stride=692
            for i in range(3):
                off=start+i*stride
                struct.pack_into("<I",b,off+8,0)
                struct.pack_into("<3I",b,off+12,0xffffffff,0xffffffff,0xffffffff)
                struct.pack_into("<I",b,off+24,0xffffffff)
                cb=off+52
                struct.pack_into("<f",b,cb+392,3)
                struct.pack_into("<3f",b,cb+592,0,2,2)
            (d/"volume.bin").write_bytes(b)
            data=ddgi.load_volume(d/"capture.json","fixture")
            for frame in data["timeline"]:self.assertEqual(frame["ids"].tolist(),[0,2])

    def test_refuse_corrupt_header_history_and_volume(self):
        for case in ("magic","frame","duplicate","bad-id","count","cb-sample","skip","truncated","trailing","capacity"):
            with self.subTest(case=case),tempfile.TemporaryDirectory() as temp:
                d=Path(temp);m,b=self.fixture(d);start=40+4*36;stride=12+12+28+640
                if case=="magic":b[0]=0
                elif case=="frame":struct.pack_into("<I",b,32,45)
                elif case=="duplicate":struct.pack_into("<I",b,start+16,0)
                elif case=="bad-id":struct.pack_into("<I",b,start+16,3)
                elif case=="count":struct.pack_into("<I",b,start+24,3)
                elif case=="cb-sample":struct.pack_into("<f",b,start+12+12+28+80,99)
                elif case=="skip":struct.pack_into("<I",b,start+stride,99)
                elif case=="truncated":b=b[:-1]
                elif case=="trailing":b+=b"bad"
                elif case=="capacity":struct.pack_into("<I",b,16,0xffffffff)
                (d/"volume.bin").write_bytes(b)
                with self.assertRaises(RuntimeError):ddgi.load_volume(d/"capture.json","fixture")


if __name__=="__main__":unittest.main()
