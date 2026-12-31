/**
 ******************************************************************************
 * @file    test_bf693_687_harness_adapters.c
 * @brief   BF-693 / BF-687 Unit Test Suite:
 *          1. Declarative bf_vendor_caps_gen.h & Layer-3 adapter dispatch;
 *          2. AGY 100% preservation (turbo --dangerously-skip-permissions,
 *             acceptEdits <-> accept-edits, skip set_mode, transcript path);
 *          3. Codex nested sessions/YYYY/MM/DD/rollout-*-<threadId>.jsonl lookup
 *             (newest date selection + legacy flat fallback);
 *          4. Codex native modelContextWindow vs catalog/policy fallback separation;
 *          5. Codex compaction_zero_tokens_is_unknown guard & max shift threshold;
 *          6. Guard launch flags (Codex multi_agent=false, OpenCode env, native sys).
 ******************************************************************************
 */

#include <dm.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include "api/agent_acp/adapters/bf_acp_adapter.h"
#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "api/agent_acp/bf_vendor_caps_gen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
  do                                                                                               \
  {                                                                                                \
    long long _va = (long long)(a);                                                                \
    long long _vb = (long long)(b);                                                                \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define CHECK_STR_EQ(a, b)                                                                         \
  do                                                                                               \
  {                                                                                                \
    const char *_sa = (a);                                                                         \
    const char *_sb = (b);                                                                         \
    if ((NULL == _sa) || (NULL == _sb) || (0 != strcmp(_sa, _sb)))                                 \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__,                          \
              (NULL != _sa) ? _sa : "(null)", (NULL != _sb) ? _sb : "(null)");                     \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

static int test_declarative_caps_and_dispatch(void)
{
  const bf_acp_adapter_vtbl_st *pstAgy = bf_acp_adapter_get("agy");
  const bf_acp_adapter_vtbl_st *pstCodex = bf_acp_adapter_get("codex");
  const bf_acp_adapter_vtbl_st *pstClaude = bf_acp_adapter_get("claude");
  const bf_acp_adapter_vtbl_st *pstUnknown = bf_acp_adapter_get("nonexistent_vendor");
  const bf_vendor_harness_caps_st *pstHC = NULL;
  bf_acp_vendor_caps_st stMux;

  CHECK(NULL != pstAgy);
  CHECK(NULL != pstCodex);
  CHECK(NULL != pstClaude);
  CHECK(NULL == pstUnknown);
  CHECK_STR_EQ(pstAgy->pcProtocol, "acp_stdio");
  CHECK_STR_EQ(pstClaude->pcProtocol, "acp_stdio");
  CHECK_STR_EQ(pstCodex->pcProtocol, "codex_app_server");
  CHECK(pstAgy == pstClaude);
  CHECK(pstAgy != pstCodex);

  CHECK_EQ(bf_acp_vendor_mux_caps_get("agy", &stMux), DM_OK);
  CHECK_EQ(stMux.bSupportsMux, DM_TRUE);
  CHECK_EQ(stMux.bSupportsSessionLoad, DM_TRUE);
  CHECK_EQ(stMux.u32MaxMuxSessions, 16u);

  CHECK_EQ(bf_acp_vendor_mux_caps_get("codex", &stMux), DM_OK);
  CHECK_EQ(stMux.bSupportsMux, DM_TRUE);
  CHECK_EQ(stMux.eSteerMode, BF_ACP_STEER_RPC);
  CHECK_EQ(stMux.u32MaxMuxSessions, 16u);

  CHECK_EQ(bf_acp_vendor_mux_caps_get("opencode", &stMux), DM_OK);
  CHECK_EQ(stMux.u32MaxMuxSessions, 64u);

  CHECK_EQ(bf_acp_vendor_mux_caps_get("gemini", &stMux), DM_OK);
  CHECK_EQ(stMux.bSupportsMux, DM_FALSE);
  CHECK_EQ(stMux.u32MaxMuxSessions, 1u);

  CHECK_EQ(bf_acp_vendor_mux_caps_get("deepseek", &stMux), DM_OK);
  CHECK_EQ(stMux.bSupportsSessionLoad, DM_FALSE);

  pstHC = bf_vendor_harness_caps_by_id("codex");
  CHECK(NULL != pstHC);
  CHECK_EQ(pstHC->stCtxPolicy.bCompactionZeroTokensIsUnknown, DM_TRUE);
  CHECK_EQ(pstHC->stCtxPolicy.bTrustNativeWindow, DM_TRUE);
  CHECK_EQ(pstHC->bUsesGlobalSharedPool, DM_TRUE);
  CHECK_EQ(bf_vendor_harness_has_native_sys_channel("agy"), DM_TRUE);
  CHECK_EQ(bf_vendor_harness_has_native_sys_channel("claude"), DM_TRUE);
  CHECK_EQ(bf_vendor_harness_has_native_sys_channel("codex"), DM_TRUE);
  CHECK_EQ(bf_vendor_harness_has_native_sys_channel("gemini"), DM_FALSE);

  printf("  [PASS] test_declarative_caps_and_dispatch\n");
  return 0;
}

static int test_agy_preservation_invariants(void)
{
  bf_acp_cmd_req_st stReq;
  bf_acp_cmd_spec_st stSpec;
  const bf_vendor_harness_caps_st *pstHC = bf_vendor_harness_caps_by_id("agy");
  const bf_acp_adapter_vtbl_st *pstAdp = bf_acp_adapter_get("agy");
  bool_t bFoundSkip = DM_FALSE;
  uint32 u32I = 0u;

  CHECK(NULL != pstHC);
  CHECK(NULL != pstAdp);

  /* AGY turbo must keep --dangerously-skip-permissions & bSkipPerms=TRUE */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "agy";
  stReq.pcPermMode = "turbo";
  CHECK_EQ(bf_acp_build_cmd(&stReq, &stSpec), DM_OK);
  CHECK_EQ(stSpec.bSkipPerms, DM_TRUE);
  CHECK_EQ(stSpec.bHasDangerSkipFlag, DM_TRUE);
  for (u32I = 0u; u32I < stSpec.u32ArgCount; u32I++)
  {
    if (0 == strcmp(stSpec.aacArgs[u32I], "--dangerously-skip-permissions"))
      bFoundSkip = DM_TRUE;
  }
  CHECK_EQ(bFoundSkip, DM_TRUE);

  /* AGY turbo skips session/set_mode; acceptEdits maps cleanly to/from wire */
  CHECK_EQ(pstAdp->pfShouldSkipSessionSetMode(pstHC, "turbo"), DM_TRUE);
  CHECK_EQ(pstAdp->pfShouldSkipSessionSetMode(pstHC, "default"), DM_FALSE);
  CHECK_STR_EQ(bf_acp__map_perm_mode_to_acp("agy", "acceptEdits"), "accept-edits");
  CHECK_STR_EQ(bf_acp__map_perm_mode_from_acp("agy", "accept-edits"), "acceptEdits");
  CHECK_STR_EQ(bf_acp__map_perm_mode_to_acp("opencode", "default"), "build");

  /* Non-codex rejects codex service_tier */
  stReq.pcServiceTier = "fast";
  CHECK_EQ(bf_acp_build_cmd(&stReq, &stSpec), DM_INVALID);

  /* Codex accepts fast service_tier */
  memset(&stReq, 0, sizeof(stReq));
  stReq.pcVendor = "codex";
  stReq.pcServiceTier = "fast";
  CHECK_EQ(bf_acp_build_cmd(&stReq, &stSpec), DM_OK);
  CHECK_STR_EQ(stSpec.acServiceTier, "fast");

  printf("  [PASS] test_agy_preservation_invariants\n");
  return 0;
}

static int test_codex_nested_rollout_lookup(void)
{
  char acTmpBase[512];
  size_t uTmpLen = sizeof(acTmpBase);
  char acRoot[640];
  char acOldDir[768];
  char acNewDir[768];
  char acOldFile[896];
  char acNewFile[896];
  char acFlatFile[896];
  char acResolved[1024];
  const char *pcPayload = "{\"type\":\"compacted\"}\n";

  CHECK_EQ(dm_os_tmpdir(acTmpBase, &uTmpLen), 0);
  (void)snprintf(acRoot, sizeof(acRoot), "%s/bf687_rollout_test_%llu", acTmpBase,
                 (unsigned long long)bf_now_mono_ms());
  (void)dm_fs_rm_rf(acRoot);

  (void)snprintf(acOldDir, sizeof(acOldDir), "%s/sessions/2026/12/20", acRoot);
  (void)snprintf(acNewDir, sizeof(acNewDir), "%s/sessions/2026/12/25", acRoot);
  CHECK_EQ(dm_fs_mkdir_p(acOldDir, 0755), DM_OK);
  CHECK_EQ(dm_fs_mkdir_p(acNewDir, 0755), DM_OK);

  (void)snprintf(acOldFile, sizeof(acOldFile), "%s/rollout-2026-12-20T09-00-00-thr_bf687_abc.jsonl",
                 acOldDir);
  (void)snprintf(acNewFile, sizeof(acNewFile), "%s/rollout-2026-12-25T10-30-00-thr_bf687_abc.jsonl",
                 acNewDir);
  CHECK_EQ(dm_fs_write_atomic(acOldFile, pcPayload, strlen(pcPayload), 0644), DM_OK);
  CHECK_EQ(dm_fs_write_atomic(acNewFile, pcPayload, strlen(pcPayload), 0644), DM_OK);

  /* Nested YYYY/MM/DD picks newest date rollout */
  {
    char acSessRoot[700];
    (void)snprintf(acSessRoot, sizeof(acSessRoot), "%s/sessions", acRoot);
    CHECK_EQ(bf_acp_adapter_codex_find_rollout(acSessRoot, "thr_bf687_abc", acResolved,
                                               sizeof(acResolved)),
             DM_TRUE);
    CHECK_STR_EQ(acResolved, acNewFile);

    /* Legacy flat <threadId>.jsonl fallback still works */
    (void)snprintf(acFlatFile, sizeof(acFlatFile), "%s/thr_legacy_flat.jsonl", acSessRoot);
    CHECK_EQ(dm_fs_write_atomic(acFlatFile, pcPayload, strlen(pcPayload), 0644), DM_OK);
    CHECK_EQ(bf_acp_adapter_codex_find_rollout(acSessRoot, "thr_legacy_flat", acResolved,
                                               sizeof(acResolved)),
             DM_TRUE);
    CHECK_STR_EQ(acResolved, acFlatFile);

    /* Missing thread returns DM_FALSE */
    CHECK_EQ(bf_acp_adapter_codex_find_rollout(acSessRoot, "thr_missing_xyz", acResolved,
                                               sizeof(acResolved)),
             DM_FALSE);
  }

  (void)dm_fs_rm_rf(acRoot);
  printf("  [PASS] test_codex_nested_rollout_lookup\n");
  return 0;
}

static int test_codex_rollout_path_traversal_guard(void)
{
  char acTmpBase[512];
  size_t uTmpLen = sizeof(acTmpBase);
  char acRoot[640];
  char acSessRoot[700];
  char acOutsideFile[768];
  char acResolved[1024];
  const char *pcPayload = "{\"secret\":\"must_never_escape\"}\n";
  const char *apcBadIDs[] = {"../outside_secret",
                             "..\\outside_secret",
                             "2026/12/25/rollout-foo",
                             "2026\\12\\25\\rollout-foo",
                             "thr..evil",
                             ".",
                             "..",
                             "thr_ctrl\nid",
                             "thr_ctrl\x01id",
                             ""};
  size_t uI = 0u;

  CHECK_EQ(dm_os_tmpdir(acTmpBase, &uTmpLen), 0);
  (void)snprintf(acRoot, sizeof(acRoot), "%s/bf687_trav_test_%llu", acTmpBase,
                 (unsigned long long)bf_now_mono_ms());
  (void)dm_fs_rm_rf(acRoot);
  (void)snprintf(acSessRoot, sizeof(acSessRoot), "%s/sessions", acRoot);
  CHECK_EQ(dm_fs_mkdir_p(acSessRoot, 0755), DM_OK);
  (void)snprintf(acOutsideFile, sizeof(acOutsideFile), "%s/outside_secret.jsonl", acRoot);
  CHECK_EQ(dm_fs_write_atomic(acOutsideFile, pcPayload, strlen(pcPayload), 0644), DM_OK);

  for (uI = 0u; uI < (sizeof(apcBadIDs) / sizeof(apcBadIDs[0])); uI++)
  {
    acResolved[0] = 'X';
    acResolved[1] = '\0';
    CHECK_EQ(bf_acp_adapter_codex_find_rollout(acSessRoot, apcBadIDs[uI], acResolved,
                                               sizeof(acResolved)),
             DM_FALSE);
    CHECK_EQ(acResolved[0], '\0');
  }

  (void)dm_fs_rm_rf(acRoot);
  printf("  [PASS] test_codex_rollout_path_traversal_guard\n");
  return 0;
}

static int test_codex_window_and_compaction_guards(void)
{
  bf_acp_context_window_res_st stWin;
  bf_acp_compaction_eval_st stComp;
  bf_acp_slot_st stSlot;

  /* 1. Native modelContextWindow (258400) NEVER overwritten by 400K/520K fallback */
  CHECK_EQ(bf_acp_adapter_resolve_context_window("codex", 258400u, DM_FALSE, 400000u, &stWin),
           DM_TRUE);
  CHECK_EQ(stWin.u64EffectiveWindow, 258400u);
  CHECK_EQ(stWin.bIsNative, DM_TRUE);
  CHECK_EQ(stWin.bWindowKnown, DM_TRUE);

  /* 2. Explicit zero window returns unknown (no catalog fallback overwrite) */
  CHECK_EQ(bf_acp_adapter_resolve_context_window("codex", 0u, DM_TRUE, 400000u, &stWin), DM_FALSE);
  CHECK_EQ(stWin.u64EffectiveWindow, 0u);
  CHECK_EQ(stWin.bIsNative, DM_FALSE);
  CHECK_EQ(stWin.bWindowKnown, DM_FALSE);

  /* 3. Absent native window falls back cleanly to catalog, then policy default */
  CHECK_EQ(bf_acp_adapter_resolve_context_window("codex", 0u, DM_FALSE, 272000u, &stWin), DM_TRUE);
  CHECK_EQ(stWin.u64EffectiveWindow, 272000u);
  CHECK_EQ(stWin.bIsNative, DM_FALSE);

  CHECK_EQ(bf_acp_adapter_resolve_context_window("codex", 0u, DM_FALSE, 0u, &stWin), DM_TRUE);
  CHECK_EQ(stWin.u64EffectiveWindow, 400000u);
  CHECK_EQ(stWin.bIsNative, DM_FALSE);

  /* 4. Codex compaction_zero_tokens_is_unknown: after_tokens==0 -> bContextKnown=FALSE */
  bf_acp_adapter_eval_post_compaction("codex", 2u, 0u, &stComp);
  CHECK_EQ(stComp.u32NextCompactCount, 3u);
  CHECK_EQ(stComp.bContextKnown, DM_FALSE);
  CHECK_EQ(stComp.bShouldShift, DM_FALSE);

  /* 5. Codex compaction reaching max_native_compactions_before_shift (5) triggers shift */
  bf_acp_adapter_eval_post_compaction("codex", 4u, 0u, &stComp);
  CHECK_EQ(stComp.u32NextCompactCount, 5u);
  CHECK_EQ(stComp.bContextKnown, DM_FALSE);
  CHECK_EQ(stComp.bShouldShift, DM_TRUE);

  /* 6. AGY post-compaction with 0 tokens still keeps bContextKnown=TRUE (AGY policy) */
  bf_acp_adapter_eval_post_compaction("agy", 1u, 0u, &stComp);
  CHECK_EQ(stComp.u32NextCompactCount, 2u);
  CHECK_EQ(stComp.bContextKnown, DM_TRUE);
  CHECK_EQ(stComp.bShouldShift, DM_FALSE);

  /* 7. Watermark integration clears bHasContextThisTurn when Codex compaction has 0 tokens */
  memset(&stSlot, 0, sizeof(stSlot));
  bf_acp__copy_str(stSlot.acVendor, sizeof(stSlot.acVendor), "codex");
  stSlot.bHasContextThisTurn = DM_TRUE;
  stSlot.u32CompactCount = 1u;
  bf_acp__watermark_on_compaction_done(&stSlot, 0u);
  CHECK_EQ(stSlot.u32CompactCount, 2u);
  CHECK_EQ(stSlot.bHasContextThisTurn, DM_FALSE);

  /* 8. Guard launch delegation: Codex strips conflicting multi_agent=true, OpenCode sets env */
  {
    char acExtra[512];
    char acEnv[256];
    bf_acp__guard_resolve_launch("codex", DM_TRUE, "-c features.multi_agent=true --foo bar",
                                 acExtra, sizeof(acExtra), acEnv, sizeof(acEnv));
    CHECK(NULL != strstr(acExtra, "features.multi_agent=false"));
    CHECK(NULL == strstr(acExtra, "features.multi_agent=true"));
    CHECK(NULL != strstr(acExtra, "--foo bar"));
    CHECK_STR_EQ(acEnv, "");

    bf_acp__guard_resolve_launch("opencode", DM_TRUE, "--flag", acExtra, sizeof(acExtra), acEnv,
                                 sizeof(acEnv));
    CHECK_STR_EQ(acExtra, "--flag");
    CHECK(NULL != strstr(acEnv, "OPENCODE_CONFIG_CONTENT="));
  }

  printf("  [PASS] test_codex_window_and_compaction_guards\n");
  return 0;
}

int main(void)
{
  size_t uLeaked = 0u;
  int iRc = 0;

  dm_mem_tag_init();

  if (0 == iRc)
    iRc = test_declarative_caps_and_dispatch();
  if (0 == iRc)
    iRc = test_agy_preservation_invariants();
  if (0 == iRc)
    iRc = test_codex_nested_rollout_lookup();
  if (0 == iRc)
    iRc = test_codex_rollout_path_traversal_guard();
  if (0 == iRc)
    iRc = test_codex_window_and_compaction_guards();

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", uLeaked);
    return 1;
  }
  if (0 == iRc)
  {
    printf("[PASS] test_bf693_687_harness_adapters (all tests passed, 0B leaked)\n");
  }
  return iRc;
}
