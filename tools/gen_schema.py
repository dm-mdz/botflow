#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
BotFlow Phase 3 deterministic schema code generator.

Sources (Single Source of Truth):
  - schema/vendors.json
  - schema/wire_proto.json
  - schema/rpc_api.json
  - schema/proxy_templates.json

Outputs:
  C11 (--c-only):
    - src/api/local_rpc/bf_rpc_gen.h
    - src/api/agent_acp/bf_vendor_caps_gen.h
    - src/svc/usage/bf_catalog_gen.h
    - src/svc/sync/bf_wire_gen.h
    - src/api/proxy/bf_proxy_templates_gen.h
  TypeScript:
    - packages/core/protocol/vendors.gen.ts
    - packages/core/protocol/wire.gen.ts
    - packages/core/protocol/rpc.gen.ts
    - packages/core/protocol/proxy_templates.gen.ts
  Dart (Boss Option A standalone golden contract package):
    - test/contracts/dart_presence_golden/lib/shared/proto/gen/vendors.gen.dart
    - test/contracts/dart_presence_golden/lib/shared/proto/gen/wire.gen.dart
    - test/contracts/dart_presence_golden/lib/shared/proto/gen/rpc.gen.dart

Usage:
  python3 tools/gen_schema.py                    # generate all files
  python3 tools/gen_schema.py --check            # verify zero drift (exit 0 or 1)
  python3 tools/gen_schema.py --c-only           # generate only the 5 C11 headers
  python3 tools/gen_schema.py --c-only --check   # verify only the 5 C11 headers
"""

from __future__ import annotations

import argparse
import hashlib
import json
import sys
from pathlib import Path
from typing import Any


ROOT = Path(__file__).resolve().parent.parent
SCHEMA_DIR = ROOT / "schema"

# AUD-15: tool.cu.lease.release(5665) is strictly forbidden on portable/mobile clients.
PORTABLE_FORBIDDEN_RPC_IDS = frozenset({5665})


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def load_schema(filename: str) -> tuple[dict[str, Any], str]:
    path = SCHEMA_DIR / filename
    raw = path.read_bytes()
    digest = sha256_bytes(raw)
    obj = json.loads(raw.decode("utf-8"))
    return obj, digest


def c_str(val: str) -> str:
    escaped = (
        val.replace("\\", "\\\\")
        .replace('"', '\\"')
        .replace("\n", "\\n")
        .replace("\r", "\\r")
        .replace("\t", "\\t")
    )
    return f'"{escaped}"'


def dart_str(val: str) -> str:
    escaped = (
        val.replace("\\", "\\\\")
        .replace("'", "\\'")
        .replace("$", "\\$")
        .replace("\n", "\\n")
        .replace("\r", "\\r")
        .replace("\t", "\\t")
    )
    return f"'{escaped}'"


def ident_upper(name: str) -> str:
    out = []
    for ch in name:
        if ch.isalnum():
            out.append(ch.upper())
        else:
            out.append("_")
    return "".join(out)


def dart_camel(name: str) -> str:
    parts = [p for p in name.replace("-", "_").replace(".", "_").split("_") if p]
    if not parts:
        return "unknown"
    head = parts[0].lower()
    tail = [p[0].upper() + p[1:].lower() for p in parts[1:]]
    return head + "".join(tail)


def validate_schemas(
    vendors: dict[str, Any],
    wire: dict[str, Any],
    rpc: dict[str, Any],
    proxy_templates: dict[str, Any],
) -> None:
    seen_v_ids: set[str] = set()
    seen_v_enums: set[int] = set()
    forbidden_vendors = frozenset({"mistral", "vibe", "goose"})
    for v in vendors["vendors"]:
        vid = v["id"]
        eid = int(v["enum_id"])
        assert vid not in forbidden_vendors, f"forbidden vendor id (S1226-055137): {vid}"
        assert vid not in seen_v_ids, f"duplicate vendor id: {vid}"
        assert eid not in seen_v_enums, f"duplicate vendor enum_id: {eid}"
        seen_v_ids.add(vid)
        seen_v_enums.add(eid)
        if vid == "qwen":
            assert "--safe-mode" not in v["args"], (
                "qwen args must NOT contain --safe-mode (drops mcpServers)"
            )
        assert v["perm_modes"], f"vendor {vid} missing perm_modes"
        assert v["models"], f"vendor {vid} missing models"
        assert len(v["probe_bins"]) <= 8, f"vendor {vid} probe_bins exceeds 8"
        assert len(v["args"]) <= 4, f"vendor {vid} args exceeds 4"
        h = v.get("harness")
        assert isinstance(h, dict), f"vendor {vid} missing harness capability block"
        assert h["protocol"] in ("acp_stdio", "codex_app_server"), (
            f"vendor {vid} invalid harness.protocol: {h['protocol']}"
        )
        assert h["proc_model"] in ("shared_mux", "per_session"), (
            f"vendor {vid} invalid harness.proc_model: {h['proc_model']}"
        )
        assert h["steer_mode"] in ("none", "concurrent_prompt", "rpc"), (
            f"vendor {vid} invalid harness.steer_mode: {h['steer_mode']}"
        )
        assert int(h["max_sessions_per_proc"]) >= 1, (
            f"vendor {vid} max_sessions_per_proc must be >= 1"
        )
        assert int(h["scale_up_threshold"]) >= 1, (
            f"vendor {vid} scale_up_threshold must be >= 1"
        )
        cp = h.get("context_policy")
        assert isinstance(cp, dict), f"vendor {vid} missing harness.context_policy"
        assert 1 <= int(cp["presync_pct"]) <= 100
        assert 1 <= int(cp["handoff_consecutive_pct"]) <= 100
        assert int(cp["handoff_consecutive_turns"]) >= 1
        assert int(cp["max_native_compactions_before_shift"]) >= 1

    assert int(wire["current_proto_ver"]) == 3, "wire_proto current_proto_ver must be 3"
    assert len(wire["channels"]) == 4, "wire_proto must define 4 isolated channels"

    seen_rpc_ids: set[int] = set()
    seen_rpc_names: set[str] = set()
    valid_roles = set(rpc["roles"].keys())
    valid_flags = set(rpc["iface_flags"].keys())
    for item in rpc["rpcs"]:
        rid = int(item["id"])
        mod_id = int(item["module_id"])
        sub_op = int(item["sub_op"])
        expected = (mod_id << 8) | sub_op
        assert rid == expected, (
            f"RPC {item['name']}: id={rid} != ({mod_id}<<8)|{sub_op}={expected}"
        )
        assert rid != 6402, "deprecated RPC 6402 (dev.route.resolve) must not exist"
        assert rid not in seen_rpc_ids, f"duplicate RPC id: {rid}"
        assert item["name"] not in seen_rpc_names, f"duplicate RPC name: {item['name']}"
        seen_rpc_ids.add(rid)
        seen_rpc_names.add(item["name"])
        for role in item["roles"]:
            assert role in valid_roles, f"RPC {item['name']}: invalid role {role}"
        for flag in item["flags"]:
            assert flag in valid_flags, f"RPC {item['name']}: invalid flag {flag}"
        if rid == 5665:
            assert "DM_ROLE_MOBILE" not in item["roles"], (
                "AUD-15 violation: 5665 must not allow DM_ROLE_MOBILE"
            )

    seen_err_codes: set[int] = set()
    seen_err_names: set[str] = set()
    for err in rpc["errors"]:
        code = int(err["code"])
        name = err["name"]
        ec = int(err["cli_exit_code"])
        assert code < 0, f"error code must be negative: {name}={code}"
        assert code not in seen_err_codes, f"duplicate error code: {code}"
        assert name not in seen_err_names, f"duplicate error name: {name}"
        assert 0 <= ec <= 9, f"cli_exit_code out of 0..9: {name}={ec}"
        seen_err_codes.add(code)
        seen_err_names.add(name)
    assert len(rpc["errors"]) == 84, f"expected 84 BF_* errors, got {len(rpc['errors'])}"

    # BF-794: Validate schema/proxy_templates.json (8 families / 14 protocol-pure variants).
    tpl_list = proxy_templates.get("templates")
    assert isinstance(tpl_list, list) and len(tpl_list) == 14, (
        f"proxy_templates.json must define exact 14 variants, got {len(tpl_list or [])}"
    )
    seen_tpl_ids: set[str] = set()
    seen_groups: set[str] = set()
    valid_protocols = {"openai_compat": "@ai-sdk/openai-compatible", "anthropic_compat": "@ai-sdk/anthropic"}
    for t in tpl_list:
        tid = t["id"]
        grp = t["group"]
        proto = t["protocol"]
        assert tid not in seen_tpl_ids, f"duplicate proxy template id: {tid}"
        seen_tpl_ids.add(tid)
        seen_groups.add(grp)
        assert proto in valid_protocols, f"proxy template {tid} invalid protocol: {proto}"
        assert t["opencode_npm"] == valid_protocols[proto], (
            f"proxy template {tid} opencode_npm {t['opencode_npm']} mismatches protocol {proto}"
        )
        assert t["auth_mode"] in ("bearer", "x_api_key"), (
            f"proxy template {tid} invalid auth_mode: {t['auth_mode']}"
        )
        assert t["probe_path"].startswith("/"), f"proxy template {tid} probe_path must start with /"
        alt_urls = t.get("alt_base_urls", [])
        assert len(alt_urls) <= 4, f"proxy template {tid} alt_base_urls exceeds 4"
        all_urls = ([t["base_url"]] if t["base_url"] else []) + list(alt_urls)
        for u in all_urls:
            assert u.startswith("https://") or u.startswith("http://"), (
                f"proxy template {tid} invalid URL: {u}"
            )
            if proto == "anthropic_compat":
                assert "/compatible-mode/" not in u and "/paas/v4" not in u and not u.endswith("/v1") and not u.endswith("/v3"), (
                    f"proxy template {tid} cross-protocol URL in anthropic_compat: {u}"
                )
            else:
                assert "/anthropic" not in u, (
                    f"proxy template {tid} cross-protocol URL in openai_compat: {u}"
                )
        extra_hdrs = t.get("extra_headers", {})
        assert isinstance(extra_hdrs, dict) and len(extra_hdrs) <= 4
        smodels = t.get("suggested_models", [])
        assert isinstance(smodels, list) and len(smodels) <= 4
        if not t.get("requires_explicit_models", False):
            assert len(smodels) >= 1, f"proxy template {tid} missing suggested_models"
        if not t.get("requires_explicit_url", False):
            assert bool(t["base_url"]), f"proxy template {tid} missing non-empty base_url"
        else:
            assert t["base_url"] == "", f"proxy template {tid} requires_explicit_url expects empty base_url"
        for sm in smodels:
            assert int(sm["context_window"]) > 0, f"proxy template {tid} model {sm['id']} context_window <= 0"
            assert int(sm["max_output_tokens"]) > 0, f"proxy template {tid} model {sm['id']} max_output_tokens <= 0"
    assert len(seen_groups) == 8, f"proxy_templates.json must define exact 8 families, got {len(seen_groups)}"


def gen_c_rpc_header(rpc: dict[str, Any], digest: str) -> str:
    lines: list[str] = [
        f"/* GENERATED FROM schema/rpc_api.json sha256:{digest} DO NOT EDIT */",
        "/**",
        " ******************************************************************************",
        " * @file    bf_rpc_gen.h",
        " * @brief   Auto-generated BotFlow RPC LinkIDs, roles, topics, BF_* error codes,",
        " *          and standard 0..9 CLI exit-code mapping.",
        " ******************************************************************************",
        " */",
        "#ifndef BF_RPC_GEN_H",
        "#define BF_RPC_GEN_H",
        "",
        "#include <dm/errno.h>",
        "#include <dm/type.h>",
        "",
        "#ifdef __cplusplus",
        'extern "C"',
        "{",
        "#endif",
        "",
        f"#define BF_RPC_SCHEMA_VERSION {int(rpc['schema_version'])}u",
        f"#define BF_RPC_COUNT {len(rpc['rpcs'])}u",
        f"#define BF_ERRNO_COUNT {len(rpc['errors'])}u",
        "",
        "/* Module IDs */",
    ]
    for mod in rpc["modules"]:
        lines.append(f"#define BF_MOD_ID_{ident_upper(mod['name'])} {int(mod['id'])}u")

    lines.append("")
    lines.append("/* Role bitmasks */")
    for k, v in rpc["roles"].items():
        lines.append(f"#define {k} {int(v)}u")

    lines.append("")
    lines.append("/* Interface flags */")
    for k, v in rpc["iface_flags"].items():
        lines.append(f"#define {k} {int(v)}u")

    lines.append("")
    lines.append("/* M2 Push Topics */")
    lines.append("typedef enum bf_topic_id")
    lines.append("{")
    for idx, t in enumerate(rpc["topics"]):
        comma = "," if idx + 1 < len(rpc["topics"]) else ""
        lines.append(f"  BF_{t['const_name']} = {int(t['id'])}u{comma}")
    lines.append("} bf_topic_id_et;")

    lines.append("")
    lines.append("/* Standard CLI exit codes (0..9) */")
    for ec in rpc["cli_exit_codes"]:
        lines.append(f"#define {ec['const_name']} {int(ec['code'])}")

    lines.append("")
    lines.append("/* RPC LinkIDs */")
    lines.append("typedef enum bf_rpc_id")
    lines.append("{")
    for idx, item in enumerate(rpc["rpcs"]):
        comma = "," if idx + 1 < len(rpc["rpcs"]) else ""
        lines.append(f"  BF_RPC_{ident_upper(item['name'])} = {int(item['id'])}u{comma}")
    lines.append("} bf_rpc_id_et;")

    lines.append("")
    lines.append(f"/* BotFlow module error codes ({len(rpc['errors'])} entries) */")
    for err in rpc["errors"]:
        lines.append(f"#define {err['name']} ({int(err['code'])})")

    lines.append("")
    lines.append("/* Check whether LinkID requires DM_FRAME_F_SENSITIVE (0x04) */")
    lines.append("static inline bool_t bf_rpc_is_sensitive(dm_in uint32 u32LinkID)")
    lines.append("{")
    lines.append("  switch (u32LinkID)")
    lines.append("  {")
    for item in rpc["rpcs"]:
        if "DM_IFACE_SENSITIVE" in item["flags"]:
            lines.append(f"  case BF_RPC_{ident_upper(item['name'])}:")
    lines.append("    return DM_TRUE;")
    lines.append("  default:")
    lines.append("    return DM_FALSE;")
    lines.append("  }")
    lines.append("}")

    lines.append("")
    lines.append("/* Lookup DM_* / BF_* error constant name (returns \"UNKNOWN\" if unmatched) */")
    lines.append("static inline const char *bf_errno_name(dm_in int iErr)")
    lines.append("{")
    lines.append("  switch (iErr)")
    lines.append("  {")
    lines.append("  case DM_OK:")
    lines.append('    return "DM_OK";')
    dm_errnos = [
        ("DM__FAILD", "DM_FAILD"),
        ("DM__INVALID", "DM_INVALID"),
        ("DM__ALLOC", "DM_ALLOC"),
        ("DM__NOT_FOUND", "DM_NOT_FOUND"),
        ("DM__EXISTS", "DM_EXISTS"),
        ("DM__BUSY", "DM_BUSY"),
        ("DM__IO", "DM_IO"),
        ("DM__TIMEOUT", "DM_TIMEOUT"),
        ("DM__PERM", "DM_PERM"),
        ("DM__RANGE", "DM_RANGE"),
        ("DM__OVERFLOW", "DM_OVERFLOW"),
        ("DM__LINK_ERR_ARG", "DM_LINK_ERR_ARG"),
        ("DM__LINK_ERR_STATE", "DM_LINK_ERR_STATE"),
        ("DM__LINK_ERR_NO_BEFORE", "DM_LINK_ERR_NO_BEFORE"),
        ("DM__LINK_ERR_NOT_FOUND", "DM_LINK_ERR_NOT_FOUND"),
        ("DM__LINK_ERR_REREGIST", "DM_LINK_ERR_REREGIST"),
        ("DM__LINK_ERR_WIRE", "DM_LINK_ERR_WIRE"),
        ("DM__UNSUPPORTED", "DM_UNSUPPORTED"),
        ("DM__LINK_ERR_PROTO_FULL", "DM_LINK_ERR_PROTO_FULL"),
        ("DM__LINK_ERR_PROTO_UNREG", "DM_LINK_ERR_PROTO_UNREG"),
        ("DM__LINK_ERR_TLS", "DM_LINK_ERR_TLS"),
        ("DM__MOD_ERR_LOAD", "DM_MOD_ERR_LOAD"),
        ("DM__MOD_ERR_ABI", "DM_MOD_ERR_ABI"),
        ("DM__MOD_ERR_INIT", "DM_MOD_ERR_INIT"),
        ("DM__MOD_ERR_BUSY", "DM_MOD_ERR_BUSY"),
        ("DM__MOD_ERR_NOT_FOUND", "DM_MOD_ERR_NOT_FOUND"),
        ("(DM_ERR_EXT_BASE - 0)", "DM_CRYPTO_AUTH"),
        ("(DM_ERR_EXT_BASE - 1)", "DM_CRYPTO_WEAK_KEY"),
        ("(DM_ERR_EXT_BASE - 16)", "DM_DB_CONSTRAINT"),
        ("(DM_ERR_EXT_BASE - 17)", "DM_DB_CORRUPT"),
        ("(DM_ERR_EXT_BASE - 32)", "DM_JSON_SYNTAX"),
        ("(DM_ERR_EXT_BASE - 48)", "DM_HTTP_BAD_REQ"),
    ]
    for c_expr, err_name in dm_errnos:
        lines.append(f"  case {c_expr}:")
        lines.append(f"    return {c_str(err_name)};")
    for err in rpc["errors"]:
        lines.append(f"  case {err['name']}:")
        lines.append(f"    return {c_str(err['name'])};")
    lines.append("  default:")
    lines.append('    return "UNKNOWN";')
    lines.append("  }")
    lines.append("}")

    lines.append("")
    lines.append("/* Map DM_* / BF_* backend error code to standard 0..9 CLI exit code */")
    lines.append("static inline int bf_cli_exit_code(dm_in int iErr)")
    lines.append("{")
    lines.append("  switch (iErr)")
    lines.append("  {")
    lines.append("  case DM_OK:")
    lines.append("    return BF_CLI_EXIT_OK;")
    lines.append("  case DM__INVALID:")
    lines.append("  case DM__RANGE:")
    lines.append("  case DM__OVERFLOW:")
    lines.append("  case (DM_ERR_EXT_BASE - 32): /* DM_JSON_SYNTAX */")
    lines.append("  case (DM_ERR_EXT_BASE - 48): /* DM_HTTP_BAD_REQ */")
    lines.append("    return BF_CLI_EXIT_BAD_ARG;")
    lines.append("  case DM__PERM:")
    lines.append("  case (DM_ERR_EXT_BASE - 0): /* DM_CRYPTO_AUTH */")
    lines.append("    return BF_CLI_EXIT_AUTH_DENIED;")
    lines.append("  case DM__NOT_FOUND:")
    lines.append("    return BF_CLI_EXIT_NOT_FOUND;")
    lines.append("  case DM__BUSY:")
    lines.append("  case DM__EXISTS:")
    lines.append("  case (DM_ERR_EXT_BASE - 16): /* DM_DB_CONSTRAINT */")
    lines.append("    return BF_CLI_EXIT_CONFLICT;")
    lines.append("  case DM__UNSUPPORTED:")
    lines.append("    return BF_CLI_EXIT_UNSATISFIED;")
    lines.append("  case DM__TIMEOUT:")
    lines.append("    return BF_CLI_EXIT_OFFLINE_TMO;")
    for err in rpc["errors"]:
        exit_const = rpc["cli_exit_codes"][int(err["cli_exit_code"])]["const_name"]
        lines.append(f"  case {err['name']}:")
        lines.append(f"    return {exit_const};")
    lines.append("  default:")
    lines.append("    return BF_CLI_EXIT_INTERNAL;")
    lines.append("  }")
    lines.append("}")

    lines.append("")
    lines.append("#ifdef __cplusplus")
    lines.append("}")
    lines.append("#endif")
    lines.append("")
    lines.append("#endif /* BF_RPC_GEN_H */")
    lines.append("")
    return "\n".join(lines)


def gen_c_catalog_header(vendors: dict[str, Any], digest: str) -> str:
    vlist = vendors["vendors"]
    all_models = [(v["id"], m) for v in vlist for m in v["models"]]
    all_perms = [(v["id"], pm) for v in vlist for pm in v["perm_modes"]]

    lines: list[str] = [
        f"/* GENERATED FROM schema/vendors.json sha256:{digest} DO NOT EDIT */",
        "/**",
        " ******************************************************************************",
        " * @file    bf_catalog_gen.h",
        " * @brief   Auto-generated read-only AI vendor catalog, probe bins/args,",
        " *          permission mode whitelist, capability flags, and model pricing.",
        " ******************************************************************************",
        " */",
        "#ifndef BF_CATALOG_GEN_H",
        "#define BF_CATALOG_GEN_H",
        "",
        "#include <dm/type.h>",
        "#include <string.h>",
        "",
        "#ifdef __cplusplus",
        'extern "C"',
        "{",
        "#endif",
        "",
        f"#define BF_VENDORS_SCHEMA_VERSION {int(vendors['schema_version'])}u",
        f"#define BF_VENDOR_COUNT {len(vlist)}u",
        "#define BF_VENDOR_PROBE_BINS_MAX 8u",
        "#define BF_VENDOR_ARGS_MAX 4u",
        "",
        "typedef enum bf_vendor_id",
        "{",
        "  BF_VENDOR_UNKNOWN = 0u,",
    ]
    for idx, v in enumerate(vlist):
        comma = "," if idx + 1 < len(vlist) else ""
        lines.append(f"  BF_VENDOR_{ident_upper(v['id'])} = {int(v['enum_id'])}u{comma}")
    lines.append("} bf_vendor_id_et;")

    lines.append("")
    lines.append("typedef struct bf_cat_perm_mode")
    lines.append("{")
    lines.append("  const char *pcVendorID;")
    lines.append("  const char *pcModeID;")
    lines.append("  const char *pcName;")
    lines.append("  bool_t bSkipPerms;")
    lines.append("} bf_cat_perm_mode_st;")

    lines.append("")
    lines.append("typedef struct bf_cat_model")
    lines.append("{")
    lines.append("  const char *pcVendorID;")
    lines.append("  const char *pcModelID;")
    lines.append("  const char *pcDisplayName;")
    lines.append("  uint32 u32ContextWindow;")
    lines.append("  uint32 u32MaxOutputTokens;")
    lines.append("  bool_t bSupportsVision;")
    lines.append("  bool_t bSupportsReasoning;")
    lines.append("  double dPriceInputPerM;")
    lines.append("  double dPriceOutputPerM;")
    lines.append("  double dPriceCacheReadPerM;")
    lines.append("  double dPriceCacheCreatePerM;")
    lines.append("} bf_cat_model_st;")

    lines.append("")
    lines.append("typedef struct bf_cat_vendor")
    lines.append("{")
    lines.append("  bf_vendor_id_et eID;")
    lines.append("  const char *pcID;")
    lines.append("  const char *pcLabel;")
    lines.append("  const char *pcExeName;")
    lines.append("  const char *apcProbeBins[BF_VENDOR_PROBE_BINS_MAX];")
    lines.append("  uint32 u32ProbeBinCount;")
    lines.append("  const char *apcArgs[BF_VENDOR_ARGS_MAX];")
    lines.append("  uint32 u32ArgCount;")
    lines.append("  const char *pcDefaultModel;")
    lines.append("  const char *pcDefaultTier;")
    lines.append("  const char *pcDefaultPermMode;")
    lines.append("  bool_t bCapExtraDirs;")
    lines.append("  bool_t bCapAudio;")
    lines.append("  bool_t bCapResume;")
    lines.append("  bool_t bSupportsFast;")
    lines.append("  bool_t bUsageIsCumulative;")
    lines.append("  bool_t bInputIncludesCache;")
    lines.append("  uint32 u32IdleCloseSec;")
    lines.append("} bf_cat_vendor_st;")

    lines.append("")
    lines.append("static const bf_cat_vendor_st g_astBfVendors[BF_VENDOR_COUNT] = {")
    for idx, v in enumerate(vlist):
        comma = "," if idx + 1 < len(vlist) else ""
        pb_list = [c_str(b) for b in v["probe_bins"]] + ["NULL"] * (8 - len(v["probe_bins"]))
        arg_list = [c_str(a) for a in v["args"]] + ["NULL"] * (4 - len(v["args"]))
        b_ed = "DM_TRUE" if v["cap_extra_dirs"] else "DM_FALSE"
        b_au = "DM_TRUE" if v["cap_audio"] else "DM_FALSE"
        b_re = "DM_TRUE" if v["cap_resume"] else "DM_FALSE"
        b_fa = "DM_TRUE" if v["supports_fast"] else "DM_FALSE"
        b_cu = "DM_TRUE" if v["usage_is_cumulative"] else "DM_FALSE"
        b_ic = "DM_TRUE" if v["input_includes_cache"] else "DM_FALSE"
        lines.append(
            f"  {{BF_VENDOR_{ident_upper(v['id'])}, {c_str(v['id'])}, {c_str(v['label'])}, "
            f"{c_str(v['exe_name'])}, {{{', '.join(pb_list)}}}, {len(v['probe_bins'])}u, "
            f"{{{', '.join(arg_list)}}}, {len(v['args'])}u, "
            f"{c_str(v['default_model'])}, {c_str(v['default_tier'])}, "
            f"{c_str(v['default_perm_mode'])}, {b_ed}, {b_au}, {b_re}, {b_fa}, {b_cu}, {b_ic}, "
            f"{int(v['idle_close_sec'])}u}}{comma}"
        )
    lines.append("};")

    lines.append("")
    lines.append(f"#define BF_CATALOG_PERM_MODE_COUNT {len(all_perms)}u")
    lines.append(
        "static const bf_cat_perm_mode_st g_astBfPermModes[BF_CATALOG_PERM_MODE_COUNT] = {"
    )
    for idx, (vid, pm) in enumerate(all_perms):
        comma = "," if idx + 1 < len(all_perms) else ""
        b_sp = "DM_TRUE" if pm["skip_perms"] else "DM_FALSE"
        lines.append(
            f"  {{{c_str(vid)}, {c_str(pm['id'])}, {c_str(pm['name'])}, {b_sp}}}{comma}"
        )
    lines.append("};")

    lines.append("")
    lines.append(f"#define BF_CATALOG_MODEL_COUNT {len(all_models)}u")
    lines.append("static const bf_cat_model_st g_astBfModels[BF_CATALOG_MODEL_COUNT] = {")
    for idx, (vid, m) in enumerate(all_models):
        comma = "," if idx + 1 < len(all_models) else ""
        b_vis = "DM_TRUE" if m["supports_vision"] else "DM_FALSE"
        b_rsn = "DM_TRUE" if m["supports_reasoning"] else "DM_FALSE"
        lines.append(
            f"  {{{c_str(vid)}, {c_str(m['id'])}, {c_str(m['display_name'])}, "
            f"{int(m['context_window'])}u, {int(m['max_output_tokens'])}u, "
            f"{b_vis}, {b_rsn}, "
            f"{float(m['price_input_per_m']):.6f}, {float(m['price_output_per_m']):.6f}, "
            f"{float(m['price_cache_read_per_m']):.6f}, {float(m['price_cache_create_per_m']):.6f}}}{comma}"
        )
    lines.append("};")

    lines.extend([
        "",
        "/* Inline readonly lookup helpers (also prevents -Wunused-const-variable) */",
        "static inline const bf_cat_vendor_st *bf_cat_vendor_by_id(dm_in const char *pcVendorID)",
        "{",
        "  uint32 u32I = 0u;",
        "  if (NULL == pcVendorID)",
        "  {",
        "    return NULL;",
        "  }",
        "  for (u32I = 0u; u32I < BF_VENDOR_COUNT; u32I++)",
        "  {",
        "    if (0 == strcmp(g_astBfVendors[u32I].pcID, pcVendorID))",
        "    {",
        "      return &g_astBfVendors[u32I];",
        "    }",
        "  }",
        "  return NULL;",
        "}",
        "",
        "static inline const bf_cat_perm_mode_st *bf_cat_perm_mode_find(",
        "    dm_in const char *pcVendorID, dm_in const char *pcModeID)",
        "{",
        "  uint32 u32I = 0u;",
        "  if ((NULL == pcVendorID) || (NULL == pcModeID))",
        "  {",
        "    return NULL;",
        "  }",
        "  for (u32I = 0u; u32I < BF_CATALOG_PERM_MODE_COUNT; u32I++)",
        "  {",
        "    if ((0 == strcmp(g_astBfPermModes[u32I].pcVendorID, pcVendorID)) &&",
        "        (0 == strcmp(g_astBfPermModes[u32I].pcModeID, pcModeID)))",
        "    {",
        "      return &g_astBfPermModes[u32I];",
        "    }",
        "  }",
        "  return NULL;",
        "}",
        "",
        "static inline const bf_cat_model_st *bf_cat_model_by_id(",
        "    dm_in const char *pcVendorID, dm_in const char *pcModelID)",
        "{",
        "  uint32 u32I = 0u;",
        "  if ((NULL == pcVendorID) || (NULL == pcModelID))",
        "  {",
        "    return NULL;",
        "  }",
        "  for (u32I = 0u; u32I < BF_CATALOG_MODEL_COUNT; u32I++)",
        "  {",
        "    if ((0 == strcmp(g_astBfModels[u32I].pcVendorID, pcVendorID)) &&",
        "        (0 == strcmp(g_astBfModels[u32I].pcModelID, pcModelID)))",
        "    {",
        "      return &g_astBfModels[u32I];",
        "    }",
        "  }",
        "  return NULL;",
        "}",
        "",
        "#ifdef __cplusplus",
        "}",
        "#endif",
        "",
        "#endif /* BF_CATALOG_GEN_H */",
        "",
    ])
    return "\n".join(lines)


def gen_c_vendor_caps_header(vendors: dict[str, Any], digest: str) -> str:
    vlist = vendors["vendors"]
    proc_enum = {
        "shared_mux": "BF_VENDOR_PROC_SHARED_MUX",
        "per_session": "BF_VENDOR_PROC_PER_SESSION",
    }
    steer_enum = {
        "none": "BF_VENDOR_STEER_NONE",
        "concurrent_prompt": "BF_VENDOR_STEER_CONCURRENT_PROMPT",
        "rpc": "BF_VENDOR_STEER_RPC",
    }
    lines: list[str] = [
        f"/* GENERATED FROM schema/vendors.json sha256:{digest} DO NOT EDIT */",
        "/**",
        " ******************************************************************************",
        " * @file    bf_vendor_caps_gen.h",
        " * @brief   Auto-generated declarative Harness capability matrix (BF-693/BF-687):",
        " *          process model, concurrency caps, context watermark policy, rules mount,",
        " *          and protocol routing metadata derived solely from schema/vendors.json.",
        " ******************************************************************************",
        " */",
        "#ifndef BF_VENDOR_CAPS_GEN_H",
        "#define BF_VENDOR_CAPS_GEN_H",
        "",
        "#include <dm/type.h>",
        "#include <string.h>",
        "",
        "#ifdef __cplusplus",
        'extern "C"',
        "{",
        "#endif",
        "",
        f"#define BF_VENDOR_HARNESS_COUNT {len(vlist)}u",
        "",
        "typedef enum bf_vendor_proc_model",
        "{",
        "  BF_VENDOR_PROC_SHARED_MUX = 1u,",
        "  BF_VENDOR_PROC_PER_SESSION = 2u",
        "} bf_vendor_proc_model_et;",
        "",
        "typedef enum bf_vendor_steer_kind",
        "{",
        "  BF_VENDOR_STEER_NONE = 0u,",
        "  BF_VENDOR_STEER_CONCURRENT_PROMPT = 1u,",
        "  BF_VENDOR_STEER_RPC = 2u",
        "} bf_vendor_steer_kind_et;",
        "",
        "typedef struct bf_vendor_context_policy",
        "{",
        "  bool_t bTrustNativeWindow;",
        "  uint64 u64DefaultFallbackWindow;",
        "  uint32 u32PresyncPct;",
        "  uint32 u32HandoffConsecutivePct;",
        "  uint32 u32HandoffConsecutiveTurns;",
        "  uint32 u32MaxNativeCompactionsBeforeShift;",
        "  bool_t bCompactionZeroTokensIsUnknown;",
        "} bf_vendor_context_policy_st;",
        "",
        "typedef struct bf_vendor_rules_mount_caps",
        "{",
        "  bool_t bEnabled;",
        "  uint32 u32MountOrder;",
        "  const char *pcEnvVar;",
        "  const char *pcSubDir;",
        "  const char *pcFileName;",
        "  bool_t bOptionalAppDataRules;",
        "} bf_vendor_rules_mount_caps_st;",
        "",
        "typedef struct bf_vendor_harness_caps",
        "{",
        "  const char *pcVendorID;",
        "  const char *pcProtocol;",
        "  bf_vendor_proc_model_et eProcModel;",
        "  uint32 u32MaxSessionsPerProc;",
        "  uint32 u32ScaleUpThreshold;",
        "  uint32 u32IdleReapSec;",
        "  bool_t bSupportsSessionLoad;",
        "  bool_t bSupportsSessionClose;",
        "  bool_t bSupportsSteer;",
        "  bf_vendor_steer_kind_et eSteerKind;",
        "  bool_t bSteerProbeMeta;",
        "  bool_t bSupportsNativeCompaction;",
        "  bool_t bHasNativeSysChannel;",
        "  bool_t bSupportsCompactProbe;",
        "  bool_t bUsesGlobalSharedPool;",
        "  bool_t bExcludeGeminiApiBin;",
        "  bool_t bSessionMetaClaudeDisallowed;",
        "  bool_t bSessionMetaSystemPrompt;",
        "  bf_vendor_context_policy_st stCtxPolicy;",
        "  const char *pcSessionProbeGlob;",
        "  const char *pcMcpInjectMode;",
        "  const char *pcPermSkipFlag;",
        "  const char *pcPermSkipMode;",
        "  const char *pcHardBoundaryNote;",
        "  bf_vendor_rules_mount_caps_st stRulesMount;",
        "} bf_vendor_harness_caps_st;",
        "",
        "static const bf_vendor_harness_caps_st g_astBfVendorHarnessCaps[BF_VENDOR_HARNESS_COUNT] = {",
    ]
    def b_lit(flag: bool) -> str:
        return "DM_TRUE" if flag else "DM_FALSE"

    for idx, v in enumerate(vlist):
        h = v["harness"]
        cp = h["context_policy"]
        rm = h["rules_mount"]
        comma = "," if idx + 1 < len(vlist) else ""
        lines.append(
            f"  {{{c_str(v['id'])}, {c_str(h['protocol'])}, {proc_enum[h['proc_model']]}, "
            f"{int(h['max_sessions_per_proc'])}u, {int(h['scale_up_threshold'])}u, "
            f"{int(h['idle_reap_sec'])}u, "
            f"{b_lit(h['supports_session_load'])}, {b_lit(h['supports_session_close'])}, "
            f"{b_lit(h['supports_steer'])}, {steer_enum[h['steer_mode']]}, "
            f"{b_lit(h['steer_probe_meta'])}, {b_lit(h['supports_native_compaction'])}, "
            f"{b_lit(h['has_native_sys_channel'])}, {b_lit(h['supports_compact_probe'])}, "
            f"{b_lit(h['uses_global_shared_pool'])}, {b_lit(h['exclude_gemini_api_bin'])}, "
            f"{b_lit(h['session_meta_claude_disallowed'])}, {b_lit(h['session_meta_system_prompt'])}, "
            f"{{{b_lit(cp['trust_native_window'])}, {int(cp['default_fallback_window'])}ULL, "
            f"{int(cp['presync_pct'])}u, {int(cp['handoff_consecutive_pct'])}u, "
            f"{int(cp['handoff_consecutive_turns'])}u, "
            f"{int(cp['max_native_compactions_before_shift'])}u, "
            f"{b_lit(cp['compaction_zero_tokens_is_unknown'])}}}, "
            f"{c_str(h['session_probe_glob'])}, {c_str(h['mcp_inject_mode'])}, "
            f"{c_str(h['perm_skip_flag'])}, {c_str(h['perm_skip_mode'])}, "
            f"{c_str(h['hard_boundary_note'])}, "
            f"{{{b_lit(rm['enabled'])}, {int(rm.get('mount_order', 99))}u, {c_str(rm['env_var'])}, "
            f"{c_str(rm['sub_dir'])}, {c_str(rm['file_name'])}, "
            f"{b_lit(rm['optional_appdata_rules'])}}}}}{comma}"
        )
    lines.extend([
        "};",
        "",
        "static inline const bf_vendor_harness_caps_st *",
        "bf_vendor_harness_caps_by_id(dm_in const char *pcVendorID)",
        "{",
        "  uint32 u32I = 0u;",
        "  if (NULL == pcVendorID)",
        "  {",
        "    return NULL;",
        "  }",
        "  for (u32I = 0u; u32I < BF_VENDOR_HARNESS_COUNT; u32I++)",
        "  {",
        "    if (0 == strcmp(g_astBfVendorHarnessCaps[u32I].pcVendorID, pcVendorID))",
        "    {",
        "      return &g_astBfVendorHarnessCaps[u32I];",
        "    }",
        "  }",
        "  return NULL;",
        "}",
        "",
        "static inline bool_t bf_vendor_harness_is_codex_proto(dm_in const char *pcVendorID)",
        "{",
        "  const bf_vendor_harness_caps_st *pstC = bf_vendor_harness_caps_by_id(pcVendorID);",
        "  return ((NULL != pstC) && (0 == strcmp(pstC->pcProtocol, \"codex_app_server\")))",
        "             ? DM_TRUE",
        "             : DM_FALSE;",
        "}",
        "",
        "static inline bool_t bf_vendor_harness_uses_global_pool(dm_in const char *pcVendorID)",
        "{",
        "  const bf_vendor_harness_caps_st *pstC = bf_vendor_harness_caps_by_id(pcVendorID);",
        "  return ((NULL != pstC) && (DM_TRUE == pstC->bUsesGlobalSharedPool)) ? DM_TRUE : DM_FALSE;",
        "}",
        "",
        "static inline bool_t bf_vendor_harness_supports_compact_probe(dm_in const char *pcVendorID)",
        "{",
        "  const bf_vendor_harness_caps_st *pstC = bf_vendor_harness_caps_by_id(pcVendorID);",
        "  return ((NULL != pstC) && (DM_TRUE == pstC->bSupportsCompactProbe)) ? DM_TRUE : DM_FALSE;",
        "}",
        "",
        "static inline bool_t bf_vendor_harness_has_native_sys_channel(dm_in const char *pcVendorID)",
        "{",
        "  const bf_vendor_harness_caps_st *pstC = bf_vendor_harness_caps_by_id(pcVendorID);",
        "  return ((NULL != pstC) && (DM_TRUE == pstC->bHasNativeSysChannel)) ? DM_TRUE : DM_FALSE;",
        "}",
        "",
        "static inline bool_t bf_vendor_harness_exclude_gemini_api(dm_in const char *pcVendorID)",
        "{",
        "  const bf_vendor_harness_caps_st *pstC = bf_vendor_harness_caps_by_id(pcVendorID);",
        "  return ((NULL != pstC) && (DM_TRUE == pstC->bExcludeGeminiApiBin)) ? DM_TRUE : DM_FALSE;",
        "}",
        "",
        "#ifdef __cplusplus",
        "}",
        "#endif",
        "",
        "#endif /* BF_VENDOR_CAPS_GEN_H */",
        "",
    ])
    return "\n".join(lines)


def gen_c_wire_header(wire: dict[str, Any], digest: str) -> str:
    lim = wire["frame_limits"]
    lines: list[str] = [
        f"/* GENERATED FROM schema/wire_proto.json sha256:{digest} DO NOT EDIT */",
        "/**",
        " ******************************************************************************",
        " * @file    bf_wire_gen.h",
        " * @brief   Auto-generated 4-channel wire protocol constants, frame limits,",
        " *          device_form_factor, role_tier, and cluster_role enumerations.",
        " ******************************************************************************",
        " */",
        "#ifndef BF_WIRE_GEN_H",
        "#define BF_WIRE_GEN_H",
        "",
        "#include <dm/type.h>",
        "",
        "#ifdef __cplusplus",
        'extern "C"',
        "{",
        "#endif",
        "",
        f"#define BF_WIRE_SCHEMA_VERSION {int(wire['schema_version'])}u",
        f"#define BF_WIRE_MIN_PROTO_VER {int(wire['min_proto_ver'])}u",
        f"#define BF_WIRE_CURRENT_PROTO_VER {int(wire['current_proto_ver'])}u",
        "",
        "/* Frame size & rate limits */",
        f"#define BF_WIRE_HEAD_BYTES {int(lim['head_bytes'])}u",
        f"#define BF_WIRE_RPC_MAX_BYTES {int(lim['rpc_max_bytes'])}u",
        f"#define BF_WIRE_SYNC_MAX_BYTES {int(lim['sync_max_bytes'])}u",
        f"#define BF_WIRE_BLOB_CHUNK_MIN_BYTES {int(lim['blob_chunk_min_bytes'])}u",
        f"#define BF_WIRE_BLOB_CHUNK_MAX_BYTES {int(lim['blob_chunk_max_bytes'])}u",
        f"#define BF_WIRE_BLOB_FILE_MAX_BYTES {int(lim['blob_file_max_bytes'])}u",
        f"#define BF_WIRE_METERED_RATE_BPS {int(lim['metered_rate_bps'])}u",
        "",
        "/* 4 isolated wire channels */",
    ]
    for ch in wire["channels"]:
        cn = ch["const_name"]
        lines.append(f"#define BF_CHAN_ID_{cn} {int(ch['id'])}u")
        lines.append(f"#define BF_CHAN_PORT_{cn} {int(ch['peer_port'])}u")
        lines.append(f"#define BF_CHAN_ALPN_{cn} {c_str(ch['alpn'])}")
        lines.append(f"#define BF_CHAN_MAX_FRAME_{cn} {int(ch['max_frame_bytes'])}u")
        if "media_port" in ch:
            lines.append(f"#define BF_CHAN_MEDIA_PORT {int(ch['media_port'])}u")
            lines.append(f"#define BF_CHAN_MEDIA_ALPN {c_str(ch['media_alpn'])}")

    lines.append("")
    lines.append("/* Device form factors */")
    lines.append("typedef enum bf_device_form_factor")
    lines.append("{")
    ffs = wire["enums"]["device_form_factor"]
    for idx, ff in enumerate(ffs):
        comma = "," if idx + 1 < len(ffs) else ""
        lines.append(f"  BF_FORM_{ident_upper(ff)} = {idx + 1}u{comma}")
    lines.append("} bf_device_form_factor_et;")

    lines.append("")
    lines.append("/* Role tiers */")
    lines.append("typedef enum bf_role_tier")
    lines.append("{")
    rt_items = list(wire["enums"]["role_tier"].items())
    for idx, (k, v) in enumerate(rt_items):
        comma = "," if idx + 1 < len(rt_items) else ""
        lines.append(f"  BF_ROLE_TIER_{k} = {int(v)}u{comma}")
    lines.append("} bf_role_tier_et;")

    lines.append("")
    lines.append("/* Cluster roles */")
    lines.append("typedef enum bf_wire_cluster_role")
    lines.append("{")
    crs = wire["enums"]["cluster_role"]
    for idx, cr in enumerate(crs):
        comma = "," if idx + 1 < len(crs) else ""
        lines.append(f"  BF_WIRE_CROLE_{cr} = {idx}u{comma}")
    lines.append("} bf_wire_cluster_role_et;")

    lines.append("")
    lines.append("/* M7 BLOB channel subtypes (0x10..0x15) */")
    lines.append("typedef enum bf_blob_subtype")
    lines.append("{")
    bs_items = list(wire["enums"]["blob_subtypes"].items())
    for idx, (k, v) in enumerate(bs_items):
        comma = "," if idx + 1 < len(bs_items) else ""
        lines.append(f"  BF_BLOB_SUB_{k} = 0x{int(v):02X}u{comma}")
    lines.append("} bf_blob_subtype_et;")

    pres_map: dict[str, int] = wire["enums"]["bot_presence_state"]
    busy_codes: list[int] = [int(x) for x in wire["enums"]["bot_presence_busy_codes"]]
    steady_codes: list[int] = [int(x) for x in wire["enums"]["bot_presence_steady_codes"]]
    pres_items = sorted(pres_map.items(), key=lambda kv: int(kv[1]))

    lines.append("")
    lines.append("/* Authoritative Bot Presence States (0..10) */")
    lines.append("typedef enum bf_wire_presence_state")
    lines.append("{")
    for idx, (k, v) in enumerate(pres_items):
        comma = "," if idx + 1 < len(pres_items) else ""
        lines.append(f"  BF_WIRE_PRES_{k} = {int(v)}u{comma}")
    lines.append("} bf_wire_presence_state_et;")

    lines.append("")
    lines.append("static inline bool_t bf_wire_presence_is_busy(dm_in uint32 u32State)")
    lines.append("{")
    lines.append("  switch (u32State)")
    lines.append("  {")
    for k, v in pres_items:
        if int(v) in busy_codes:
            lines.append(f"  case BF_WIRE_PRES_{k}:")
    lines.append("    return DM_TRUE;")
    lines.append("  default:")
    lines.append("    return DM_FALSE;")
    lines.append("  }")
    lines.append("}")

    lines.append("")
    lines.append("static inline bool_t bf_wire_presence_is_steady(dm_in uint32 u32State)")
    lines.append("{")
    lines.append("  switch (u32State)")
    lines.append("  {")
    for k, v in pres_items:
        if int(v) in steady_codes:
            lines.append(f"  case BF_WIRE_PRES_{k}:")
    lines.append("    return DM_TRUE;")
    lines.append("  default:")
    lines.append("    return DM_FALSE;")
    lines.append("  }")
    lines.append("}")

    lines.append("")
    lines.append("static inline const char *bf_wire_presence_state_name(dm_in uint32 u32State)")
    lines.append("{")
    lines.append("  switch (u32State)")
    lines.append("  {")
    for k, _v in pres_items:
        lines.append(f"  case BF_WIRE_PRES_{k}:")
        lines.append(f"    return {c_str(k)};")
    lines.append("  default:")
    lines.append('    return "IDLE";')
    lines.append("  }")
    lines.append("}")

    lines.append("")
    lines.append("#ifdef __cplusplus")
    lines.append("}")
    lines.append("#endif")
    lines.append("")
    lines.append("#endif /* BF_WIRE_GEN_H */")
    lines.append("")
    return "\n".join(lines)


def gen_ts_vendors(vendors: dict[str, Any], digest: str) -> str:
    ids = " | ".join(json.dumps(v["id"]) for v in vendors["vendors"])
    ts_vendors = [{k: val for k, val in v.items() if k != "harness"} for v in vendors["vendors"]]
    body = json.dumps(ts_vendors, ensure_ascii=False, indent=2)
    return (
        f"// GENERATED FROM schema/vendors.json sha256:{digest} DO NOT EDIT\n\n"
        f"export const VENDORS_SCHEMA_VERSION = {int(vendors['schema_version'])} as const;\n"
        f"export const VENDORS_VERSION = {json.dumps(vendors['version'])} as const;\n\n"
        f"export type VendorId = {ids};\n\n"
        "export interface VendorPermMode {\n"
        "  readonly id: string;\n"
        "  readonly name: string;\n"
        "  readonly description: string;\n"
        "  readonly skip_perms: boolean;\n"
        "}\n\n"
        "export interface VendorModelSpec {\n"
        "  readonly id: string;\n"
        "  readonly display_name: string;\n"
        "  readonly context_window: number;\n"
        "  readonly max_output_tokens: number;\n"
        "  readonly supports_vision: boolean;\n"
        "  readonly supports_reasoning: boolean;\n"
        "  readonly price_input_per_m: number;\n"
        "  readonly price_output_per_m: number;\n"
        "  readonly price_cache_read_per_m: number;\n"
        "  readonly price_cache_create_per_m: number;\n"
        "}\n\n"
        "export interface VendorSpec {\n"
        "  readonly id: VendorId;\n"
        "  readonly enum_id: number;\n"
        "  readonly label: string;\n"
        "  readonly short_label: string;\n"
        "  readonly exe_name: string;\n"
        "  readonly probe_bins: readonly string[];\n"
        "  readonly args: readonly string[];\n"
        "  readonly version_args: readonly string[];\n"
        "  readonly compat_range: string;\n"
        "  readonly reserved: boolean;\n"
        "  readonly cap_extra_dirs: boolean;\n"
        "  readonly cap_audio: boolean;\n"
        "  readonly cap_resume: boolean;\n"
        "  readonly supports_http_mcp: boolean;\n"
        "  readonly supports_mid_turn_inject: boolean;\n"
        "  readonly supports_fast: boolean;\n"
        "  readonly service_tiers: readonly string[];\n"
        "  readonly usage_is_cumulative: boolean;\n"
        "  readonly input_includes_cache: boolean;\n"
        "  readonly idle_close_sec: number;\n"
        "  readonly aliases: readonly string[];\n"
        "  readonly default_model: string;\n"
        "  readonly reasoning_tiers: readonly string[];\n"
        "  readonly default_tier: string;\n"
        "  readonly default_perm_mode: string;\n"
        "  readonly perm_modes: readonly VendorPermMode[];\n"
        "  readonly models: readonly VendorModelSpec[];\n"
        "}\n\n"
        f"export const VENDORS: readonly VendorSpec[] = {body} as const;\n"
    )


def gen_ts_wire(wire: dict[str, Any], digest: str) -> str:
    ffs = " | ".join(json.dumps(x) for x in wire["enums"]["device_form_factor"])
    crs = " | ".join(json.dumps(x) for x in wire["enums"]["cluster_role"])
    flags_json = json.dumps(wire["frame_flags"], ensure_ascii=False, indent=2)
    limits_json = json.dumps(wire["frame_limits"], ensure_ascii=False, indent=2)
    role_tier_json = json.dumps(wire["enums"]["role_tier"], ensure_ascii=False, indent=2)
    blob_sub_json = json.dumps(wire["enums"]["blob_subtypes"], ensure_ascii=False, indent=2)
    pres_map: dict[str, int] = wire["enums"]["bot_presence_state"]
    busy_codes: list[int] = [int(x) for x in wire["enums"]["bot_presence_busy_codes"]]
    steady_codes: list[int] = [int(x) for x in wire["enums"]["bot_presence_steady_codes"]]
    pres_json = json.dumps(pres_map, ensure_ascii=False, indent=2)
    busy_names = [k for k, v in sorted(pres_map.items(), key=lambda kv: int(kv[1])) if int(v) in busy_codes]
    channels_json = json.dumps(wire["channels"], ensure_ascii=False, indent=2)
    topics_json = json.dumps(wire["topics"], ensure_ascii=False, indent=2)
    return (
        f"// GENERATED FROM schema/wire_proto.json sha256:{digest} DO NOT EDIT\n\n"
        f"export const WIRE_SCHEMA_VERSION = {int(wire['schema_version'])} as const;\n"
        f"export const WIRE_MIN_PROTO_VER = {int(wire['min_proto_ver'])} as const;\n"
        f"export const WIRE_CURRENT_PROTO_VER = {int(wire['current_proto_ver'])} as const;\n\n"
        f"export type DeviceFormFactor = {ffs};\n"
        f"export type ClusterRole = {crs};\n\n"
        f"export const FRAME_FLAGS = {flags_json} as const;\n\n"
        f"export const FRAME_LIMITS = {limits_json} as const;\n\n"
        f"export const ROLE_TIER = {role_tier_json} as const;\n"
        "export type RoleTier = (typeof ROLE_TIER)[keyof typeof ROLE_TIER];\n\n"
        f"export const BLOB_SUBTYPES = {blob_sub_json} as const;\n\n"
        f"export const BOT_PRESENCE_STATE = {pres_json} as const;\n"
        "export type BotPresenceStateName = keyof typeof BOT_PRESENCE_STATE;\n"
        "export type BotPresenceStateCode = (typeof BOT_PRESENCE_STATE)[BotPresenceStateName];\n\n"
        f"export const BOT_PRESENCE_BUSY_CODES: ReadonlySet<number> = new Set({json.dumps(busy_codes)});\n"
        f"export const BOT_PRESENCE_STEADY_CODES: ReadonlySet<number> = new Set({json.dumps(steady_codes)});\n"
        f"export const BOT_PRESENCE_BUSY_NAMES: ReadonlySet<string> = new Set({json.dumps(busy_names)});\n\n"
        "export function isBotPresenceBusy(state: number | string | null | undefined): boolean {\n"
        "  if (typeof state === 'number') {\n"
        "    return BOT_PRESENCE_BUSY_CODES.has(state);\n"
        "  }\n"
        "  if (typeof state === 'string') {\n"
        "    return BOT_PRESENCE_BUSY_NAMES.has(state.trim().toUpperCase());\n"
        "  }\n"
        "  return false;\n"
        "}\n\n"
        f"export const WIRE_CHANNELS = {channels_json} as const;\n\n"
        f"export const PUSH_TOPICS = {topics_json} as const;\n"
    )


def gen_ts_rpc(rpc: dict[str, Any], digest: str) -> str:
    link_map = {item["name"]: int(item["id"]) for item in rpc["rpcs"]}
    sens_list = [int(item["id"]) for item in rpc["rpcs"] if "DM_IFACE_SENSITIVE" in item["flags"]]
    err_map = {err["name"]: int(err["code"]) for err in rpc["errors"]}
    exit_map = {ec["const_name"]: int(ec["code"]) for ec in rpc["cli_exit_codes"]}
    topic_map = {t["const_name"]: int(t["id"]) for t in rpc["topics"]}
    return (
        f"// GENERATED FROM schema/rpc_api.json sha256:{digest} DO NOT EDIT\n\n"
        f"export const RPC_SCHEMA_VERSION = {int(rpc['schema_version'])} as const;\n"
        f"export const RPC_API_VERSION = {json.dumps(rpc['version'])} as const;\n\n"
        f"export const DM_ROLES = {json.dumps(rpc['roles'], indent=2)} as const;\n\n"
        f"export const DM_IFACE_FLAGS = {json.dumps(rpc['iface_flags'], indent=2)} as const;\n\n"
        f"export const TOPICS = {json.dumps(topic_map, indent=2)} as const;\n\n"
        f"export const RPC_LINK_IDS = {json.dumps(link_map, indent=2)} as const;\n"
        "export type RpcMethodName = keyof typeof RPC_LINK_IDS;\n\n"
        f"export const SENSITIVE_LINK_IDS: ReadonlySet<number> = new Set({json.dumps(sens_list)});\n\n"
        f"export const BF_ERRORS = {json.dumps(err_map, indent=2)} as const;\n"
        "export type BfErrorName = keyof typeof BF_ERRORS;\n\n"
        f"export const CLI_EXIT_CODES = {json.dumps(exit_map, indent=2)} as const;\n"
    )


def _dart_str_list(items: list[str]) -> str:
    if not items:
        return "<String>[]"
    return "<String>[" + ", ".join(dart_str(x) for x in items) + "]"


def gen_dart_vendors(vendors: dict[str, Any], digest: str) -> str:
    lines: list[str] = [
        f"// GENERATED FROM schema/vendors.json sha256:{digest} DO NOT EDIT",
        "",
        f"const int vendorsSchemaVersion = {int(vendors['schema_version'])};",
        f"const String vendorsVersion = {dart_str(vendors['version'])};",
        "",
        "class VendorPermMode {",
        "  const VendorPermMode({",
        "    required this.id,",
        "    required this.name,",
        "    required this.description,",
        "    required this.skipPerms,",
        "  });",
        "",
        "  final String id;",
        "  final String name;",
        "  final String description;",
        "  final bool skipPerms;",
        "}",
        "",
        "class VendorModelSpec {",
        "  const VendorModelSpec({",
        "    required this.id,",
        "    required this.displayName,",
        "    required this.contextWindow,",
        "    required this.maxOutputTokens,",
        "    required this.supportsVision,",
        "    required this.supportsReasoning,",
        "    required this.priceInputPerM,",
        "    required this.priceOutputPerM,",
        "    required this.priceCacheReadPerM,",
        "    required this.priceCacheCreatePerM,",
        "  });",
        "",
        "  final String id;",
        "  final String displayName;",
        "  final int contextWindow;",
        "  final int maxOutputTokens;",
        "  final bool supportsVision;",
        "  final bool supportsReasoning;",
        "  final double priceInputPerM;",
        "  final double priceOutputPerM;",
        "  final double priceCacheReadPerM;",
        "  final double priceCacheCreatePerM;",
        "}",
        "",
        "class VendorSpec {",
        "  const VendorSpec({",
        "    required this.id,",
        "    required this.enumId,",
        "    required this.label,",
        "    required this.shortLabel,",
        "    required this.exeName,",
        "    required this.capExtraDirs,",
        "    required this.capAudio,",
        "    required this.capResume,",
        "    required this.supportsFast,",
        "    required this.serviceTiers,",
        "    required this.usageIsCumulative,",
        "    required this.inputIncludesCache,",
        "    required this.defaultModel,",
        "    required this.reasoningTiers,",
        "    required this.defaultTier,",
        "    required this.defaultPermMode,",
        "    required this.permModes,",
        "    required this.models,",
        "  });",
        "",
        "  final String id;",
        "  final int enumId;",
        "  final String label;",
        "  final String shortLabel;",
        "  final String exeName;",
        "  final bool capExtraDirs;",
        "  final bool capAudio;",
        "  final bool capResume;",
        "  final bool supportsFast;",
        "  final List<String> serviceTiers;",
        "  final bool usageIsCumulative;",
        "  final bool inputIncludesCache;",
        "  final String defaultModel;",
        "  final List<String> reasoningTiers;",
        "  final String defaultTier;",
        "  final String defaultPermMode;",
        "  final List<VendorPermMode> permModes;",
        "  final List<VendorModelSpec> models;",
        "}",
        "",
        "const List<VendorSpec> bfVendors = <VendorSpec>[",
    ]
    for v in vendors["vendors"]:
        lines.append("  VendorSpec(")
        lines.append(f"    id: {dart_str(v['id'])},")
        lines.append(f"    enumId: {int(v['enum_id'])},")
        lines.append(f"    label: {dart_str(v['label'])},")
        lines.append(f"    shortLabel: {dart_str(v['short_label'])},")
        lines.append(f"    exeName: {dart_str(v['exe_name'])},")
        lines.append(f"    capExtraDirs: {'true' if v['cap_extra_dirs'] else 'false'},")
        lines.append(f"    capAudio: {'true' if v['cap_audio'] else 'false'},")
        lines.append(f"    capResume: {'true' if v['cap_resume'] else 'false'},")
        lines.append(f"    supportsFast: {'true' if v['supports_fast'] else 'false'},")
        lines.append(f"    serviceTiers: {_dart_str_list(v['service_tiers'])},")
        lines.append(
            f"    usageIsCumulative: {'true' if v['usage_is_cumulative'] else 'false'},"
        )
        lines.append(
            f"    inputIncludesCache: {'true' if v['input_includes_cache'] else 'false'},"
        )
        lines.append(f"    defaultModel: {dart_str(v['default_model'])},")
        lines.append(f"    reasoningTiers: {_dart_str_list(v['reasoning_tiers'])},")
        lines.append(f"    defaultTier: {dart_str(v['default_tier'])},")
        lines.append(f"    defaultPermMode: {dart_str(v['default_perm_mode'])},")
        lines.append("    permModes: <VendorPermMode>[")
        for pm in v["perm_modes"]:
            lines.append("      VendorPermMode(")
            lines.append(f"        id: {dart_str(pm['id'])},")
            lines.append(f"        name: {dart_str(pm['name'])},")
            desc_line = f"        description: {dart_str(pm['description'])},"
            if len(desc_line) > 80:
                lines.append("        description:")
                lines.append(f"            {dart_str(pm['description'])},")
            else:
                lines.append(desc_line)
            lines.append(f"        skipPerms: {'true' if pm['skip_perms'] else 'false'},")
            lines.append("      ),")
        lines.append("    ],")
        lines.append("    models: <VendorModelSpec>[")
        for m in v["models"]:
            lines.append("      VendorModelSpec(")
            lines.append(f"        id: {dart_str(m['id'])},")
            lines.append(f"        displayName: {dart_str(m['display_name'])},")
            lines.append(f"        contextWindow: {int(m['context_window'])},")
            lines.append(f"        maxOutputTokens: {int(m['max_output_tokens'])},")
            lines.append(
                f"        supportsVision: {'true' if m['supports_vision'] else 'false'},"
            )
            lines.append(
                f"        supportsReasoning: {'true' if m['supports_reasoning'] else 'false'},"
            )
            lines.append(f"        priceInputPerM: {float(m['price_input_per_m'])},")
            lines.append(f"        priceOutputPerM: {float(m['price_output_per_m'])},")
            lines.append(
                f"        priceCacheReadPerM: {float(m['price_cache_read_per_m'])},"
            )
            lines.append(
                f"        priceCacheCreatePerM: {float(m['price_cache_create_per_m'])},"
            )
            lines.append("      ),")
        lines.append("    ],")
        lines.append("  ),")
    lines.append("];")
    lines.append("")
    return "\n".join(lines)


def gen_dart_wire(wire: dict[str, Any], digest: str) -> str:
    lim = wire["frame_limits"]
    lines: list[str] = [
        f"// GENERATED FROM schema/wire_proto.json sha256:{digest} DO NOT EDIT",
        "",
        f"const int wireSchemaVersion = {int(wire['schema_version'])};",
        f"const int wireMinProtoVer = {int(wire['min_proto_ver'])};",
        f"const int wireCurrentProtoVer = {int(wire['current_proto_ver'])};",
        "",
        "abstract final class DmFrameFlags {",
    ]
    for k, v in wire["frame_flags"].items():
        lines.append(f"  static const int {dart_camel(k)} = 0x{int(v):02X};")
    lines.append("}")
    lines.append("")
    lines.append("abstract final class WireFrameLimits {")
    for k, v in lim.items():
        lines.append(f"  static const int {dart_camel(k)} = {int(v)};")
    lines.append("}")
    lines.append("")
    lines.append("enum DeviceFormFactor {")
    for ff in wire["enums"]["device_form_factor"]:
        lines.append(f"  {ff}({dart_str(ff)}),")
    lines[-1] = lines[-1][:-1] + ";"
    lines.append("")
    lines.append("  const DeviceFormFactor(this.wireValue);")
    lines.append("  final String wireValue;")
    lines.append("}")
    lines.append("")
    lines.append("enum ClusterRole {")
    for cr in wire["enums"]["cluster_role"]:
        lines.append(f"  {dart_camel(cr)}({dart_str(cr)}),")
    lines[-1] = lines[-1][:-1] + ";"
    lines.append("")
    lines.append("  const ClusterRole(this.wireValue);")
    lines.append("  final String wireValue;")
    lines.append("}")
    lines.append("")
    lines.append("abstract final class RoleTier {")
    for k, v in wire["enums"]["role_tier"].items():
        lines.append(f"  static const int {dart_camel(k)} = {int(v)};")
    lines.append("}")
    lines.append("")
    lines.append("abstract final class WireChannels {")
    for ch in wire["channels"]:
        cn = dart_camel(ch["const_name"])
        lines.append(f"  static const int {cn}Id = {int(ch['id'])};")
        lines.append(f"  static const int {cn}Port = {int(ch['peer_port'])};")
        lines.append(f"  static const String {cn}Alpn = {dart_str(ch['alpn'])};")
        if "media_port" in ch:
            lines.append(f"  static const int mediaPort = {int(ch['media_port'])};")
            lines.append(f"  static const String mediaAlpn = {dart_str(ch['media_alpn'])};")
    lines.append("}")
    lines.append("")
    lines.append("abstract final class BlobSubtypes {")
    for k, v in wire["enums"]["blob_subtypes"].items():
        lines.append(f"  static const int {dart_camel(k)} = 0x{int(v):02X};")
    lines.append("}")
    lines.append("")
    pres_map: dict[str, int] = wire["enums"]["bot_presence_state"]
    busy_codes: list[int] = [int(x) for x in wire["enums"]["bot_presence_busy_codes"]]
    steady_codes: list[int] = [int(x) for x in wire["enums"]["bot_presence_steady_codes"]]
    pres_items = sorted(pres_map.items(), key=lambda kv: int(kv[1]))
    lines.append("enum BfPresenceCode {")
    for idx, (k, v) in enumerate(pres_items):
        term = ";" if idx + 1 == len(pres_items) else ","
        lines.append(f"  {dart_camel(k)}({int(v)}, {dart_str(k)}){term}")
    lines.append("")
    lines.append("  const BfPresenceCode(this.code, this.wireName);")
    lines.append("  final int code;")
    lines.append("  final String wireName;")
    lines.append("}")
    lines.append("")
    lines.append(
        "const Set<int> bfPresenceBusyCodes = <int>{"
        + ", ".join(str(c) for c in busy_codes)
        + "};"
    )
    lines.append(
        "const Set<int> bfPresenceSteadyCodes = <int>{"
        + ", ".join(str(c) for c in steady_codes)
        + "};"
    )
    lines.append("")
    lines.append("bool bfIsPresenceBusyCode(int code) =>")
    lines.append("    bfPresenceBusyCodes.contains(code);")
    lines.append("")
    lines.append("bool bfIsPresenceBusyName(String? name) {")
    lines.append("  if (name == null) return false;")
    lines.append("  final String upper = name.trim().toUpperCase();")
    lines.append("  for (final BfPresenceCode v in BfPresenceCode.values) {")
    lines.append("    if (v.wireName == upper) return bfIsPresenceBusyCode(v.code);")
    lines.append("  }")
    lines.append("  return false;")
    lines.append("}")
    lines.append("")
    lines.append("BfPresenceCode bfPresenceFromCode(int code) {")
    lines.append("  for (final BfPresenceCode v in BfPresenceCode.values) {")
    lines.append("    if (v.code == code) return v;")
    lines.append("  }")
    lines.append("  return BfPresenceCode.idle;")
    lines.append("}")
    lines.append("")
    lines.append("BfPresenceCode bfPresenceFromName(String? name) {")
    lines.append("  if (name == null) return BfPresenceCode.idle;")
    lines.append("  final String upper = name.trim().toUpperCase();")
    lines.append("  for (final BfPresenceCode v in BfPresenceCode.values) {")
    lines.append("    if (v.wireName == upper) return v;")
    lines.append("  }")
    lines.append("  return BfPresenceCode.idle;")
    lines.append("}")
    lines.append("")
    lines.append("class PushTopic {")
    lines.append("  const PushTopic({")
    lines.append("    required this.id,")
    lines.append("    required this.constName,")
    lines.append("    required this.name,")
    lines.append("    required this.stream,")
    lines.append("  });")
    lines.append("")
    lines.append("  final int id;")
    lines.append("  final String constName;")
    lines.append("  final String name;")
    lines.append("  final bool stream;")
    lines.append("}")
    lines.append("")
    lines.append("const List<PushTopic> pushTopics = <PushTopic>[")
    for t in wire["topics"]:
        stream_lit = "true" if t["stream"] else "false"
        single = (
            f"  PushTopic(id: {int(t['id'])}, constName: {dart_str(t['const_name'])}, "
            f"name: {dart_str(t['name'])}, stream: {stream_lit}),"
        )
        if len(single) <= 80:
            lines.append(single)
        else:
            lines.append("  PushTopic(")
            lines.append(f"    id: {int(t['id'])},")
            lines.append(f"    constName: {dart_str(t['const_name'])},")
            lines.append(f"    name: {dart_str(t['name'])},")
            lines.append(f"    stream: {stream_lit},")
            lines.append("  ),")
    lines.append("];")
    lines.append("")
    return "\n".join(lines)


def gen_dart_rpc(rpc: dict[str, Any], digest: str) -> str:
    portable_rpcs = [
        item for item in rpc["rpcs"] if int(item["id"]) not in PORTABLE_FORBIDDEN_RPC_IDS
    ]
    sens_list = [
        int(item["id"])
        for item in portable_rpcs
        if "DM_IFACE_SENSITIVE" in item["flags"]
    ]
    lines: list[str] = [
        f"// GENERATED FROM schema/rpc_api.json sha256:{digest} DO NOT EDIT",
        "// AUD-15: tool.cu.lease.release is excluded from portable clients.",
        "",
        f"const int rpcSchemaVersion = {int(rpc['schema_version'])};",
        f"const String rpcApiVersion = {dart_str(rpc['version'])};",
        "",
        "abstract final class DmRoles {",
    ]
    for k, v in rpc["roles"].items():
        lines.append(f"  static const int {dart_camel(k)} = {int(v)};")
    lines.append("}")
    lines.append("")
    lines.append("abstract final class BfTopics {")
    for t in rpc["topics"]:
        lines.append(f"  static const int {dart_camel(t['const_name'])} = {int(t['id'])};")
    lines.append("}")
    lines.append("")
    lines.append("abstract final class BfRpcIds {")
    for item in portable_rpcs:
        lines.append(f"  static const int {dart_camel(item['name'])} = {int(item['id'])};")
    lines.append("}")
    lines.append("")
    lines.append("const Set<int> bfSensitiveLinkIds = <int>{")
    for sid in sens_list:
        lines.append(f"  {sid},")
    lines.append("};")
    lines.append("")
    lines.append("abstract final class BfErrors {")
    for err in rpc["errors"]:
        lines.append(f"  static const int {dart_camel(err['name'])} = {int(err['code'])};")
    lines.append("}")
    lines.append("")
    lines.append("abstract final class BfCliExitCodes {")
    for ec in rpc["cli_exit_codes"]:
        lines.append(f"  static const int {dart_camel(ec['const_name'])} = {int(ec['code'])};")
    lines.append("}")
    lines.append("")
    out = "\n".join(lines)
    for forbidden_id in PORTABLE_FORBIDDEN_RPC_IDS:
        assert str(forbidden_id) not in out, (
            f"AUD-15 violation: forbidden RPC id {forbidden_id} leaked into rpc.gen.dart"
        )
    return out


def gen_c_proxy_templates_header(proxy_templates: dict[str, Any], digest: str) -> str:
    tlist = proxy_templates["templates"]
    groups = sorted({t["group"] for t in tlist})

    def b_lit(flag: bool) -> str:
        return "DM_TRUE" if flag else "DM_FALSE"

    lines: list[str] = [
        f"/* GENERATED FROM schema/proxy_templates.json sha256:{digest} DO NOT EDIT */",
        "/**",
        " ******************************************************************************",
        " * @file    bf_proxy_templates_gen.h",
        " * @brief   Auto-generated read-only proxy pool preset templates (BF-794):",
        " *          8 families / 14 single-protocol pure variants derived solely from",
        " *          schema/proxy_templates.json (zero hardcoded secrets).",
        " ******************************************************************************",
        " */",
        "#ifndef BF_PROXY_TEMPLATES_GEN_H",
        "#define BF_PROXY_TEMPLATES_GEN_H",
        "",
        "#include <dm/type.h>",
        "#include <string.h>",
        "",
        "#ifdef __cplusplus",
        'extern "C"',
        "{",
        "#endif",
        "",
        f"#define BF_PROXY_TEMPLATES_SCHEMA_VERSION {int(proxy_templates['schema_version'])}u",
        f"#define BF_PROXY_TEMPLATE_COUNT {len(tlist)}u",
        f"#define BF_PROXY_TEMPLATE_FAMILY_COUNT {len(groups)}u",
        "#define BF_PROXY_TEMPLATE_ALT_URLS_MAX 4u",
        "#define BF_PROXY_TEMPLATE_MODEL_MAX 4u",
        "#define BF_PROXY_TEMPLATE_HEADERS_MAX 4u",
        "",
        "typedef struct bf_proxy_tpl_model",
        "{",
        "  const char *pcID;",
        "  const char *pcName;",
        "  uint32 u32ContextWindow;",
        "  uint32 u32MaxOutputTokens;",
        "  bool_t bReasoning;",
        "} bf_proxy_tpl_model_st;",
        "",
        "typedef struct bf_proxy_tpl_header",
        "{",
        "  const char *pcKey;",
        "  const char *pcValue;",
        "} bf_proxy_tpl_header_st;",
        "",
        "typedef struct bf_proxy_template_def",
        "{",
        "  const char *pcID;",
        "  const char *pcGroup;",
        "  const char *pcLabel;",
        "  const char *pcProtocol;",
        "  const char *pcWireApi;",
        "  const char *pcDefaultVendor;",
        "  const char *pcBaseUrl;",
        "  const char *apcAltBaseUrls[BF_PROXY_TEMPLATE_ALT_URLS_MAX];",
        "  uint32 u32AltBaseUrlCount;",
        "  const char *pcAuthMode;",
        "  bool_t bAllowXApiKey;",
        "  const char *pcProbePath;",
        "  const char *pcOpencodeNpm;",
        "  bool_t bSetCacheKey;",
        "  const char *pcDefaultModelMapJson;",
        "  bf_proxy_tpl_header_st astExtraHeaders[BF_PROXY_TEMPLATE_HEADERS_MAX];",
        "  uint32 u32ExtraHeaderCount;",
        "  bf_proxy_tpl_model_st astModels[BF_PROXY_TEMPLATE_MODEL_MAX];",
        "  uint32 u32ModelCount;",
        "  bool_t bEditableBaseUrl;",
        "  bool_t bRequiresExplicitUrl;",
        "  bool_t bRequiresExplicitModels;",
        "  bool_t bAllowSelfSigned;",
        "} bf_proxy_template_def_st;",
        "",
        "static const bf_proxy_template_def_st g_astBfProxyTemplates[BF_PROXY_TEMPLATE_COUNT] = {",
    ]
    for idx, t in enumerate(tlist):
        comma = "," if idx + 1 < len(tlist) else ""
        alt_urls = t.get("alt_base_urls", [])
        alt_entries = [c_str(u) for u in alt_urls] + ["NULL"] * (4 - len(alt_urls))
        hdr_items = list(t.get("extra_headers", {}).items())
        hdr_entries = [f"{{{c_str(k)}, {c_str(v)}}}" for k, v in hdr_items] + [
            "{NULL, NULL}"
        ] * (4 - len(hdr_items))
        smodels = t.get("suggested_models", [])
        mod_entries = [
            f"{{{c_str(m['id'])}, {c_str(m['name'])}, {int(m['context_window'])}u, "
            f"{int(m['max_output_tokens'])}u, {b_lit(bool(m.get('reasoning', False)))}}}"
            for m in smodels
        ] + ["{NULL, NULL, 0u, 0u, DM_FALSE}"] * (4 - len(smodels))
        mmap_str = json.dumps(
            t.get("default_model_map", {}), ensure_ascii=False, separators=(",", ":")
        )
        lines.append(
            f"  {{{c_str(t['id'])}, {c_str(t['group'])}, {c_str(t['label'])}, "
            f"{c_str(t['protocol'])}, {c_str(t['wire_api'])}, {c_str(t['default_vendor'])}, "
            f"{c_str(t['base_url'])}, {{{', '.join(alt_entries)}}}, {len(alt_urls)}u, "
            f"{c_str(t['auth_mode'])}, {b_lit(bool(t.get('allow_x_api_key', False)))}, "
            f"{c_str(t['probe_path'])}, {c_str(t['opencode_npm'])}, "
            f"{b_lit(bool(t.get('set_cache_key', True)))}, {c_str(mmap_str)}, "
            f"{{{', '.join(hdr_entries)}}}, {len(hdr_items)}u, "
            f"{{{', '.join(mod_entries)}}}, {len(smodels)}u, "
            f"{b_lit(bool(t.get('editable_base_url', True)))}, "
            f"{b_lit(bool(t.get('requires_explicit_url', False)))}, "
            f"{b_lit(bool(t.get('requires_explicit_models', False)))}, "
            f"{b_lit(bool(t.get('allow_self_signed', False)))}}}{comma}"
        )
    lines.extend([
        "};",
        "",
        "/* Inline readonly lookup helpers (also prevents -Wunused-const-variable) */",
        "static inline const bf_proxy_template_def_st *",
        "bf_proxy_template_by_id(dm_in const char *pcTemplateID)",
        "{",
        "  uint32 u32I = 0u;",
        "  if (NULL == pcTemplateID)",
        "  {",
        "    return NULL;",
        "  }",
        "  for (u32I = 0u; u32I < BF_PROXY_TEMPLATE_COUNT; u32I++)",
        "  {",
        "    if (0 == strcmp(g_astBfProxyTemplates[u32I].pcID, pcTemplateID))",
        "    {",
        "      return &g_astBfProxyTemplates[u32I];",
        "    }",
        "  }",
        "  return NULL;",
        "}",
        "",
        "static inline const bf_proxy_template_def_st *bf_proxy_template_at(dm_in uint32 u32Idx)",
        "{",
        "  if (u32Idx >= BF_PROXY_TEMPLATE_COUNT)",
        "  {",
        "    return NULL;",
        "  }",
        "  return &g_astBfProxyTemplates[u32Idx];",
        "}",
        "",
        "#ifdef __cplusplus",
        "}",
        "#endif",
        "",
        "#endif /* BF_PROXY_TEMPLATES_GEN_H */",
        "",
    ])
    return "\n".join(lines)


def gen_ts_proxy_templates(proxy_templates: dict[str, Any], digest: str) -> str:
    tlist = proxy_templates["templates"]
    protocols = sorted({str(t["protocol"]) for t in tlist})
    proto_union = " | ".join(json.dumps(p) for p in protocols)
    lines = [
        f"// GENERATED FROM schema/proxy_templates.json sha256:{digest} DO NOT EDIT",
        "",
        f"export const PROXY_TEMPLATES_SCHEMA_VERSION = {int(proxy_templates['schema_version'])} as const;",
        f"export const PROXY_TEMPLATES_VERSION = {json.dumps(str(proxy_templates.get('version', '3.0.0')))} as const;",
        "",
        f"export type ProxyTemplateProtocol = {proto_union};",
        "",
        "export interface ProxyTemplateSuggestedModel {",
        "  readonly id: string;",
        "  readonly name: string;",
        "  readonly context_window: number;",
        "  readonly max_output_tokens: number;",
        "  readonly reasoning: boolean;",
        "}",
        "",
        "export interface ProxyTemplateItem {",
        "  readonly id: string;",
        "  readonly group: string;",
        "  readonly label: string;",
        "  readonly protocol: ProxyTemplateProtocol;",
        "  readonly wire_api: string;",
        "  readonly default_vendor: string;",
        "  readonly compatible_clis: readonly string[];",
        "  readonly base_url: string;",
        "  readonly alt_base_urls: readonly string[];",
        "  readonly auth_mode: string;",
        "  readonly allow_x_api_key: boolean;",
        "  readonly probe_path: string;",
        "  readonly opencode_npm: string;",
        "  readonly set_cache_key: boolean;",
        "  readonly extra_headers: Readonly<Record<string, string>>;",
        "  readonly default_model_map: Readonly<Record<string, string>>;",
        "  readonly suggested_models: readonly ProxyTemplateSuggestedModel[];",
        "  readonly key_hint: string;",
        "  readonly editable_base_url: boolean;",
        "  readonly requires_explicit_url: boolean;",
        "  readonly requires_explicit_models: boolean;",
        "  readonly allow_self_signed: boolean;",
        "  readonly proposed_opencode_adapter: boolean;",
        "  readonly allowed_protocols?: readonly ProxyTemplateProtocol[];",
        "  readonly base_url_placeholder?: string;",
        "}",
        "",
        f"export const PROXY_TEMPLATES: readonly ProxyTemplateItem[] = {json.dumps(tlist, ensure_ascii=False, indent=2)};",
        "",
        "export const PROXY_TEMPLATE_BY_ID: Readonly<Record<string, ProxyTemplateItem>> =",
        "  Object.fromEntries(PROXY_TEMPLATES.map((item) => [item.id, item]));",
        "",
    ]
    return "\n".join(lines)


def build_outputs(c_only: bool = False) -> dict[Path, str]:
    vendors, v_sha = load_schema("vendors.json")
    wire, w_sha = load_schema("wire_proto.json")
    rpc, r_sha = load_schema("rpc_api.json")
    proxy_templates, pt_sha = load_schema("proxy_templates.json")
    validate_schemas(vendors, wire, rpc, proxy_templates)

    c_outputs: dict[Path, str] = {
        ROOT / "src/api/local_rpc/bf_rpc_gen.h": gen_c_rpc_header(rpc, r_sha),
        ROOT / "src/api/agent_acp/bf_vendor_caps_gen.h": gen_c_vendor_caps_header(vendors, v_sha),
        ROOT / "src/svc/usage/bf_catalog_gen.h": gen_c_catalog_header(vendors, v_sha),
        ROOT / "src/svc/sync/bf_wire_gen.h": gen_c_wire_header(wire, w_sha),
        ROOT / "src/api/proxy/bf_proxy_templates_gen.h": gen_c_proxy_templates_header(
            proxy_templates, pt_sha
        ),
    }
    if c_only:
        return c_outputs

    return {
        **c_outputs,
        ROOT / "packages/core/protocol/vendors.gen.ts": gen_ts_vendors(vendors, v_sha),
        ROOT / "packages/core/protocol/wire.gen.ts": gen_ts_wire(wire, w_sha),
        ROOT / "packages/core/protocol/rpc.gen.ts": gen_ts_rpc(rpc, r_sha),
        ROOT / "packages/core/protocol/proxy_templates.gen.ts": gen_ts_proxy_templates(
            proxy_templates, pt_sha
        ),
        ROOT / "test/contracts/dart_presence_golden/lib/shared/proto/gen/vendors.gen.dart": gen_dart_vendors(vendors, v_sha),
        ROOT / "test/contracts/dart_presence_golden/lib/shared/proto/gen/wire.gen.dart": gen_dart_wire(wire, w_sha),
        ROOT / "test/contracts/dart_presence_golden/lib/shared/proto/gen/rpc.gen.dart": gen_dart_rpc(rpc, r_sha),
    }


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="BotFlow deterministic schema code generator")
    parser.add_argument(
        "--check",
        action="store_true",
        help="Verify generated files match schemas byte-for-byte without modifying disk",
    )
    parser.add_argument(
        "--c-only",
        action="store_true",
        help="Generate or verify only the 5 C11 schema headers (0 clients/ or packages/ writes)",
    )
    args = parser.parse_args(argv)

    outputs = build_outputs(c_only=args.c_only)
    if args.check:
        drifts: list[str] = []
        for path, expected in sorted(outputs.items()):
            rel = path.relative_to(ROOT).as_posix()
            if not path.is_file():
                drifts.append(f"MISSING: {rel}")
                continue
            actual = path.read_text(encoding="utf-8")
            if actual != expected:
                drifts.append(f"DRIFT:   {rel}")
        if drifts:
            for msg in drifts:
                print(msg, file=sys.stderr)
            print(f"[gen_schema] FAILED ({len(drifts)} drifted files)", file=sys.stderr)
            return 1
        print(f"[gen_schema] OK ({len(outputs)} files verified, zero drift)")
        return 0

    for path, content in sorted(outputs.items()):
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(content.encode("utf-8"))
    print(f"[gen_schema] generated {len(outputs)} files")
    return 0


if __name__ == "__main__":
    sys.exit(main())
