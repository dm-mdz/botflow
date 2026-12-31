/**
 ******************************************************************************
 * @file    test_bf650_global_rules_sync_mount.c
 * @brief   BF-650 统一全局 AGENTS.md 跨机同步与全厂商无损挂载全量单元测试
 *          （TC-BF650-01 .. TC-BF650-11，严格 BOTFLOW_RULES_MOUNT_ROOT 隔离，0B 泄漏）。
 ******************************************************************************
 */

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_rules_mount.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_global_rules.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <dm.h>
#include <dm/db.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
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

typedef struct bf650_rules_wait
{
  bool_t bDone;
  int iRc;
  bf_chat_global_rules_st stOut;
} bf650_rules_wait_st;

typedef struct bf650_rpc_wait
{
  bool_t bDone;
  int iRc;
  char *pcJson;
} bf650_rpc_wait_st;

typedef struct bf650_dfx_cap
{
  uint32 u32WarnCnt;
  bool_t bSawPii;
  char acForbiddenSub[64];
} bf650_dfx_cap_st;

typedef void (*bf650_dfx_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                  dm_io void *pvUser);
extern void bf_dfx_log_set_sink(dm_in bf650_dfx_sink_fn pfSink, dm_io void *pvUser);

static char g_acBaseDir[256];

static void t_env_set(const char *pcName, const char *pcVal)
{
#ifdef _WIN32
  (void)_putenv_s(pcName, (NULL != pcVal) ? pcVal : "");
#else
  if ((NULL != pcVal) && ('\0' != pcVal[0]))
  {
    (void)dm_os_setenv(pcName, pcVal);
  }
  else
  {
    (void)dm_os_unsetenv(pcName);
  }
#endif
}

static void t_drain(uint32 u32Rounds)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Rounds; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
}

static void t_on_rules(dm_in int iRc, dm_in const bf_chat_global_rules_st *pstRules,
                       dm_io void *pvUser)
{
  bf650_rules_wait_st *pstW = (bf650_rules_wait_st *)pvUser;
  pstW->bDone = DM_TRUE;
  pstW->iRc = iRc;
  if (NULL != pstRules)
  {
    pstW->stOut.i64Rev = pstRules->i64Rev;
    pstW->stOut.i64UpdatedMs = pstRules->i64UpdatedMs;
    bf_str_copy(pstW->stOut.acUpdatedBy, sizeof(pstW->stOut.acUpdatedBy), pstRules->acUpdatedBy);
    if (NULL != pstRules->pcContent)
    {
      pstW->stOut.pcContent = (char *)dm_malloc_tag(pstRules->uLen + 1u, DM_MEM_TAG_SCENARIO);
      if (NULL != pstW->stOut.pcContent)
      {
        memcpy(pstW->stOut.pcContent, pstRules->pcContent, pstRules->uLen);
        pstW->stOut.pcContent[pstRules->uLen] = '\0';
        pstW->stOut.uLen = pstRules->uLen;
      }
    }
  }
}

static int t_rules_set_sync(const char *pcContent, size_t uLen, int64 i64ExpRev, const char *pcBy,
                            bf650_rules_wait_st *pstW)
{
  int iRc = DM_OK;
  uint32 u32I = 0u;
  memset(pstW, 0, sizeof(*pstW));
  iRc = bf_chat_global_rules_set_async(pcContent, uLen, i64ExpRev, pcBy, t_on_rules, pstW);
  if (DM_OK != iRc)
  {
    pstW->iRc = iRc;
    return iRc;
  }
  for (u32I = 0u; (u32I < 100u) && (DM_FALSE == pstW->bDone); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
  return pstW->iRc;
}

static int t_rules_get_sync(bf650_rules_wait_st *pstW)
{
  int iRc = DM_OK;
  uint32 u32I = 0u;
  memset(pstW, 0, sizeof(*pstW));
  iRc = bf_chat_global_rules_get_async(t_on_rules, pstW);
  if (DM_OK != iRc)
  {
    pstW->iRc = iRc;
    return iRc;
  }
  for (u32I = 0u; (u32I < 100u) && (DM_FALSE == pstW->bDone); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
  return pstW->iRc;
}

static void t_on_rpc(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                     dm_io void *pvUser)
{
  bf650_rpc_wait_st *pstW = (bf650_rpc_wait_st *)pvUser;
  pstW->bDone = DM_TRUE;
  pstW->iRc = iRc;
  if ((NULL != pcRespJson) && (uRespLen > 0u))
  {
    pstW->pcJson = (char *)dm_malloc_tag(uRespLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pstW->pcJson)
    {
      memcpy(pstW->pcJson, pcRespJson, uRespLen);
      pstW->pcJson[uRespLen] = '\0';
    }
  }
}

static int t_rpc_call(uint32 u32Role, uint32 u32LinkID, const char *pcJson, bf650_rpc_wait_st *pstW)
{
  int iRc = DM_OK;
  uint32 u32I = 0u;
  memset(pstW, 0, sizeof(*pstW));
  iRc = bf_api_local_rpc_dispatch_async(u32Role, 0u, u32LinkID, pcJson, strlen(pcJson), t_on_rpc,
                                        pstW);
  for (u32I = 0u; (u32I < 150u) && (DM_FALSE == pstW->bDone); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
  return (DM_TRUE == pstW->bDone) ? pstW->iRc : iRc;
}

static bool_t t_file_exists(const char *pcPath)
{
  dm_fs_st stFs;
  bool_t bOk = DM_FALSE;
  memset(&stFs, 0, sizeof(stFs));
  if (0 == dm_fs_lstat(NULL, &stFs, pcPath, NULL))
    bOk = DM_TRUE;
  dm_fs_req_cleanup(&stFs);
  return bOk;
}

static int t_make_dir_link(const char *pcTarget, const char *pcLink)
{
  dm_fs_st stReq;
  int iRc = 0;
  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_symlink(NULL, &stReq, pcTarget, pcLink, DM_FS_SYMLINK_JUNCTION, NULL);
  dm_fs_req_cleanup(&stReq);
  if (0 == iRc)
    return 0;
  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_symlink(NULL, &stReq, pcTarget, pcLink, DM_FS_SYMLINK_DIR, NULL);
  dm_fs_req_cleanup(&stReq);
  return iRc;
}

static void t_clear_vendor_envs(void)
{
  t_env_set("CLAUDE_CONFIG_DIR", NULL);
  t_env_set("CODEX_HOME", NULL);
  t_env_set("ANTIGRAVITY_GEMINI_DIR", NULL);
  t_env_set("ANTIGRAVITY_APP_DATA_DIR", NULL);
}

static int t_setup_db_chat_sync(const char *pcDbPath, const char *pcDevID)
{
  bf_svc_sync_opt_st stSyncOpt;
  dm_set_init_phase(DM_TRUE);
  CHECK_EQ(dm_db_open(pcDbPath), DM_OK);
  CHECK_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = pcDevID;
  CHECK_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  CHECK_EQ(bf_biz_chat_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);
  return 0;
}

static void t_teardown_db_chat_sync(void)
{
  t_drain(20u);
  bf_biz_chat_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  dm_db_close();
}

/* ======================== TC-BF650-01: CRUD, CAS, Mig#12, chat.import ======================== */

static int tc_bf650_01_crud_cas_and_import_preserve(void)
{
  char acDb[320];
  bf650_rules_wait_st stW;
  bf_chat_import_counts_st stImp;
  const char *pcImp = "{\"global_memory\":\"imported mem v1\"}";

  (void)snprintf(acDb, sizeof(acDb), "%s/tc01.db", g_acBaseDir);
  CHECK_EQ(t_setup_db_chat_sync(acDb, "dev-tc01"), 0);

  /* Idempotent Migration #12 re-run */
  dm_set_init_phase(DM_TRUE);
  CHECK_EQ(bf_chat_global_rules_migrate_v12_init(dm_db_init_handle()), DM_OK);
  CHECK_EQ(bf_chat_global_rules_migrate_v12_init(dm_db_init_handle()), DM_OK);
  dm_set_init_phase(DM_FALSE);

  CHECK_EQ(t_rules_set_sync("# Rule v1\n", 10u, 0, "dev-tc01", &stW), DM_OK);
  CHECK_EQ(stW.stOut.i64Rev, 1);
  bf_chat_global_rules_free(&stW.stOut);

  /* Stale expected_rev=0 -> BF_CHAT_E_RULES_CONFLICT (-207021) with current rev=1 */
  CHECK_EQ(t_rules_set_sync("# Stale\n", 8u, 0, "dev-tc01", &stW), BF_CHAT_E_RULES_CONFLICT);
  CHECK_EQ(stW.stOut.i64Rev, 1);
  bf_chat_global_rules_free(&stW.stOut);

  /* Matching expected_rev=1 -> rev=2 */
  CHECK_EQ(t_rules_set_sync("# Rule v2\n", 10u, 1, "dev-tc01", &stW), DM_OK);
  CHECK_EQ(stW.stOut.i64Rev, 2);
  bf_chat_global_rules_free(&stW.stOut);

  /* P1-2 regression: chat.import global_memory MUST NOT wipe agents_md* */
  memset(&stImp, 0, sizeof(stImp));
  dm_set_init_phase(DM_TRUE);
  CHECK_EQ(bf_chat_import_extra_db(dm_db_init_handle(), "tc01", pcImp, strlen(pcImp), NULL, &stImp),
           DM_OK);
  dm_set_init_phase(DM_FALSE);
  CHECK_EQ(stImp.u32Mems, 1u);

  CHECK_EQ(t_rules_get_sync(&stW), DM_OK);
  CHECK_EQ(stW.stOut.i64Rev, 2);
  CHECK(NULL != stW.stOut.pcContent);
  CHECK_EQ(strcmp(stW.stOut.pcContent, "# Rule v2\n"), 0);
  bf_chat_global_rules_free(&stW.stOut);

  t_teardown_db_chat_sync();
  printf("  [PASS] TC-BF650-01: async CRUD, CAS -207021, Mig#12 idempotent & chat.import safe\n");
  return 0;
}

/* ======================== TC-BF650-02: Cross-Host LWW Sync & 64 KiB JSON ===================== */

static int tc_bf650_02_lww_sync_64k_and_after_commit(void)
{
  char acDb[320];
  char acRoot[320];
  char acGem[360];
  char acTarget[400];
  bf__sync_entity_st *pstEnt = NULL;
  char *pcBig = NULL;
  char *pcWire = NULL;
  char *pcRead = NULL;
  size_t uReadLen = 0u;
  bf650_rules_wait_st stW;
  const char *pcOlder = "{\"content\":\"# old\",\"rev\":1,\"updated_ms\":999,\"updated_by\":\"z\"}";
  const char *pcTieWin =
      "{\"content\":\"# tie_win\",\"rev\":5,\"updated_ms\":200,\"updated_by\":\"dev-z\"}";
  size_t uI = 0u;

  (void)snprintf(acDb, sizeof(acDb), "%s/tc02.db", g_acBaseDir);
  (void)snprintf(acRoot, sizeof(acRoot), "%s/tc02_root", g_acBaseDir);
  (void)snprintf(acGem, sizeof(acGem), "%s/.gemini", acRoot);
  (void)snprintf(acTarget, sizeof(acTarget), "%s/AGENTS.md", acGem);
  CHECK_EQ(dm_fs_mkdir_p(acGem, 0755), DM_OK);
  t_clear_vendor_envs();
  t_env_set("BOTFLOW_RULES_MOUNT_ROOT", acRoot);

  CHECK_EQ(t_setup_db_chat_sync(acDb, "dev-a"), 0);
  bf_chat_global_rules_set_hooks(bf_acp_rules_mount_apply, bf_acp_rules_mount_get_status, NULL);

  /* Build 65536B heavily escaped payload (>110 KiB wire JSON, <256 KiB BF_SYNC_FRAME_MAX) */
  pcBig = (char *)dm_malloc_tag(BF_GLOBAL_RULES_MAX_BYTES + 1u, DM_MEM_TAG_SCENARIO);
  CHECK(NULL != pcBig);
  for (uI = 0u; uI < BF_GLOBAL_RULES_MAX_BYTES; uI++)
  {
    pcBig[uI] =
        (0u == (uI % 4u)) ? '"' : ((1u == (uI % 4u)) ? '\\' : ((2u == (uI % 4u)) ? '\n' : 'A'));
  }
  pcBig[BF_GLOBAL_RULES_MAX_BYTES] = '\0';
  CHECK_EQ(t_rules_set_sync(pcBig, BF_GLOBAL_RULES_MAX_BYTES, 0, "dev-a", &stW), DM_OK);
  bf_chat_global_rules_free(&stW.stOut);

  pstEnt = sync__find_entity("global_rules");
  CHECK((NULL != pstEnt) && (NULL != pstEnt->stReg.pfSerialize) && (NULL != pstEnt->stReg.pfApply));
  dm_set_init_phase(DM_TRUE);
  CHECK_EQ(pstEnt->stReg.pfSerialize(dm_db_init_handle(), "agents_md", &pcWire, NULL), DM_OK);
  CHECK((NULL != pcWire) && (strlen(pcWire) > 100000u) && (strlen(pcWire) < BF_SYNC_FRAME_MAX));

  /* Apply rev=5 tie-breaker, then older rev=1 must be ignored */
  CHECK_EQ(pstEnt->stReg.pfApply(dm_db_init_handle(), "agents_md", pcTieWin, NULL), DM_OK);
  CHECK_EQ(pstEnt->stReg.pfApply(dm_db_init_handle(), "agents_md", pcOlder, NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Commit-safe pfAfterCommit mounts staged rev=5 snapshot with 0 main-thread DB I/O */
  pstEnt->stReg.pfAfterCommit(1u, NULL);
  CHECK_EQ(dm_fs_read_file(acTarget, 65536u, &pcRead, &uReadLen), DM_OK);
  CHECK((NULL != strstr(pcRead, "<!-- botflow:agents:begin rev=5 -->")) &&
        (NULL != strstr(pcRead, "# tie_win")));
  dm_free(pcRead);
  dm_free_tag(pcWire);
  dm_free_tag(pcBig);

  bf_acp_rules_mount_reset();
  t_teardown_db_chat_sync();
  printf("  [PASS] TC-BF650-02: 64KiB escaped sync JSON, LWW & commit-safe pfAfterCommit\n");
  return 0;
}

/* ======================== TC-BF650-03 & 04: BOM/CRLF/dao & Malformed Markers ================= */

static int tc_bf650_03_04_merge_bom_crlf_dao_and_malformed(void)
{
  const char acOrig[] = "\xEF\xBB\xBF# User Rules\r\n<!-- dao:begin version=\"0.2.1\" -->\r\n"
                        "dao line\r\n<!-- dao:end -->\r\n";
  char *pcM1 = NULL;
  char *pcM2 = NULL;
  char *pcM3 = NULL;
  size_t uL1 = 0u;
  size_t uL2 = 0u;
  size_t uL3 = 0u;
  bool_t bChg = DM_FALSE;
  char acTag[32];

  /* TC-BF650-03: BOM + CRLF + dao preserved verbatim */
  CHECK_EQ(bf_acp_rules_merge_block(acOrig, sizeof(acOrig) - 1u, "global line 1", 13u, 1, &pcM1,
                                    &uL1, &bChg),
           DM_OK);
  CHECK_EQ(bChg, DM_TRUE);
  CHECK((uL1 > sizeof(acOrig)) && (0 == memcmp(pcM1, acOrig, sizeof(acOrig) - 1u)));
  CHECK(NULL != strstr(pcM1, "<!-- botflow:agents:begin rev=1 -->\r\nglobal line 1\r\n"
                             "<!-- botflow:agents:end -->\r\n"));

  /* Byte-identical idempotency */
  CHECK_EQ(bf_acp_rules_merge_block(pcM1, uL1, "global line 1", 13u, 1, &pcM2, &uL2, &bChg), DM_OK);
  CHECK_EQ(bChg, DM_FALSE);
  dm_free_tag(pcM2);

  /* Rev update replaces ONLY BotFlow block */
  CHECK_EQ(bf_acp_rules_merge_block(pcM1, uL1, "global v2", 9u, 2, &pcM2, &uL2, &bChg), DM_OK);
  CHECK_EQ(bChg, DM_TRUE);
  CHECK((0 == memcmp(pcM2, acOrig, sizeof(acOrig) - 1u)) && (NULL != strstr(pcM2, "rev=2")) &&
        (NULL == strstr(pcM2, "global line 1")));

  /* Empty content strips ONLY BotFlow block, restoring BOM+CRLF+dao verbatim */
  CHECK_EQ(bf_acp_rules_merge_block(pcM2, uL2, "", 0u, 3, &pcM3, &uL3, &bChg), DM_OK);
  CHECK_EQ(bChg, DM_TRUE);
  CHECK((uL3 == (sizeof(acOrig) - 1u)) && (0 == memcmp(pcM3, acOrig, uL3)));
  dm_free_tag(pcM1);
  dm_free_tag(pcM2);
  dm_free_tag(pcM3);

  /* TC-BF650-04: malformed / unclosed / reversed / duplicate-begin / duplicate-end fail closed */
  {
    static const char *const s_apcBad[] = {
        "<!-- botflow:agents:begin rev=1\nbody\n<!-- botflow:agents:end -->\n",
        "<!-- botflow:agents:begin rev=1 -->\nbody\n",
        "<!-- botflow:agents:end -->\n<!-- botflow:agents:begin rev=1 -->\n",
        "<!-- botflow:agents:begin rev=1 -->\n<!-- botflow:agents:begin rev=2 -->\n"
        "<!-- botflow:agents:end -->\n",
        "<!-- botflow:agents:begin rev=1 -->\nbody\n<!-- botflow:agents:end -->\n"
        "<!-- botflow:agents:end -->\n"};
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcBad); u32I++)
    {
      CHECK_EQ(bf_acp_rules_merge_block(s_apcBad[u32I], strlen(s_apcBad[u32I]), "ok", 2u, 4, &pcM1,
                                        &uL1, &bChg),
               DM_INVALID);
      CHECK(NULL == pcM1);
    }
  }
  CHECK_EQ(bf_chat_global_rules_validate_and_scan("x\n<!-- botflow:agents:end -->\n", 30u, acTag,
                                                  sizeof(acTag)),
           DM_INVALID);
  CHECK_EQ(bf_chat_global_rules_validate_and_scan("bad\x01"
                                                  "ctrl",
                                                  8u, acTag, sizeof(acTag)),
           DM_INVALID);
  printf("  [PASS] TC-BF650-03/04: BOM+CRLF+dao preserved & malformed/dup-end fail-closed\n");
  return 0;
}

/* ======================== TC-BF650-05/06/07: Sandbox, agy_profiles & Symlinks ================ */

static int tc_bf650_05_06_07_paths_denylist_and_symlinks(void)
{
  char acRoot[320];
  char acDecoy[320];
  char acSib[320];
  char acDir[384];
  char acFile[416];
  char acAgyProf[384];
  bf_chat_rules_mount_stat_st astSt[4];
  uint32 u32Cnt = 0u;

  (void)snprintf(acRoot, sizeof(acRoot), "%s/tc567_root", g_acBaseDir);
  (void)snprintf(acDecoy, sizeof(acDecoy), "%s/tc567_decoy", g_acBaseDir);
  (void)snprintf(acSib, sizeof(acSib), "%s/tc567_root2", g_acBaseDir);
  CHECK_EQ(dm_fs_mkdir_p(acDecoy, 0755), DM_OK);
  CHECK_EQ(dm_fs_mkdir_p(acSib, 0755), DM_OK);

  /* TC-BF650-05: BOTFLOW_RULES_MOUNT_ROOT ignores decoy host P1 & sibling root2 */
  (void)snprintf(acDir, sizeof(acDir), "%s/.codex", acRoot);
  CHECK_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);
  (void)snprintf(acDir, sizeof(acDir), "%s/.gemini", acRoot);
  CHECK_EQ(dm_fs_mkdir_p(acDir, 0755), DM_OK);
  t_clear_vendor_envs();
  t_env_set("BOTFLOW_RULES_MOUNT_ROOT", acRoot);
  t_env_set("CODEX_HOME", acDecoy);
  t_env_set("ANTIGRAVITY_GEMINI_DIR", acSib);

  bf_acp_rules_mount_apply("# sandbox rule", 14u, 7, NULL);
  (void)snprintf(acFile, sizeof(acFile), "%s/AGENTS.md", acDecoy);
  CHECK_EQ(t_file_exists(acFile), DM_FALSE);
  (void)snprintf(acFile, sizeof(acFile), "%s/AGENTS.md", acSib);
  CHECK_EQ(t_file_exists(acFile), DM_FALSE);
  (void)snprintf(acFile, sizeof(acFile), "%s/.claude", acRoot);
  CHECK_EQ(t_file_exists(acFile), DM_FALSE);
  (void)snprintf(acFile, sizeof(acFile), "%s/.codex/AGENTS.md", acRoot);
  CHECK_EQ(t_file_exists(acFile), DM_TRUE);
  (void)snprintf(acFile, sizeof(acFile), "%s/.gemini/AGENTS.md", acRoot);
  CHECK_EQ(t_file_exists(acFile), DM_TRUE);
  u32Cnt = bf_acp_rules_mount_get_status(astSt, 4u, NULL);
  CHECK_EQ(u32Cnt, 3u);
  CHECK_EQ(strcmp(astSt[0].acStatus, "skipped_missing_dir"), 0);
  CHECK_EQ(strcmp(astSt[1].acStatus, "mounted"), 0);
  CHECK_EQ(strcmp(astSt[2].acStatus, "mounted"), 0);

  /* TC-BF650-06a: pre-realpath agy_profiles denylist */
  (void)snprintf(acAgyProf, sizeof(acAgyProf), "%s/agy_profiles/code", acRoot);
  CHECK_EQ(dm_fs_mkdir_p(acAgyProf, 0755), DM_OK);
  t_clear_vendor_envs();
  t_env_set("ANTIGRAVITY_GEMINI_DIR", acAgyProf);
  bf_acp_rules_mount_apply("# deny agy_profiles", 19u, 8, NULL);
  (void)snprintf(acFile, sizeof(acFile), "%s/AGENTS.md", acAgyProf);
  CHECK_EQ(t_file_exists(acFile), DM_FALSE);
  u32Cnt = bf_acp_rules_mount_get_status(astSt, 4u, NULL);
  CHECK_EQ(strcmp(astSt[2].acStatus, "error"), 0);
  CHECK_EQ(astSt[2].i32ErrCode, DM_PERM);

  /* TC-BF650-06b & 07: symlink/junction to agy_profiles + dangling junction + '..' traversal */
  (void)snprintf(acDir, sizeof(acDir), "%s/.gemini", acRoot);
  (void)dm_fs_rm_rf(acDir);
  if (0 == t_make_dir_link(acAgyProf, acDir))
  {
    t_clear_vendor_envs();
    bf_acp_rules_mount_apply("# deny sym agy_profiles", 23u, 9, NULL);
    (void)snprintf(acFile, sizeof(acFile), "%s/AGENTS.md", acAgyProf);
    CHECK_EQ(t_file_exists(acFile), DM_FALSE);
    u32Cnt = bf_acp_rules_mount_get_status(astSt, 4u, NULL);
    CHECK_EQ(astSt[2].i32ErrCode, DM_PERM);
  }
  {
    char acMissing[384];
    char acDangle[384];
    (void)snprintf(acMissing, sizeof(acMissing), "%s/nonexistent_target", acRoot);
    (void)snprintf(acDangle, sizeof(acDangle), "%s/.claude", acRoot);
    if (0 == t_make_dir_link(acMissing, acDangle))
    {
      t_clear_vendor_envs();
      bf_acp_rules_mount_apply("# deny dangling", 15u, 10, NULL);
      u32Cnt = bf_acp_rules_mount_get_status(astSt, 4u, NULL);
      CHECK_EQ(astSt[0].i32ErrCode, DM_PERM);
    }
  }
  {
    char acDotDot[384];
    (void)snprintf(acDotDot, sizeof(acDotDot), "%s/.codex/../tc567_decoy", acRoot);
    t_clear_vendor_envs();
    t_env_set("CODEX_HOME", acDotDot);
    bf_acp_rules_mount_apply("# deny dotdot", 13u, 11, NULL);
    u32Cnt = bf_acp_rules_mount_get_status(astSt, 4u, NULL);
    CHECK_EQ(astSt[1].i32ErrCode, DM_PERM);
  }

  t_clear_vendor_envs();
  bf_acp_rules_mount_reset();
  printf("  [PASS] TC-BF650-05/06/07: P0 sandbox, pre+post agy_profiles, junctions & .. blocked\n");
  return 0;
}

/* ======================== TC-BF650-08: Secret Scanner, Allowlist & Size Caps ================= */

static int tc_bf650_08_secrets_allowlist_and_caps(void)
{
  static const char *const s_apcSecrets[] = {"key sk-ant-abcdefghijklmnop1234",
                                             "token ghp_0123456789abcdefghij",
                                             "tailscale tskey-auth-k1234567890abcdef",
                                             "Authorization: bearer AbCdEfGhIjKlMnOpQrStUvWxYz",
                                             ("-----BEGIN "
                                              "RSA PRIVATE KEY-----\nMIIE...\n"),
                                             "api_key: \"real_secret_value_12345678\"",
                                             "{\"access_token\": \"tok_real_secret_987654321\"}"};
  static const char *const s_apcSafe[] = {
      "Use branch my-task-sk-123456789012345678901234 for work", "api_key: <YOUR_KEY_HERE>",
      "access_token=\"${API_KEY_ENV_VAR_LONG}\"", "password=REDACTED_VALUE_1234567890"};
  char acTag[32];
  char acRoot[320];
  char acCodex[360];
  char acTarget[400];
  char *pcHuge = NULL;
  uint32 u32I = 0u;
  bf_chat_rules_mount_stat_st astSt[4];

  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcSecrets); u32I++)
  {
    CHECK_EQ(bf_chat_global_rules_validate_and_scan(s_apcSecrets[u32I], strlen(s_apcSecrets[u32I]),
                                                    acTag, sizeof(acTag)),
             DM_PERM);
    CHECK('\0' != acTag[0]);
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcSafe); u32I++)
  {
    CHECK_EQ(bf_chat_global_rules_validate_and_scan(s_apcSafe[u32I], strlen(s_apcSafe[u32I]), acTag,
                                                    sizeof(acTag)),
             DM_OK);
  }
  pcHuge = (char *)dm_malloc_tag(BF_GLOBAL_RULES_MAX_BYTES + 2u, DM_MEM_TAG_SCENARIO);
  CHECK(NULL != pcHuge);
  memset(pcHuge, 'x', BF_GLOBAL_RULES_MAX_BYTES + 1u);
  pcHuge[BF_GLOBAL_RULES_MAX_BYTES + 1u] = '\0';
  CHECK_EQ(bf_chat_global_rules_validate_and_scan(pcHuge, BF_GLOBAL_RULES_MAX_BYTES + 1u, acTag,
                                                  sizeof(acTag)),
           DM_OVERFLOW);
  dm_free_tag(pcHuge);

  /* > 512 KiB host file cleanly skipped (never truncated) */
  (void)snprintf(acRoot, sizeof(acRoot), "%s/tc08_root", g_acBaseDir);
  (void)snprintf(acCodex, sizeof(acCodex), "%s/.codex", acRoot);
  (void)snprintf(acTarget, sizeof(acTarget), "%s/AGENTS.md", acCodex);
  CHECK_EQ(dm_fs_mkdir_p(acCodex, 0755), DM_OK);
  pcHuge = (char *)dm_malloc_tag(530000u, DM_MEM_TAG_SCENARIO);
  CHECK(NULL != pcHuge);
  memset(pcHuge, 'A', 530000u);
  CHECK_EQ(dm_fs_write_atomic(acTarget, pcHuge, 530000u, 0600), DM_OK);
  dm_free_tag(pcHuge);

  t_clear_vendor_envs();
  t_env_set("BOTFLOW_RULES_MOUNT_ROOT", acRoot);
  bf_acp_rules_mount_apply("# tiny", 6u, 1, NULL);
  (void)bf_acp_rules_mount_get_status(astSt, 4u, NULL);
  CHECK_EQ(strcmp(astSt[1].acStatus, "error"), 0);
  CHECK_EQ(astSt[1].i32ErrCode, DM_RANGE);
  bf_acp_rules_mount_reset();
  printf("  [PASS] TC-BF650-08: secret scanner, placeholder allowlist & 64K/512K caps\n");
  return 0;
}

/* ======================== TC-BF650-09: RPC 5382/5383, MOBILE Block & Follower ================ */

static int tc_bf650_09_rpc_mobile_follower_and_64k(void)
{
  char acDb[320];
  char acRoot[320];
  char acGem[360];
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf650_rpc_wait_st stW;
  char *pcBigReq = NULL;
  size_t uOff = 0u;
  size_t uI = 0u;

  (void)snprintf(acDb, sizeof(acDb), "%s/tc09.db", g_acBaseDir);
  (void)snprintf(acRoot, sizeof(acRoot), "%s/tc09_root", g_acBaseDir);
  (void)snprintf(acGem, sizeof(acGem), "%s/.gemini", acRoot);
  CHECK_EQ(dm_fs_mkdir_p(acGem, 0755), DM_OK);
  t_clear_vendor_envs();
  t_env_set("BOTFLOW_RULES_MOUNT_ROOT", acRoot);

  CHECK_EQ(t_setup_db_chat_sync(acDb, "dev-tc09"), 0);
  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev-tc09";
  stClOpt.pcLocalName = "TC09";
  stClOpt.pcLocalOs = "windows";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  dm_set_init_phase(DM_TRUE);
  CHECK_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev-tc09";
  CHECK_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  bf_chat_global_rules_set_hooks(bf_acp_rules_mount_apply, bf_acp_rules_mount_get_status, NULL);

  /* 1. DM_ROLE_MOBILE on 5383 -> DM_PERM */
  CHECK_EQ(t_rpc_call(DM_ROLE_MOBILE, BF_RPC_AGENT_RULES_SET, "{\"content\":\"x\"}", &stW),
           DM_PERM);
  if (NULL != stW.pcJson)
    dm_free_tag(stW.pcJson);

  /* 2. DM_ROLE_UI on 5383 (Primary) with 64KiB escaped JSON (>130KiB req) -> DM_OK */
  pcBigReq = (char *)dm_malloc_tag(160000u, DM_MEM_TAG_SCENARIO);
  CHECK(NULL != pcBigReq);
  uOff = (size_t)snprintf(pcBigReq, 160000u, "{\"expected_rev\":0,\"content\":\"");
  for (uI = 0u; uI < BF_GLOBAL_RULES_MAX_BYTES; uI++)
  {
    if (0u == (uI % 2u))
    {
      pcBigReq[uOff++] = '\\';
      pcBigReq[uOff++] = 'n';
    }
    else
    {
      pcBigReq[uOff++] = 'B';
    }
  }
  memcpy(pcBigReq + uOff, "\"}", 3u);
  CHECK_EQ(t_rpc_call(DM_ROLE_UI, BF_RPC_AGENT_RULES_SET, pcBigReq, &stW), DM_OK);
  CHECK((NULL != stW.pcJson) && (NULL != strstr(stW.pcJson, "\"rev\":1")) &&
        (NULL == strstr(stW.pcJson, acRoot)));
  dm_free_tag(stW.pcJson);
  dm_free_tag(pcBigReq);

  /* 3. DM_ROLE_MOBILE on 5382 -> DM_OK, 0 host paths exposed */
  CHECK_EQ(t_rpc_call(DM_ROLE_MOBILE, BF_RPC_AGENT_RULES_GET, "{}", &stW), DM_OK);
  CHECK((NULL != stW.pcJson) && (NULL != strstr(stW.pcJson, "\"rev\":1")) &&
        (NULL != strstr(stW.pcJson, "\"max_bytes\":65536")) &&
        (NULL == strstr(stW.pcJson, acRoot)));
  dm_free_tag(stW.pcJson);

  /* 4. Demote to FOLLOWER -> 5383 MUST fail closed with BF_SCHED_E_NOT_PRIMARY (-214002) */
  CHECK_EQ(bf_cluster_sync_remote_epoch(9u, "dev-remote-primary"), DM_OK);
  CHECK_EQ(t_rpc_call(DM_ROLE_UI, BF_RPC_AGENT_RULES_SET, "{\"content\":\"blocked\"}", &stW),
           BF_SCHED_E_NOT_PRIMARY);
  if (NULL != stW.pcJson)
    dm_free_tag(stW.pcJson);

  bf_acp_rules_mount_reset();
  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  t_teardown_db_chat_sync();
  printf("  [PASS] TC-BF650-09: RPC 5382/5383, MOBILE deny, 64KiB escaped & Follower block\n");
  return 0;
}

/* ======================== TC-BF650-10 & 11: Boot Reconcile, RL DFX & 0 PII =================== */

static void t_dfx_sink(dm_in dm_log_level_et eLevel, dm_in const char *pcLine, dm_io void *pvUser)
{
  bf650_dfx_cap_st *pstC = (bf650_dfx_cap_st *)pvUser;
  if ((NULL == pstC) || (NULL == pcLine))
  {
    return;
  }
  if (DM_LOG_LEVEL_WARN == eLevel)
  {
    pstC->u32WarnCnt++;
  }
  if (('\0' != pstC->acForbiddenSub[0]) && (NULL != strstr(pcLine, pstC->acForbiddenSub)))
  {
    pstC->bSawPii = DM_TRUE;
  }
}

static int tc_bf650_10_11_boot_reconcile_and_dfx_rl(void)
{
  char acDb[320];
  char acRoot[320];
  char acGem[360];
  char acTarget[400];
  bf650_rules_wait_st stW;
  bf650_dfx_cap_st stCap;
  uint32 u32I = 0u;

  (void)snprintf(acDb, sizeof(acDb), "%s/tc10.db", g_acBaseDir);
  (void)snprintf(acRoot, sizeof(acRoot), "%s/tc10_root", g_acBaseDir);
  (void)snprintf(acGem, sizeof(acGem), "%s/.gemini", acRoot);
  (void)snprintf(acTarget, sizeof(acTarget), "%s/AGENTS.md", acGem);
  CHECK_EQ(dm_fs_mkdir_p(acGem, 0755), DM_OK);
  t_clear_vendor_envs();
  t_env_set("BOTFLOW_RULES_MOUNT_ROOT", acRoot);

  /* TC-BF650-10a: Fresh empty DB -> boot reconcile performs 0 disk writes */
  CHECK_EQ(t_setup_db_chat_sync(acDb, "dev-tc10"), 0);
  CHECK_EQ(bf_api_acp_init(NULL), DM_OK);
  CHECK_EQ(bf_chat_global_rules_boot_reconcile(), DM_OK);
  t_drain(30u);
  CHECK_EQ(t_file_exists(acTarget), DM_FALSE);

  /* Save rev=1, tear down & re-init ACP -> boot reconcile auto-mounts */
  CHECK_EQ(t_rules_set_sync("# Boot Reconcile Rule", 21u, 0, "dev-tc10", &stW), DM_OK);
  bf_chat_global_rules_free(&stW.stOut);
  bf_api_acp_fini();
  (void)dm_fs_rm_rf(acTarget);
  CHECK_EQ(t_file_exists(acTarget), DM_FALSE);

  CHECK_EQ(bf_api_acp_init(NULL), DM_OK);
  CHECK_EQ(bf_chat_global_rules_boot_reconcile(), DM_OK);
  t_drain(40u);
  CHECK_EQ(t_file_exists(acTarget), DM_TRUE);

  /* TC-BF650-10b: Immediate fini cancels pending boot reconcile (0 UAF) */
  bf_api_acp_fini();
  CHECK_EQ(bf_api_acp_init(NULL), DM_OK);
  CHECK_EQ(bf_chat_global_rules_boot_reconcile(), DM_OK);
  bf_api_acp_fini();
  t_drain(30u);

  /* TC-BF650-11: Burst 10 blocked mounts -> 60s RL caps warns with 0 PII echo */
  memset(&stCap, 0, sizeof(stCap));
  bf_str_copy(stCap.acForbiddenSub, sizeof(stCap.acForbiddenSub), acRoot);
  bf_dfx_log_set_sink(t_dfx_sink, &stCap);
  {
    char acBadPath[384];
    (void)snprintf(acBadPath, sizeof(acBadPath), "%s/agy_profiles/code", acRoot);
    t_env_set("ANTIGRAVITY_GEMINI_DIR", acBadPath);
    for (u32I = 0u; u32I < 10u; u32I++)
    {
      bf_acp_rules_mount_apply("# secret-free body", 18u, (int64)(u32I + 1u), NULL);
    }
  }
  bf_dfx_log_set_sink(NULL, NULL);
  CHECK((stCap.u32WarnCnt >= 1u) && (stCap.u32WarnCnt <= 6u));
  CHECK_EQ(stCap.bSawPii, DM_FALSE);

  t_clear_vendor_envs();
  bf_acp_rules_mount_reset();
  t_teardown_db_chat_sync();
  printf("  [PASS] TC-BF650-10/11: boot reconcile no-op/mount/fini-safe & 60s RL 0-PII DFX\n");
  return 0;
}

int main(void)
{
  char acOldRoot[512];
  const char *pcEnv = NULL;
  size_t uLeak = 0u;
  int iRc = 0;

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  acOldRoot[0] = '\0';
  pcEnv = getenv("BOTFLOW_RULES_MOUNT_ROOT");
  if (NULL != pcEnv)
  {
    bf_str_copy(acOldRoot, sizeof(acOldRoot), pcEnv);
  }

  CHECK_EQ(bf_test_db_fixture_make_dir("bf650_rules", g_acBaseDir, sizeof(g_acBaseDir)), DM_OK);

  if (0 == iRc)
    iRc = tc_bf650_01_crud_cas_and_import_preserve();
  if (0 == iRc)
    iRc = tc_bf650_02_lww_sync_64k_and_after_commit();
  if (0 == iRc)
    iRc = tc_bf650_03_04_merge_bom_crlf_dao_and_malformed();
  if (0 == iRc)
    iRc = tc_bf650_05_06_07_paths_denylist_and_symlinks();
  if (0 == iRc)
    iRc = tc_bf650_08_secrets_allowlist_and_caps();
  if (0 == iRc)
    iRc = tc_bf650_09_rpc_mobile_follower_and_64k();
  if (0 == iRc)
    iRc = tc_bf650_10_11_boot_reconcile_and_dfx_rl();

  t_clear_vendor_envs();
  t_env_set("BOTFLOW_RULES_MOUNT_ROOT", ('\0' != acOldRoot[0]) ? acOldRoot : NULL);
  (void)dm_fs_rm_rf(g_acBaseDir);
  t_drain(20u);
  (void)dm_loop_close(dm_default_loop());

  uLeak = dm_mem_leaked_bytes();
  if ((0 == iRc) && (0u != uLeak))
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] test_bf650_global_rules_sync_mount leaked %zu bytes\n", uLeak);
    return 1;
  }
  if (0 == iRc)
  {
    printf("[PASS] test_bf650_global_rules_sync_mount ALL 11 TCs OK (leaked=0 bytes)\n");
  }
  return iRc;
}
