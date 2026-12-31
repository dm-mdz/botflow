/**
 ******************************************************************************
 * @file    test_bf924_l1_sql_decouple.c
 * @brief   BF-924 Option A L1 SQL=0 (bf_sync_ref_resolver_vtbl_st) & bProjectScoped
 *          privacy gate unit tests:
 *          1. sec_sync & usage_sync route all L2 FK UID/ID/exists/orphan-prune
 *             lookups via injected bf_sync_ref_resolver_vtbl_st (both real L2
 *             resolvers and counting spy wrapper) and gracefully handle NULL.
 *          2. bProjectScoped flag is the sole SSOT for project-scoped privacy
 *             gating (all 13 entities + custom entity; global & flag=false bypass).
 ******************************************************************************
 */

#include <dm.h>
#include <dm/adapter.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include "biz/chat/bf_biz_chat.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "common/bf_sync_ref_resolver.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_priv.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/usage/bf_svc_usage.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                              \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

extern bool_t bf_ws_sync_ref_proj_db(dm_db_st *pstDb, int iOp, int64 i64LocalID, const char *pcUid,
                                     char *pcUidOut, size_t uCap, int64 *pi64LocalIdOut);
extern bool_t bf_chat_sync_ref_db(dm_db_st *pstDb, bf_sync_ref_kind_et eKind, int iOp,
                                  int64 i64LocalID, const char *pcUid, char *pcUidOut, size_t uCap,
                                  int64 *pi64LocalIdOut);
extern bool_t bf_task_sync_ref_db(dm_db_st *pstDb, int iOp, int64 i64LocalID, const char *pcUid,
                                  char *pcUidOut, size_t uCap, int64 *pi64LocalIdOut);

typedef struct spy_counts
{
  uint32 u32Ready;
  uint32 u32UidById;
  uint32 u32IdByUid;
  uint32 u32Exists;
} spy_counts_st;

static spy_counts_st g_stSpy;

static bool_t spy__dispatch(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind, dm_in int iOp,
                            dm_in int64 i64Id, dm_in const char *pcUid, dm_out char *pcUidOut,
                            dm_in size_t uCap, dm_out int64 *pi64IdOut)
{
  if (BF_SYNC_REF_PROJ == eKind)
  {
    return bf_ws_sync_ref_proj_db(pstDb, iOp, i64Id, pcUid, pcUidOut, uCap, pi64IdOut);
  }
  if (BF_SYNC_REF_TASK == eKind)
  {
    return bf_task_sync_ref_db(pstDb, iOp, i64Id, pcUid, pcUidOut, uCap, pi64IdOut);
  }
  return bf_chat_sync_ref_db(pstDb, eKind, iOp, i64Id, pcUid, pcUidOut, uCap, pi64IdOut);
}

static bool_t spy__ready(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind)
{
  g_stSpy.u32Ready++;
  return spy__dispatch(pstDb, eKind, 0, 0, NULL, NULL, 0u, NULL);
}

static bool_t spy__uid_by_id(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                             dm_in int64 i64Id, dm_out char *pcUidOut, dm_in size_t uCap)
{
  g_stSpy.u32UidById++;
  return spy__dispatch(pstDb, eKind, 1, i64Id, NULL, pcUidOut, uCap, NULL);
}

static bool_t spy__id_by_uid(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                             dm_in const char *pcUid, dm_out int64 *pi64IdOut)
{
  g_stSpy.u32IdByUid++;
  return spy__dispatch(pstDb, eKind, 2, 0, pcUid, NULL, 0u, pi64IdOut);
}

static bool_t spy__exists(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind, dm_in int64 i64Id)
{
  g_stSpy.u32Exists++;
  return spy__dispatch(pstDb, eKind, 3, i64Id, NULL, NULL, 0u, NULL);
}

static const bf_sync_ref_resolver_vtbl_st g_stSpyVtbl = {
    spy__ready,
    spy__uid_by_id,
    spy__id_by_uid,
    spy__exists,
};

typedef struct db_wait
{
  int iPending;
  int iRc;
} db_wait_st;

static void on_db_done(dm_in int iRc, dm_io void *pvUser)
{
  db_wait_st *pstW = (db_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending--;
}

static int run_db_job(dm_in dm_db_job_fn pfJob)
{
  db_wait_st stW = {1, DM_OK};
  CHECK(DM_OK == dm_db_submit(pfJob, on_db_done, &stW));
  while (stW.iPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  return stW.iRc;
}

static void make_tmp_dir(dm_in const char *pcTag, dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[256] = "";
  size_t uSz = sizeof(acTmp);
  CHECK(0 == dm_os_tmpdir(acTmp, &uSz));
  (void)snprintf(pcOut, uCap, "%s/bf924_%s_%llu", acTmp, pcTag, (unsigned long long)dm_os_getpid());
  (void)dm_fs_rm_rf(pcOut);
  CHECK(0 == dm_fs_mkdir_p(pcOut, 0700));
}

static bool_t row_exists_by_text(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                 dm_in const char *pcVal)
{
  dm_stmt_st *pstS = NULL;
  bool_t bOk = DM_FALSE;
  if (DM_OK == dm_db_prep(pstDb, pcSql, &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcVal, -1);
    bOk = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
  }
  return bOk;
}

static int job_verify_sec_and_usage_with_vtbl(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__sync_entity_st *pstSec = sync__find_entity("sec_gate_pending");
  bf_sync_digest_st stDig;
  char *pcSecJson = NULL;
  char *pcUsageJson = NULL;
  char *pcBdgJson = NULL;
  dm_stmt_st *pstS = NULL;
  int64 i64P = 0, i64C = 0, i64B = 0, i64T = 0;

  (void)pvUser;
  CHECK((NULL != pstSec) && (NULL != pstSec->stReg.pfSerialize) &&
        (NULL != pstSec->stReg.pfApply) && (NULL != pstSec->stReg.pfDigest));

  /* Seed minimal L2 reference tables with local IDs (101, 202, 303, 404) */
  CHECK(DM_OK ==
        dm_db_exec(
            pstDb,
            "CREATE TABLE IF NOT EXISTS chat_proj(id INTEGER PRIMARY KEY, proj_uid TEXT UNIQUE);"
            "CREATE TABLE IF NOT EXISTS chat_conv(id INTEGER PRIMARY KEY, conv_uid TEXT UNIQUE);"
            "CREATE TABLE IF NOT EXISTS chat_bot(id INTEGER PRIMARY KEY, bot_uid TEXT UNIQUE);"
            "CREATE TABLE IF NOT EXISTS task_item(id INTEGER PRIMARY KEY, task_uid TEXT UNIQUE);"
            "INSERT OR REPLACE INTO chat_proj(id, proj_uid) VALUES(101, 'p_uid_101');"
            "INSERT OR REPLACE INTO chat_conv(id, conv_uid) VALUES(202, 'c_uid_202');"
            "INSERT OR REPLACE INTO chat_bot(id, bot_uid) VALUES(303, 'b_uid_303');"
            "INSERT OR REPLACE INTO task_item(id, task_uid) VALUES(404, 't_uid_404');"
            "INSERT INTO sec_gate_pending(todo_id,kind,status,proj_id,conv_id,bot_id,actor_bot_id,"
            "created_ms,updated_ms) VALUES('todo_valid','acp_perm','pending',101,202,303,303,1,1);"
            "INSERT INTO sec_gate_pending(todo_id,kind,status,proj_id,conv_id,bot_id,created_ms,"
            "updated_ms) VALUES('todo_orphan_ans','acp_perm','answered',999,202,303,1,2);"
            "INSERT INTO sec_gate_pending(todo_id,kind,status,proj_id,conv_id,bot_id,created_ms,"
            "updated_ms) VALUES('todo_orphan_pend','acp_perm','pending',999,202,303,1,2);"
            "INSERT INTO acct_usage(turn_id,turn_uid,proj_id,conv_id,bot_id,task_id,device_id,"
            "vendor,model,provider_id,input_tokens,output_tokens,cache_read_tokens,"
            "cache_creation_tokens,reasoning_tokens,cost_usd,ttft_ms,gen_ms,tps,data_source,"
            "created_ms) VALUES(7,'tu_924',101,202,303,404,'dev1','agy','m1',0,10,5,0,0,0,0.01,"
            "10,20,1.0,'acp',1000);"
            "INSERT INTO acct_budget(scope_type,scope_id,period,warn_usd,block_usd,warn_tokens,"
            "enabled,updated_ms) VALUES('project',101,'monthly',5.0,10.0,1000,1,1000);"));

  /* 1. sec_gate_pending serialize + digest + orphan prune via injected vtable */
  memset(&g_stSpy, 0, sizeof(g_stSpy));
  CHECK(DM_OK == pstSec->stReg.pfSerialize(pstDb, "todo_valid", &pcSecJson, pstSec->stReg.pvCtx));
  CHECK(NULL != pcSecJson);
  CHECK(NULL != strstr(pcSecJson, "\"proj_uid\":\"p_uid_101\""));
  CHECK(NULL != strstr(pcSecJson, "\"conv_uid\":\"c_uid_202\""));
  CHECK(NULL != strstr(pcSecJson, "\"bot_uid\":\"b_uid_303\""));
  CHECK(NULL != strstr(pcSecJson, "\"actor_bot_uid\":\"b_uid_303\""));
  dm_free_tag(pcSecJson);
  pcSecJson = NULL;
  CHECK(DM_NOT_FOUND ==
        pstSec->stReg.pfSerialize(pstDb, "todo_orphan_ans", &pcSecJson, pstSec->stReg.pvCtx));
  CHECK(NULL == pcSecJson);

  memset(&stDig, 0, sizeof(stDig));
  CHECK(DM_OK == pstSec->stReg.pfDigest(pstDb, &stDig, pstSec->stReg.pvCtx));
  CHECK(1u == stDig.u32LiveCount);
  CHECK((NULL != stDig.pcLiveUidsJson) && (NULL != strstr(stDig.pcLiveUidsJson, "todo_valid")));
  CHECK(NULL == strstr(stDig.pcLiveUidsJson, "todo_orphan_ans"));
  dm_free_tag(stDig.pcLiveUidsJson);

  sec__sync_prune_orphan_nonpending_db(pstDb);
  CHECK(DM_TRUE == row_exists_by_text(pstDb, "SELECT 1 FROM sec_gate_pending WHERE todo_id=?1;",
                                      "todo_valid"));
  CHECK(DM_FALSE == row_exists_by_text(pstDb, "SELECT 1 FROM sec_gate_pending WHERE todo_id=?1;",
                                       "todo_orphan_ans"));
  CHECK(DM_TRUE == row_exists_by_text(pstDb, "SELECT 1 FROM sec_gate_pending WHERE todo_id=?1;",
                                      "todo_orphan_pend"));

  /* 2. sec_gate_pending apply remaps remote IDs (5,6,7) -> local (101,202,303) & rejects unmapped
   */
  CHECK(
      DM_OK ==
      pstSec->stReg.pfApply(
          pstDb, "todo_remote_ok",
          "{\"todo_id\":\"todo_remote_ok\",\"kind\":\"acp_perm\",\"status\":\"pending\","
          "\"proj_id\":5,\"proj_uid\":\"p_uid_101\",\"conv_id\":6,\"conv_uid\":\"c_uid_202\","
          "\"bot_id\":7,\"bot_uid\":\"b_uid_303\",\"version\":1,\"created_ms\":2,\"updated_ms\":2}",
          pstSec->stReg.pvCtx));
  CHECK(DM_OK ==
        pstSec->stReg.pfApply(
            pstDb, "todo_remote_bad",
            "{\"todo_id\":\"todo_remote_bad\",\"kind\":\"acp_perm\",\"status\":\"pending\","
            "\"proj_id\":5,\"conv_id\":6,\"bot_id\":7,\"version\":1}",
            pstSec->stReg.pvCtx));
  CHECK(DM_OK == dm_db_prep(pstDb,
                            "SELECT proj_id, conv_id, bot_id FROM sec_gate_pending "
                            "WHERE todo_id='todo_remote_ok';",
                            &pstS));
  CHECK(DM_DB_ROW == dm_db_step(pstS));
  CHECK((101 == dm_db_col_int64(pstS, 0)) && (202 == dm_db_col_int64(pstS, 1)) &&
        (303 == dm_db_col_int64(pstS, 2)));
  dm_db_finalize(pstS);
  CHECK(DM_FALSE == row_exists_by_text(pstDb, "SELECT 1 FROM sec_gate_pending WHERE todo_id=?1;",
                                       "todo_remote_bad"));
  CHECK((g_stSpy.u32Ready > 0u) && (g_stSpy.u32UidById > 0u) && (g_stSpy.u32IdByUid > 0u) &&
        (g_stSpy.u32Exists > 0u));

  /* 3. usage_sync serialize & apply (acct_usage + acct_budget) via injected vtable */
  memset(&g_stSpy, 0, sizeof(g_stSpy));
  CHECK(DM_OK == usage_sync_usage_serialize_db(pstDb, "tu_924", &pcUsageJson));
  CHECK((NULL != pcUsageJson) && (NULL != strstr(pcUsageJson, "\"proj_uid\":\"p_uid_101\"")) &&
        (NULL != strstr(pcUsageJson, "\"conv_uid\":\"c_uid_202\"")) &&
        (NULL != strstr(pcUsageJson, "\"bot_uid\":\"b_uid_303\"")) &&
        (NULL != strstr(pcUsageJson, "\"task_uid\":\"t_uid_404\"")));
  dm_free_tag(pcUsageJson);
  CHECK(DM_OK == usage_sync_budget_serialize_db(pstDb, "project:101:monthly", &pcBdgJson));
  CHECK((NULL != pcBdgJson) && (NULL != strstr(pcBdgJson, "\"proj_uid\":\"p_uid_101\"")));
  dm_free_tag(pcBdgJson);

  CHECK(DM_OK == usage_sync_usage_apply_db(
                     pstDb, "tu_924_rem",
                     "{\"turn_id\":8,\"turn_uid\":\"tu_924_rem\",\"proj_id\":1,\"proj_uid\":"
                     "\"p_uid_101\",\"conv_id\":2,\"conv_uid\":\"c_uid_202\",\"bot_id\":3,"
                     "\"bot_uid\":\"b_uid_303\",\"task_id\":4,\"task_uid\":\"t_uid_404\","
                     "\"device_id\":\"dev2\",\"vendor\":\"agy\",\"model\":\"m1\","
                     "\"input_tokens\":1,\"output_tokens\":1,\"cost_usd\":0.01,\"created_ms\":9}"));
  CHECK(DM_OK == dm_db_prep(pstDb,
                            "SELECT proj_id, conv_id, bot_id, task_id FROM acct_usage "
                            "WHERE turn_uid='tu_924_rem';",
                            &pstS));
  CHECK(DM_DB_ROW == dm_db_step(pstS));
  i64P = dm_db_col_int64(pstS, 0);
  i64C = dm_db_col_int64(pstS, 1);
  i64B = dm_db_col_int64(pstS, 2);
  i64T = dm_db_col_int64(pstS, 3);
  dm_db_finalize(pstS);
  CHECK((101 == i64P) && (202 == i64C) && (303 == i64B) && (404 == i64T));

  CHECK(DM_OK == usage_sync_budget_apply_db(
                     pstDb, "project:9:daily",
                     "{\"scope_type\":\"project\",\"scope_id\":9,\"proj_uid\":\"p_uid_101\","
                     "\"period\":\"daily\",\"warn_usd\":2.0,\"block_usd\":4.0,\"enabled\":1,"
                     "\"updated_ms\":2000}"));
  CHECK(DM_TRUE ==
        row_exists_by_text(pstDb,
                           "SELECT 1 FROM acct_budget WHERE scope_type='project' AND scope_id=101 "
                           "AND period=?1;",
                           "daily"));
  CHECK((g_stSpy.u32UidById >= 5u) && (g_stSpy.u32IdByUid >= 5u));
  return DM_OK;
}

static int job_verify_null_vtbl_graceful(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf__sync_entity_st *pstSec = sync__find_entity("sec_gate_pending");
  bf_sync_digest_st stDig;
  char *pcJson = NULL;

  (void)pvUser;
  CHECK(NULL != pstSec);

  /* With NULL resolver: no crash, no false orphan prune, raw fallback works cleanly */
  CHECK(DM_OK ==
        dm_db_exec(pstDb,
                   "INSERT INTO sec_gate_pending(todo_id,kind,status,proj_id,conv_id,bot_id,"
                   "created_ms,updated_ms) VALUES('todo_null_res','acp_perm','answered',777,0,0,1,"
                   "2);"));
  sec__sync_prune_orphan_nonpending_db(pstDb);
  CHECK(DM_TRUE == row_exists_by_text(pstDb, "SELECT 1 FROM sec_gate_pending WHERE todo_id=?1;",
                                      "todo_null_res"));

  memset(&stDig, 0, sizeof(stDig));
  CHECK(DM_OK == pstSec->stReg.pfDigest(pstDb, &stDig, pstSec->stReg.pvCtx));
  CHECK((NULL != stDig.pcLiveUidsJson) && (NULL != strstr(stDig.pcLiveUidsJson, "todo_null_res")));
  dm_free_tag(stDig.pcLiveUidsJson);

  CHECK(DM_OK == pstSec->stReg.pfSerialize(pstDb, "todo_null_res", &pcJson, pstSec->stReg.pvCtx));
  CHECK(NULL != pcJson);
  dm_free_tag(pcJson);
  pcJson = NULL;

  CHECK(DM_OK == usage_sync_usage_serialize_db(pstDb, "tu_924", &pcJson));
  CHECK(NULL != pcJson);
  dm_free_tag(pcJson);
  return DM_OK;
}

static void tc_bf924_ref_resolver_sec_and_usage(void)
{
  char acDir[320], acDb[384];
  bf_svc_sec_hooks_st stSecHooks;

  make_tmp_dir("ref", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sync_init(NULL));
  bf_svc_sec_set_ref_resolver(&g_stSpyVtbl);
  bf_svc_usage_set_ref_resolver(&g_stSpyVtbl);
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  CHECK(DM_OK == bf_svc_sec_init(&stSecHooks));
  CHECK(DM_OK == bf_svc_usage_init(NULL));
  dm_set_init_phase(DM_FALSE);

  CHECK(DM_OK == run_db_job(job_verify_sec_and_usage_with_vtbl));

  /* Clear resolver to NULL and verify graceful fallback */
  bf_svc_sec_set_ref_resolver(NULL);
  bf_svc_usage_set_ref_resolver(NULL);
  CHECK(DM_OK == run_db_job(job_verify_null_vtbl_graceful));

  bf_svc_sec_flush_synced_events();
  bf_svc_usage_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-BF924-01 sec/usage ref resolver vtable + orphan prune + NULL fallback\n");
}

static int job_verify_privacy_flags(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  static const char *const s_apcProj13[13] = {
      "proj",          "role",       "group",           "bot",  "conv",
      "msg",           "mem_bot",    "task_batch",      "task", "task_decision",
      "task_schedule", "task_pause", "sec_gate_pending"};
  static const char *const s_apcGlob3[3] = {"mem_global", "global_rules", "sec_vault_item"};
  uint32 u32I = 0u;

  (void)pvUser;
  CHECK(DM_OK ==
        dm_db_exec(pstDb,
                   "CREATE TABLE IF NOT EXISTS dev_proj_sync_policy ("
                   " proj_uid TEXT PRIMARY KEY, sync_enabled INTEGER NOT NULL DEFAULT 1,"
                   " updated_ms INTEGER NOT NULL DEFAULT 0);"
                   "INSERT OR REPLACE INTO dev_proj_sync_policy(proj_uid,sync_enabled,updated_ms) "
                   "VALUES('proj_priv', 0, 1), ('proj_pub', 1, 1);"));

  /* 1. Verify all 13 real registered entities enforce privacy gate when sync_enabled=0 */
  for (u32I = 0u; u32I < 13u; u32I++)
  {
    bf__sync_entity_st *pstE = sync__find_entity(s_apcProj13[u32I]);
    const char *pcUid = (0 == strcmp(s_apcProj13[u32I], "proj")) ? "proj_priv" : "ent_priv_1";
    const char *pcPubUid = (0 == strcmp(s_apcProj13[u32I], "proj")) ? "proj_pub" : "ent_pub_1";
    CHECK(NULL != pstE);
    CHECK(DM_TRUE == sync__entity_is_project_scoped(pstE));
    CHECK(DM_FALSE == sync__proj_gate_allow_db(pstDb, pstE, pcUid, "{\"proj_uid\":\"proj_priv\"}"));
    CHECK(DM_TRUE ==
          sync__proj_gate_allow_db(pstDb, pstE, pcPubUid, "{\"proj_uid\":\"proj_pub\"}"));
  }

  /* 2. Global entities (bProjectScoped=DM_FALSE) bypass privacy gate */
  for (u32I = 0u; u32I < 3u; u32I++)
  {
    bf__sync_entity_st *pstE = sync__find_entity(s_apcGlob3[u32I]);
    CHECK(NULL != pstE);
    CHECK(DM_FALSE == sync__entity_is_project_scoped(pstE));
    CHECK(DM_TRUE == sync__proj_gate_allow_db(pstDb, pstE, "g1", "{\"proj_uid\":\"proj_priv\"}"));
  }

  /* 3. Custom entity with bProjectScoped=DM_TRUE is gated; bProjectScoped=DM_FALSE is not */
  {
    bf_sync_entity_reg_st stCustom;
    bf__sync_entity_st *pstC = NULL;
    memset(&stCustom, 0, sizeof(stCustom));
    stCustom.pcEntityType = "bf924_custom_proj";
    stCustom.u32SchemaVer = 1u;
    stCustom.bProjectScoped = DM_TRUE;
    CHECK(DM_OK == sync_register_entity(&stCustom));
    pstC = sync__find_entity("bf924_custom_proj");
    CHECK((NULL != pstC) && (DM_TRUE == sync__entity_is_project_scoped(pstC)));
    CHECK(DM_FALSE == sync__proj_gate_allow_db(pstDb, pstC, "c1", "{\"proj_uid\":\"proj_priv\"}"));
    CHECK(DM_TRUE == sync__proj_gate_allow_db(pstDb, pstC, "c2", "{\"proj_uid\":\"proj_pub\"}"));
  }
  return DM_OK;
}

static void tc_bf924_bproject_scoped_privacy_gate(void)
{
  char acDir[320], acDb[384];
  bf_svc_sec_hooks_st stSecHooks;

  make_tmp_dir("priv", acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sync_init(NULL));
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  CHECK(DM_OK == bf_svc_sec_init(&stSecHooks));
  CHECK(DM_OK == bf_biz_workspace_init(NULL));
  CHECK(DM_OK == bf_biz_chat_init(NULL));
  CHECK(DM_OK == bf_biz_task_init_with_defaults(NULL, NULL));
  dm_set_init_phase(DM_FALSE);

  CHECK(DM_OK == run_db_job(job_verify_privacy_flags));

  /* Verify hardcoded g_apcProjectScopedTypes is gone: msg registered with DM_FALSE is NOT scoped */
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == bf_svc_sync_init(NULL));
  dm_set_init_phase(DM_FALSE);
  {
    bf_sync_entity_reg_st stUnscoped;
    bf__sync_entity_st *pstU = NULL;
    memset(&stUnscoped, 0, sizeof(stUnscoped));
    stUnscoped.pcEntityType = "msg";
    stUnscoped.u32SchemaVer = 1u;
    stUnscoped.bProjectScoped = DM_FALSE;
    CHECK(DM_OK == sync_register_entity(&stUnscoped));
    pstU = sync__find_entity("msg");
    CHECK((NULL != pstU) && (DM_FALSE == sync__entity_is_project_scoped(pstU)));
  }

  bf_svc_sync_fini();
  dm_db_close();
  (void)dm_fs_rm_rf(acDir);
  printf("[PASS] TC-BF924-02 bProjectScoped privacy gate (13 real entities + custom + no array)\n");
}

int main(void)
{
  tc_bf924_ref_resolver_sec_and_usage();
  tc_bf924_bproject_scoped_privacy_gate();
  (void)dm_loop_close(dm_default_loop());
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %llu bytes\n",
            (unsigned long long)dm_mem_leaked_bytes());
    return 1;
  }
  printf("ALL PASS (0B leak)\n");
  return 0;
}
