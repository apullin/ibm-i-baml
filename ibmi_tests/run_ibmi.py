#!/usr/bin/env python3
"""Push BAML runtime + generated ILE RPG to IBM i (PUB400), build via TIMI, and run E2E tests."""

from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

BAML_ROOT = Path(__file__).resolve().parent.parent
AS400 = BAML_ROOT.parent / "workbench" / "bin" / "as400"
REMOTE_BASE = "/home/APULLIN/src/baml"


def run_as400(*args: str, check: bool = True) -> subprocess.CompletedProcess[str]:
    proc = subprocess.run([str(AS400), *args], text=True, capture_output=True)
    if check and proc.returncode != 0:
        sys.stderr.write(proc.stdout)
        sys.stderr.write(proc.stderr)
        raise SystemExit(proc.returncode)
    return proc


def main() -> int:
    # 1. Regenerate RPG client from examples/baml_src
    subprocess.run(
        [
            sys.executable, "-m", "baml_ibmi", "generate",
            str(BAML_ROOT / "examples" / "baml_src"),
            "-o", str(BAML_ROOT / "ibmi_tests" / "gen"),
            "--prefix", "erp_ai",
        ],
        cwd=str(BAML_ROOT),
        check=True,
    )

    # 2. Push C runtime + binder source + generated RPG + E2E test suite
    files = [
        ("runtime/baml_sap.h", f"{REMOTE_BASE}/runtime/baml_sap.h"),
        ("runtime/baml_sap.c", f"{REMOTE_BASE}/runtime/baml_sap.c"),
        ("runtime/baml_prompt.h", f"{REMOTE_BASE}/runtime/baml_prompt.h"),
        ("runtime/baml_prompt.c", f"{REMOTE_BASE}/runtime/baml_prompt.c"),
        ("runtime/baml_ibmi.c", f"{REMOTE_BASE}/runtime/baml_ibmi.c"),
        ("runtime/baml_into_pgm.c", f"{REMOTE_BASE}/runtime/baml_into_pgm.c"),
        ("runtime/bamlrt.bnd", f"{REMOTE_BASE}/runtime/bamlrt.bnd"),
        ("ibmi_tests/gen/bamlrt_h.rpgleinc", f"{REMOTE_BASE}/ibmi_tests/gen/bamlrt_h.rpgleinc"),
        ("ibmi_tests/gen/erp_ai_h.rpgleinc", f"{REMOTE_BASE}/ibmi_tests/gen/erp_ai_h.rpgleinc"),
        ("ibmi_tests/gen/erp_ai.rpgle", f"{REMOTE_BASE}/ibmi_tests/gen/erp_ai.rpgle"),
        ("ibmi_tests/test_e2e.rpgle", f"{REMOTE_BASE}/ibmi_tests/test_e2e.rpgle"),
    ]
    for local_rel, remote_path in files:
        run_as400("push", str(BAML_ROOT / local_rel), remote_path)
        print(f"pushed {local_rel}")

    # 3. Compile builder CL (deleting any prior copy first to avoid QRPLOBJ bloat)
    run_as400("cl", "DLTPGM PGM(APULLIN1/BAMLBLD)", check=False)
    run_as400(
        "compile",
        str(BAML_ROOT / "ibmi_tests" / "build_and_test.clle"),
        "--lib", "APULLIN1",
        "--name", "BAMLBLD",
    )

    # 4. Run build + E2E test job, then clean up temporary builder *PGM
    res = run_as400("cl", "CALL PGM(APULLIN1/BAMLBLD)", check=False)
    run_as400("cl", "DLTPGM PGM(APULLIN1/BAMLBLD)", check=False)

    out = res.stdout + "\n" + res.stderr
    results = [
        line.strip()
        for line in out.splitlines()
        if re.match(r"^\s*(PASS:|FAIL:|SUMMARY:)", line)
    ]
    for line in results:
        print(line)

    if res.returncode != 0 or any(l.startswith("FAIL:") for l in results) or not results:
        print("\nIBM i E2E run failed; tail of output:", file=sys.stderr)
        print("\n".join(out.splitlines()[-60:]), file=sys.stderr)
        return 1

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
