# Optional Region16 recovery receipt check

Run on the **report.json** produced by the crash-recovery handoff, not on a
Storam store. The external harness is pinned to the specific source reference
listed here. This repository does not bundle or run the fault-injection harness.

    python tests/region16_recovery_receipt/verify_receipt.py path/to/report.json
    python -B -m unittest discover -s tests/region16_recovery_receipt -v

The checker rejects missing source or build evidence, inconsistent physical
measurements, malformed commands, unexpected return codes and missing expected
fault/rejection records. The negative fixtures are synthetic. The checker
validates receipt consistency, not the actual source bytes or authenticity of
the printed observations; it must not replace independent replay. It doesn't
establish native crash recovery, power-loss durability, or added system RAM.
