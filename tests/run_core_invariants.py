"""Run core_invariants_smoke scenarios and seeds in parallel (see doc/core-invariants.md).

usage: run_core_invariants.py <exe> --scenarios 1,2,4 [--seeds 1-24] [--jobs 8]
"""
import argparse
import os
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor

ap = argparse.ArgumentParser()
ap.add_argument("exe")
ap.add_argument("--scenarios", default="")
ap.add_argument("--seeds", default="", help="first-last")
ap.add_argument("--jobs", type=int, default=8)
a = ap.parse_args()
exe = os.path.abspath(a.exe)

runs = [("--scenario", s) for s in a.scenarios.split(",") if s]
if a.seeds:
    first, last = a.seeds.split("-")
    runs += [("--seed", str(s)) for s in range(int(first), int(last) + 1)]
if not runs:
    ap.error("nothing to run: give --scenarios and/or --seeds")


def run(args):
    try:
        p = subprocess.run([exe, *args], capture_output=True, text=True, errors="replace", timeout=120)
        return args, p.returncode, p.stdout + p.stderr
    except subprocess.TimeoutExpired:
        return args, -1, "timed out after 120 s\n"


failed = []
with ThreadPoolExecutor(max_workers=a.jobs) as pool:
    for args, rc, out in pool.map(run, runs):
        name = " ".join(args)
        print(f"{'ok  ' if rc == 0 else 'FAIL'} {name} (exit={rc})", flush=True)
        if rc != 0:
            failed.append(name)
            print(out, flush=True)
print(f"SMOKE SUMMARY: {len(runs) - len(failed)} passed, {len(failed)} failed {failed}", flush=True)
sys.exit(1 if failed else 0)
