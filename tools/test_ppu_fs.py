#!/usr/bin/env python3
import importlib.util
import os
import shutil
import subprocess
import sys
import tempfile

TOOLS = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(TOOLS)
FIXTURES = ["test_fs_errors", "test_fs_large_file", "test_fs_rw_switch"]
INCLUDE_DIRS = ["include", "runtime/ppu", "runtime/memory", "runtime", "libs", "."]


def _cxx():
    return (shutil.which(os.environ.get("CXX", "c++")) or shutil.which("g++")
            or shutil.which("clang++"))


def _stub_header():
    spec = importlib.util.spec_from_file_location(
        "ppu_lifter", os.path.join(TOOLS, "ppu_lifter.py"))
    lifter = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(lifter)
    return lifter.HEADER_PREAMBLE


def main():
    cxx = _cxx()
    if cxx is None:
        if os.environ.get("CI"):
            print("FAIL: no C++ compiler found")
            return 1
        print("skip test_ppu_fs: no C++ compiler")
        return 0
    rc = 0
    with tempfile.TemporaryDirectory() as td:
        with open(os.path.join(td, "ppu_recomp.h"), "w") as fh:
            fh.write(_stub_header())
        for name in FIXTURES:
            exe = os.path.join(td, name)
            cmd = [cxx, "-std=gnu++17", "-w", "-I" + td]
            cmd += ["-I" + os.path.join(ROOT, d) for d in INCLUDE_DIRS]
            cmd += ["-o", exe, os.path.join(ROOT, "runtime", "ppu", "tests", name + ".cpp")]
            if "mingw" in os.path.basename(cxx):
                cmd += ["-static"]
            r = subprocess.run(cmd, capture_output=True, text=True)
            if r.returncode != 0:
                print(f"FAIL: {name} did not build")
                print((r.stdout + r.stderr)[-4000:])
                rc = 1
                continue
            work = os.path.join(td, name + ".d")
            os.mkdir(work)
            r = subprocess.run([exe, work], capture_output=True, text=True)
            sys.stdout.write(r.stdout)
            sys.stderr.write(r.stderr)
            if r.returncode != 0:
                rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main())
