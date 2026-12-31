/* GENERATED FROM schema/vendors.json sha256:c88a6c6ac8262481bfb63881734769e70b98f291588e49948453f44b96bf28a2 DO NOT EDIT */
/**
 ******************************************************************************
 * @file    bf_vendor_caps_gen.h
 * @brief   Auto-generated declarative Harness capability matrix (BF-693/BF-687):
 *          process model, concurrency caps, context watermark policy, rules mount,
 *          and protocol routing metadata derived solely from schema/vendors.json.
 ******************************************************************************
 */
#ifndef BF_VENDOR_CAPS_GEN_H
#define BF_VENDOR_CAPS_GEN_H

#include <dm/type.h>
#include <string.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_VENDOR_HARNESS_COUNT 8u

typedef enum bf_vendor_proc_model
{
  BF_VENDOR_PROC_SHARED_MUX = 1u,
  BF_VENDOR_PROC_PER_SESSION = 2u
} bf_vendor_proc_model_et;

typedef enum bf_vendor_steer_kind
{
  BF_VENDOR_STEER_NONE = 0u,
  BF_VENDOR_STEER_CONCURRENT_PROMPT = 1u,
  BF_VENDOR_STEER_RPC = 2u
} bf_vendor_steer_kind_et;

typedef struct bf_vendor_context_policy
{
  bool_t bTrustNativeWindow;
  uint64 u64DefaultFallbackWindow;
  uint32 u32PresyncPct;
  uint32 u32HandoffConsecutivePct;
  uint32 u32HandoffConsecutiveTurns;
  uint32 u32MaxNativeCompactionsBeforeShift;
  bool_t bCompactionZeroTokensIsUnknown;
} bf_vendor_context_policy_st;

typedef struct bf_vendor_rules_mount_caps
{
  bool_t bEnabled;
  uint32 u32MountOrder;
  const char *pcEnvVar;
  const char *pcSubDir;
  const char *pcFileName;
  bool_t bOptionalAppDataRules;
} bf_vendor_rules_mount_caps_st;

typedef struct bf_vendor_harness_caps
{
  const char *pcVendorID;
  const char *pcProtocol;
  bf_vendor_proc_model_et eProcModel;
  uint32 u32MaxSessionsPerProc;
  uint32 u32ScaleUpThreshold;
  uint32 u32IdleReapSec;
  bool_t bSupportsSessionLoad;
  bool_t bSupportsSessionClose;
  bool_t bSupportsSteer;
  bf_vendor_steer_kind_et eSteerKind;
  bool_t bSteerProbeMeta;
  bool_t bSupportsNativeCompaction;
  bool_t bHasNativeSysChannel;
  bool_t bSupportsCompactProbe;
  bool_t bUsesGlobalSharedPool;
  bool_t bExcludeGeminiApiBin;
  bool_t bSessionMetaClaudeDisallowed;
  bool_t bSessionMetaSystemPrompt;
  bf_vendor_context_policy_st stCtxPolicy;
  const char *pcSessionProbeGlob;
  const char *pcMcpInjectMode;
  const char *pcPermSkipFlag;
  const char *pcPermSkipMode;
  const char *pcHardBoundaryNote;
  bf_vendor_rules_mount_caps_st stRulesMount;
} bf_vendor_harness_caps_st;

static const bf_vendor_harness_caps_st g_astBfVendorHarnessCaps[BF_VENDOR_HARNESS_COUNT] = {
  {"agy", "acp_stdio", BF_VENDOR_PROC_SHARED_MUX, 16u, 12u, 900u, DM_TRUE, DM_TRUE, DM_TRUE, BF_VENDOR_STEER_CONCURRENT_PROMPT, DM_FALSE, DM_FALSE, DM_TRUE, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE, DM_TRUE, {DM_TRUE, 1048576ULL, 70u, 92u, 2u, 5u, DM_FALSE}, "brain/{id}/.system_generated/logs/transcript.jsonl", "stdio_config", "--dangerously-skip-permissions", "turbo", "env_fp + turbo(--dangerously-skip-permissions) + extra_flags", {DM_TRUE, 2u, "ANTIGRAVITY_GEMINI_DIR", ".gemini", "AGENTS.md", DM_TRUE}},
  {"claude", "acp_stdio", BF_VENDOR_PROC_SHARED_MUX, 16u, 12u, 900u, DM_TRUE, DM_TRUE, DM_TRUE, BF_VENDOR_STEER_CONCURRENT_PROMPT, DM_FALSE, DM_FALSE, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE, DM_TRUE, DM_TRUE, {DM_TRUE, 200000ULL, 70u, 92u, 2u, 5u, DM_FALSE}, "", "stdio_config", "", "", "env_fp + extra_flags (session-level perms)", {DM_TRUE, 0u, "CLAUDE_CONFIG_DIR", ".claude", "CLAUDE.md", DM_FALSE}},
  {"codex", "codex_app_server", BF_VENDOR_PROC_SHARED_MUX, 16u, 12u, 900u, DM_TRUE, DM_TRUE, DM_TRUE, BF_VENDOR_STEER_RPC, DM_FALSE, DM_TRUE, DM_TRUE, DM_TRUE, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE, {DM_TRUE, 400000ULL, 70u, 92u, 2u, 5u, DM_TRUE}, "sessions/YYYY/MM/DD/rollout-*-{id}.jsonl", "stdio_config", "", "", "env_fp + extra_flags (native codex app-server; session-level perms)", {DM_TRUE, 1u, "CODEX_HOME", ".codex", "AGENTS.md", DM_FALSE}},
  {"gemini", "acp_stdio", BF_VENDOR_PROC_PER_SESSION, 1u, 1u, 900u, DM_TRUE, DM_FALSE, DM_FALSE, BF_VENDOR_STEER_NONE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_TRUE, DM_FALSE, DM_FALSE, {DM_TRUE, 1048576ULL, 70u, 92u, 2u, 5u, DM_FALSE}, "", "stdio_config", "", "", "conservative per-session isolation + env_fp + yolo(skip_perms) + extra_flags", {DM_FALSE, 99u, "", "", "", DM_FALSE}},
  {"deepseek", "acp_stdio", BF_VENDOR_PROC_PER_SESSION, 1u, 1u, 900u, DM_FALSE, DM_FALSE, DM_FALSE, BF_VENDOR_STEER_NONE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, {DM_TRUE, 131072ULL, 70u, 92u, 2u, 5u, DM_FALSE}, "", "stdio_config", "", "", "per-session isolation + SQLite history recovery fallback (loadSession unsupported)", {DM_FALSE, 99u, "", "", "", DM_FALSE}},
  {"opencode", "acp_stdio", BF_VENDOR_PROC_SHARED_MUX, 64u, 48u, 900u, DM_TRUE, DM_TRUE, DM_TRUE, BF_VENDOR_STEER_RPC, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, {DM_TRUE, 200000ULL, 70u, 92u, 2u, 5u, DM_FALSE}, "", "stdio_config", "", "", "env_fp + mode(build/plan) + extra_flags", {DM_FALSE, 99u, "", "", "", DM_FALSE}},
  {"qwen", "acp_stdio", BF_VENDOR_PROC_PER_SESSION, 1u, 1u, 900u, DM_TRUE, DM_FALSE, DM_FALSE, BF_VENDOR_STEER_NONE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, {DM_TRUE, 983616ULL, 70u, 92u, 2u, 5u, DM_FALSE}, "", "stdio_config", "", "", "conservative per-session isolation (qwen --acp, no --safe-mode) + env_fp + extra_flags", {DM_FALSE, 99u, "", ".qwen", "QWEN.md", DM_FALSE}},
  {"kimi", "acp_stdio", BF_VENDOR_PROC_PER_SESSION, 1u, 1u, 900u, DM_TRUE, DM_FALSE, DM_FALSE, BF_VENDOR_STEER_NONE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, {DM_TRUE, 1048576ULL, 70u, 92u, 2u, 5u, DM_FALSE}, "", "stdio_config", "", "", "conservative per-session isolation (kimi acp, updater=NONE) + env_fp + extra_flags", {DM_FALSE, 99u, "", ".kimi", "AGENTS.md", DM_FALSE}}
};

static inline const bf_vendor_harness_caps_st *
bf_vendor_harness_caps_by_id(dm_in const char *pcVendorID)
{
  uint32 u32I = 0u;
  if (NULL == pcVendorID)
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_VENDOR_HARNESS_COUNT; u32I++)
  {
    if (0 == strcmp(g_astBfVendorHarnessCaps[u32I].pcVendorID, pcVendorID))
    {
      return &g_astBfVendorHarnessCaps[u32I];
    }
  }
  return NULL;
}

static inline bool_t bf_vendor_harness_is_codex_proto(dm_in const char *pcVendorID)
{
  const bf_vendor_harness_caps_st *pstC = bf_vendor_harness_caps_by_id(pcVendorID);
  return ((NULL != pstC) && (0 == strcmp(pstC->pcProtocol, "codex_app_server")))
             ? DM_TRUE
             : DM_FALSE;
}

static inline bool_t bf_vendor_harness_uses_global_pool(dm_in const char *pcVendorID)
{
  const bf_vendor_harness_caps_st *pstC = bf_vendor_harness_caps_by_id(pcVendorID);
  return ((NULL != pstC) && (DM_TRUE == pstC->bUsesGlobalSharedPool)) ? DM_TRUE : DM_FALSE;
}

static inline bool_t bf_vendor_harness_supports_compact_probe(dm_in const char *pcVendorID)
{
  const bf_vendor_harness_caps_st *pstC = bf_vendor_harness_caps_by_id(pcVendorID);
  return ((NULL != pstC) && (DM_TRUE == pstC->bSupportsCompactProbe)) ? DM_TRUE : DM_FALSE;
}

static inline bool_t bf_vendor_harness_has_native_sys_channel(dm_in const char *pcVendorID)
{
  const bf_vendor_harness_caps_st *pstC = bf_vendor_harness_caps_by_id(pcVendorID);
  return ((NULL != pstC) && (DM_TRUE == pstC->bHasNativeSysChannel)) ? DM_TRUE : DM_FALSE;
}

static inline bool_t bf_vendor_harness_exclude_gemini_api(dm_in const char *pcVendorID)
{
  const bf_vendor_harness_caps_st *pstC = bf_vendor_harness_caps_by_id(pcVendorID);
  return ((NULL != pstC) && (DM_TRUE == pstC->bExcludeGeminiApiBin)) ? DM_TRUE : DM_FALSE;
}

#ifdef __cplusplus
}
#endif

#endif /* BF_VENDOR_CAPS_GEN_H */
