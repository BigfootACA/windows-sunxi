# SPDX-License-Identifier: GPL-2.0-or-later
"""Verify pinned ShuffleNetV2 references offline or check both Windows VIP interfaces."""
import argparse
import ctypes as ct
import json
from pathlib import Path
import sys

from nbg_reference import SHUFFLE, digest, require, shuffle_cases

sys.path.insert(0, str(Path(__file__).resolve().parents[1]/"winml_ep"))


def read_cases(model, sample, folder):
    require(digest(model) == SHUFFLE, "Wrong binary graph")
    record = json.loads((folder/"shuffle3.json").read_text(encoding="utf-8"))
    require(record["model_sha256"] == SHUFFLE, "Wrong reference model")
    wanted = record["cases"]
    cases = []
    for name,x in shuffle_cases(sample):
        raw = x.tobytes()
        require(wanted[name]["input_sha256"] == digest(raw), f"{name} input hash")
        y = (folder/f"shuffle3-{name}.bin").read_bytes()
        require(len(y) == 2 and list(y) == wanted[name]["output"], f"{name} output mismatch")
        cases.append((name, raw, y))
    require(len(cases) == len(wanted) == 16, "Incorrect number of reference cases")
    return cases


def on_device(model, cases, path, native_only):
    from run_nbg import compare, execute, tensors
    from run_qconv import DeviceInfo, NAME, counters
    dll = ct.CDLL(str(path.resolve(strict=True)))
    dll.SunxiNpuEpOpen.argtypes = [ct.POINTER(ct.c_void_p)]
    dll.SunxiNpuEpClose.argtypes = [ct.c_void_p]
    dll.SunxiNpuEpClose.restype = None
    dll.SunxiNpuEpQueryDeviceInfo.argtypes = [ct.c_void_p, ct.POINTER(DeviceInfo)]
    src, dst = tensors(dll,model)
    require(src == [(2,150528)] and dst == [(2,2)], "Unexpected tensor contract")
    if not native_only:
        import onnxruntime as ort
        from run_epcontext import BoundGraph
        from sunxi_winml import session
        from wrap_nbg import describe, wrap
        ort.register_execution_provider_library(NAME,str(path.resolve(strict=True)))
        bound = BoundGraph(session(wrap(model)),describe(model),[cases[0][1]])

    def check(name, before, actual, expected):
        after = counters(dll)
        require(before.luid == after.luid and after.faults == before.faults and
                after.submitted-before.submitted >= 2 and after.completed-before.completed >= 2,
                f"{name} hardware counters")
        compare(name,actual,expected)
        print(f"PASS {name} output={actual.hex()} completions={after.completed-before.completed}")

    for name, source, want in cases:
        print(f"{name} input={digest(source)}",flush=True)
        before = counters(dll)
        raw = execute(dll,model,[source],dst,1,False)
        check(name+" native",before,raw[0],want)
        if not native_only:
            bound.inputs[0].view("u1")[:] = memoryview(source)
            before = counters(dll)
            check(name+" EPContext",before,bound.run()[0],want)


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("model",type=Path)
    cli.add_argument("input",type=Path)
    cli.add_argument("references",type=Path)
    cli.add_argument("--dll",type=Path,help="Run on Windows with the selected VIP9000 DLL")
    cli.add_argument("--native-only",action="store_true",help="Use the older single-port API only")
    args = cli.parse_args()
    if args.native_only and not args.dll:
        cli.error("--native-only requires --dll")
    model = args.model.read_bytes()
    cases = read_cases(model,args.input.read_bytes(),args.references)
    print(f"PASS {len(cases)} ShuffleNetV2 reference files and input hashes, VPMN SHA-256 {digest(model)}")
    if args.dll:
        on_device(model,cases,args.dll,args.native_only)


if __name__ == "__main__":
    main()
