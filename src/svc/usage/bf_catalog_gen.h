/* GENERATED FROM schema/vendors.json sha256:c88a6c6ac8262481bfb63881734769e70b98f291588e49948453f44b96bf28a2 DO NOT EDIT */
/**
 ******************************************************************************
 * @file    bf_catalog_gen.h
 * @brief   Auto-generated read-only AI vendor catalog, probe bins/args,
 *          permission mode whitelist, capability flags, and model pricing.
 ******************************************************************************
 */
#ifndef BF_CATALOG_GEN_H
#define BF_CATALOG_GEN_H

#include <dm/type.h>
#include <string.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_VENDORS_SCHEMA_VERSION 1u
#define BF_VENDOR_COUNT 8u
#define BF_VENDOR_PROBE_BINS_MAX 8u
#define BF_VENDOR_ARGS_MAX 4u

typedef enum bf_vendor_id
{
  BF_VENDOR_UNKNOWN = 0u,
  BF_VENDOR_AGY = 1u,
  BF_VENDOR_CLAUDE = 2u,
  BF_VENDOR_CODEX = 3u,
  BF_VENDOR_GEMINI = 4u,
  BF_VENDOR_DEEPSEEK = 5u,
  BF_VENDOR_OPENCODE = 6u,
  BF_VENDOR_QWEN = 7u,
  BF_VENDOR_KIMI = 8u
} bf_vendor_id_et;

typedef struct bf_cat_perm_mode
{
  const char *pcVendorID;
  const char *pcModeID;
  const char *pcName;
  bool_t bSkipPerms;
} bf_cat_perm_mode_st;

typedef struct bf_cat_model
{
  const char *pcVendorID;
  const char *pcModelID;
  const char *pcDisplayName;
  uint32 u32ContextWindow;
  uint32 u32MaxOutputTokens;
  bool_t bSupportsVision;
  bool_t bSupportsReasoning;
  double dPriceInputPerM;
  double dPriceOutputPerM;
  double dPriceCacheReadPerM;
  double dPriceCacheCreatePerM;
} bf_cat_model_st;

typedef struct bf_cat_vendor
{
  bf_vendor_id_et eID;
  const char *pcID;
  const char *pcLabel;
  const char *pcExeName;
  const char *apcProbeBins[BF_VENDOR_PROBE_BINS_MAX];
  uint32 u32ProbeBinCount;
  const char *apcArgs[BF_VENDOR_ARGS_MAX];
  uint32 u32ArgCount;
  const char *pcDefaultModel;
  const char *pcDefaultTier;
  const char *pcDefaultPermMode;
  bool_t bCapExtraDirs;
  bool_t bCapAudio;
  bool_t bCapResume;
  bool_t bSupportsFast;
  bool_t bUsageIsCumulative;
  bool_t bInputIncludesCache;
  uint32 u32IdleCloseSec;
} bf_cat_vendor_st;

static const bf_cat_vendor_st g_astBfVendors[BF_VENDOR_COUNT] = {
  {BF_VENDOR_AGY, "agy", "Antigravity (AGY)", "agy", {"agy", NULL, NULL, NULL, NULL, NULL, NULL, NULL}, 1u, {"acp", NULL, NULL, NULL}, 1u, "gemini-2.5-pro", "medium", "default", DM_TRUE, DM_FALSE, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE, 900u},
  {BF_VENDOR_CLAUDE, "claude", "Claude Code", "claude-agent-acp", {"claude-agent-acp", "claude", NULL, NULL, NULL, NULL, NULL, NULL}, 2u, {NULL, NULL, NULL, NULL}, 0u, "claude-sonnet-4-5", "medium", "default", DM_TRUE, DM_FALSE, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE, 900u},
  {BF_VENDOR_CODEX, "codex", "OpenAI Codex", "codex", {"codex", NULL, NULL, NULL, NULL, NULL, NULL, NULL}, 1u, {"app-server", NULL, NULL, NULL}, 1u, "gpt-5-codex", "medium", "default", DM_TRUE, DM_FALSE, DM_TRUE, DM_TRUE, DM_TRUE, DM_TRUE, 900u},
  {BF_VENDOR_GEMINI, "gemini", "Gemini CLI", "gemini", {"gemini", NULL, NULL, NULL, NULL, NULL, NULL, NULL}, 1u, {"--experimental-acp", NULL, NULL, NULL}, 1u, "gemini-2.5-pro", "medium", "default", DM_TRUE, DM_TRUE, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE, 900u},
  {BF_VENDOR_DEEPSEEK, "deepseek", "DeepSeek (dsh)", "dsh", {"dsh", NULL, NULL, NULL, NULL, NULL, NULL, NULL}, 1u, {"--profile", "acp", NULL, NULL}, 2u, "deepseek-reasoner", "medium", "default", DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_FALSE, DM_TRUE, 900u},
  {BF_VENDOR_OPENCODE, "opencode", "OpenCode", "opencode", {"opencode", NULL, NULL, NULL, NULL, NULL, NULL, NULL}, 1u, {"acp", NULL, NULL, NULL}, 1u, "opencode/big-pickle", "medium", "build", DM_TRUE, DM_FALSE, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE, 900u},
  {BF_VENDOR_QWEN, "qwen", "Qwen Code", "qwen", {"qwen", NULL, NULL, NULL, NULL, NULL, NULL, NULL}, 1u, {"--acp", NULL, NULL, NULL}, 1u, "qwen3.8-max", "medium", "default", DM_TRUE, DM_FALSE, DM_TRUE, DM_FALSE, DM_FALSE, DM_TRUE, 900u},
  {BF_VENDOR_KIMI, "kimi", "Kimi Code CLI", "kimi", {"kimi", NULL, NULL, NULL, NULL, NULL, NULL, NULL}, 1u, {"acp", NULL, NULL, NULL}, 1u, "kimi-k3.1-pro", "medium", "default", DM_TRUE, DM_FALSE, DM_TRUE, DM_FALSE, DM_FALSE, DM_TRUE, 900u}
};

#define BF_CATALOG_PERM_MODE_COUNT 29u
static const bf_cat_perm_mode_st g_astBfPermModes[BF_CATALOG_PERM_MODE_COUNT] = {
  {"agy", "default", "Default", DM_FALSE},
  {"agy", "acceptEdits", "Accept Edits", DM_FALSE},
  {"agy", "plan", "Plan", DM_FALSE},
  {"agy", "auto", "Auto", DM_FALSE},
  {"agy", "turbo", "Turbo", DM_TRUE},
  {"claude", "default", "Default", DM_FALSE},
  {"claude", "acceptEdits", "Accept Edits", DM_FALSE},
  {"claude", "plan", "Plan", DM_FALSE},
  {"claude", "bypassPermissions", "Bypass Permissions", DM_TRUE},
  {"codex", "default", "Suggest", DM_FALSE},
  {"codex", "autoEdit", "Auto Edit", DM_FALSE},
  {"codex", "fullAuto", "Full Auto", DM_TRUE},
  {"gemini", "default", "Default", DM_FALSE},
  {"gemini", "autoEdit", "Auto Edit", DM_FALSE},
  {"gemini", "yolo", "YOLO", DM_TRUE},
  {"deepseek", "default", "Default", DM_FALSE},
  {"deepseek", "acceptEdits", "Accept Edits", DM_FALSE},
  {"deepseek", "auto", "Auto", DM_FALSE},
  {"opencode", "build", "Build", DM_FALSE},
  {"opencode", "plan", "Plan", DM_FALSE},
  {"qwen", "default", "Default", DM_FALSE},
  {"qwen", "plan", "Plan", DM_FALSE},
  {"qwen", "auto-edit", "Auto Edit", DM_FALSE},
  {"qwen", "auto", "Auto", DM_FALSE},
  {"qwen", "yolo", "YOLO", DM_TRUE},
  {"kimi", "default", "Default", DM_FALSE},
  {"kimi", "plan", "Plan", DM_FALSE},
  {"kimi", "auto", "Auto", DM_FALSE},
  {"kimi", "yolo", "YOLO", DM_TRUE}
};

#define BF_CATALOG_MODEL_COUNT 15u
static const bf_cat_model_st g_astBfModels[BF_CATALOG_MODEL_COUNT] = {
  {"agy", "gemini-2.5-pro", "Gemini 2.5 Pro", 1048576u, 65536u, DM_TRUE, DM_TRUE, 1.250000, 10.000000, 0.312500, 1.250000},
  {"agy", "gemini-2.5-flash", "Gemini 2.5 Flash", 1048576u, 65536u, DM_TRUE, DM_TRUE, 0.150000, 0.600000, 0.037500, 0.150000},
  {"claude", "claude-opus-4-6", "Claude Opus 4.6", 200000u, 32768u, DM_TRUE, DM_TRUE, 15.000000, 75.000000, 1.500000, 18.750000},
  {"claude", "claude-sonnet-4-5", "Claude Sonnet 4.5", 200000u, 16384u, DM_TRUE, DM_TRUE, 3.000000, 15.000000, 0.300000, 3.750000},
  {"codex", "gpt-5-codex", "GPT-5 Codex", 400000u, 128000u, DM_TRUE, DM_TRUE, 1.250000, 10.000000, 0.125000, 1.250000},
  {"codex", "o3", "OpenAI o3", 200000u, 100000u, DM_TRUE, DM_TRUE, 2.000000, 8.000000, 0.500000, 2.000000},
  {"gemini", "gemini-2.5-pro", "Gemini 2.5 Pro", 1048576u, 65536u, DM_TRUE, DM_TRUE, 1.250000, 10.000000, 0.312500, 1.250000},
  {"gemini", "gemini-2.5-flash", "Gemini 2.5 Flash", 1048576u, 65536u, DM_TRUE, DM_TRUE, 0.150000, 0.600000, 0.037500, 0.150000},
  {"deepseek", "deepseek-reasoner", "DeepSeek Reasoner", 131072u, 65536u, DM_FALSE, DM_TRUE, 0.550000, 2.190000, 0.140000, 0.550000},
  {"deepseek", "deepseek-chat", "DeepSeek Chat", 131072u, 8192u, DM_FALSE, DM_FALSE, 0.270000, 1.100000, 0.070000, 0.270000},
  {"opencode", "opencode/big-pickle", "OpenCode Big Pickle", 200000u, 32768u, DM_TRUE, DM_TRUE, 0.000000, 0.000000, 0.000000, 0.000000},
  {"qwen", "qwen3.8-max", "Qwen3.8 Max", 983616u, 65536u, DM_TRUE, DM_TRUE, 0.400000, 1.200000, 0.080000, 0.400000},
  {"qwen", "qwen3-coder-plus", "Qwen3 Coder Plus", 262144u, 65536u, DM_FALSE, DM_TRUE, 0.300000, 1.500000, 0.060000, 0.300000},
  {"kimi", "kimi-k3.1-pro", "Kimi K3.1 Pro", 1048576u, 131072u, DM_TRUE, DM_TRUE, 0.600000, 2.500000, 0.150000, 0.600000},
  {"kimi", "kimi-for-coding", "Kimi for Coding", 1048576u, 131072u, DM_TRUE, DM_TRUE, 0.600000, 2.500000, 0.150000, 0.600000}
};

/* Inline readonly lookup helpers (also prevents -Wunused-const-variable) */
static inline const bf_cat_vendor_st *bf_cat_vendor_by_id(dm_in const char *pcVendorID)
{
  uint32 u32I = 0u;
  if (NULL == pcVendorID)
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_VENDOR_COUNT; u32I++)
  {
    if (0 == strcmp(g_astBfVendors[u32I].pcID, pcVendorID))
    {
      return &g_astBfVendors[u32I];
    }
  }
  return NULL;
}

static inline const bf_cat_perm_mode_st *bf_cat_perm_mode_find(
    dm_in const char *pcVendorID, dm_in const char *pcModeID)
{
  uint32 u32I = 0u;
  if ((NULL == pcVendorID) || (NULL == pcModeID))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_CATALOG_PERM_MODE_COUNT; u32I++)
  {
    if ((0 == strcmp(g_astBfPermModes[u32I].pcVendorID, pcVendorID)) &&
        (0 == strcmp(g_astBfPermModes[u32I].pcModeID, pcModeID)))
    {
      return &g_astBfPermModes[u32I];
    }
  }
  return NULL;
}

static inline const bf_cat_model_st *bf_cat_model_by_id(
    dm_in const char *pcVendorID, dm_in const char *pcModelID)
{
  uint32 u32I = 0u;
  if ((NULL == pcVendorID) || (NULL == pcModelID))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_CATALOG_MODEL_COUNT; u32I++)
  {
    if ((0 == strcmp(g_astBfModels[u32I].pcVendorID, pcVendorID)) &&
        (0 == strcmp(g_astBfModels[u32I].pcModelID, pcModelID)))
    {
      return &g_astBfModels[u32I];
    }
  }
  return NULL;
}

#ifdef __cplusplus
}
#endif

#endif /* BF_CATALOG_GEN_H */
