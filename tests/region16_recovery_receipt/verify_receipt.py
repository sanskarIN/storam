"""Check completeness and consistency of the pinned Region16 recovery receipt.

This is not authentication and never runs the harness or inspects a store.
"""
import argparse
import json
import math
from pathlib import Path, PureWindowsPath
import re

REFERENCE = json.loads(Path(__file__).with_name("source-reference.json").read_text(encoding="utf-8"))
PIN = REFERENCE["reference_commit"]
BLOBS = REFERENCE["reference_git_blob_sha256"]
CASES = {
    "intact", "noop", "clear-recreate", "import-export", "one-sided-cross-change",
    "clear-one-side", "missing-pack", "corrupt-pack", "corrupt-manifest",
    "create-after_stage_flush", "create-after_publish",
    *(f"fault-pack-{phase}-{ordinal}" for phase in ("after_stage_flush", "after_publish")
      for ordinal in (1, 2)),
    *(f"fault-manifest-{phase}-1" for phase in ("after_stage_flush", "after_publish")),
}
REJECTIONS = {"intact": "range", "missing-pack": "could not open snapshot",
              "corrupt-pack": "sha-256 mismatch", "corrupt-manifest": "sha-256 mismatch",
              "create-after_stage_flush": "could not open snapshot"}


def integer(value, minimum=0):
    return type(value) is int and value >= minimum


def digest(value):
    return isinstance(value, str) and re.fullmatch(r"[0-9a-f]{64}", value) is not None


def mapping(value):
    return value if isinstance(value, dict) else {}


def command(record, executable):
    args = record.get("args")
    wall = record.get("wall_seconds")
    return (isinstance(args, list) and len(args) >= 2
            and all(isinstance(x, str) and x and "\0" not in x for x in args)
            and PureWindowsPath(args[0]).name.lower() in (executable, executable + ".exe")
            and integer(record.get("exit_code"))
            and isinstance(record.get("stdout"), str) and isinstance(record.get("stderr"), str)
            and type(wall) in (int, float) and 0 <= wall < math.inf)


def expected_fault(name):
    if name.startswith("create-"):
        return "manifest:" + name.removeprefix("create-") + ":1", "create"
    if name.startswith("fault-"):
        return name.removeprefix("fault-").replace("-", ":"), "set"
    return None, None


def validate(value):
    r = mapping(value)
    errors = []
    if r.get("source_commit_reference") != PIN or r.get("source_pinned_git_blob_sha256") != BLOBS:
        errors.append("wrong or missing candidate source pins")
    files = mapping(r.get("source_files"))
    if files.keys() != BLOBS.keys() or any(
        (f := mapping(files.get(name))).get("git_blob_sha256") != blob
        or not digest(f.get("sha256")) or not integer(f.get("bytes"), 1)
        for name, blob in BLOBS.items()
    ):
        errors.append("source file evidence incomplete")
    if not str(r.get("platform", "")).lower().startswith("windows-") or r.get("status") != "PASS":
        errors.append("not a passing Windows receipt")
    tools = mapping(r.get("toolchain"))
    for prefix in ("clean", "instrumented"):
        for phase, exe, required in (
            ("configure", "cmake", "-DSTORAM_BUILD_REGION16_DEMO=ON"),
            ("build", "cmake", "--build"), ("ctest", "ctest", "--output-on-failure"),
        ):
            row = mapping(tools.get(f"{prefix}_{phase}"))
            if not command(row, exe) or row["exit_code"] != 0 or required not in row["args"]:
                errors.append(f"missing or inconsistent {prefix} {phase}")
        if (not digest(tools.get(prefix + "_exe_sha256"))
                or tools.get(prefix + "_exe_pe_machine") not in ("0x8664", "0xaa64")):
            errors.append(f"missing {prefix} x64 executable evidence")
    if tools.get("clean_exe_sha256") == tools.get("instrumented_exe_sha256"):
        errors.append("clean and instrumented executables must differ")
    cases = r.get("cases")
    if not isinstance(cases, list) or not all(isinstance(c, dict) and isinstance(c.get("name"), str) for c in cases):
        return errors + ["invalid case list"]
    if len(cases) != len(CASES) or {c["name"] for c in cases} != CASES:
        errors.append("incomplete or duplicated case list")
    for case in cases:
        name = case["name"]
        if case.get("status") != "PASS":
            errors.append(f"{name}: case not marked PASS")
        for point in ("memory_before", "memory_after"):
            mm = mapping(case.get(point))
            total, avail = mm.get("total_physical_bytes"), mm.get("available_physical_bytes")
            if not integer(total, 1) or not integer(avail) or avail > total:
                errors.append(f"{name}: inconsistent {point}")
        disk = mapping(case.get("storage_after"))
        cluster, used, total, free = (disk.get(k) for k in
            ("cluster_bytes", "total_file_allocated_bytes", "volume_total_bytes", "volume_free_bytes"))
        if (not integer(cluster, 1) or cluster & (cluster - 1) or not integer(used)
                or not integer(total, 1) or not integer(free) or max(used, free) > total):
            errors.append(f"{name}: inconsistent storage measurements")
        rows = case.get("commands")
        if not isinstance(rows, list) or not rows:
            errors.append(f"{name}: missing command evidence")
            continue
        fault, fault_op = expected_fault(name)
        stops = rejects = reads = 0
        for row in map(mapping, rows):
            if not command(row, "region16"):
                errors.append(f"{name}: malformed command record")
                continue
            op, rc, injected = row["args"][1], row["exit_code"], row.get("explicit_fault_injection")
            if op not in {"create", "set", "read", "info", "import", "export"}:
                errors.append(f"{name}: unexpected command {op}")
            if op == "read":
                reads += 1
            if rc == 93 and fault and injected == fault and op == fault_op:
                stops += 1
            elif rc == 1 and not injected and op == "read" and name in REJECTIONS and (
                    not row["stdout"].strip() and REJECTIONS[name] in row["stderr"].lower()):
                rejects += 1
            elif rc != 0 or (injected is not None and not (
                    name == "noop" and op == "set" and injected in
                    {"pack:after_publish:1", "manifest:after_publish:1"})):
                errors.append(f"{name}: unexpected exit {rc} or fault injection")
        if stops != int(fault is not None) or rejects != int(name in REJECTIONS) or not reads:
            errors.append(f"{name}: incomplete interruption/recovery command evidence")
    return errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("report", type=Path)
    args = parser.parse_args()
    try:
        issues = validate(json.loads(args.report.read_text(encoding="utf-8-sig")))
    except (OSError, ValueError) as exc:
        issues = [str(exc)]
    for item in issues:
        print("INCOMPLETE:", item)
    if not issues:
        print("Receipt is internally consistent; does not authenticate execution or prove durability.")
    return int(bool(issues))


if __name__ == "__main__":
    raise SystemExit(main())
