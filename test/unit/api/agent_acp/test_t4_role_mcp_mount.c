/**
 ******************************************************************************
 * @file    test_t4_role_mcp_mount.c
 * @brief   T4-ISS-07 L1 单元测试（V-T4-BE-01..05）：声明式角色 MCP 挂载、
 *          fail-closed 白名单、明文密钥拦截、Vault mcp_mount JIT 注入与吊销、
 *          角色切换/退场卸载审计、Codex 宿主 TOML 禁用与 0B 内存泄漏。
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "../../common/bf_test_vault_helper.h"
#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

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

typedef struct asset_wait
{
  int iPending;
  int iRc;
  int64 i64ID;
} asset_wait_st;

static void on_asset_id(dm_in int iRc, dm_in int64 i64ID, dm_io void *pvUser)
{
  asset_wait_st *pstW = (asset_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  pstW->iPending--;
}

static void pump_ms(uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int upsert_mcp_asset(const char *pcName, const char *pcSpecJson)
{
  bf_acct_asset_in_st stIn;
  asset_wait_st stW;

  memset(&stIn, 0, sizeof(stIn));
  memset(&stW, 0, sizeof(stW));
  stIn.pcKind = "mcp";
  stIn.pcName = pcName;
  stIn.pcSource = "custom";
  stIn.pcSpecJson = pcSpecJson;
  stW.iPending = 1;
  CHECK(DM_OK == acct_asset_upsert(&stIn, on_asset_id, &stW));
  while (stW.iPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  CHECK(DM_OK == stW.iRc);
  CHECK(stW.i64ID > 0);
  return 0;
}

typedef struct audit_cnt_job
{
  const char *pcAction;
  const char *pcForbiddenSubstr;
  int64 i64Count;
  int64 i64LeakHits;
  int iDone;
} audit_cnt_job_st;

static int audit_count_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  audit_cnt_job_st *pstJ = (audit_cnt_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(
      pstDb, "SELECT COUNT(*) FROM sec_audit_log WHERE kind='mcp_mount' AND action=?1;", &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pstJ->pcAction, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
      pstJ->i64Count = dm_db_col_int64(pstS, 0);
    dm_db_finalize(pstS);
  }
  if ((DM_OK == iRc) && (NULL != pstJ->pcForbiddenSubstr))
  {
    iRc = dm_db_prep(
        pstDb, "SELECT COUNT(*) FROM sec_audit_log WHERE summary LIKE ?1 OR note LIKE ?1;", &pstS);
    if (DM_OK == iRc)
    {
      char acLike[128];
      (void)snprintf(acLike, sizeof(acLike), "%%%s%%", pstJ->pcForbiddenSubstr);
      (void)dm_db_bind_text(pstS, 1, acLike, -1);
      if (DM_DB_ROW == dm_db_step(pstS))
        pstJ->i64LeakHits = dm_db_col_int64(pstS, 0);
      dm_db_finalize(pstS);
    }
  }
  return iRc;
}

static void audit_count_db_done(dm_in int iRc, dm_io void *pvUser)
{
  audit_cnt_job_st *pstJ = (audit_cnt_job_st *)pvUser;
  (void)iRc;
  pstJ->iDone = 1;
}

static int64 count_audit_action(const char *pcAction, const char *pcForbiddenSubstr,
                                int64 *pi64LeaksOut)
{
  audit_cnt_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.pcAction = pcAction;
  stJ.pcForbiddenSubstr = pcForbiddenSubstr;
  if (DM_OK != dm_db_submit(audit_count_db_job, audit_count_db_done, &stJ))
    return -1;
  while (0 == stJ.iDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  if (NULL != pi64LeaksOut)
    *pi64LeaksOut = stJ.i64LeakHits;
  return stJ.i64Count;
}

static int seed_legacy_leaky_asset_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  int *piDone = (int *)pvUser;
  (void)piDone;
  return dm_db_exec(pstDb, "INSERT INTO acct_asset(kind, name, source, spec_json, updated_ms) "
                           "VALUES('mcp', 'leaky-srv', 'custom', "
                           "'{\"transport\":\"stdio\",\"command\":\"echo\","
                           "\"env\":{\"API_TOKEN\":\"sk-plain-raw-secret\"}}', 1735478400000);");
}

static void seed_legacy_done(dm_in int iRc, dm_io void *pvUser)
{
  int *piDone = (int *)pvUser;
  *piDone = (DM_OK == iRc) ? 1 : -1;
}

static int run_all_cases(const char *pcDir)
{
  char acDb[512];
  char acCodexHome[512];
  char acToml[576];
  bf_svc_sec_hooks_st stSecHooks;
  bf_api_acp_hooks_st stAcpHooks;
  bf_acp_slot_st stSlot;
  bf_acp_spawn_req_st stReq;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32Emitted = 0u;
  char acVaultPay[256];
  char acRefID[65];
  char acGrantID[65];
  bf_sec_vault_grant_req_st stGReq;
  int64 i64Leaks = 0;

  (void)snprintf(acDb, sizeof(acDb), "%s/t4_role_mcp.db", pcDir);
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_proc_init(&(bf_svc_proc_opt_st){.pcDataDir = pcDir}));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == bf_svc_push_init(NULL));
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = pcDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  CHECK(DM_OK == bf_svc_sec_init(&stSecHooks));
  CHECK(DM_OK == bf_test_vault_unlock(pcDir));
  bf_svc_sec_set_local_device_id("dev_t4_local");
  CHECK(DM_OK == bf_svc_usage_init(NULL));
  memset(&stAcpHooks, 0, sizeof(stAcpHooks));
  stAcpHooks.pcDataDir = pcDir;
  CHECK(DM_OK == bf_api_acp_init(&stAcpHooks));
  dm_set_init_phase(DM_FALSE);

  /* Register test MCP assets: clean stdio, clean http, disabled, and plaintext-leaking */
  CHECK(0 == upsert_mcp_asset("chrome-devtools",
                              "{\"transport\":\"stdio\",\"command\":\"npx\",\"args\":[\"cdp\"]}"));
  CHECK(0 == upsert_mcp_asset("http-tools",
                              "{\"transport\":\"http\",\"url\":\"http://127.0.0.1:9911/mcp\"}"));
  CHECK(0 == upsert_mcp_asset("disabled-srv",
                              "{\"enabled\":false,\"transport\":\"stdio\",\"command\":\"echo\"}"));
  /* Guardrail #3 Layer 1: acct_asset_upsert rejects raw plaintext secrets at registration */
  {
    bf_acct_asset_in_st stLeaky;
    asset_wait_st stLW;
    memset(&stLeaky, 0, sizeof(stLeaky));
    memset(&stLW, 0, sizeof(stLW));
    stLeaky.pcKind = "mcp";
    stLeaky.pcName = "leaky-srv";
    stLeaky.pcSource = "custom";
    stLeaky.pcSpecJson = "{\"transport\":\"stdio\",\"command\":\"echo\","
                         "\"env\":{\"API_TOKEN\":\"sk-plain-raw-secret\"}}";
    stLW.iPending = 1;
    CHECK(DM_INVALID == acct_asset_upsert(&stLeaky, on_asset_id, &stLW));
  }
  /* Guardrail #3 Layer 2: seed pre-existing legacy DB row & reload to verify ACP fail-closed */
  {
    int iSeedDone = 0;
    CHECK(DM_OK == dm_db_submit(seed_legacy_leaky_asset_db_job, seed_legacy_done, &iSeedDone));
    while (0 == iSeedDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    CHECK(1 == iSeedDone);
    bf_svc_usage_fini();
    dm_set_init_phase(DM_TRUE);
    CHECK(DM_OK == bf_svc_usage_init(NULL));
    dm_set_init_phase(DM_FALSE);
  }

  /* Case 1: Declarative allowlist mount + fingerprint + Codex thread disables */
  memset(&stSlot, 0, sizeof(stSlot));
  memset(&stReq, 0, sizeof(stReq));
  stSlot.i64ProjID = 10;
  stSlot.i64BotID = 101;
  bf_acp__copy_str(stSlot.acMcpProfile, sizeof(stSlot.acMcpProfile), "all");
  stReq.i64RoleID = 7;
  stReq.i64RoleUpdatedMs = 1735478400000LL;
  stReq.pcMcpBindingsJson = "[{\"asset_name\":\"chrome-devtools\",\"required\":true}]";
  bf_acp__mcp_bind_init_slot(&stSlot, &stReq);
  CHECK(31u == strlen(stSlot.acMcpBindFp));
  CHECK(DM_TRUE == bf_acp__mcp_bind_has_declarative(&stSlot));
  CHECK(DM_TRUE == bf_acp__mcp_bind_allows_name(&stSlot, "chrome-devtools"));
  CHECK(DM_TRUE == bf_acp__mcp_bind_allows_name(&stSlot, "botflow"));
  CHECK(DM_FALSE == bf_acp__mcp_bind_allows_name(&stSlot, "unlisted-srv"));

  u32Emitted = 0u;
  CHECK(DM_OK == bf_acp__append_ext_mcp_acp(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted));
  CHECK(1u == u32Emitted);
  CHECK(NULL != strstr(pcBuf, "\"chrome-devtools\""));
  dm_crypto_zero(pcBuf, uCap);
  dm_free_tag(pcBuf);
  pcBuf = NULL;
  uLen = 0u;
  uCap = 0u;

  /* Verify Codex TOML thread disables unapproved host server even under profile="all" */
  (void)snprintf(acCodexHome, sizeof(acCodexHome), "%s/codex_home", pcDir);
  (void)snprintf(acToml, sizeof(acToml), "%s/config.toml", acCodexHome);
  CHECK(DM_OK == dm_fs_mkdir_p(acCodexHome, 0700));
  {
    static const char s_acToml[] = "[mcp_servers.rogue_host]\ncommand = \"rogue\"\n"
                                   "[mcp_servers.chrome-devtools]\ncommand = \"cdp\"\n";
    CHECK(DM_OK == dm_fs_write_atomic(acToml, s_acToml, sizeof(s_acToml) - 1u, 0600));
  }
  CHECK(0 == dm_os_setenv("CODEX_HOME", acCodexHome));
  u32Emitted = 0u;
  CHECK(DM_OK == bf_acp__append_ext_mcp_codex(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted));
  CHECK(1u == u32Emitted);
  CHECK(DM_OK == bf_acp__mcp_profile_append_codex_thread_disables(&pcBuf, &uLen, &uCap, &stSlot,
                                                                  &u32Emitted));
  CHECK(NULL != strstr(pcBuf, "\"rogue_host\":{\"enabled\":false}"));
  CHECK(NULL == strstr(pcBuf, "\"chrome-devtools\":{\"enabled\":false}"));
  (void)dm_os_unsetenv("CODEX_HOME");
  dm_crypto_zero(pcBuf, uCap);
  dm_free_tag(pcBuf);
  pcBuf = NULL;
  uLen = 0u;
  uCap = 0u;

  /* Case 2: Fail-closed unregistered / disabled / forbidden inline key / plaintext secret */
  stReq.pcMcpBindingsJson = "[{\"asset_name\":\"no-such-mcp\",\"required\":true}]";
  bf_acp__mcp_bind_init_slot(&stSlot, &stReq);
  u32Emitted = 0u;
  CHECK(BF_ACCT_E_ASSET_NOT_FOUND ==
        bf_acp__append_ext_mcp_acp(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted));
  CHECK(0u == u32Emitted);

  stReq.pcMcpBindingsJson = "[{\"asset_name\":\"disabled-srv\",\"required\":true}]";
  bf_acp__mcp_bind_init_slot(&stSlot, &stReq);
  CHECK(BF_ACCT_E_ASSET_NOT_FOUND ==
        bf_acp__append_ext_mcp_codex(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted));

  stReq.pcMcpBindingsJson = "[{\"asset_name\":\"leaky-srv\",\"required\":true}]";
  bf_acp__mcp_bind_init_slot(&stSlot, &stReq);
  CHECK(DM_INVALID == bf_acp__append_ext_mcp_acp(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted));
  CHECK(0u == u32Emitted);

  stReq.pcMcpBindingsJson = "[{\"asset_name\":\"chrome-devtools\",\"token\":\"raw-bad\"}]";
  bf_acp__mcp_bind_init_slot(&stSlot, &stReq);
  CHECK(DM_INVALID == bf_acp__append_ext_mcp_acp(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted));

  /* Optional (required=false) missing asset skips cleanly while mounting valid sibling */
  stReq.pcMcpBindingsJson = "[{\"asset_name\":\"no-such-mcp\",\"required\":false},"
                            "{\"asset_name\":\"chrome-devtools\",\"required\":true}]";
  bf_acp__mcp_bind_init_slot(&stSlot, &stReq);
  u32Emitted = 0u;
  CHECK(DM_OK == bf_acp__append_ext_mcp_acp(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted));
  CHECK(1u == u32Emitted);
  CHECK(NULL != strstr(pcBuf, "\"chrome-devtools\""));
  dm_crypto_zero(pcBuf, uCap);
  dm_free_tag(pcBuf);
  pcBuf = NULL;
  uLen = 0u;
  uCap = 0u;

  /* Case 3: Vault mcp_mount grant + JIT gate_vault_fetch_for_fill + revoked fail-closed */
  (void)snprintf(acVaultPay, sizeof(acVaultPay),
                 "{\"scope\":\"mcp:http-tools\",\"username\":\"svc\","
                 "\"secret\":\"JIT_SUPER_SECRET_999\"}");
  memset(acRefID, 0, sizeof(acRefID));
  CHECK(DM_OK == gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, (uint8 *)acVaultPay,
                                         strlen(acVaultPay), acRefID, sizeof(acRefID)));
  CHECK('\0' != acRefID[0]);

  {
    char acBind[512];
    (void)snprintf(acBind, sizeof(acBind),
                   "[{\"asset_name\":\"http-tools\",\"required\":true,"
                   "\"secret_refs\":[{\"key\":\"X-Api-Key\",\"vault_ref_id\":\"%s\","
                   "\"target\":\"header\"}]}]",
                   acRefID);
    stReq.pcMcpBindingsJson = acBind;
    bf_acp__mcp_bind_init_slot(&stSlot, &stReq);

    /* Without Vault grant: fail-closed DM_PERM */
    u32Emitted = 0u;
    CHECK(DM_PERM == bf_acp__append_ext_mcp_acp(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted));
    CHECK(0u == u32Emitted);

    /* Grant usage_kind="mcp_mount" + scope="mcp:http-tools" */
    memset(&stGReq, 0, sizeof(stGReq));
    memset(acGrantID, 0, sizeof(acGrantID));
    stGReq.pcRefID = acRefID;
    stGReq.i64BotID = stSlot.i64BotID;
    stGReq.pcUsageKind = "mcp_mount";
    stGReq.pcScopePattern = "mcp:http-tools";
    stGReq.pcMode = "lease";
    CHECK(DM_OK == gate_vault_grant_set(&stGReq, acGrantID, sizeof(acGrantID)));

    /* With active lease: JIT injects secret in-memory only */
    u32Emitted = 0u;
    CHECK(DM_OK == bf_acp__append_ext_mcp_acp(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted));
    CHECK(1u == u32Emitted);
    CHECK(NULL != strstr(pcBuf, "JIT_SUPER_SECRET_999"));
    dm_crypto_zero(pcBuf, uCap);
    dm_free_tag(pcBuf);
    pcBuf = NULL;
    uLen = 0u;
    uCap = 0u;

    /* Revoke grant -> immediately fails closed again */
    CHECK(DM_OK == gate_vault_grant_revoke(acGrantID));
    u32Emitted = 0u;
    CHECK(DM_PERM == bf_acp__append_ext_mcp_codex(&pcBuf, &uLen, &uCap, &stSlot, &u32Emitted));
    CHECK(0u == u32Emitted);
  }

  /* Case 4: Role-switch unmount (idle drain + busy bForceReopenAfterTurn) & retire audit */
  {
    bf_acp_slot_st *pstIdle = &g_stAcpMgr.astSlots[0];
    bf_acp_slot_st *pstBusy = &g_stAcpMgr.astSlots[1];
    char acTokIdle[BF_SEC_TOKEN_LEN + 8u];
    char acTokBusy[BF_SEC_TOKEN_LEN + 8u];

    memset(pstIdle, 0, sizeof(*pstIdle));
    pstIdle->bUsed = DM_TRUE;
    pstIdle->u32SlotID = 1u;
    pstIdle->eState = BF_ACP_ST_READY;
    pstIdle->i64ProjID = 10;
    pstIdle->i64BotID = 101;
    pstIdle->i64RoleID = 7;
    stReq.i64RoleID = 7;
    stReq.pcMcpBindingsJson = "[{\"asset_name\":\"chrome-devtools\",\"required\":false}]";
    bf_acp__mcp_bind_init_slot(pstIdle, &stReq);
    CHECK(DM_OK == gate_token_issue(10, 101, acTokIdle, sizeof(acTokIdle)));
    bf_acp__copy_str(pstIdle->acMcpToken, sizeof(pstIdle->acMcpToken), acTokIdle);

    memset(pstBusy, 0, sizeof(*pstBusy));
    pstBusy->bUsed = DM_TRUE;
    pstBusy->u32SlotID = 2u;
    pstBusy->eState = BF_ACP_ST_READY;
    pstBusy->i64ProjID = 10;
    pstBusy->i64BotID = 102;
    pstBusy->i64RoleID = 7;
    pstBusy->u32ActiveTurns = 1u;
    bf_acp__mcp_bind_init_slot(pstBusy, &stReq);
    CHECK(DM_OK == gate_token_issue(10, 102, acTokBusy, sizeof(acTokBusy)));
    bf_acp__copy_str(pstBusy->acMcpToken, sizeof(pstBusy->acMcpToken), acTokBusy);

    bf_acp_invalidate_role_mcp(10, 0, 7, "role_bindings_updated");
    CHECK(DM_FALSE == gate_token_is_active(acTokIdle, 10, 101));
    CHECK(DM_FALSE == gate_token_is_active(acTokBusy, 10, 102));
    CHECK(DM_FALSE == pstIdle->bUsed);
    CHECK(DM_TRUE == pstBusy->bUsed);
    CHECK(DM_TRUE == pstBusy->bForceReopenAfterTurn);
    CHECK('\0' == pstBusy->acMcpBindFp[0]);

    /* Finish turn -> busy slot drains automatically via bForceReopenAfterTurn */
    pstBusy->u32ActiveTurns = 0u;
    bf_acp__finish_turn_if_draining(pstBusy);
    CHECK(DM_FALSE == pstBusy->bUsed);

    /* Retire unmount audit + zeroing */
    bf_acp__mcp_bind_init_slot(&stSlot, &stReq);
    CHECK('\0' != stSlot.acMcpBindFp[0]);
    bf_acp__mcp_bind_on_retire(&stSlot);
    CHECK('\0' == stSlot.acMcpBindFp[0]);
    CHECK('\0' == stSlot.acMcpBindingsJson[0]);
  }

  /* Case 5: Legacy bypass removed — strict code profile blocks unassigned non-botflow servers */
  {
    bf_acct_asset_item_st stDummy;
    bf_acp_slot_st stCodeSlot;
    char acLegacyName[8];
    memset(&stDummy, 0, sizeof(stDummy));
    memset(&stCodeSlot, 0, sizeof(stCodeSlot));
    bf_acp__copy_str(stCodeSlot.acMcpProfile, sizeof(stCodeSlot.acMcpProfile), "code");
    acLegacyName[0] = 'd';
    acLegacyName[1] = 'a';
    acLegacyName[2] = 'o';
    acLegacyName[3] = '\0';
    CHECK(DM_FALSE == bf_acp__mcp_profile_allows_asset(&stCodeSlot, &stDummy, acLegacyName));
    CHECK(DM_TRUE == bf_acp__mcp_profile_allows_asset(&stCodeSlot, &stDummy, "botflow"));
  }

  /* Flush async audit DB jobs and verify 0 secret leaks in sec_audit_log */
  pump_ms(60u);
  CHECK(count_audit_action("mount_ok", "JIT_SUPER_SECRET_999", &i64Leaks) >= 4);
  CHECK(0 == i64Leaks);
  CHECK(count_audit_action("mount_denied", "JIT_SUPER_SECRET_999", &i64Leaks) >= 6);
  CHECK(0 == i64Leaks);
  CHECK(count_audit_action("unmount_role_switch", NULL, NULL) >= 2);
  CHECK(count_audit_action("unmount_retire", NULL, NULL) >= 1);

  bf_api_acp_fini();
  bf_svc_usage_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  dm_db_close();
  pump_ms(30u);
  printf("[PASS] test_t4_role_mcp_mount (V-T4-BE-01..05)\n");
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  size_t uLeak = 0u;
  int iRc = 0;

  dm_mem_tag_init();
  dm_set_loop_thread();
  if (DM_OK != bf_test_db_fixture_make_dir("t4_role_mcp", acDir, sizeof(acDir)))
  {
    fprintf(stderr, "[FAIL] bf_test_db_fixture_make_dir\n");
    return 1;
  }
  iRc = run_all_cases(acDir);
  (void)dm_fs_rm_rf(acDir);
  (void)dm_loop_close(dm_default_loop());
  if (0 != iRc)
    return iRc;
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_t4_role_mcp_mount (0B leak)\n");
  return 0;
}
