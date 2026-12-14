import copy
import unittest

from verify_receipt import BLOBS, CASES, PIN, REJECTIONS, expected_fault, validate


def cmd(exe, *args, rc=0, stdout="", stderr="", fault=None):
    return {"args": [exe, *args], "exit_code": rc, "stdout": stdout, "stderr": stderr,
            "wall_seconds": 0.01, "explicit_fault_injection": fault}


def fixture():
    toolchain = {}
    for i, prefix in enumerate(("clean", "instrumented"), start=1):
        toolchain.update({
            prefix + "_configure": cmd("cmake", "-DSTORAM_BUILD_REGION16_DEMO=ON"),
            prefix + "_build": cmd("cmake", "--build"),
            prefix + "_ctest": cmd("ctest", "--output-on-failure"),
            prefix + "_exe_sha256": str(i) * 64,
            prefix + "_exe_pe_machine": "0x8664",
        })
    cases = []
    for name in sorted(CASES):
        reads = [cmd("region16.exe", "read", stdout="00")]
        fault, op = expected_fault(name)
        if fault:
            reads.insert(0, cmd("region16.exe", op, rc=93, fault=fault))
        if name in REJECTIONS:
            reads.append(cmd("region16.exe", "read", rc=1, stderr=REJECTIONS[name]))
        mem = {"total_physical_bytes": 16_000, "available_physical_bytes": 8_000}
        disk = {"cluster_bytes": 4096, "total_file_allocated_bytes": 8192,
                "volume_total_bytes": 65536, "volume_free_bytes": 16384}
        cases.append({"name": name, "status": "PASS", "commands": reads,
                      "memory_before": dict(mem), "memory_after": dict(mem), "storage_after": disk})
    return {"source_commit_reference": PIN, "source_pinned_git_blob_sha256": BLOBS,
            "source_files": {name: {"git_blob_sha256": bid, "sha256": "a" * 64, "bytes": 10}
                             for name, bid in BLOBS.items()},
            "platform": "Windows-11-AMD64", "status": "PASS", "cases": cases, "toolchain": toolchain}


class ReceiptTests(unittest.TestCase):
    def test_coherent_fabricated_shape(self):
        self.assertEqual(validate(fixture()), [])

    def test_false_pass_report(self):
        r = fixture()
        for case in r["cases"]:
            case["commands"] = [{"exit_code": 999}]
            case["memory_after"]["total_physical_bytes"] = -1
            case["storage_after"]["total_file_allocated_bytes"] = -1
        issues = validate(r)
        for phrase in ("malformed command record", "inconsistent memory_after", "inconsistent storage"):
            self.assertTrue(any(phrase in error for error in issues))

    def test_wrong_boundary_or_no_recovery(self):
        r = fixture()
        for case in r["cases"]:
            if case["name"] == "fault-pack-after_publish-2":
                case["commands"] = [cmd("region16.exe", "create", rc=93, fault="pack:after_publish:1")]
        self.assertTrue(any("incomplete interruption" in issue for issue in validate(r)))

    def test_random_failure_cannot_stand_in_for_expected_rejection(self):
        r = fixture()
        case = next(c for c in r["cases"] if c["name"] == "missing-pack")
        case["commands"][-1]["stderr"] = "unrelated I/O failure"
        self.assertTrue(any("unexpected exit" in issue for issue in validate(r)))

    def test_missing_attestation_and_malformed_measurements(self):
        r = copy.deepcopy(fixture())
        r["source_files"].pop(next(iter(BLOBS)))
        r["cases"][0]["memory_before"]["available_physical_bytes"] = True
        r["toolchain"]["instrumented_exe_sha256"] = r["toolchain"]["clean_exe_sha256"]
        issues = validate(r)
        for phrase in ("source file evidence", "inconsistent memory_before", "executables must differ"):
            self.assertTrue(any(phrase in issue for issue in issues))

    def test_multiple_rows_cannot_hide_duplicate_case(self):
        r = fixture()
        r["cases"][0] = r["cases"][1]
        self.assertTrue(any("duplicated case" in issue for issue in validate(r)))


if __name__ == "__main__":
    unittest.main()
