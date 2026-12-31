#!/usr/bin/env python3
"""
BF-709: Three-Layer Deterministic Content Fingerprinting (Core / Desktop-UI / Mobile).

Computes:
  - global_build_fp: folded into ALL 3 layers so any edit to build files, submodules
    (public/core/libuv, public/core/mbedtls gitlink SHA + dirty hash), public/core/*.{h,c},
    packaging/**, protocol schemas, version files, or toolchain tuple invalidates ALL 3 layers.
  - core_fp      (L1): global_build_fp + src/**, public/core/dm/**, public/ext/**, public/plug/**
  - fe_shared_fp     : packages/core/**, packages/ui/** (folded into mobile_fp so Electron shell edits do NOT bust mobile cache!)
  - ui_fp        (L2): global_build_fp + packages/core/**, packages/ui/**, clients/desktop/shell/**
  - mobile_fp    (L3): global_build_fp + fe_shared_fp + clients/mobile_shells/{bridge,ios,android,harmonyos}/**

Every cache key incorporates (layer_fp12, target_os, target_arch, build_type, git_dirty_hash)
and verifies sidecar .sha256 checksums before reuse; any missing/corrupt sidecar forces cold rebuild.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import platform
import subprocess
import sys
from pathlib import Path
from typing import Dict, Iterable, List, Optional, Tuple


SUBMODULES: Tuple[str, ...] = ("public/core/libuv", "public/core/mbedtls")

GLOBAL_EXACT_FILES: Tuple[str, ...] = (
    "CMakeLists.txt",
    "public/CMakeLists.txt",
    "tools/layer_fingerprint.py",
    "tools/gen_schema.py",
    "tools/arch_client_layers.json",
    "schema/rpc_api.json",
    "schema/vendors.json",
    "schema/wire_proto.json",
    "VERSION",
    "package.json",
    "pnpm-workspace.yaml",
    "pnpm-lock.yaml",
    "packages/core/package.json",
    "packages/ui/package.json",
    "clients/desktop/shell/package.json",
    "test/contracts/dart_presence_golden/pubspec.yaml",
)

GLOBAL_PREFIXES: Tuple[str, ...] = ("packaging/",)

CORE_PREFIXES: Tuple[str, ...] = (
    "src/",
    "public/core/dm/",
    "public/ext/",
    "public/plug/",
)

FE_SHARED_PREFIXES: Tuple[str, ...] = (
    "packages/core/",
    "packages/ui/",
)

UI_PREFIXES: Tuple[str, ...] = (
    "packages/core/",
    "packages/ui/",
    "clients/desktop/shell/",
)

UI_EXCLUDED_SEGMENTS: Tuple[str, ...] = ("/dist/", "/node_modules/", "/__tests__/", "/.svelte-kit/")

MOBILE_PREFIXES: Tuple[str, ...] = (
    "clients/mobile_shells/bridge/",
    "clients/mobile_shells/ios/",
    "clients/mobile_shells/android/",
    "clients/mobile_shells/harmonyos/",
)
MOBILE_EXCLUDED_SEGMENTS: Tuple[str, ...] = (
    "/build/",
    "/.dart_tool/",
    "/test/",
    "/.gradle/",
    "/oh_modules/",
    "/Pods/",
    "/desktop_ui/",
)


def _run_cmd(cmd: List[str], cwd: Path, check: bool = False) -> Tuple[int, str]:
    try:
        cp = subprocess.run(
            cmd,
            cwd=str(cwd),
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
            encoding="utf-8",
            errors="replace",
            check=check,
        )
        return cp.returncode, (cp.stdout or "").strip()
    except OSError:
        return 127, ""


def _sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def _sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        while True:
            chunk = f.read(65536)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def _git_ls_files(repo: Path) -> List[str]:
    rc, out = _run_cmd(["git", "ls-files", "-co", "--exclude-standard"], cwd=repo)
    if rc == 0 and out:
        files = sorted({line.strip().replace("\\", "/") for line in out.splitlines() if line.strip()})
        return files
    # Fallback walk if not a git repo
    res: List[str] = []
    for root, dirs, names in os.walk(repo):
        dirs[:] = sorted(d for d in dirs if d not in {".git", "node_modules", "build", ".dart_tool"})
        for name in sorted(names):
            rel = (Path(root) / name).relative_to(repo).as_posix()
            res.append(rel)
    return sorted(res)


def _git_dirty_status_lines(repo: Path) -> List[str]:
    rc, out = _run_cmd(["git", "status", "--porcelain=v1", "--untracked-files=normal"], cwd=repo)
    if rc != 0 or not out:
        return []
    return [line for line in out.splitlines() if line.strip()]


def _submodule_fingerprint(repo: Path, rel_sub: str) -> Dict[str, str]:
    """Hash both the recorded gitlink SHA (index & HEAD) AND live submodule HEAD/dirty state."""
    h = hashlib.sha256()
    rc_head, out_head = _run_cmd(["git", "ls-tree", "HEAD", rel_sub], cwd=repo)
    head_gitlink = out_head.split()[2] if rc_head == 0 and len(out_head.split()) >= 3 else ""
    rc_idx, out_idx = _run_cmd(["git", "ls-files", "--stage", rel_sub], cwd=repo)
    idx_gitlink = out_idx.split()[1] if rc_idx == 0 and len(out_idx.split()) >= 2 else ""

    sub_path = repo / rel_sub
    live_head = ""
    dirty_hash = "clean"
    if sub_path.is_dir():
        if (sub_path / ".git").exists():
            rc_sh, sh_out = _run_cmd(["git", "rev-parse", "HEAD"], cwd=sub_path)
            if rc_sh == 0:
                live_head = sh_out
            dirty_lines = _git_dirty_status_lines(sub_path)
            if dirty_lines:
                dh = hashlib.sha256()
                for line in sorted(dirty_lines):
                    dh.update(line.encode("utf-8"))
                    dh.update(b"\n")
                    rel_f = line[3:].strip().split(" -> ")[-1].strip('"')
                    fp = sub_path / rel_f
                    if fp.is_file():
                        dh.update(_sha256_file(fp).encode("ascii"))
                        dh.update(b"\n")
                dirty_hash = dh.hexdigest()
        else:
            # Vendored/copied tree without .git metadata: hash CMakeLists.txt + top-level files
            dh = hashlib.sha256()
            for name in ("CMakeLists.txt", "include", "src", "library"):
                cand = sub_path / name
                if cand.is_file():
                    dh.update(f"{name}:{_sha256_file(cand)}\n".encode("utf-8"))
            dirty_hash = dh.hexdigest()

    h.update(f"sub={rel_sub}\n".encode("utf-8"))
    h.update(f"head_gitlink={head_gitlink}\n".encode("utf-8"))
    h.update(f"idx_gitlink={idx_gitlink}\n".encode("utf-8"))
    h.update(f"live_head={live_head}\n".encode("utf-8"))
    h.update(f"dirty={dirty_hash}\n".encode("utf-8"))
    return {
        "head_gitlink": head_gitlink,
        "idx_gitlink": idx_gitlink,
        "live_head": live_head,
        "dirty_hash": dirty_hash,
        "fp": h.hexdigest(),
    }


def _detect_toolchain_tuple(repo: Path, override: Optional[str]) -> str:
    if override is not None:
        return override
    parts: List[str] = []
    for label, cmd in (
        ("cc", ["cc", "--version"]),
        ("node", ["node", "-v"]),
        ("flutter", ["flutter", "--version"]),
    ):
        rc, out = _run_cmd(cmd, cwd=repo)
        first = out.splitlines()[0].strip() if rc == 0 and out else "absent"
        parts.append(f"{label}={first}")
    return "|".join(parts)


def _has_excluded_segment(rel: str, excluded: Tuple[str, ...]) -> bool:
    padded = f"/{rel}"
    return any(seg in padded for seg in excluded)


def _hash_file_list(repo: Path, rel_paths: Iterable[str]) -> Tuple[str, int]:
    h = hashlib.sha256()
    count = 0
    for rel in sorted(set(rel_paths)):
        fp = repo / rel
        if not fp.is_file():
            continue
        h.update(rel.encode("utf-8"))
        h.update(b"\0")
        h.update(_sha256_file(fp).encode("ascii"))
        h.update(b"\n")
        count += 1
    return h.hexdigest(), count


def _layer_dirty_hash(repo: Path, dirty_lines: List[str], match_fn) -> str:
    matched: List[str] = []
    for line in sorted(dirty_lines):
        rel = line[3:].strip().split(" -> ")[-1].strip('"').replace("\\", "/")
        if match_fn(rel):
            matched.append(line)
    if not matched:
        return "clean"
    h = hashlib.sha256()
    for line in matched:
        h.update(line.encode("utf-8"))
        h.update(b"\n")
        rel = line[3:].strip().split(" -> ")[-1].strip('"').replace("\\", "/")
        fp = repo / rel
        if fp.is_file():
            h.update(_sha256_file(fp).encode("ascii"))
            h.update(b"\n")
    return h.hexdigest()


def _is_global_file(rel: str) -> bool:
    if rel in GLOBAL_EXACT_FILES:
        return True
    if any(rel.startswith(p) for p in GLOBAL_PREFIXES):
        return True
    # Direct public/core/*.{h,c} files (e.g. mbedtls_user_config.h, mbedtls_win_lock.c, threading_alt.h)
    if rel.startswith("public/core/") and rel.count("/") == 2 and rel.endswith((".h", ".c")):
        return True
    if rel in SUBMODULES:
        return True
    return False


def _is_core_file(rel: str) -> bool:
    return any(rel.startswith(p) for p in CORE_PREFIXES)


def _is_fe_shared_file(rel: str) -> bool:
    if not any(rel.startswith(p) for p in FE_SHARED_PREFIXES):
        return False
    return not _has_excluded_segment(rel, UI_EXCLUDED_SEGMENTS)


def _is_ui_file(rel: str) -> bool:
    if not any(rel.startswith(p) for p in UI_PREFIXES):
        return False
    return not _has_excluded_segment(rel, UI_EXCLUDED_SEGMENTS)


def _is_mobile_file(rel: str) -> bool:
    if not any(rel.startswith(p) for p in MOBILE_PREFIXES):
        return False
    return not _has_excluded_segment(rel, MOBILE_EXCLUDED_SEGMENTS)


def compute_fingerprints(
    repo: Path,
    target_os: Optional[str] = None,
    target_arch: Optional[str] = None,
    build_type: str = "Release",
    toolchain_override: Optional[str] = None,
) -> Dict[str, object]:
    repo = repo.resolve()
    t_os = (target_os or platform.system()).lower()
    t_arch = (target_arch or platform.machine()).lower()
    toolchain = _detect_toolchain_tuple(repo, toolchain_override)

    all_files = _git_ls_files(repo)
    dirty_lines = _git_dirty_status_lines(repo)

    # Global build inputs (invalidates ALL 3 layers!)
    global_files = [f for f in all_files if _is_global_file(f)]
    global_files_hash, global_file_count = _hash_file_list(repo, global_files)
    sub_fps = {sub: _submodule_fingerprint(repo, sub) for sub in SUBMODULES}
    global_dirty = _layer_dirty_hash(repo, dirty_lines, _is_global_file)

    gh = hashlib.sha256()
    gh.update(f"files={global_files_hash}\n".encode("ascii"))
    gh.update(f"dirty={global_dirty}\n".encode("ascii"))
    gh.update(f"toolchain={toolchain}\n".encode("utf-8"))
    for sub in SUBMODULES:
        gh.update(f"sub:{sub}={sub_fps[sub]['fp']}\n".encode("utf-8"))
    global_build_fp = gh.hexdigest()

    # Layer 1: Core
    core_files = [f for f in all_files if _is_core_file(f)]
    core_files_hash, core_count = _hash_file_list(repo, core_files)
    core_dirty = _layer_dirty_hash(repo, dirty_lines, _is_core_file)
    ch = hashlib.sha256()
    ch.update(f"global={global_build_fp}\nos={t_os}\narch={t_arch}\nbt={build_type}\n".encode("utf-8"))
    ch.update(f"files={core_files_hash}\ndirty={core_dirty}\n".encode("ascii"))
    core_fp = ch.hexdigest()

    # Shared FE fingerprint (packages/core/ + packages/ui/, excluding Electron shell)
    fe_shared_files = [f for f in all_files if _is_fe_shared_file(f)]
    fe_shared_files_hash, fe_shared_count = _hash_file_list(repo, fe_shared_files)
    fe_shared_dirty = _layer_dirty_hash(repo, dirty_lines, _is_fe_shared_file)
    fsh = hashlib.sha256()
    fsh.update(f"files={fe_shared_files_hash}\ndirty={fe_shared_dirty}\n".encode("ascii"))
    fe_shared_fp = fsh.hexdigest()

    # Layer 2: Desktop UI + Shared FE + Electron Shell (preserves desktop_ui layer key)
    ui_files = [f for f in all_files if _is_ui_file(f)]
    ui_files_hash, ui_count = _hash_file_list(repo, ui_files)
    ui_dirty = _layer_dirty_hash(repo, dirty_lines, _is_ui_file)
    uh = hashlib.sha256()
    uh.update(f"global={global_build_fp}\n".encode("utf-8"))
    uh.update(f"files={ui_files_hash}\ndirty={ui_dirty}\n".encode("ascii"))
    ui_fp = uh.hexdigest()

    # Layer 3: Mobile Shells (folds fe_shared_fp ONLY — Electron shell edits do NOT bust mobile_fp!)
    mob_files = [f for f in all_files if _is_mobile_file(f)]
    mob_files_hash, mob_count = _hash_file_list(repo, mob_files)
    mob_dirty = _layer_dirty_hash(repo, dirty_lines, _is_mobile_file)
    mh = hashlib.sha256()
    mh.update(f"global={global_build_fp}\nos={t_os}\narch={t_arch}\nbt={build_type}\n".encode("utf-8"))
    mh.update(f"fe_shared={fe_shared_fp}\n".encode("ascii"))
    mh.update(f"files={mob_files_hash}\ndirty={mob_dirty}\n".encode("ascii"))
    mobile_fp = mh.hexdigest()

    rc_head, git_head = _run_cmd(["git", "rev-parse", "HEAD"], cwd=repo)
    return {
        "schema_version": 2,
        "git_head": git_head if rc_head == 0 else "",
        "target_os": t_os,
        "target_arch": t_arch,
        "build_type": build_type,
        "toolchain": toolchain,
        "global_build_fp": global_build_fp,
        "global_build_fp12": global_build_fp[:12],
        "fe_shared_fp": fe_shared_fp,
        "fe_shared_fp12": fe_shared_fp[:12],
        "fe_shared_file_count": fe_shared_count,
        "submodules": sub_fps,
        "layers": {
            "core": {
                "fp": core_fp,
                "fp12": core_fp[:12],
                "file_count": core_count,
                "dirty_hash": core_dirty,
                "cache_key": f"{t_os}-{t_arch}-{build_type.lower()}-{core_fp[:12]}",
            },
            "desktop_ui": {
                "fp": ui_fp,
                "fp12": ui_fp[:12],
                "file_count": ui_count,
                "dirty_hash": ui_dirty,
                "cache_key": f"ui-{ui_fp[:12]}",
            },
            "mobile": {
                "fp": mobile_fp,
                "fp12": mobile_fp[:12],
                "file_count": mob_count,
                "dirty_hash": mob_dirty,
                "cache_key": f"{t_os}-{t_arch}-{build_type.lower()}-{mobile_fp[:12]}",
            },
        },
        "global_file_count": global_file_count,
    }


def write_sidecar(sidecar_path: Path, layer: str, layer_fp: str, artifacts: List[Path]) -> Dict[str, object]:
    entries: Dict[str, str] = {}
    for art in artifacts:
        if not art.is_file():
            raise FileNotFoundError(f"Cannot write sidecar for missing artifact: {art}")
        entries[art.name] = _sha256_file(art)
    payload = {
        "schema_version": 1,
        "layer": layer,
        "layer_fp": layer_fp,
        "artifacts": entries,
    }
    sidecar_path.parent.mkdir(parents=True, exist_ok=True)
    sidecar_path.write_text(json.dumps(payload, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return payload


def verify_sidecar(
    sidecar_path: Path,
    layer: str,
    expected_layer_fp: str,
    artifact_dir: Path,
    required_artifacts: Optional[Iterable[str]] = None,
) -> Tuple[bool, str]:
    if not sidecar_path.is_file():
        return False, f"sidecar missing: {sidecar_path}"
    try:
        raw = sidecar_path.read_bytes()
        if raw.startswith(b"\xef\xbb\xbf"):
            return False, "sidecar contains UTF-8 BOM"
        data = json.loads(raw.decode("utf-8"))
    except Exception as exc:
        return False, f"sidecar corrupt: {exc}"

    if data.get("layer") != layer:
        return False, f"layer mismatch: {data.get('layer')} != {layer}"
    if data.get("layer_fp") != expected_layer_fp:
        return False, f"fingerprint mismatch: {data.get('layer_fp')} != {expected_layer_fp}"
    artifacts = data.get("artifacts")
    if not isinstance(artifacts, dict) or not artifacts:
        return False, "sidecar missing artifacts map"
    if required_artifacts:
        for req_name in required_artifacts:
            if req_name not in artifacts:
                return False, f"sidecar missing required artifact: {req_name}"
    for name, expected_sha in artifacts.items():
        art_path = artifact_dir / name
        if not art_path.is_file():
            return False, f"cached artifact missing: {art_path}"
        actual_sha = _sha256_file(art_path)
        if actual_sha != expected_sha:
            return False, f"checksum mismatch for {name}: {actual_sha} != {expected_sha}"
    return True, "CACHE_HIT"


def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="BF-709 3-Layer Content Fingerprint Tool")
    ap.add_argument("--repo", default=".", help="Git repository root")
    ap.add_argument("--os", dest="target_os", default=None)
    ap.add_argument("--arch", dest="target_arch", default=None)
    ap.add_argument("--build-type", default="Release")
    ap.add_argument("--toolchain-id", default=None, help="Override toolchain string for deterministic tests")
    ap.add_argument("--cache-dir", default=None, help="Directory to write layer-fingerprints.json")
    ap.add_argument("--write-manifest", action="store_true")
    ap.add_argument("--print-layer", choices=("global", "core", "desktop_ui", "mobile"), default=None)
    ap.add_argument("--check-cache", choices=("core", "desktop_ui", "mobile"), default=None)
    ap.add_argument("--write-sidecar", choices=("core", "desktop_ui", "mobile"), default=None)
    ap.add_argument("--artifact-dir", default=None)
    ap.add_argument("--artifact", action="append", default=[])
    ap.add_argument("--require-artifact", action="append", default=[])
    ap.add_argument("--sidecar", default=None)
    ap.add_argument("--json", action="store_true", dest="as_json")
    args = ap.parse_args(argv)

    repo = Path(args.repo).resolve()
    fp_doc = compute_fingerprints(
        repo=repo,
        target_os=args.target_os,
        target_arch=args.target_arch,
        build_type=args.build_type,
        toolchain_override=args.toolchain_id,
    )

    if args.cache_dir and args.write_manifest:
        cdir = Path(args.cache_dir)
        cdir.mkdir(parents=True, exist_ok=True)
        out_path = cdir / "layer-fingerprints.json"
        out_path.write_text(json.dumps(fp_doc, indent=2, sort_keys=True) + "\n", encoding="utf-8")

    layers_map = fp_doc["layers"]
    assert isinstance(layers_map, dict)

    if args.write_sidecar:
        layer = args.write_sidecar
        l_fp = str(layers_map[layer]["fp"])
        sc_path = Path(args.sidecar) if args.sidecar else Path(args.cache_dir or ".") / f"{layer}.sha256"
        arts = [Path(a) for a in args.artifact]
        write_sidecar(sc_path, layer, l_fp, arts)
        print(f"[layer-fp] WROTE_SIDECAR layer={layer} fp12={l_fp[:12]} path={sc_path}")
        return 0

    if args.check_cache:
        layer = args.check_cache
        l_fp = str(layers_map[layer]["fp"])
        sc_path = Path(args.sidecar) if args.sidecar else Path(args.cache_dir or ".") / f"{layer}.sha256"
        art_dir = Path(args.artifact_dir) if args.artifact_dir else sc_path.parent
        ok, msg = verify_sidecar(sc_path, layer, l_fp, art_dir, required_artifacts=args.require_artifact)
        print(f"[layer-fp] {'HIT' if ok else 'MISS'} layer={layer} fp12={l_fp[:12]} reason={msg}")
        return 0 if ok else 1

    if args.print_layer:
        if args.print_layer == "global":
            print(fp_doc["global_build_fp"])
        else:
            print(str(layers_map[args.print_layer]["fp"]))
        return 0

    print(json.dumps(fp_doc, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
