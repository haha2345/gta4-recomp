#!/usr/bin/env python3
"""
tools/qa/verify_phase0_completion.py

Backward-compatible thin wrapper delegating to tools/qa/verify_phase_completion.py
with --phase 0. Zero third-party pip dependencies.
"""

from __future__ import annotations

import sys
from typing import List, Optional

try:
    import verify_phase_completion as _impl
except ImportError:
    from tools.qa import verify_phase_completion as _impl

CHECKBOX_RE = _impl.CHECKBOX_RE
ANY_M0_CHECKBOX_RE = _impl.ANY_M0_CHECKBOX_RE
REGISTRY_BLOCK_RE = _impl.REGISTRY_BLOCK_RE
VALID_SCOPES = _impl.VALID_SCOPES
REQUIRED_ENV_KEYS = _impl.REQUIRED_ENV_KEYS

parse_plan = _impl.parse_plan
lookup_json_path = _impl.lookup_json_path
eval_assertion = _impl.eval_assertion
verify_sha256sums = _impl.verify_sha256sums
validate_gates = _impl.validate_gates
run_audit = _impl.run_audit


def main(argv: Optional[List[str]] = None) -> int:
    raw = list(sys.argv[1:] if argv is None else argv)
    return _impl.main(["--phase", "0", *raw])


if __name__ == "__main__":
    raise SystemExit(main())
