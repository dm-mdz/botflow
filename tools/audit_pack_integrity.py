#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Zero-Tolerance Pre-Submit Integrity & Real-Human UX Audit Gate for QC Evidence Packs (BF-1097).

Checks a track or root evidence pack directory for:
  1. Zero byte-identical duplicate images (.png/.jpg/.jpeg/.webp)
  2. Zero unredacted secrets/tokens/keys in text logs/json/md/csv
     (master_key_b64, Bearer tokens, JWTs, auth_token JSON fields, raw seed secrets)
  3. 100% SHA256SUMS.txt integrity (0 BAD, 0 MISSING)
  4. Summary of all raw JSON boolean fields with value False for manual reconciliation
  5. Fail-closed 5-dimension Real-Human Exploratory UX Audit ledger validation
     (enabled via --require-ux-audit, or auto-validated whenever the ledger file exists)

Accepted UX Audit Ledger Schema (default: <root>/ux_audit_ledger.json):
  {
    "schema_version": 1,
    "device": "iPad Air 4",
    "build_sha": "<commit>",
    "dimensions": {
      "duplicate_entrypoints": {
        "status": "PASS",                # PASS | FAIL | BLOCKED_HW
        "observations": ">=16 non-whitespace chars of concrete human findings",
        "screenshots": ["shots/01.png"]  # required non-empty for PASS/FAIL
      },
      "tap_feedback_haptics": { ... },
      "icon_theme_polish": { ... },
      "portrait_sheet_scroll_ergonomics": { ... },
      "cross_orientation_parity": {
        "status": "BLOCKED_HW",
        "observations": ">=16 non-whitespace chars describing hardware limitation",
        "blocked_reason": ">=12 non-whitespace chars required for BLOCKED_HW"
      }
    }
  }
  (Top-level dimension keys are also tolerated when the "dimensions" wrapper is omitted.)

Exit code: 0 if report["pass"] is True; 1 if any hard check fails; 2 on CLI usage error.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import re
import sys
from pathlib import Path, PurePosixPath
from typing import Any

SECRET_PATTERNS: list[tuple[str, re.Pattern[str]]] = [
    ("master_key_b64", re.compile(r'"master_key_b64"\s*:\s*"(?!\[REDACTED\])[^"]{8,}"')),
    ("bearer_token", re.compile(r"Bearer\s+[A-Za-z0-9._\-]{20,}")),
    ("jwt_token", re.compile(r"\beyJ[A-Za-z0-9_\-]{10,}\.[A-Za-z0-9_\-]{10,}\.[A-Za-z0-9_\-]{10,}\b")),
    (
        "auth_token_json",
        re.compile(
            r'"(?:access_token|refresh_token|session_token|token|auth_token)"\s*:\s*"(?!\[REDACTED\])[A-Za-z0-9._\-]{20,}"'
        ),
    ),
    ("raw_seed_secret", re.compile(r"(?:VltSeedB6!\d\d|bf_v2_secret_\d\d|E2eHunt506!2026)")),
]

IMG_EXTS: frozenset[str] = frozenset({".png", ".jpg", ".jpeg", ".webp"})
TEXT_EXTS: frozenset[str] = frozenset({".log", ".txt", ".json", ".jsonl", ".md", ".csv"})

MANDATORY_UX_DIMENSIONS: tuple[str, ...] = (
    "duplicate_entrypoints",
    "tap_feedback_haptics",
    "icon_theme_polish",
    "portrait_sheet_scroll_ergonomics",
    "cross_orientation_parity",
)

VALID_UX_STATUSES: frozenset[str] = frozenset({"PASS", "FAIL", "BLOCKED_HW"})

BOILERPLATE_OBSERVATIONS: frozenset[str] = frozenset(
    {
        "n/a",
        "na",
        "none",
        "todo",
        "tbd",
        "ok",
        "pass",
        "passed",
        "looks good",
        "lgtm",
        "no issues",
        "checked",
        "placeholder",
        "done",
        "无",
        "正常",
        "通过",
        "已测",
        "同上",
        "良好",
        "没问题",
    }
)

MIN_OBSERVATION_NON_WS_CHARS = 16
MIN_BLOCKED_REASON_NON_WS_CHARS = 12
WINDOWS_DRIVE_RE = re.compile(r"^[A-Za-z]:")


def sha256_file(p: Path) -> str:
    h = hashlib.sha256()
    with p.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def _non_ws_len(text: str) -> int:
    return len(re.sub(r"\s+", "", text))


def _norm_observation(text: str) -> str:
    return re.sub(r"\s+", " ", text.strip()).lower()


def _is_safe_rel_path(rel_str: str) -> bool:
    if not rel_str or not isinstance(rel_str, str):
        return False
    if rel_str.startswith("/") or rel_str.startswith("\\"):
        return False
    if WINDOWS_DRIVE_RE.match(rel_str):
        return False
    if Path(rel_str).is_absolute():
        return False
    normalized = rel_str.replace("\\", "/")
    parts = PurePosixPath(normalized).parts
    if not parts or ".." in parts:
        return False
    return True


def _validate_screenshot_citation(root_resolved: Path, raw_ref: Any) -> Path | None:
    if not isinstance(raw_ref, str):
        return None
    ref = raw_ref.strip()
    if not _is_safe_rel_path(ref):
        return None
    norm_ref = ref.replace("\\", "/")
    if Path(norm_ref).suffix.lower() not in IMG_EXTS:
        return None
    try:
        candidate = (root_resolved / norm_ref).resolve()
    except OSError:
        return None
    if not candidate.is_relative_to(root_resolved):
        return None
    try:
        if not candidate.is_file():
            return None
        if candidate.stat().st_size <= 0:
            return None
    except OSError:
        return None
    return candidate


def _validate_ux_audit(
    root: Path,
    require_ux_audit: bool,
    ux_ledger_rel: str,
    images_total: int,
) -> dict[str, Any]:
    root_resolved = root.resolve()
    errors: list[str] = []
    dims_checked: list[str] = []

    if not _is_safe_rel_path(ux_ledger_rel):
        errors.append(f"INVALID_UX_LEDGER_JSON:unsafe_ledger_path:{ux_ledger_rel}")
        return {
            "ux_audit_required": require_ux_audit,
            "ux_audit_present": False,
            "ux_audit_pass": False,
            "ux_audit_errors": errors,
            "ux_audit_dimensions_checked": dims_checked,
        }

    ledger_path = (root_resolved / ux_ledger_rel.replace("\\", "/")).resolve()
    if not ledger_path.is_relative_to(root_resolved):
        errors.append(f"INVALID_UX_LEDGER_JSON:ledger_outside_root:{ux_ledger_rel}")
        return {
            "ux_audit_required": require_ux_audit,
            "ux_audit_present": False,
            "ux_audit_pass": False,
            "ux_audit_errors": errors,
            "ux_audit_dimensions_checked": dims_checked,
        }

    present = ledger_path.exists()
    if not present:
        if require_ux_audit:
            errors.append(f"MISSING_UX_LEDGER:{ux_ledger_rel}")
        return {
            "ux_audit_required": require_ux_audit,
            "ux_audit_present": False,
            "ux_audit_pass": (not require_ux_audit),
            "ux_audit_errors": errors,
            "ux_audit_dimensions_checked": dims_checked,
        }

    if not ledger_path.is_file():
        errors.append(f"INVALID_UX_LEDGER_JSON:not_a_file:{ux_ledger_rel}")
        return {
            "ux_audit_required": require_ux_audit,
            "ux_audit_present": True,
            "ux_audit_pass": False,
            "ux_audit_errors": errors,
            "ux_audit_dimensions_checked": dims_checked,
        }

    try:
        raw_obj = json.loads(ledger_path.read_text(encoding="utf-8"))
    except Exception as exc:
        errors.append(f"INVALID_UX_LEDGER_JSON:{exc}")
        return {
            "ux_audit_required": require_ux_audit,
            "ux_audit_present": True,
            "ux_audit_pass": False,
            "ux_audit_errors": errors,
            "ux_audit_dimensions_checked": dims_checked,
        }

    if not isinstance(raw_obj, dict):
        errors.append("INVALID_UX_LEDGER_JSON:root_not_object")
        return {
            "ux_audit_required": require_ux_audit,
            "ux_audit_present": True,
            "ux_audit_pass": False,
            "ux_audit_errors": errors,
            "ux_audit_dimensions_checked": dims_checked,
        }

    if "dimensions" in raw_obj:
        if not isinstance(raw_obj["dimensions"], dict):
            errors.append("INVALID_UX_LEDGER_JSON:dimensions_not_object")
            return {
                "ux_audit_required": require_ux_audit,
                "ux_audit_present": True,
                "ux_audit_pass": False,
                "ux_audit_errors": errors,
                "ux_audit_dimensions_checked": dims_checked,
            }
        dim_map: dict[str, Any] = raw_obj["dimensions"]
    else:
        dim_map = raw_obj

    obs_seen: dict[str, list[str]] = {}
    cited_distinct_images: set[Path] = set()
    non_blocked_dims = 0

    for dim in MANDATORY_UX_DIMENSIONS:
        entry = dim_map.get(dim)
        if not isinstance(entry, dict):
            errors.append(f"MISSING_DIMENSION:{dim}")
            continue
        dims_checked.append(dim)

        status = entry.get("status")
        if not isinstance(status, str) or status not in VALID_UX_STATUSES:
            errors.append(f"INVALID_STATUS:{dim}")

        obs = entry.get("observations")
        if not isinstance(obs, str):
            errors.append(f"BOILERPLATE_OR_EMPTY_OBSERVATIONS:{dim}")
        else:
            norm_obs = _norm_observation(obs)
            stripped_punct = norm_obs.rstrip(".!。~ ")
            if (
                _non_ws_len(obs) < MIN_OBSERVATION_NON_WS_CHARS
                or norm_obs in BOILERPLATE_OBSERVATIONS
                or stripped_punct in BOILERPLATE_OBSERVATIONS
            ):
                errors.append(f"BOILERPLATE_OR_EMPTY_OBSERVATIONS:{dim}")
            else:
                obs_seen.setdefault(norm_obs, []).append(dim)

        if status == "BLOCKED_HW":
            reason = entry.get("blocked_reason")
            if not isinstance(reason, str) or _non_ws_len(reason) < MIN_BLOCKED_REASON_NON_WS_CHARS:
                errors.append(f"MISSING_BLOCKED_REASON:{dim}")
            # Optional screenshots on BLOCKED_HW must still be valid if provided.
            opt_shots = entry.get("screenshots")
            if opt_shots is not None:
                if not isinstance(opt_shots, list):
                    errors.append(f"INVALID_SCREENSHOT_CITATION:{dim}:NOT_A_LIST")
                else:
                    for s in opt_shots:
                        resolved_shot = _validate_screenshot_citation(root_resolved, s)
                        if resolved_shot is None:
                            errors.append(f"INVALID_SCREENSHOT_CITATION:{dim}:{s}")
                        else:
                            cited_distinct_images.add(resolved_shot)
        elif status in ("PASS", "FAIL"):
            non_blocked_dims += 1
            shots = entry.get("screenshots")
            if not isinstance(shots, list) or len(shots) == 0:
                errors.append(f"INVALID_SCREENSHOT_CITATION:{dim}:EMPTY")
            else:
                for s in shots:
                    resolved_shot = _validate_screenshot_citation(root_resolved, s)
                    if resolved_shot is None:
                        errors.append(f"INVALID_SCREENSHOT_CITATION:{dim}:{s}")
                    else:
                        cited_distinct_images.add(resolved_shot)

    for norm_obs, dims in obs_seen.items():
        if len(dims) >= 2:
            errors.append(f"DUPLICATE_OBSERVATIONS:{','.join(dims)}")

    if images_total >= 2 and non_blocked_dims >= 2 and len(cited_distinct_images) < 2:
        errors.append(
            f"INSUFFICIENT_DISTINCT_SCREENSHOTS:cited={len(cited_distinct_images)},pack_images={images_total}"
        )

    return {
        "ux_audit_required": require_ux_audit,
        "ux_audit_present": True,
        "ux_audit_pass": (len(errors) == 0),
        "ux_audit_errors": errors,
        "ux_audit_dimensions_checked": dims_checked,
    }


def audit_dir(
    root: Path,
    require_ux_audit: bool = False,
    ux_ledger_rel: str = "ux_audit_ledger.json",
) -> dict[str, Any]:
    root = Path(root)
    img_hashes: dict[str, str] = {}
    dupes: list[tuple[str, str, str]] = []
    secret_hits: list[tuple[str, str, str]] = []
    false_bools: list[tuple[str, str]] = []

    if not root.exists() or not root.is_dir():
        return {
            "root": str(root),
            "images_total": 0,
            "byte_identical_dupes": [],
            "secret_leaks": [],
            "sha256_ok": 0,
            "sha256_bad": [(str(root), "ROOT_NOT_FOUND")],
            "json_false_booleans_for_manual_check": [],
            "ux_audit_required": require_ux_audit,
            "ux_audit_present": False,
            "ux_audit_pass": False,
            "ux_audit_errors": ["ROOT_NOT_FOUND"],
            "ux_audit_dimensions_checked": [],
            "pass": False,
        }

    for p in sorted(root.rglob("*")):
        if not p.is_file():
            continue
        rel = str(p.relative_to(root))
        ext = p.suffix.lower()
        if ext in IMG_EXTS:
            h = sha256_file(p)
            if h in img_hashes:
                dupes.append((rel, img_hashes[h], h[:12]))
            else:
                img_hashes[h] = rel
        elif ext in TEXT_EXTS and p.stat().st_size < 10 * 1024 * 1024:
            try:
                txt = p.read_text(encoding="utf-8", errors="ignore")
            except Exception:
                continue
            for name, pat in SECRET_PATTERNS:
                for m in pat.finditer(txt):
                    secret_hits.append((rel, name, m.group(0)[:24] + "..."))
                    break
            if ext == ".json":
                try:
                    obj = json.loads(txt)

                    def walk(o: Any, prefix: str = "") -> None:
                        if isinstance(o, dict):
                            for k, v in o.items():
                                walk(v, f"{prefix}.{k}" if prefix else k)
                        elif isinstance(o, list):
                            for i, v in enumerate(o[:20]):
                                walk(v, f"{prefix}[{i}]")
                        elif o is False:
                            false_bools.append((rel, prefix))

                    walk(obj)
                except Exception:
                    pass

    sha_ok = 0
    sha_bad: list[tuple[str, str]] = []
    sums = root / "SHA256SUMS.txt"
    if sums.exists():
        for line in sums.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = line.split(None, 1)
            if len(parts) != 2:
                continue
            exp, fname = parts[0], parts[1].lstrip("*").strip()
            fp = root / fname
            if not fp.exists():
                sha_bad.append((fname, "MISSING"))
            else:
                act = sha256_file(fp)
                if act != exp:
                    sha_bad.append((fname, f"MISMATCH {act[:12]}!={exp[:12]}"))
                else:
                    sha_ok += 1

    images_total = len(img_hashes) + len(dupes)
    ux_res = _validate_ux_audit(
        root=root,
        require_ux_audit=require_ux_audit,
        ux_ledger_rel=ux_ledger_rel,
        images_total=images_total,
    )

    ux_gate_enforced = require_ux_audit or ux_res["ux_audit_present"]
    overall_pass = (
        len(dupes) == 0
        and len(secret_hits) == 0
        and len(sha_bad) == 0
        and (ux_res["ux_audit_pass"] if ux_gate_enforced else True)
    )

    return {
        "root": str(root),
        "images_total": images_total,
        "byte_identical_dupes": dupes,
        "secret_leaks": secret_hits,
        "sha256_ok": sha_ok,
        "sha256_bad": sha_bad,
        "json_false_booleans_for_manual_check": false_bools[:80],
        "ux_audit_required": ux_res["ux_audit_required"],
        "ux_audit_present": ux_res["ux_audit_present"],
        "ux_audit_pass": ux_res["ux_audit_pass"],
        "ux_audit_errors": ux_res["ux_audit_errors"],
        "ux_audit_dimensions_checked": ux_res["ux_audit_dimensions_checked"],
        "pass": overall_pass,
    }


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="BotFlow QC evidence pack integrity & BF-1097 5-dimension UX audit gate"
    )
    parser.add_argument("dir", help="Target evidence pack directory to audit")
    parser.add_argument(
        "--require-ux-audit",
        action="store_true",
        help="Fail closed unless a valid 5-dimension Real-Human UX audit ledger is present",
    )
    parser.add_argument(
        "--ux-ledger",
        default="ux_audit_ledger.json",
        help="Relative path to UX audit ledger inside <dir> (default: ux_audit_ledger.json)",
    )
    return parser


def main(argv: list[str] | None = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(argv)
    report = audit_dir(
        Path(args.dir),
        require_ux_audit=bool(args.require_ux_audit),
        ux_ledger_rel=str(args.ux_ledger),
    )
    print(json.dumps(report, ensure_ascii=False, indent=2))
    return 0 if report["pass"] else 1


if __name__ == "__main__":
    sys.exit(main())
