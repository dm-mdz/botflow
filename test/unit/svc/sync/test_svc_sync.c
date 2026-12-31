/**
 ******************************************************************************
 * @file    test_svc_sync.c
 * @brief   M3 跨设备通信与同步服务单元测试（覆盖 TC-SVC-009 ~ TC-SVC-013, TC-SVC-033,
 *          TC-DM-026 及红队 P0/P1/P2 线程边界/Unicode 剥离/hello 降权/512+扩容回归）。
 ******************************************************************************
 */

#include "svc/sync/bf_svc_sync.h"
#include "common/bf_common_util.h"
#include "svc/sync/bf_svc_sync_priv.h"

extern void sync_set_clock_offset_ms(dm_in int64 i64OffsetMs);
extern void sync_get_stats(dm_out bf_sync_stats_st *pstOut);

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/sha256.h>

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

#define TEST_PROJ_MAX 16u

typedef struct test_proj_rec
{
  bool_t bUsed;
  char acUid[64];
  char acName[64];
  char acLocalWorkDir[128];
  int64 i64CreatedMs;
  bool_t bHasChildren;
} test_proj_rec_st;

typedef struct test_wire_cap
{
  uint32 u32ChanFrames[4];
  uint64 u64ChanBytes[4];
  uint32 u32DeltaCnt;
  uint32 u32TxOffLoopCount;
  char acLastDelta[8192];
  bool_t bEchoInApply;
} test_wire_cap_st;

typedef struct test_conc_gate
{
  bool_t bEnabled;
  dm_sem_t stEnteredApply;
  dm_sem_t stReleaseApply;
} test_conc_gate_st;

typedef struct test_env
{
  test_proj_rec_st astProjs[TEST_PROJ_MAX];
  test_wire_cap_st stWire;
  test_conc_gate_st stGate;
  uint32 u32AppliedTotal;
  uint32 u32AfterCommitCount;
  uint32 u32AfterCommitOffLoop;
  uint32 u32OnAppliedOffLoop;
} test_env_st;

static test_env_st g_stEnv;

static void test__hex_encode(const uint8 *pu8In, size_t uLen, char *pcOut)
{
  static const char s_acHex[] = "0123456789abcdef";
  size_t uI = 0u;
  for (uI = 0u; uI < uLen; uI++)
  {
    pcOut[uI * 2u] = s_acHex[(pu8In[uI] >> 4u) & 0x0Fu];
    pcOut[uI * 2u + 1u] = s_acHex[pu8In[uI] & 0x0Fu];
  }
  pcOut[uLen * 2u] = '\0';
}

static test_proj_rec_st *test__proj_find(const char *pcUid)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < TEST_PROJ_MAX; u32I++)
  {
    if ((DM_TRUE == g_stEnv.astProjs[u32I].bUsed) &&
        (0 == strcmp(g_stEnv.astProjs[u32I].acUid, pcUid)))
    {
      return &g_stEnv.astProjs[u32I];
    }
  }
  return NULL;
}

static test_proj_rec_st *test__proj_upsert(const char *pcUid, const char *pcName,
                                           const char *pcLocalWorkDir, int64 i64CreatedMs)
{
  test_proj_rec_st *pstR = test__proj_find(pcUid);
  uint32 u32I = 0u;
  if (NULL == pstR)
  {
    for (u32I = 0u; u32I < TEST_PROJ_MAX; u32I++)
    {
      if (DM_FALSE == g_stEnv.astProjs[u32I].bUsed)
      {
        pstR = &g_stEnv.astProjs[u32I];
        memset(pstR, 0, sizeof(*pstR));
        pstR->bUsed = DM_TRUE;
        snprintf(pstR->acUid, sizeof(pstR->acUid), "%s", pcUid);
        break;
      }
    }
  }
  if (NULL != pstR)
  {
    if (NULL != pcName)
    {
      snprintf(pstR->acName, sizeof(pstR->acName), "%s", pcName);
    }
    if (NULL != pcLocalWorkDir)
    {
      snprintf(pstR->acLocalWorkDir, sizeof(pstR->acLocalWorkDir), "%s", pcLocalWorkDir);
    }
    if (i64CreatedMs > 0)
    {
      pstR->i64CreatedMs = i64CreatedMs;
    }
  }
  return pstR;
}

static int test__proj_serialize(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                dm_out char **ppcJsonOut, dm_io void *pvCtx)
{
  test_proj_rec_st *pstR = test__proj_find(pcUid);
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstRoot = NULL;
  (void)pstDb;
  (void)pvCtx;

  if (NULL == pstR)
  {
    return DM_NOT_FOUND;
  }
  pstDoc = dm_json_mut_new(DM_FALSE);
  pstRoot = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstRoot);
  (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "name", pstR->acName);
  (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "work_dir", pstR->acLocalWorkDir);
  (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "local_cached_path", "/tmp/local_cache_blob");
  (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "cli_abs_path", "/usr/local/bin/claude");
  *ppcJsonOut = dm_json_write(pstDoc, NULL);
  dm_json_mut_free(pstDoc);
  return (NULL != *ppcJsonOut) ? DM_OK : DM_ALLOC;
}

static int test__proj_apply(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                            dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 0u, &iErr);
  const dm_json_val_t *pstRoot = NULL;
  const char *pcName = NULL;
  dm_stmt_st *pstS = NULL;
  (void)pvCtx;

  if (NULL == pstDoc)
  {
    return DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcName = dm_json_str(pstRoot, "/name", "");
  (void)test__proj_upsert(pcUid, pcName, NULL, 0);
  if ((NULL != pstDb) &&
      (DM_OK == dm_db_prep(pstDb,
                           "INSERT OR REPLACE INTO test_mock_proj(uid, name) VALUES(?1, ?2);",
                           &pstS)))
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    (void)dm_db_bind_text(pstS, 2, pcName, -1);
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  dm_json_doc_free(pstDoc);

  if (DM_TRUE == g_stEnv.stGate.bEnabled)
  {
    /* 通知主线程：DB 线程当前正处于 bApplyingRemote=TRUE 的回放中途 */
    dm_sem_post(&g_stEnv.stGate.stEnteredApply);
    dm_sem_wait(&g_stEnv.stGate.stReleaseApply);
  }
  if (DM_TRUE == g_stEnv.stWire.bEchoInApply)
  {
    (void)sync_notify_change("chat_proj", pcUid, pcJson);
  }
  return DM_OK;
}

static int test__proj_delete(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  test_proj_rec_st *pstR = test__proj_find(pcUid);
  (void)pstDb;
  (void)pvCtx;
  if (NULL != pstR)
  {
    memset(pstR, 0, sizeof(*pstR));
  }
  (void)sync_notify_delete("chat_proj", pcUid);
  return DM_OK;
}

static int test__cmp_uid_ptr(const void *pvA, const void *pvB)
{
  const char *const *ppcA = (const char *const *)pvA;
  const char *const *ppcB = (const char *const *)pvB;
  return strcmp(*ppcA, *ppcB);
}

static int test__compute_digest_uids(dm_in const char *pcEntityType,
                                     dm_in const char *const *ppcUids, dm_in uint32 u32Count,
                                     dm_out bf_sync_digest_st *pstOut)
{
  const char **ppcSorted = NULL;
  dm_sha256_ctx_t stSha;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  char *pcArr = NULL;
  size_t uArrLen = 0u;
  size_t uArrCap = 128u;
  uint32 u32I = 0u;

  if ((NULL == pcEntityType) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  (void)snprintf(pstOut->acEntityType, sizeof(pstOut->acEntityType), "%s", pcEntityType);
  pstOut->u32LiveCount = u32Count;
  if ((u32Count > 0u) && (NULL != ppcUids))
  {
    ppcSorted = (const char **)dm_calloc_tag(u32Count, sizeof(const char *), DM_MEM_TAG_SCENARIO);
    if (NULL == ppcSorted)
    {
      return DM_ALLOC;
    }
    for (u32I = 0u; u32I < u32Count; u32I++)
    {
      ppcSorted[u32I] = (NULL != ppcUids[u32I]) ? ppcUids[u32I] : "";
    }
    qsort(ppcSorted, u32Count, sizeof(const char *), test__cmp_uid_ptr);
  }
  dm_sha256_init(&stSha);
  pcArr = (char *)dm_malloc_tag(uArrCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcArr)
  {
    if (NULL != ppcSorted)
    {
      dm_free_tag(ppcSorted);
    }
    return DM_ALLOC;
  }
  pcArr[0] = '\0';
  (void)sync__buf_append(&pcArr, &uArrLen, &uArrCap, "[", 1u);
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    (void)dm_sha256_update(&stSha, ppcSorted[u32I], strlen(ppcSorted[u32I]));
    (void)dm_sha256_update(&stSha, "\n", 1u);
    if (u32I > 0u)
    {
      (void)sync__buf_append(&pcArr, &uArrLen, &uArrCap, ",", 1u);
    }
    (void)sync__append_json_escaped(&pcArr, &uArrLen, &uArrCap, ppcSorted[u32I]);
  }
  (void)sync__buf_append(&pcArr, &uArrLen, &uArrCap, "]", 1u);
  (void)dm_sha256_final(&stSha, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex));
  if (NULL != ppcSorted)
  {
    dm_free_tag(ppcSorted);
  }
  pstOut->pcLiveUidsJson = pcArr;
  return DM_OK;
}

static int test__proj_digest(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                             dm_io void *pvCtx)
{
  const char *apcUids[TEST_PROJ_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  (void)pstDb;
  (void)pvCtx;
  for (u32I = 0u; u32I < TEST_PROJ_MAX; u32I++)
  {
    if (DM_TRUE == g_stEnv.astProjs[u32I].bUsed)
    {
      apcUids[u32Cnt++] = g_stEnv.astProjs[u32I].acUid;
    }
  }
  return test__compute_digest_uids("chat_proj", apcUids, u32Cnt, pstOut);
}

static void test__proj_after_commit(dm_in uint32 u32AppliedCount, dm_io void *pvCtx)
{
  (void)pvCtx;
  if (DM_TRUE != dm_in_loop())
  {
    g_stEnv.u32AfterCommitOffLoop++;
  }
  g_stEnv.u32AfterCommitCount += u32AppliedCount;
}

static int64 test__created_ms(dm_in dm_db_st *pstDb, dm_in const char *pcEntityType,
                              dm_in const char *pcUid, dm_io void *pvUser)
{
  test_proj_rec_st *pstR = test__proj_find(pcUid);
  (void)pstDb;
  (void)pcEntityType;
  (void)pvUser;
  return (NULL != pstR) ? pstR->i64CreatedMs : 0;
}

static uint32 test__children_cb(dm_in dm_db_st *pstDb, dm_in const char *pcEntityType,
                                dm_in const char *pcUid, dm_out char aacChildUids[][96],
                                dm_in uint32 u32MaxChildren, dm_io void *pvUser)
{
  test_proj_rec_st *pstR = test__proj_find(pcUid);
  (void)pstDb;
  (void)pcEntityType;
  (void)pvUser;
  if ((NULL == pstR) || (DM_TRUE != pstR->bHasChildren) || (u32MaxChildren < 5u))
  {
    return 0u;
  }
  snprintf(aacChildUids[0], 96u, "%s:bot_1", pcUid);
  snprintf(aacChildUids[1], 96u, "%s:bot_2", pcUid);
  snprintf(aacChildUids[2], 96u, "%s:conv_1", pcUid);
  snprintf(aacChildUids[3], 96u, "%s:conv_2", pcUid);
  snprintf(aacChildUids[4], 96u, "%s:conv_3", pcUid);
  return 5u;
}

static int test__peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                         dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  test_wire_cap_st *pstCap = (test_wire_cap_st *)pvUser;
  (void)pcPeerID;
  /* 硬校验：所有跨节点发包必须严格在主循环线程触发（严禁 DB 线程无锁发包） */
  if (DM_TRUE != dm_in_loop())
  {
    pstCap->u32TxOffLoopCount++;
  }
  if ((u8ChanID >= 1u) && (u8ChanID <= 4u))
  {
    pstCap->u32ChanFrames[u8ChanID - 1u]++;
    pstCap->u64ChanBytes[u8ChanID - 1u] += (uint64)u32Len;
  }
  if ((BF_CHAN_ID_SYNC == u8ChanID) && (u32Len > DM_FRAME_HEAD))
  {
    uint32 u32PayLen = u32Len - DM_FRAME_HEAD;
    if (u32PayLen >= sizeof(pstCap->acLastDelta))
    {
      u32PayLen = (uint32)(sizeof(pstCap->acLastDelta) - 1u);
    }
    memcpy(pstCap->acLastDelta, pu8Frame + DM_FRAME_HEAD, u32PayLen);
    pstCap->acLastDelta[u32PayLen] = '\0';
    pstCap->u32DeltaCnt++;
  }
  return DM_OK;
}

static void test__on_applied(dm_in const char *pcEntityType, dm_in uint32 u32Count,
                             dm_io void *pvUser)
{
  (void)pcEntityType;
  (void)pvUser;
  if (DM_TRUE != dm_in_loop())
  {
    g_stEnv.u32OnAppliedOffLoop++;
  }
  g_stEnv.u32AppliedTotal += u32Count;
}

typedef struct test_db_run_ctx
{
  dm_db_job_fn pfJob;
  void *pvArg;
  int iRc;
  bool_t bDone;
} test_db_run_ctx_st;

static int test__db_job_wrap(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  test_db_run_ctx_st *pstCtx = (test_db_run_ctx_st *)pvUser;
  return pstCtx->pfJob(pstDb, pstCtx->pvArg);
}

static void test__db_done_wrap(dm_in int iRc, dm_io void *pvUser)
{
  test_db_run_ctx_st *pstCtx = (test_db_run_ctx_st *)pvUser;
  pstCtx->iRc = iRc;
  pstCtx->bDone = DM_TRUE;
}

static int test__run_on_db(dm_db_job_fn pfJob, void *pvArg)
{
  test_db_run_ctx_st stCtx;
  int iRc = DM_OK;

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.pfJob = pfJob;
  stCtx.pvArg = pvArg;
  iRc = dm_db_submit(test__db_job_wrap, test__db_done_wrap, &stCtx);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while (DM_FALSE == stCtx.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  /* 主循环安全排空 DB 线程通过 dm_async 投递的待发帧与定时器请求 */
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  sync_drain_main_pending();
  return stCtx.iRc;
}

static int job__clear_entity_hash(dm_in dm_db_st *pstDb, dm_io void *pvArg)
{
  const char *pcUid = (const char *)pvArg;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "DELETE FROM sync_entity_hash WHERE entity_uid=?1;", &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  return iRc;
}

static void test__setup(const char *pcLocalDev)
{
  bf_svc_sync_opt_st stOpt;
  bf_sync_entity_reg_st stReg;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  (void)dm_db_open(":memory:");
  (void)dm_db_exec(dm_db_init_handle(),
                   "CREATE TABLE IF NOT EXISTS test_mock_proj(uid TEXT PRIMARY KEY, name TEXT);");

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = pcLocalDev;
  stOpt.u32DebounceMs = 60u;
  stOpt.pfOnApplied = test__on_applied;
  (void)bf_svc_sync_init(&stOpt);
  dm_set_init_phase(DM_FALSE);

  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "chat_proj";
  stReg.u32SchemaVer = 1u;
  stReg.bPrimaryAuthoritative = DM_TRUE;
  stReg.pfSerialize = test__proj_serialize;
  stReg.pfApply = test__proj_apply;
  stReg.pfDelete = test__proj_delete;
  stReg.pfDigest = test__proj_digest;
  stReg.pfAfterCommit = test__proj_after_commit;
  (void)sync_register_entity(&stReg);
  g_stSync.pfCreatedMs = test__created_ms;
  g_stSync.pfChildren = test__children_cb;
  g_stSync.pvGuardUser = NULL;
}

static void test__teardown(void)
{
  bf_svc_sync_fini();
  dm_db_close();
}

/* ---------------- TC-SVC-009: 100ms 防抖合并 + 哈希防乒乓 + 零回声 ---------------- */

static int job__flush_all(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pvUser;
  return sync_flush_now(pstDb, NULL);
}

typedef struct apply_arg
{
  const char *pcPeer;
  const char *pcJson;
} apply_arg_st;

static int job__apply_delta(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  apply_arg_st *pstA = (apply_arg_st *)pvUser;
  return sync_apply_delta_frame(pstDb, pstA->pcPeer, pstA->pcJson, strlen(pstA->pcJson));
}

static int tc_svc_009_debounce_and_no_echo(void)
{
  uint32 u32I = 0u;
  bf_sync_stats_st stStats;
  apply_arg_st stApply;
  char acSavedDelta[8192];

  test__setup("dev-node-a");
  bf_svc_sync_set_epoch(5u, DM_TRUE);
  CHECK(DM_OK == sync_peer_register("dev-node-b", NULL, DM_TRUE, test__peer_tx, &g_stEnv.stWire));
  sync_peer_set_authed("dev-node-b", DM_TRUE);

  CHECK(BF_SYNC_E_ENTITY_UNREG == sync_notify_change("unknown_ent", "u1", "{}"));

  for (u32I = 1u; u32I <= 20u; u32I++)
  {
    char acName[32];
    snprintf(acName, sizeof(acName), "BotFlow-v%u", (unsigned)u32I);
    (void)test__proj_upsert("p1", acName, "/tmp/mac_app", 1000LL);
    CHECK(DM_OK == sync_notify_change("chat_proj", "p1", NULL));
  }
  CHECK(1u == sync_dirty_count());

  while (0u == g_stEnv.stWire.u32DeltaCnt)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);

  sync_get_stats(&stStats);
  CHECK(0u == g_stEnv.stWire.u32TxOffLoopCount);
  CHECK(1u == g_stEnv.stWire.u32DeltaCnt);
  CHECK(19u == stStats.u64Coalesced);
  CHECK(NULL != strstr(g_stEnv.stWire.acLastDelta, "BotFlow-v20"));
  snprintf(acSavedDelta, sizeof(acSavedDelta), "%s", g_stEnv.stWire.acLastDelta);

  /* 相同内容二次通知：命中 sync_entity_hash，发出 0 帧 */
  CHECK(DM_OK == sync_notify_change("chat_proj", "p1", NULL));
  CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));
  sync_get_stats(&stStats);
  CHECK(1u == g_stEnv.stWire.u32DeltaCnt);
  CHECK(stStats.u64HashSkipped >= 1u);

  /* 对端回放远端 delta 期间触发本地 notify：_Thread_local 防回声拦截 + pfAfterCommit 生效
   * 单库回环模拟异机接收：先清空本机发送时写入的 sync_entity_hash */
  CHECK(DM_OK == test__run_on_db(job__clear_entity_hash, (void *)"p1"));
  g_stEnv.stWire.bEchoInApply = DM_TRUE;
  stApply.pcPeer = "dev-node-b";
  stApply.pcJson = acSavedDelta;
  CHECK(DM_OK == test__run_on_db(job__apply_delta, &stApply));
  sync_get_stats(&stStats);
  CHECK(0u == sync_dirty_count());
  CHECK(stStats.u64EchoSuppressed >= 1u);
  CHECK(1u == g_stEnv.stWire.u32DeltaCnt);
  CHECK(1u == g_stEnv.u32AfterCommitCount);
  CHECK(1u == g_stEnv.u32AppliedTotal);
  CHECK(0u == g_stEnv.u32AfterCommitOffLoop);
  CHECK(0u == g_stEnv.u32OnAppliedOffLoop);

  test__teardown();
  printf("[PASS] TC-SVC-009 debounce_100ms_and_no_echo\n");
  return 0;
}

/* ---------------- TC-SVC-010: 剥离本机路径 (BF-243) + 旧 epoch 拦截 ---------------- */

static int tc_svc_010_strip_work_dir_and_stale_epoch(void)
{
  apply_arg_st stApply;
  test_proj_rec_st *pstB = NULL;
  char acDelta[8192];

  test__setup("dev-mac-a");
  bf_svc_sync_set_epoch(10u, DM_TRUE);
  CHECK(DM_OK == sync_peer_register("dev-win-b", NULL, DM_TRUE, test__peer_tx, &g_stEnv.stWire));
  sync_peer_set_authed("dev-win-b", DM_TRUE);

  (void)test__proj_upsert("p_cross", "CrossProjNew", "/Volumes/SSD/app", 1000LL);
  CHECK(DM_OK == sync_notify_change("chat_proj", "p_cross", NULL));
  CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));
  CHECK(0u == g_stEnv.stWire.u32TxOffLoopCount);
  CHECK(1u == g_stEnv.stWire.u32DeltaCnt);
  snprintf(acDelta, sizeof(acDelta), "%s", g_stEnv.stWire.acLastDelta);

  CHECK(NULL == strstr(acDelta, "work_dir"));
  CHECK(NULL == strstr(acDelta, "local_cached_path"));
  CHECK(NULL == strstr(acDelta, "cli_abs_path"));
  CHECK(NULL != strstr(acDelta, "CrossProjNew"));

  (void)test__proj_upsert("p_cross", "OldName", "D:/app", 900LL);
  CHECK(DM_OK == test__run_on_db(job__clear_entity_hash, (void *)"p_cross"));
  stApply.pcPeer = "dev-mac-a";
  stApply.pcJson = acDelta;
  CHECK(DM_OK == test__run_on_db(job__apply_delta, &stApply));
  pstB = test__proj_find("p_cross");
  CHECK(NULL != pstB);
  CHECK(0 == strcmp(pstB->acName, "CrossProjNew"));
  CHECK(0 == strcmp(pstB->acLocalWorkDir, "D:/app"));

  {
    const char *pcStale = "{\"type\":\"delta\",\"epoch\":9,\"origin_dev\":\"dev-old\",\"seq\":1,"
                          "\"items\":[{\"entity_type\":\"chat_proj\",\"uid\":\"p_cross\","
                          "\"op\":\"put\",\"deleted_ms\":0,\"payload\":{\"name\":\"Stale\"}}]}";
    stApply.pcPeer = "dev-old";
    stApply.pcJson = pcStale;
    CHECK(BF_CLUSTER_E_STALE_EPOCH == test__run_on_db(job__apply_delta, &stApply));
    CHECK(0 == strcmp(pstB->acName, "CrossProjNew"));
  }

  test__teardown();
  printf("[PASS] TC-SVC-010 strip_work_dir_and_stale_epoch\n");
  return 0;
}

/* ---------------- TC-SVC-011: 30 天墓碑清理 + oplog_pull(-212002) ---------------- */

typedef struct gc_arg
{
  int64 i64Now;
  uint32 u32Purged;
} gc_arg_st;

static int job__tomb_gc(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  gc_arg_st *pstA = (gc_arg_st *)pvUser;
  return sync_tombstone_gc_db(pstDb, pstA->i64Now, &pstA->u32Purged);
}

typedef struct oplog_arg
{
  const char *pcPeer;
  int64 i64Since;
  int64 i64Now;
  char *pcResp;
} oplog_arg_st;

static int job__oplog_pull(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  oplog_arg_st *pstA = (oplog_arg_st *)pvUser;
  return sync_oplog_pull_db(pstDb, pstA->pcPeer, pstA->i64Since, pstA->i64Now, &pstA->pcResp);
}

static int tc_svc_011_tombstone_30d_and_snapshot_req(void)
{
  const int64 i64BaseMs = 1764820800000LL;
  const int64 i64DayMs = 24LL * 3600LL * 1000LL;
  gc_arg_st stGc;
  oplog_arg_st stPull;

  test__setup("dev-primary");
  bf_svc_sync_set_epoch(3u, DM_TRUE);
  CHECK(DM_OK == sync_peer_register("dev-offline", NULL, DM_TRUE, test__peer_tx, &g_stEnv.stWire));
  sync_peer_set_authed("dev-offline", DM_TRUE);

  sync_set_clock_offset_ms(i64BaseMs - sync__now_ms());
  CHECK(DM_OK == sync_notify_delete("chat_proj", "p_old"));
  CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));

  memset(&stPull, 0, sizeof(stPull));
  stPull.pcPeer = "dev-offline";
  stPull.i64Since = i64BaseMs - i64DayMs;
  stPull.i64Now = i64BaseMs + 5LL * i64DayMs;
  CHECK(DM_OK == test__run_on_db(job__oplog_pull, &stPull));
  CHECK(NULL != stPull.pcResp);
  CHECK(NULL != strstr(stPull.pcResp, "p_old"));
  dm_free_tag(stPull.pcResp);

  stGc.i64Now = i64BaseMs + 31LL * i64DayMs;
  stGc.u32Purged = 0u;
  CHECK(DM_OK == test__run_on_db(job__tomb_gc, &stGc));
  CHECK(1u == stGc.u32Purged);

  memset(&stPull, 0, sizeof(stPull));
  stPull.pcPeer = "dev-offline";
  stPull.i64Now = i64BaseMs + 31LL * i64DayMs;
  stPull.i64Since = stPull.i64Now - 31LL * i64DayMs;
  CHECK(BF_SYNC_E_SNAPSHOT_REQUIRED == test__run_on_db(job__oplog_pull, &stPull));
  CHECK(NULL == stPull.pcResp);

  test__teardown();
  printf("[PASS] TC-SVC-011 tombstone_30d_and_snapshot_req\n");
  return 0;
}

/* ---------------- TC-SVC-012: 60s 摘要对账与 BF-258 防误删 ---------------- */

typedef struct seed_hash_arg
{
  const char *pcUid;
  const char *pcType;
} seed_hash_arg_st;

static int job__seed_hash(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  seed_hash_arg_st *pstA = (seed_hash_arg_st *)pvUser;
  return sync__hash_upsert_db(pstDb, pstA->pcType, pstA->pcUid,
                              "0000000000000000000000000000000000000000000000000000000000000001",
                              sync__now_ms());
}

typedef struct check_hash_arg
{
  const char *pcType;
  const char *pcUid;
  bool_t bFound;
} check_hash_arg_st;

static int job__check_hash(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  check_hash_arg_st *pstA = (check_hash_arg_st *)pvUser;
  char acHex[DM_SHA256_HEX_SIZE];
  return sync__hash_get_db(pstDb, pstA->pcType, pstA->pcUid, acHex, &pstA->bFound);
}

typedef struct rec_arg
{
  const char *pcPeer;
  const bf_sync_digest_st *pstPrimary;
  uint32 u32Missing;
  uint32 u32Deleted;
  uint32 u32Protected;
} rec_arg_st;

static int job__reconcile(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  rec_arg_st *pstA = (rec_arg_st *)pvUser;
  return sync_reconcile_apply_digest_db(pstDb, pstA->pcPeer, pstA->pstPrimary, &pstA->u32Missing,
                                        &pstA->u32Deleted, &pstA->u32Protected);
}

typedef struct seed_tomb_arg
{
  const char *pcType;
  const char *pcUid;
  int64 i64DeletedMs;
  uint64 u64Epoch;
} seed_tomb_arg_st;

static int job__seed_tombstone(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  seed_tomb_arg_st *pstA = (seed_tomb_arg_st *)pvUser;
  return sync__tombstone_upsert_db(pstDb, pstA->pcType, pstA->pcUid, pstA->i64DeletedMs,
                                   pstA->u64Epoch);
}

static int tc_svc_012_reconcile_bf258_guard(void)
{
  test_proj_rec_st *pstP1 = NULL;
  seed_hash_arg_st stSeed;
  seed_tomb_arg_st stTomb;
  check_hash_arg_st stChk;
  bf_sync_digest_st stPrimaryDig;
  bf_sync_digest_st stFinalLocalDig;
  bf_sync_digest_st stFinalPrimaryDig;
  rec_arg_st stRec;
  bf_sync_stats_st stStats;
  const char *apcKids[5] = {"P1:bot_1", "P1:bot_2", "P1:conv_1", "P1:conv_2", "P1:conv_3"};
  uint32 u32I = 0u;
  int64 i64Now = 0;

  test__setup("dev-follower");
  bf_svc_sync_set_epoch(7u, DM_FALSE);
  bf_svc_sync_set_primary("dev-primary");
  i64Now = sync__now_ms();

  pstP1 = test__proj_upsert("P1", "ToBeDeleted", "/tmp/p1", i64Now - 600000LL);
  CHECK(NULL != pstP1);
  pstP1->bHasChildren = DM_TRUE;
  stSeed.pcUid = "P1";
  stSeed.pcType = "chat_proj";
  CHECK(DM_OK == test__run_on_db(job__seed_hash, &stSeed));
  stTomb.pcType = "chat_proj";
  stTomb.pcUid = "P1";
  stTomb.i64DeletedMs = i64Now - 1000LL;
  stTomb.u64Epoch = 7u;
  CHECK(DM_OK == test__run_on_db(job__seed_tombstone, &stTomb));
  for (u32I = 0u; u32I < 5u; u32I++)
  {
    stSeed.pcUid = apcKids[u32I];
    stSeed.pcType = (u32I < 2u) ? "chat_bot" : "chat_conv";
    CHECK(DM_OK == test__run_on_db(job__seed_hash, &stSeed));
  }

  CHECK(NULL != test__proj_upsert("P2", "LocalNewProj", "/tmp/p2", i64Now - 5000LL));

  CHECK(DM_OK == test__compute_digest_uids("chat_proj", NULL, 0u, &stPrimaryDig));
  memset(&stRec, 0, sizeof(stRec));
  stRec.pcPeer = "dev-primary";
  stRec.pstPrimary = &stPrimaryDig;
  CHECK(DM_OK == test__run_on_db(job__reconcile, &stRec));
  dm_free_tag(stPrimaryDig.pcLiveUidsJson);

  CHECK(NULL == test__proj_find("P1"));
  CHECK(1u == stRec.u32Deleted);
  for (u32I = 0u; u32I < 5u; u32I++)
  {
    stChk.pcType = (u32I < 2u) ? "chat_bot" : "chat_conv";
    stChk.pcUid = apcKids[u32I];
    stChk.bFound = DM_TRUE;
    CHECK(DM_OK == test__run_on_db(job__check_hash, &stChk));
    CHECK(DM_FALSE == stChk.bFound);
  }
  sync_get_stats(&stStats);
  CHECK(stStats.u64Bf258CascadeCleaned >= 5u);

  CHECK(NULL != test__proj_find("P2"));
  CHECK(1u == stRec.u32Protected);
  CHECK(stStats.u64Bf258Protected == 1u);
  CHECK(1u == sync_dirty_count());

  {
    const char *apcP2[1] = {"P2"};
    CHECK(DM_OK == test__compute_digest_uids("chat_proj", apcP2, 1u, &stFinalPrimaryDig));
    CHECK(DM_OK == test__proj_digest(NULL, &stFinalLocalDig, NULL));
    CHECK(0 == strcmp(stFinalPrimaryDig.acSha256Hex, stFinalLocalDig.acSha256Hex));
    dm_free_tag(stFinalPrimaryDig.pcLiveUidsJson);
    dm_free_tag(stFinalLocalDig.pcLiveUidsJson);
  }

  test__teardown();
  printf("[PASS] TC-SVC-012 reconcile_60s_bf258_guard\n");
  return 0;
}

/* ---------------- TC-SVC-013 + TC-DM-026 + TC-SVC-033: 4 通道隔离、鉴权与 0x10 帧拦截
 * ---------------- */

static int tc_svc_013_and_033_channels_auth_wire(void)
{
  uint8 au8Priv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acSigHex[DM_CRYPTO_ED25519_SIG_LEN * 2u + 1u];
  char acHello[512];
  const char *pcMsg = "peer-b:nonce-42";
  uint8 *pu8Blob = NULL;
  uint8 au8Ctrl[64];
  uint8 au8Rpc[128];
  uint32 u32I = 0u;
  uint64 u64T0 = 0u;
  uint64 u64ElapsedMs = 0u;
  bf_sync_stats_st stStats;

  test__setup("peer-a");
  CHECK(DM_OK == dm_crypto_ed25519_keygen(au8Priv, au8Pub));
  CHECK(DM_OK == dm_crypto_ed25519_sign(au8Priv, (const uint8 *)pcMsg, strlen(pcMsg), au8Sig));
  test__hex_encode(au8Sig, sizeof(au8Sig), acSigHex);

  CHECK(DM_OK == sync_peer_register("peer-b", au8Pub, DM_TRUE, test__peer_tx, &g_stEnv.stWire));

  memset(au8Ctrl, 0x11, sizeof(au8Ctrl));
  CHECK(DM_PERM == peer_send_chan("peer-b", BF_CHAN_ID_CTRL, au8Ctrl, sizeof(au8Ctrl)));

  {
    const char *pcBadTablet =
        "{\"proto_ver\":3,\"role\":\"mobile\",\"device_form_factor\":\"tablet\",\"role_tier\":20}";
    const char *pcBadPhone =
        "{\"proto_ver\":3,\"role\":\"mobile\",\"device_form_factor\":\"phone\",\"role_tier\":30}";
    CHECK(DM_INVALID == sync_peer_verify_hello("peer-b", pcBadTablet, strlen(pcBadTablet)));
    CHECK(DM_INVALID == sync_peer_verify_hello("peer-b", pcBadPhone, strlen(pcBadPhone)));
  }

  snprintf(acHello, sizeof(acHello),
           "{\"proto_ver\":3,\"role\":\"peer\",\"device_form_factor\":\"desktop\","
           "\"role_tier\":20,\"nonce\":\"nonce-42\",\"sig_hex\":\"%s\"}",
           acSigHex);
  acHello[strlen(acHello) - 3u] = (acHello[strlen(acHello) - 3u] == 'a') ? 'b' : 'a';
  CHECK(DM_CRYPTO_AUTH == sync_peer_verify_hello("peer-b", acHello, strlen(acHello)));

  snprintf(acHello, sizeof(acHello),
           "{\"proto_ver\":3,\"role\":\"peer\",\"device_form_factor\":\"desktop\","
           "\"role_tier\":20,\"nonce\":\"nonce-42\",\"sig_hex\":\"%s\",\"future_flag\":1}",
           acSigHex);
  CHECK(DM_OK == sync_peer_verify_hello("peer-b", acHello, strlen(acHello)));
  CHECK(DM_TRUE == sync_peer_is_authed("peer-b"));

  /* 红队回归：hello 任意拒返路径必须显式清零 bAuthed=DM_FALSE，防止保留旧鉴权态 */
  {
    const char *apcBadHellos[4] = {
        "{\"proto_ver\":99,\"role\":\"peer\",\"device_form_factor\":\"desktop\",\"role_tier\":20}",
        "{\"proto_ver\":3,\"role\":\"peer\",\"device_form_factor\":\"desktop\",\"role_tier\":1}",
        "{\"proto_ver\":3,\"role\":\"peer\",\"device_form_factor\":\"watch\",\"role_tier\":20}",
        "{not-json",
    };
    for (u32I = 0u; u32I < 4u; u32I++)
    {
      CHECK(DM_OK == sync_peer_verify_hello("peer-b", acHello, strlen(acHello)));
      CHECK(DM_TRUE == sync_peer_is_authed("peer-b"));
      CHECK(DM_OK !=
            sync_peer_verify_hello("peer-b", apcBadHellos[u32I], strlen(apcBadHellos[u32I])));
      CHECK(DM_FALSE == sync_peer_is_authed("peer-b"));
      CHECK(DM_PERM == peer_send_chan("peer-b", BF_CHAN_ID_CTRL, au8Ctrl, sizeof(au8Ctrl)));
    }
    /* 重新合法鉴权继续 4 通道隔离压测 */
    CHECK(DM_OK == sync_peer_verify_hello("peer-b", acHello, strlen(acHello)));
  }

  pu8Blob = (uint8 *)dm_malloc_tag(BF_WIRE_BLOB_CHUNK_MAX_BYTES, DM_MEM_TAG_SCENARIO);
  CHECK(NULL != pu8Blob);
  memset(pu8Blob, 0x5A, BF_WIRE_BLOB_CHUNK_MAX_BYTES);
  memset(au8Rpc, 0x22, sizeof(au8Rpc));

  u64T0 = dm_hrtime();
  for (u32I = 0u; u32I < 160u; u32I++)
  {
    CHECK(DM_OK ==
          peer_send_chan("peer-b", BF_CHAN_ID_BLOB_MEDIA, pu8Blob, BF_WIRE_BLOB_CHUNK_MAX_BYTES));
    if (0u == (u32I % 16u))
    {
      CHECK(DM_OK == peer_send_chan("peer-b", BF_CHAN_ID_CTRL, au8Ctrl, sizeof(au8Ctrl)));
      CHECK(DM_OK == peer_send_chan("peer-b", BF_CHAN_ID_RPC, au8Rpc, sizeof(au8Rpc)));
    }
  }
  u64ElapsedMs = (dm_hrtime() - u64T0) / 1000000ULL;
  dm_free_tag(pu8Blob);

  CHECK(u64ElapsedMs < 200u);
  CHECK(0u == g_stEnv.stWire.u32TxOffLoopCount);
  CHECK(160u == g_stEnv.stWire.u32ChanFrames[BF_CHAN_ID_BLOB_MEDIA - 1u]);
  CHECK((160ULL * (uint64)BF_WIRE_BLOB_CHUNK_MAX_BYTES) ==
        g_stEnv.stWire.u64ChanBytes[BF_CHAN_ID_BLOB_MEDIA - 1u]);
  CHECK(10u == g_stEnv.stWire.u32ChanFrames[BF_CHAN_ID_CTRL - 1u]);
  CHECK(10u == g_stEnv.stWire.u32ChanFrames[BF_CHAN_ID_RPC - 1u]);

  {
    uint8 au8Raw[DM_FRAME_HEAD + 4u];
    dm_frame_head_st stHead;
    memset(&stHead, 0, sizeof(stHead));
    stHead.u16Magic = DM_FRAME_MAGIC;
    stHead.u8Ver = DM_FRAME_VER;
    stHead.u8Hlen = DM_FRAME_HLEN_MIN;
    stHead.u8Type = DM_FRAME_T_NOTIFY;
    stHead.u8Flag = 0u;
    stHead.u32Len = 4u;
    CHECK(0 == dm_frame_put(au8Raw, &stHead));
    memcpy(au8Raw + DM_FRAME_HEAD, "ping", 4u);
    CHECK(DM_OK ==
          sync_peer_on_frame_bytes("peer-b", BF_CHAN_ID_CTRL, au8Raw, sizeof(au8Raw), &stHead));
    CHECK(DM_TRUE == sync_peer_is_connected("peer-b"));

    au8Raw[3] = (uint8)((au8Raw[3] & 0xE0u) | 0x10u);
    CHECK(DM_LINK_ERR_WIRE ==
          sync_peer_on_frame_bytes("peer-b", BF_CHAN_ID_CTRL, au8Raw, sizeof(au8Raw), &stHead));
    CHECK(DM_FALSE == sync_peer_is_connected("peer-b"));
    sync_get_stats(&stStats);
    CHECK(stStats.u64BadFlagRejected >= 1u);
  }

  dm_crypto_zero(au8Priv, sizeof(au8Priv));
  test__teardown();
  printf("[PASS] TC-SVC-013 & TC-DM-026 & TC-SVC-033 channels_auth_wire\n");
  return 0;
}

/* ---------------- 红队专项回归：Unicode 转义剥离、并发 _Thread_local、512+ 扩容与控制字符转义
 * ---------------- */

static int tc_redteam_p0_p1_p2_regressions(void)
{
  char *pcStripped = NULL;
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  uint32 u32I = 0u;

  test__setup("dev-redteam");
  bf_svc_sync_set_epoch(12u, DM_TRUE);
  CHECK(DM_OK == sync_peer_register("dev-peer", NULL, DM_TRUE, test__peer_tx, &g_stEnv.stWire));
  sync_peer_set_authed("dev-peer", DM_TRUE);

  /* 1. Unicode 转义绕过 BF-243："\u0077ork_dir"、nested "work\u005fdir" 等必须 100% 被剥离 */
  {
    const char *pcEvil = "{\"name\":\"Safe\",\"\\u0077ork_dir\":\"/secret/mac\","
                         "\"nested\":{\"work\\u005fdir\":\"/secret/nested\","
                         "\"local_\\u0063ached_path\":\"/secret/cache\","
                         "\"\\u0063li_abs_path\":\"/secret/cli\",\"keep\":42}}";
    CHECK(DM_OK == sync_strip_local_paths_json(pcEvil, &pcStripped));
    CHECK(NULL != pcStripped);
    CHECK(NULL == strstr(pcStripped, "/secret/mac"));
    CHECK(NULL == strstr(pcStripped, "/secret/nested"));
    CHECK(NULL == strstr(pcStripped, "/secret/cache"));
    CHECK(NULL == strstr(pcStripped, "/secret/cli"));
    pstDoc = dm_json_read(pcStripped, strlen(pcStripped), 0u, &iErr);
    CHECK(NULL != pstDoc);
    CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/name", ""), "Safe"));
    CHECK(42 == dm_json_int(dm_json_doc_root(pstDoc), "/nested/keep", 0));
    CHECK(NULL == dm_json_str(dm_json_doc_root(pstDoc), "/work_dir", NULL));
    CHECK(NULL == dm_json_str(dm_json_doc_root(pstDoc), "/nested/work_dir", NULL));
    CHECK(NULL == dm_json_str(dm_json_doc_root(pstDoc), "/nested/local_cached_path", NULL));
    CHECK(NULL == dm_json_str(dm_json_doc_root(pstDoc), "/nested/cli_abs_path", NULL));
    dm_json_doc_free(pstDoc);
    dm_free_tag(pcStripped);
  }

  /* 2. 主/DB 线程真并发：DB 线程回放远端 delta 置 _Thread_local bApplyingRemote=TRUE
   * 期间，主线程真实编辑不被吞 */
  {
    test_db_run_ctx_st stCtx;
    apply_arg_st stApply;
    bf_sync_stats_st stStats;
    const char *pcDelta = "{\"type\":\"delta\",\"epoch\":12,\"origin_dev\":\"dev-peer\",\"seq\":1,"
                          "\"items\":[{\"entity_type\":\"chat_proj\",\"uid\":\"p_remote\","
                          "\"op\":\"put\",\"deleted_ms\":0,\"payload\":{\"name\":\"FromPeer\"}}]}";

    CHECK(DM_OK == dm_sem_init(&g_stEnv.stGate.stEnteredApply, 0u));
    CHECK(DM_OK == dm_sem_init(&g_stEnv.stGate.stReleaseApply, 0u));
    g_stEnv.stGate.bEnabled = DM_TRUE;
    g_stEnv.stWire.bEchoInApply = DM_TRUE;

    memset(&stCtx, 0, sizeof(stCtx));
    stApply.pcPeer = "dev-peer";
    stApply.pcJson = pcDelta;
    stCtx.pfJob = job__apply_delta;
    stCtx.pvArg = &stApply;

    CHECK(DM_OK == dm_db_submit(test__db_job_wrap, test__db_done_wrap, &stCtx));
    /* 等待 DB 线程进入 pfApply（此刻 DB 线程 t_bSyncApplyingRemote == DM_TRUE） */
    dm_sem_wait(&g_stEnv.stGate.stEnteredApply);

    /* 主线程此刻发起真实业务编辑：必须正常入脏队列，绝不被 DB 线程回放态吞掉 */
    CHECK(DM_OK ==
          sync_notify_change("chat_proj", "p_main_concurrent", "{\"name\":\"MainConcurrent\"}"));
    CHECK(1u == sync_dirty_count());

    /* 放行 DB 线程完成回放（其内部触发的回声应被 DB 线程 _Thread_local 精准拦截） */
    dm_sem_post(&g_stEnv.stGate.stReleaseApply);
    while (DM_FALSE == stCtx.bDone)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    sync_drain_main_pending();
    CHECK(DM_OK == stCtx.iRc);
    CHECK(1u == sync_dirty_count());
    sync_get_stats(&stStats);
    CHECK(stStats.u64EchoSuppressed >= 1u);
    CHECK(1u == g_stEnv.u32AfterCommitCount);
    CHECK(0u == g_stEnv.u32AfterCommitOffLoop);
    CHECK(0u == g_stEnv.u32OnAppliedOffLoop);

    g_stEnv.stGate.bEnabled = DM_FALSE;
    g_stEnv.stWire.bEchoInApply = DM_FALSE;
    dm_sem_destroy(&g_stEnv.stGate.stEnteredApply);
    dm_sem_destroy(&g_stEnv.stGate.stReleaseApply);
    /* 清空刚才入队的 1 条记录 */
    CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));
  }

  /* 3. 满 512 槽不丢事件：连续入队 520 个不同 UID，动态扩容全部接住并冲刷零丢 */
  for (u32I = 0u; u32I < 520u; u32I++)
  {
    char acUid[32];
    char acJson[64];
    snprintf(acUid, sizeof(acUid), "bulk_%u", (unsigned)u32I);
    snprintf(acJson, sizeof(acJson), "{\"name\":\"Item%u\"}", (unsigned)u32I);
    CHECK(DM_OK == sync_notify_change("chat_proj", acUid, acJson));
  }
  CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));
  CHECK(0u == sync_dirty_count());
  CHECK(0u == g_stEnv.stWire.u32TxOffLoopCount);

  /* 4. P2 JSON 控制字符转义（\r / \t / \x01）：生成摘要数组必须通过严格 RFC 8259 解析 */
  {
    const char *apcCtrl[1] = {"uid\twith\r\nctrl\x01end"};
    bf_sync_digest_st stDig;
    CHECK(DM_OK == test__compute_digest_uids("chat_proj", apcCtrl, 1u, &stDig));
    pstDoc = dm_json_read(stDig.pcLiveUidsJson, strlen(stDig.pcLiveUidsJson), 0u, &iErr);
    CHECK(NULL != pstDoc);
    dm_json_doc_free(pstDoc);
    dm_free_tag(stDig.pcLiveUidsJson);
  }

  test__teardown();
  printf("[PASS] TC-REDTEAM unicode_strip + thread_local_concurrent + 520_no_drop + ctrl_escape\n");
  return 0;
}

/* ---------------- BF-382: 3 节点三角拓扑防同步风暴回归 ---------------- */

typedef struct test_sql_item_ctx
{
  bool_t bSelfSkip;
} test_sql_item_ctx_st;

static int test__sql_item_apply(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                dm_in const char *pcJson, dm_io void *pvCtx)
{
  test_sql_item_ctx_st *pstC = (test_sql_item_ctx_st *)pvCtx;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  int iErr = DM_OK;
  int iRc = DM_OK;
  int64 i64Ver = 0;
  const char *pcVal = "";

  if ((NULL != pstC) && (DM_TRUE == pstC->bSelfSkip))
  {
    return DM_OK;
  }
  pstDoc = dm_json_read(pcJson, strlen(pcJson), 4096u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  pcVal = dm_json_str(pstR, "/val", "");
  i64Ver = dm_json_int(pstR, "/ver", 1);
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO test_tri_ent(uid, val, ver) VALUES(?1,?2,?3) "
                   "ON CONFLICT(uid) DO UPDATE SET val=excluded.val, ver=excluded.ver "
                   "WHERE excluded.ver > test_tri_ent.ver;",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    (void)dm_db_bind_text(pstS, 2, pcVal, -1);
    (void)dm_db_bind_int64(pstS, 3, i64Ver);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int job__create_tri_table(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pvUser;
  return dm_db_exec(pstDb, "CREATE TABLE IF NOT EXISTS test_tri_ent ("
                           " uid TEXT PRIMARY KEY, val TEXT NOT NULL, ver INTEGER NOT NULL);");
}

static int tc_bf382_triangle_anti_loop_and_noop_guard(void)
{
  test_wire_cap_st stCapA;
  test_wire_cap_st stCapC;
  test_sql_item_ctx_st stSqlCtx;
  bf_sync_entity_reg_st stReg;
  bf_sync_stats_st stStatsBefore;
  bf_sync_stats_st stStatsAfter;
  apply_arg_st stApply;
  const char *pcDelta1 =
      "{\"type\":\"delta\",\"epoch\":10,\"origin_dev\":\"node-a\",\"seq\":1,"
      "\"frame_id\":\"node-a:10:1\",\"items\":[{\"entity_type\":\"tri_ent\",\"uid\":\"k1\","
      "\"op\":\"put\",\"deleted_ms\":0,\"payload\":{\"val\":\"v2\",\"ver\":2}}]}";
  const char *pcDeltaStale =
      "{\"type\":\"delta\",\"epoch\":10,\"origin_dev\":\"node-a\",\"seq\":2,"
      "\"frame_id\":\"node-a:10:2\",\"items\":[{\"entity_type\":\"tri_ent\",\"uid\":\"k1\","
      "\"op\":\"put\",\"deleted_ms\":0,\"payload\":{\"val\":\"v1\",\"ver\":1}}]}";
  const char *pcDeltaSelfLoop =
      "{\"type\":\"delta\",\"epoch\":10,\"origin_dev\":\"node-b\",\"seq\":9,"
      "\"frame_id\":\"node-b:10:9\",\"items\":[{\"entity_type\":\"tri_ent\",\"uid\":\"k2\","
      "\"op\":\"put\",\"deleted_ms\":0,\"payload\":{\"val\":\"loop\",\"ver\":1}}]}";
  const char *pcDeltaSelfSkip =
      "{\"type\":\"delta\",\"epoch\":10,\"origin_dev\":\"node-a\",\"seq\":3,"
      "\"frame_id\":\"node-a:10:3\",\"items\":[{\"entity_type\":\"tri_ent\",\"uid\":\"k_self\","
      "\"op\":\"put\",\"deleted_ms\":0,\"payload\":{\"val\":\"skip\",\"ver\":1}}]}";

  memset(&stCapA, 0, sizeof(stCapA));
  memset(&stCapC, 0, sizeof(stCapC));
  memset(&stSqlCtx, 0, sizeof(stSqlCtx));
  test__setup("node-b");
  bf_svc_sync_set_epoch(10u, DM_FALSE);
  CHECK(DM_OK == test__run_on_db(job__create_tri_table, NULL));

  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "tri_ent";
  stReg.u32SchemaVer = 1u;
  stReg.pfApply = test__sql_item_apply;
  stReg.pvCtx = &stSqlCtx;
  CHECK(DM_OK == sync_register_entity(&stReg));
  CHECK(DM_OK == sync_peer_register("node-a", NULL, DM_TRUE, test__peer_tx, &stCapA));
  CHECK(DM_OK == sync_peer_register("node-c", NULL, DM_TRUE, test__peer_tx, &stCapC));
  sync_peer_set_authed("node-a", DM_TRUE);
  sync_peer_set_authed("node-c", DM_TRUE);

  /* 1. 首跳 A -> B：真实修改 1 行，仅向 C 中继 1 次，绝不回发给 A */
  sync__tr_submit_delta_rx("node-a", pcDelta1, (uint32)strlen(pcDelta1));
  while (0u == stCapC.u32DeltaCnt)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  CHECK(0u == stCapA.u32DeltaCnt);
  CHECK(1u == stCapC.u32DeltaCnt);

  /* 2. 三角另一侧 C -> B 再次送来同一 frame_id：命中去重环直接丢弃，0 转发 */
  sync_get_stats(&stStatsBefore);
  sync__tr_submit_delta_rx("node-c", pcDelta1, (uint32)strlen(pcDelta1));
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  sync_get_stats(&stStatsAfter);
  CHECK(stStatsAfter.u64EchoSuppressed == (stStatsBefore.u64EchoSuppressed + 1u));
  CHECK(0u == stCapA.u32DeltaCnt);
  CHECK(1u == stCapC.u32DeltaCnt);

  /* 3. 本节点源头 delta 经三角绕回 B (origin_dev == node-b)：直接丢弃，0 转发 */
  sync_get_stats(&stStatsBefore);
  sync__tr_submit_delta_rx("node-c", pcDeltaSelfLoop, (uint32)strlen(pcDeltaSelfLoop));
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  sync_get_stats(&stStatsAfter);
  CHECK(stStatsAfter.u64EchoSuppressed == (stStatsBefore.u64EchoSuppressed + 1u));
  CHECK(0u == stCapA.u32DeltaCnt);
  CHECK(1u == stCapC.u32DeltaCnt);

  /* 4. 过期更新导致 SQL 0 行变更：u32LastDeltaChanged 必为 0 且不触发中继 */
  stApply.pcPeer = "node-a";
  stApply.pcJson = pcDeltaStale;
  CHECK(DM_OK == test__run_on_db(job__apply_delta, &stApply));
  CHECK(0u == g_stSync.u32LastDeltaChanged);
  sync__tr_submit_delta_rx("node-a", pcDeltaStale, (uint32)strlen(pcDeltaStale));
  CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));
  CHECK(0u == stCapA.u32DeltaCnt);
  CHECK(1u == stCapC.u32DeltaCnt);

  /* 5. pfApply 自跳过（0 条 SQL）：u32LastDeltaChanged 必为 0 且不触发中继 */
  stSqlCtx.bSelfSkip = DM_TRUE;
  stApply.pcPeer = "node-a";
  stApply.pcJson = pcDeltaSelfSkip;
  CHECK(DM_OK == test__run_on_db(job__apply_delta, &stApply));
  CHECK(0u == g_stSync.u32LastDeltaChanged);

  test__teardown();
  printf("[PASS] TC-BF382 triangle_anti_loop_and_noop_guard\n");
  return 0;
}

/* ---------------- BF-445 (1): 600 条对账 0 误删 + truncated 保护 + 超限精简帧 ---------------- */

#define TEST_BULK_MAX 650u

typedef struct test_bulk_store
{
  bool_t abAlive[TEST_BULK_MAX];
  char aacUids[TEST_BULK_MAX][32];
  uint32 u32Total;
  uint32 u32DeletedCalls;
} test_bulk_store_st;

static test_bulk_store_st g_stBulk;

static int test__bulk_delete(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  uint32 u32I = 0u;
  (void)pstDb;
  (void)pvCtx;
  for (u32I = 0u; u32I < g_stBulk.u32Total; u32I++)
  {
    if ((DM_TRUE == g_stBulk.abAlive[u32I]) && (0 == strcmp(g_stBulk.aacUids[u32I], pcUid)))
    {
      g_stBulk.abAlive[u32I] = DM_FALSE;
      g_stBulk.u32DeletedCalls++;
      return DM_OK;
    }
  }
  return DM_OK;
}

static int test__bulk_digest(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                             dm_io void *pvCtx)
{
  const char *apcUids[TEST_BULK_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  (void)pstDb;
  (void)pvCtx;
  for (u32I = 0u; u32I < g_stBulk.u32Total; u32I++)
  {
    if (DM_TRUE == g_stBulk.abAlive[u32I])
    {
      apcUids[u32Cnt++] = g_stBulk.aacUids[u32I];
    }
  }
  return test__compute_digest_uids("bulk_ent", apcUids, u32Cnt, pstOut);
}

static uint32 test__bulk_alive_count(void)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  for (u32I = 0u; u32I < g_stBulk.u32Total; u32I++)
  {
    if (DM_TRUE == g_stBulk.abAlive[u32I])
    {
      u32Cnt++;
    }
  }
  return u32Cnt;
}

static int test__huge_digest(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                             dm_io void *pvCtx)
{
  const uint32 u32Count = 9000u;
  size_t uCap = 320000u;
  size_t uLen = 0u;
  char *pcArr = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  uint32 u32I = 0u;
  (void)pstDb;
  (void)pvCtx;

  memset(pstOut, 0, sizeof(*pstOut));
  snprintf(pstOut->acEntityType, sizeof(pstOut->acEntityType), "huge_ent");
  snprintf(pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex),
           "1111111111111111111111111111111111111111111111111111111111111111");
  pstOut->u32LiveCount = u32Count;
  if (NULL == pcArr)
  {
    return DM_ALLOC;
  }
  pcArr[uLen++] = '[';
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    int iN = snprintf(pcArr + uLen, uCap - uLen, "%s\"huge_entity_uid_record_%06u\"",
                      (u32I > 0u) ? "," : "", (unsigned)u32I);
    if (iN > 0)
    {
      uLen += (size_t)iN;
    }
  }
  pcArr[uLen++] = ']';
  pcArr[uLen] = '\0';
  pstOut->pcLiveUidsJson = pcArr;
  return DM_OK;
}

static int job__seed_bulk_hashes(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  uint32 u32I = 0u;
  int iRc = DM_OK;
  (void)pvUser;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < g_stBulk.u32Total); u32I++)
  {
    iRc = sync__hash_upsert_db(pstDb, "bulk_ent", g_stBulk.aacUids[u32I],
                               "0000000000000000000000000000000000000000000000000000000000000001",
                               sync__now_ms());
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static int job__run_reconcile_sender(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  return sync__reconcile_db_job(pstDb, pvUser);
}

static int tc_bf445_reconcile_600_and_truncated(void)
{
  bf_sync_entity_reg_st stReg;
  bf_sync_digest_st stDig600;
  rec_arg_st stRec;
  uint32 u32I = 0u;

  memset(&g_stBulk, 0, sizeof(g_stBulk));
  for (u32I = 0u; u32I < 600u; u32I++)
  {
    g_stBulk.abAlive[u32I] = DM_TRUE;
    snprintf(g_stBulk.aacUids[u32I], sizeof(g_stBulk.aacUids[u32I]), "b_%04u", (unsigned)u32I);
  }
  g_stBulk.u32Total = 600u;

  test__setup("dev-follower-600");
  bf_svc_sync_set_epoch(20u, DM_FALSE);
  bf_svc_sync_set_primary("dev-primary");
  CHECK(DM_OK == sync_peer_register("dev-primary", NULL, DM_TRUE, test__peer_tx, &g_stEnv.stWire));
  sync_peer_set_authed("dev-primary", DM_TRUE);

  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "bulk_ent";
  stReg.u32SchemaVer = 1u;
  stReg.pfDelete = test__bulk_delete;
  stReg.pfDigest = test__bulk_digest;
  CHECK(DM_OK == sync_register_entity(&stReg));
  CHECK(DM_OK == test__run_on_db(job__seed_bulk_hashes, NULL));

  /* 1. 600 条完整 digest 走 sync__tr_submit_digest_rx：旧 512 截断会误删 88 条，现必须 0 误删 */
  CHECK(DM_OK == test__bulk_digest(NULL, &stDig600, NULL));
  CHECK(600u == stDig600.u32LiveCount);
  {
    size_t uPayCap = strlen(stDig600.pcLiveUidsJson) + 256u;
    char *pcPay = (char *)dm_malloc_tag(uPayCap, DM_MEM_TAG_SCENARIO);
    int iN = 0;
    CHECK(NULL != pcPay);
    iN = snprintf(pcPay, uPayCap,
                  "{\"type\":\"digest\",\"epoch\":20,\"entity_type\":\"bulk_ent\","
                  "\"sha256_hex\":\"%s\",\"live_count\":600,\"truncated\":false,\"live_uids\":%s}",
                  stDig600.acSha256Hex, stDig600.pcLiveUidsJson);
    CHECK(iN > 0);
    sync__tr_submit_digest_rx("dev-primary", pcPay, (uint32)iN);
    dm_free_tag(pcPay);
    /* 用一条同步 DB 任务做顺序屏障，确保上面的异步 digest DB 作业已完全执行完毕 */
    CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));
    CHECK(600u == test__bulk_alive_count());
    CHECK(0u == g_stBulk.u32DeletedCalls);
  }

  /* 2. 600 条匹配 + 1 条真实 Extra（走 >64 排序 + bsearch 路径）：仅删该 1 条 Extra，600 条 0 误删
   */
  g_stBulk.abAlive[600u] = DM_TRUE;
  snprintf(g_stBulk.aacUids[600u], sizeof(g_stBulk.aacUids[600u]), "b_extra_old");
  g_stBulk.u32Total = 601u;
  CHECK(DM_OK == test__run_on_db(job__seed_bulk_hashes, NULL));
  memset(&stRec, 0, sizeof(stRec));
  stRec.pcPeer = "dev-primary";
  stRec.pstPrimary = &stDig600;
  CHECK(DM_OK == test__run_on_db(job__reconcile, &stRec));
  CHECK(0u == stRec.u32Missing);
  CHECK(1u == stRec.u32Deleted);
  CHECK(0u == stRec.u32Protected);
  CHECK(600u == test__bulk_alive_count());
  CHECK(DM_FALSE == g_stBulk.abAlive[600u]);
  g_stBulk.u32Total = 600u;

  /* 3. truncated=true 保护：哈希/数量不等时硬禁止 Extra 删除，仅置 u32Missing=1 */
  {
    bf_sync_digest_st stTrunc;
    memset(&stTrunc, 0, sizeof(stTrunc));
    snprintf(stTrunc.acEntityType, sizeof(stTrunc.acEntityType), "bulk_ent");
    snprintf(stTrunc.acSha256Hex, sizeof(stTrunc.acSha256Hex),
             "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    stTrunc.u32LiveCount = 605u;
    stTrunc.bTruncated = DM_TRUE;
    stTrunc.pcLiveUidsJson = "[]";
    memset(&stRec, 0, sizeof(stRec));
    stRec.pcPeer = "dev-primary";
    stRec.pstPrimary = &stTrunc;
    CHECK(DM_OK == test__run_on_db(job__reconcile, &stRec));
    CHECK(1u == stRec.u32Missing);
    CHECK(0u == stRec.u32Deleted);
    CHECK(600u == test__bulk_alive_count());
  }

  /* 4. 伪造 truncated=false 但 live_uids 为空或残缺：接收端与对账端双保险 0 误删 */
  {
    const char *pcPartial =
        "{\"type\":\"digest\",\"epoch\":20,\"entity_type\":\"bulk_ent\","
        "\"sha256_hex\":\"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb\","
        "\"live_count\":600,\"truncated\":false,\"live_uids\":[\"b_0000\",\"b_0001\"]}";
    sync__tr_submit_digest_rx("dev-primary", pcPartial, (uint32)strlen(pcPartial));
    CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));
    CHECK(600u == test__bulk_alive_count());

    bf_sync_digest_st stEmptyList;
    memset(&stEmptyList, 0, sizeof(stEmptyList));
    snprintf(stEmptyList.acEntityType, sizeof(stEmptyList.acEntityType), "bulk_ent");
    snprintf(stEmptyList.acSha256Hex, sizeof(stEmptyList.acSha256Hex),
             "cccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccccc");
    stEmptyList.u32LiveCount = 600u;
    stEmptyList.bTruncated = DM_FALSE;
    stEmptyList.pcLiveUidsJson = "[]";
    memset(&stRec, 0, sizeof(stRec));
    stRec.pcPeer = "dev-primary";
    stRec.pstPrimary = &stEmptyList;
    CHECK(DM_OK == test__run_on_db(job__reconcile, &stRec));
    CHECK(1u == stRec.u32Missing);
    CHECK(0u == stRec.u32Deleted);
    CHECK(600u == test__bulk_alive_count());
  }

  /* 5. 发送端超 BF_CHAN_MAX_FRAME_SYNC-256u 自动降级精简帧，绝不静默丢帧 */
  {
    bf_sync_entity_reg_st stHuge;
    uint32 u32Before = g_stEnv.stWire.u32DeltaCnt;
    bf_svc_sync_set_epoch(20u, DM_TRUE);
    bf_svc_sync_set_primary("dev-follower-600");
    memset(&stHuge, 0, sizeof(stHuge));
    stHuge.pcEntityType = "huge_ent";
    stHuge.u32SchemaVer = 1u;
    stHuge.pfDigest = test__huge_digest;
    CHECK(DM_OK == sync_register_entity(&stHuge));
    CHECK(DM_OK == test__run_on_db(job__run_reconcile_sender, NULL));
    CHECK(g_stEnv.stWire.u32DeltaCnt > u32Before);
    CHECK(NULL != strstr(g_stEnv.stWire.acLastDelta, "\"entity_type\":\"huge_ent\""));
    CHECK(NULL != strstr(g_stEnv.stWire.acLastDelta, "\"truncated\":true"));
    CHECK(NULL != strstr(g_stEnv.stWire.acLastDelta, "\"live_uids\":[]"));
    CHECK(NULL != strstr(g_stEnv.stWire.acLastDelta, "\"live_count\":9000"));
  }

  dm_free_tag(stDig600.pcLiveUidsJson);
  test__teardown();
  printf("[PASS] TC-BF445 reconcile_600_no_delete_and_truncated_guard\n");
  return 0;
}

/* ---------------- BF-445 (2): 3 节点星型中继精确路由 + sync_flush_async ---------------- */

typedef struct test_rpc_tx_cap
{
  char acLastHopPeer[64];
  uint32 u32RpcFrames;
  uint32 u32SyncFrames;
} test_rpc_tx_cap_st;

static int test__hop_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                             dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  test_rpc_tx_cap_st *pstC = (test_rpc_tx_cap_st *)pvUser;
  (void)pu8Frame;
  (void)u32Len;
  snprintf(pstC->acLastHopPeer, sizeof(pstC->acLastHopPeer), "%s", pcPeerID);
  if (BF_CHAN_ID_RPC == u8ChanID)
  {
    pstC->u32RpcFrames++;
  }
  else if (BF_CHAN_ID_SYNC == u8ChanID)
  {
    pstC->u32SyncFrames++;
  }
  return DM_OK;
}

typedef struct test_flush_async_ctx
{
  bool_t bCalled;
  bool_t bInLoop;
  int iRc;
  uint32 u32FramesAtCb;
  test_rpc_tx_cap_st *pstCap;
} test_flush_async_ctx_st;

static void test__on_flush_async_done(dm_in int iRc, dm_io void *pvUser)
{
  test_flush_async_ctx_st *pstC = (test_flush_async_ctx_st *)pvUser;
  pstC->bCalled = DM_TRUE;
  pstC->bInLoop = dm_in_loop();
  pstC->iRc = iRc;
  pstC->u32FramesAtCb = (NULL != pstC->pstCap) ? pstC->pstCap->u32SyncFrames : 0u;
}

static void test__dummy_rpc_resp(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                                 dm_io void *pvUser)
{
  (void)iRc;
  (void)pcRespJson;
  (void)uRespLen;
  (void)pvUser;
}

static int tc_bf445_star_routing_and_async_flush(void)
{
  test_rpc_tx_cap_st stCap;
  test_flush_async_ctx_st stFlushCtx;

  memset(&stCap, 0, sizeof(stCap));

  /* 场景 A：主设备视角（bIsPrimary=TRUE），直连 F1、F2，离线节点 C 不可误中继 */
  test__setup("node-primary");
  bf_svc_sync_set_epoch(10u, DM_TRUE);
  bf_svc_sync_set_primary("node-primary");
  CHECK(DM_OK == bf_svc_sync_transport_start(0u, NULL));
  CHECK(DM_OK == sync_peer_register("node-f1", NULL, DM_TRUE, test__hop_peer_tx, &stCap));
  CHECK(DM_OK == sync_peer_register("node-f2", NULL, DM_TRUE, test__hop_peer_tx, &stCap));
  sync_peer_set_authed("node-f1", DM_TRUE);
  sync_peer_set_authed("node-f2", DM_TRUE);

  CHECK(DM_TRUE == bf_svc_sync_is_direct_peer("node-f1"));
  CHECK(DM_TRUE == bf_svc_sync_is_direct_peer("node-f2"));
  CHECK(DM_FALSE == bf_svc_sync_is_direct_peer("node-offline"));
  CHECK(DM_TRUE == bf_svc_sync_has_authed_peer(NULL));
  CHECK(DM_TRUE == bf_svc_sync_has_authed_peer(""));
  CHECK(DM_TRUE == bf_svc_sync_has_authed_peer("node-f1"));
  CHECK(DM_FALSE == bf_svc_sync_has_authed_peer("node-offline"));
  CHECK(DM_NOT_FOUND == bf_svc_sync_rpc_call("node-offline", 1001u, 0u, "{}", 2u, 500u,
                                             test__dummy_rpc_resp, NULL));
  CHECK(DM_OK ==
        bf_svc_sync_rpc_call("node-f1", 1001u, 0u, "{}", 2u, 500u, test__dummy_rpc_resp, NULL));
  CHECK(0 == strcmp(stCap.acLastHopPeer, "node-f1"));
  bf_svc_sync_transport_stop();
  test__teardown();

  /* 场景 B：从设备 F1 视角（bIsPrimary=FALSE, primary=node-primary），经主设备中继到 F2 */
  memset(&stCap, 0, sizeof(stCap));
  test__setup("node-f1");
  bf_svc_sync_set_epoch(10u, DM_FALSE);
  bf_svc_sync_set_primary("node-primary");
  CHECK(DM_OK == bf_svc_sync_transport_start(0u, NULL));
  CHECK(DM_OK == sync_peer_register("node-primary", NULL, DM_TRUE, test__hop_peer_tx, &stCap));
  sync_peer_set_authed("node-primary", DM_TRUE);

  CHECK(DM_TRUE == bf_svc_sync_is_direct_peer("node-primary"));
  CHECK(DM_FALSE == bf_svc_sync_is_direct_peer("node-f2"));
  CHECK(DM_TRUE == bf_svc_sync_has_authed_peer("node-primary"));
  CHECK(DM_TRUE == bf_svc_sync_has_authed_peer("node-f2"));
  CHECK(DM_OK == bf_svc_sync_rpc_call("node-f2", 1002u, 0u, "{\"k\":1}", 7u, 500u,
                                      test__dummy_rpc_resp, NULL));
  CHECK(1u == stCap.u32RpcFrames);
  CHECK(0 == strcmp(stCap.acLastHopPeer, "node-primary"));

  /* 主设备断线后：即使直连了 F2，对 node-primary / node-f3 也必须返 FALSE（绝不乱借道 F2） */
  sync_peer_disconnect("node-primary");
  CHECK(DM_FALSE == bf_svc_sync_has_authed_peer("node-f2"));
  CHECK(DM_FALSE == bf_svc_sync_has_authed_peer(NULL));
  CHECK(DM_OK == sync_peer_register("node-f2", NULL, DM_TRUE, test__hop_peer_tx, &stCap));
  sync_peer_set_authed("node-f2", DM_TRUE);
  CHECK(DM_TRUE == bf_svc_sync_has_authed_peer("node-f2"));
  CHECK(DM_FALSE == bf_svc_sync_has_authed_peer("node-primary"));
  CHECK(DM_FALSE == bf_svc_sync_has_authed_peer("node-f3"));

  /* 场景 C：sync_flush_async 在 DB 冲刷完成后先在主循环发帧，再触发 pfDone 回调 */
  memset(&stFlushCtx, 0, sizeof(stFlushCtx));
  stFlushCtx.pstCap = &stCap;
  CHECK(DM_OK == sync_notify_change("chat_proj", "p_async_1", "{\"name\":\"AsyncOk\"}"));
  CHECK(DM_OK == sync_flush_async("node-f2", test__on_flush_async_done, &stFlushCtx));
  while (DM_FALSE == stFlushCtx.bCalled)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  CHECK(DM_OK == stFlushCtx.iRc);
  CHECK(DM_TRUE == stFlushCtx.bInLoop);
  CHECK(stFlushCtx.u32FramesAtCb >= 1u);
  CHECK(0 == strcmp(stCap.acLastHopPeer, "node-f2"));

  bf_svc_sync_transport_stop();
  test__teardown();
  printf("[PASS] TC-BF445 star_routing_3node_and_sync_flush_async\n");
  return 0;
}

/* ---------------- BF-445 (3): HB primary_device_id + ping_all + alt direct + 50x 启停
 * ---------------- */

typedef struct test_mock_peer_ctx
{
  uint8 au8SrvPriv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8SrvPub[DM_CRYPTO_ED25519_PUB_LEN];
  uint8 au8CliPriv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8CliPub[DM_CRYPTO_ED25519_PUB_LEN];
  bool_t bGotHbWithPrimary;
  bool_t bGotHbAckWithPrimary;
  bool_t bSrvGotHb;
  char acSrvGotRemotePrimary[64];
  bool_t bClosed;
  dm_tcp_st stCliTcp;
  dm_connect_st stConn;
  uint8 au8Rx[4096];
  size_t uRxLen;
  char acScratch[2048];
} test_mock_peer_ctx_st;

static test_mock_peer_ctx_st *g_pstMockPeer = NULL;

static int test__srv_build_hello(dm_in const char *pcNonce, dm_out bf_sync_hello_info_st *pstOut,
                                 dm_io void *pvUser)
{
  test_mock_peer_ctx_st *pstM = (test_mock_peer_ctx_st *)pvUser;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acMsg[128];
  int iML = 0;

  memset(pstOut, 0, sizeof(*pstOut));
  snprintf(pstOut->acDeviceID, sizeof(pstOut->acDeviceID), "srv-dev");
  snprintf(pstOut->acName, sizeof(pstOut->acName), "Srv");
  snprintf(pstOut->acOs, sizeof(pstOut->acOs), "macos");
  snprintf(pstOut->acFormFactor, sizeof(pstOut->acFormFactor), "desktop");
  snprintf(pstOut->acRole, sizeof(pstOut->acRole), "primary");
  pstOut->u32RoleTier = BF_ROLE_TIER_WORKSTATION;
  pstOut->u64ClusterEpoch = 7u;
  snprintf(pstOut->acPrimaryDeviceID, sizeof(pstOut->acPrimaryDeviceID), "dev-primary-hb");
  snprintf(pstOut->acNonce, sizeof(pstOut->acNonce), "%s", pcNonce);
  test__hex_encode(pstM->au8SrvPub, sizeof(pstM->au8SrvPub), pstOut->acEd25519PubHex);
  iML = snprintf(acMsg, sizeof(acMsg), "%s:%s", pstOut->acDeviceID, pcNonce);
  (void)dm_crypto_ed25519_sign(pstM->au8SrvPriv, (const uint8 *)acMsg, (size_t)iML, au8Sig);
  test__hex_encode(au8Sig, sizeof(au8Sig), pstOut->acSigHex);
  return DM_OK;
}

static int test__srv_verify_peer(dm_in const bf_sync_hello_info_st *pstPeer,
                                 dm_in const char *pcRemoteIp, dm_in uint16 u16SyncPort,
                                 dm_io void *pvUser)
{
  (void)pstPeer;
  (void)pcRemoteIp;
  (void)u16SyncPort;
  (void)pvUser;
  return DM_OK;
}

static void test__srv_on_hb(dm_in const char *pcPeerID, dm_in uint32 u32RttMs,
                            dm_in uint64 u64RemoteEpoch, dm_in const char *pcRemotePrimary,
                            dm_io void *pvUser)
{
  test_mock_peer_ctx_st *pstM = (test_mock_peer_ctx_st *)pvUser;
  (void)pcPeerID;
  (void)u32RttMs;
  (void)u64RemoteEpoch;
  pstM->bSrvGotHb = DM_TRUE;
  snprintf(pstM->acSrvGotRemotePrimary, sizeof(pstM->acSrvGotRemotePrimary), "%s",
           (NULL != pcRemotePrimary) ? pcRemotePrimary : "");
}

static void test__mock_peer_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug,
                                  dm_out dm_buf_st *pstB)
{
  test_mock_peer_ctx_st *pstM = (test_mock_peer_ctx_st *)pstH->data;
  (void)uSug;
  pstB->base = pstM->acScratch;
  pstB->len = sizeof(pstM->acScratch);
}

static void test__mock_peer_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                                 dm_in const dm_buf_st *pstB)
{
  test_mock_peer_ctx_st *pstM = (test_mock_peer_ctx_st *)pstS->data;
  if ((NULL == pstM) || (nRead <= 0))
  {
    return;
  }
  if ((pstM->uRxLen + (size_t)nRead) <= sizeof(pstM->au8Rx))
  {
    memcpy(pstM->au8Rx + pstM->uRxLen, pstB->base, (size_t)nRead);
    pstM->uRxLen += (size_t)nRead;
  }
  while (pstM->uRxLen >= (1u + DM_FRAME_HEAD))
  {
    dm_frame_head_st stHead;
    size_t uFrameLen = 0u;
    const char *pcPay = NULL;
    memset(&stHead, 0, sizeof(stHead));
    if (0 != dm_frame_get(pstM->au8Rx + 1u, &stHead))
    {
      break;
    }
    uFrameLen = (size_t)stHead.u8Hlen * 4u + (size_t)stHead.u32Len;
    if (pstM->uRxLen < (1u + uFrameLen))
    {
      break;
    }
    pcPay = (const char *)(pstM->au8Rx + 1u + (size_t)stHead.u8Hlen * 4u);
    if ((BF_CHAN_ID_CTRL == pstM->au8Rx[0]) && (stHead.u32Len < 512u))
    {
      char acPay[512];
      memcpy(acPay, pcPay, stHead.u32Len);
      acPay[stHead.u32Len] = '\0';
      if ((BF_SYNC_OP_HB == stHead.u.stNotify.u16TopicID) &&
          (NULL != strstr(acPay, "\"primary_device_id\":\"dev-primary-hb\"")))
      {
        pstM->bGotHbWithPrimary = DM_TRUE;
      }
      if ((BF_SYNC_OP_HB_ACK == stHead.u.stNotify.u16TopicID) &&
          (NULL != strstr(acPay, "\"primary_device_id\":\"dev-primary-hb\"")))
      {
        pstM->bGotHbAckWithPrimary = DM_TRUE;
      }
    }
    memmove(pstM->au8Rx, pstM->au8Rx + 1u + uFrameLen, pstM->uRxLen - (1u + uFrameLen));
    pstM->uRxLen -= (1u + uFrameLen);
  }
}

static void test__mock_peer_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  test_mock_peer_ctx_st *pstM = (test_mock_peer_ctx_st *)pstReq->data;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acPubHex[DM_CRYPTO_ED25519_PUB_LEN * 2u + 1u];
  char acSigHex[DM_CRYPTO_ED25519_SIG_LEN * 2u + 1u];
  char acHello[512];
  const char *pcMsg = "mock-peer-1:nonce-hb-1";
  int iLen = 0;

  if ((NULL == pstM) || (iStatus < 0))
  {
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstM->stCliTcp, test__mock_peer_alloc, test__mock_peer_read);
  test__hex_encode(pstM->au8CliPub, sizeof(pstM->au8CliPub), acPubHex);
  (void)dm_crypto_ed25519_sign(pstM->au8CliPriv, (const uint8 *)pcMsg, strlen(pcMsg), au8Sig);
  test__hex_encode(au8Sig, sizeof(au8Sig), acSigHex);
  iLen = snprintf(acHello, sizeof(acHello),
                  "{\"proto_ver\":3,\"device_id\":\"mock-peer-1\",\"name\":\"Mock\","
                  "\"os\":\"macos\",\"device_form_factor\":\"desktop\",\"role\":\"follower\","
                  "\"role_tier\":20,\"cluster_epoch\":7,\"primary_device_id\":\"dev-primary-hb\","
                  "\"ed25519_pub\":\"%s\",\"nonce\":\"nonce-hb-1\",\"sig_hex\":\"%s\","
                  "\"sync_port\":0}",
                  acPubHex, acSigHex);
  (void)sync__tr_send_stream_framed(&pstM->stCliTcp, BF_CHAN_ID_CTRL, BF_SYNC_OP_HELLO, 1u, acHello,
                                    (uint32)iLen);
}

static void test__mock_peer_on_closed(dm_io dm_handle_st *pstH)
{
  test_mock_peer_ctx_st *pstM = (test_mock_peer_ctx_st *)pstH->data;
  if (NULL != pstM)
  {
    pstM->bClosed = DM_TRUE;
  }
}

static uint32 g_u32SinkAccepted = 0u;

static void test__sink_free_closed(dm_io dm_handle_st *pstH)
{
  dm_free_tag(pstH);
}

static void test__sink_on_accept(dm_io dm_stream_st *pstSrv, dm_in int iStatus)
{
  dm_tcp_st *pstCli = NULL;
  if (iStatus < 0)
  {
    return;
  }
  pstCli = (dm_tcp_st *)dm_calloc_tag(1u, sizeof(dm_tcp_st), DM_MEM_TAG_UV_TCP);
  if (NULL == pstCli)
  {
    return;
  }
  if ((0 == dm_tcp_init(dm_default_loop(), pstCli)) &&
      (0 == dm_accept(pstSrv, (dm_stream_st *)pstCli)))
  {
    g_u32SinkAccepted++;
  }
  dm_close((dm_handle_st *)pstCli, test__sink_free_closed);
}

static uint16 test__alloc_closed_port(void)
{
  dm_tcp_st *pstTmp = (dm_tcp_st *)dm_calloc_tag(1u, sizeof(dm_tcp_st), DM_MEM_TAG_UV_TCP);
  struct sockaddr_in stAddr;
  struct sockaddr_storage stBound;
  int iLen = (int)sizeof(stBound);
  uint16 u16Port = 0u;

  if (NULL == pstTmp)
  {
    return 0u;
  }
  (void)dm_tcp_init(dm_default_loop(), pstTmp);
  memset(&stAddr, 0, sizeof(stAddr));
  (void)dm_ip4_addr("127.0.0.1", 0, &stAddr);
  (void)dm_tcp_bind(pstTmp, (const struct sockaddr *)&stAddr, 0u);
  memset(&stBound, 0, sizeof(stBound));
  if (0 == dm_tcp_getsockname(pstTmp, (struct sockaddr *)&stBound, &iLen))
  {
    const struct sockaddr_in *pstIn = (const struct sockaddr_in *)&stBound;
    u16Port = (uint16)dm_frame_rd16((const uint8 *)&pstIn->sin_port);
  }
  dm_close((dm_handle_st *)pstTmp, test__sink_free_closed);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  return u16Port;
}

static int tc_bf445_transport_hb_alt_direct_and_50x_lifecycle(void)
{
  test_mock_peer_ctx_st stMock;
  bf_svc_sync_transport_hooks_st stHooks;
  uint16 u16SrvPort = 0u;
  uint16 u16ClosedPort = 0u;
  uint32 u32I = 0u;
  uint32 u32Guard = 0u;

  memset(&stMock, 0, sizeof(stMock));
  memset(&stHooks, 0, sizeof(stHooks));
  g_pstMockPeer = &stMock;
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stMock.au8SrvPriv, stMock.au8SrvPub));
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stMock.au8CliPriv, stMock.au8CliPub));

  test__setup("srv-dev");
  bf_svc_sync_set_epoch(7u, DM_TRUE);
  bf_svc_sync_set_primary("dev-primary-hb");
  stHooks.pfBuildHello = test__srv_build_hello;
  stHooks.pfVerifyPeer = test__srv_verify_peer;
  stHooks.pfOnHeartbeat = test__srv_on_hb;
  stHooks.pvUser = &stMock;
  CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stHooks));
  u16SrvPort = bf_svc_sync_transport_port();
  CHECK(u16SrvPort > 0u);

  /* 1. 真实 TCP 握手 + ensure_peer 不覆盖活跃连接 + ping_all + HB/HB_ACK primary_device_id */
  {
    struct sockaddr_in stAddr;
    const char *pcCliHb = "{\"device_id\":\"mock-peer-1\",\"cluster_epoch\":7,"
                          "\"primary_device_id\":\"peer-side-primary\",\"ts_ms\":1000}";
    CHECK(0 == dm_tcp_init(dm_default_loop(), &stMock.stCliTcp));
    stMock.stCliTcp.data = &stMock;
    stMock.stConn.data = &stMock;
    memset(&stAddr, 0, sizeof(stAddr));
    (void)dm_ip4_addr("127.0.0.1", (int)u16SrvPort, &stAddr);
    CHECK(0 == dm_tcp_connect(&stMock.stConn, &stMock.stCliTcp, (const struct sockaddr *)&stAddr,
                              test__mock_peer_on_connect));
    while ((DM_FALSE == bf_svc_sync_is_direct_peer("mock-peer-1")) && (u32Guard++ < 200u))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    CHECK(DM_TRUE == bf_svc_sync_is_direct_peer("mock-peer-1"));

    /* 已有活跃已认证连接时再次 ensure_peer 绝不打断或覆盖 */
    CHECK(DM_OK == bf_svc_sync_transport_ensure_peer("mock-peer-1", "100.64.99.99", 1u, 0u));
    CHECK(DM_TRUE == bf_svc_sync_is_direct_peer("mock-peer-1"));

    /* ping_all 立即向已认证直连对端发 HB（含 primary_device_id） */
    CHECK(1u == bf_svc_sync_transport_ping_all());
    u32Guard = 0u;
    while ((DM_FALSE == stMock.bGotHbWithPrimary) && (u32Guard++ < 200u))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    CHECK(DM_TRUE == stMock.bGotHbWithPrimary);

    /* 对端发 HB，服务端回 HB_ACK 必须携带 primary_device_id 且回调 pfOnHeartbeat */
    CHECK(DM_OK == sync__tr_send_stream_framed(&stMock.stCliTcp, BF_CHAN_ID_CTRL, BF_SYNC_OP_HB, 0u,
                                               pcCliHb, (uint32)strlen(pcCliHb)));
    u32Guard = 0u;
    while (((DM_FALSE == stMock.bGotHbAckWithPrimary) || (DM_FALSE == stMock.bSrvGotHb)) &&
           (u32Guard++ < 200u))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    CHECK(DM_TRUE == stMock.bGotHbAckWithPrimary);
    CHECK(DM_TRUE == stMock.bSrvGotHb);
    CHECK(0 == strcmp(stMock.acSrvGotRemotePrimary, "peer-side-primary"));

    dm_close((dm_handle_st *)&stMock.stCliTcp, test__mock_peer_on_closed);
    while (DM_FALSE == stMock.bClosed)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
  }

  /* 2. 端口更新后直连切换 + 100.64.x.y 走纯 OS TCP 零劫持 */
  {
    dm_tcp_st *pstSink = (dm_tcp_st *)dm_calloc_tag(1u, sizeof(dm_tcp_st), DM_MEM_TAG_UV_TCP);
    struct sockaddr_in stAddr;
    struct sockaddr_storage stBound;
    int iLen = (int)sizeof(stBound);
    uint16 u16SinkPort = 0u;

    CHECK(NULL != pstSink);
    g_u32SinkAccepted = 0u;
    CHECK(0 == dm_tcp_init(dm_default_loop(), pstSink));
    memset(&stAddr, 0, sizeof(stAddr));
    (void)dm_ip4_addr("127.0.0.1", 0, &stAddr);
    CHECK(0 == dm_tcp_bind(pstSink, (const struct sockaddr *)&stAddr, 0u));
    CHECK(0 == dm_listen((dm_stream_st *)pstSink, 16, test__sink_on_accept));
    memset(&stBound, 0, sizeof(stBound));
    CHECK(0 == dm_tcp_getsockname(pstSink, (struct sockaddr *)&stBound, &iLen));
    u16SinkPort =
        (uint16)dm_frame_rd16((const uint8 *)&((const struct sockaddr_in *)&stBound)->sin_port);

    u16ClosedPort = test__alloc_closed_port();
    CHECK(u16ClosedPort > 0u);

    /* 先拨关闭端口失败，不触发 sink 接入 */
    CHECK(DM_OK == bf_svc_sync_transport_ensure_peer("peer-fo", "127.0.0.1", u16ClosedPort, 0u));
    for (u32I = 0u; u32I < 8u; u32I++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    }
    CHECK(0u == g_u32SinkAccepted);

    /* 更新为可用监听端口后走纯 OS TCP 直连 127.0.0.1:u16SinkPort */
    CHECK(DM_OK == bf_svc_sync_transport_ensure_peer("peer-fo", "127.0.0.1", u16SinkPort, 0u));
    u32Guard = 0u;
    while ((0u == g_u32SinkAccepted) && (u32Guard++ < 300u))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    CHECK(g_u32SinkAccepted >= 1u);

    /* BF-550: 100.64.x.y 直接走纯 OS TCP 拨号路径，无任何内置用户态代理劫持 */
    CHECK(DM_OK ==
          bf_svc_sync_transport_ensure_peer("peer-cgnat-direct", "100.64.10.20", 41690u, 0u));
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);

    dm_close((dm_handle_st *)pstSink, test__sink_free_closed);
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }

  bf_svc_sync_transport_stop();

  /* 3. 50 次并发在途拨号/探针启停压测：0 UV_HANDLE_CLOSING 崩 / 0 UAF / 0 内存泄漏 */
  for (u32I = 0u; u32I < 50u; u32I++)
  {
    CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stHooks));
    (void)bf_svc_sync_transport_ensure_peer("ghost-dial", "127.0.0.1", u16ClosedPort, 0u);
    (void)bf_svc_sync_transport_ensure_peer("ghost-probe", "127.0.0.1", 0u, u16ClosedPort);
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf_svc_sync_transport_stop();
  }

  dm_crypto_zero(stMock.au8SrvPriv, sizeof(stMock.au8SrvPriv));
  dm_crypto_zero(stMock.au8CliPriv, sizeof(stMock.au8CliPriv));
  g_pstMockPeer = NULL;
  test__teardown();
  printf("[PASS] TC-BF445 transport_hb_alt_direct_and_50x_safe_stop\n");
  return 0;
}

/* ---------------- BF-531: 22 实体同步隐私三闸门 + sec_gate_pending + 冻结保护 ---------------- */

typedef struct bf531_ent_ctx
{
  char acType[32];
  uint32 u32ApplyCount;
  uint32 u32DelCount;
  char acLiveUid[64];
  char acLivePayload[256];
} bf531_ent_ctx_st;

static int bf531__ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_out char **ppcJsonOut,
                         dm_io void *pvCtx)
{
  bf531_ent_ctx_st *pstC = (bf531_ent_ctx_st *)pvCtx;
  (void)pstDb;
  if ((NULL == pstC) || (0 != strcmp(pcUid, pstC->acLiveUid)))
  {
    return DM_NOT_FOUND;
  }
  *ppcJsonOut = sync__dup_str(pstC->acLivePayload);
  return (NULL != *ppcJsonOut) ? DM_OK : DM_ALLOC;
}

static int bf531__apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_in const char *pcJson,
                           dm_io void *pvCtx)
{
  bf531_ent_ctx_st *pstC = (bf531_ent_ctx_st *)pvCtx;
  (void)pstDb;
  (void)pcUid;
  (void)pcJson;
  if (NULL != pstC)
  {
    pstC->u32ApplyCount++;
  }
  return DM_OK;
}

static int bf531__del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  bf531_ent_ctx_st *pstC = (bf531_ent_ctx_st *)pvCtx;
  (void)pstDb;
  (void)pcUid;
  if (NULL != pstC)
  {
    pstC->u32DelCount++;
  }
  return DM_OK;
}

static int bf531__dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut, dm_io void *pvCtx)
{
  bf531_ent_ctx_st *pstC = (bf531_ent_ctx_st *)pvCtx;
  char acArr[128];
  (void)pstDb;
  memset(pstOut, 0, sizeof(*pstOut));
  if (NULL == pstC)
  {
    return DM_INVALID;
  }
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), pstC->acType);
  if ('\0' != pstC->acLiveUid[0])
  {
    (void)snprintf(acArr, sizeof(acArr), "[\"%s\"]", pstC->acLiveUid);
    pstOut->u32LiveCount = 1u;
  }
  else
  {
    bf_str_copy(acArr, sizeof(acArr), "[]");
    pstOut->u32LiveCount = 0u;
  }
  pstOut->pcLiveUidsJson = sync__dup_str(acArr);
  return (NULL != pstOut->pcLiveUidsJson) ? DM_OK : DM_ALLOC;
}

static int job__bf531_setup_policy_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pvUser;
  CHECK(DM_OK == dm_db_exec(pstDb,
                            "CREATE TABLE IF NOT EXISTS dev_proj_sync_policy ("
                            " proj_uid TEXT PRIMARY KEY, sync_enabled INTEGER NOT NULL DEFAULT 1,"
                            " updated_ms INTEGER NOT NULL DEFAULT 0);"
                            "INSERT OR REPLACE INTO dev_proj_sync_policy(proj_uid, sync_enabled, "
                            "updated_ms) VALUES('proj_secret', 0, 1), ('proj_open', 1, 1);"));
  return DM_OK;
}

static int job__bf531_enable_secret_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pvUser;
  return dm_db_exec(pstDb,
                    "UPDATE dev_proj_sync_policy SET sync_enabled=1 WHERE proj_uid='proj_secret';");
}

static int tc_bf531_22_entities_privacy_three_gates(void)
{
  static const char *const apcProj13[13] = {
      "proj",          "role",       "group",           "bot",  "conv",
      "msg",           "mem_bot",    "task_batch",      "task", "task_decision",
      "task_schedule", "task_pause", "sec_gate_pending"};
  static const char *const apcGlob9[9] = {"mem_global",       "dev_node",       "sync_policy",
                                          "cluster_settings", "account_avatar", "allowlist",
                                          "acct_asset",       "acct_usage",     "acct_budget"};
  bf531_ent_ctx_st astProjCtx[13];
  bf531_ent_ctx_st astGlobCtx[9];
  test_wire_cap_st stCap;
  uint32 u32I = 0u;
  apply_arg_st stApply;

  memset(astProjCtx, 0, sizeof(astProjCtx));
  memset(astGlobCtx, 0, sizeof(astGlobCtx));
  memset(&stCap, 0, sizeof(stCap));

  test__setup("dev-bf531");
  bf_svc_sync_set_epoch(20u, DM_TRUE);
  CHECK(DM_OK == test__run_on_db(job__bf531_setup_policy_db, NULL));
  CHECK(DM_OK == sync_peer_register("peer-b", NULL, DM_TRUE, test__peer_tx, &stCap));
  sync_peer_set_authed("peer-b", DM_TRUE);

  /* TC-L1-26: register all 22 entities and verify project-scoped vs global classification */
  for (u32I = 0u; u32I < 13u; u32I++)
  {
    bf_sync_entity_reg_st stReg;
    bf__sync_entity_st *pstEnt = NULL;
    memset(&stReg, 0, sizeof(stReg));
    bf_str_copy(astProjCtx[u32I].acType, sizeof(astProjCtx[u32I].acType), apcProj13[u32I]);
    stReg.pcEntityType = apcProj13[u32I];
    stReg.u32SchemaVer = 1u;
    stReg.bProjectScoped = DM_TRUE;
    stReg.pfSerialize = bf531__ser_db;
    stReg.pfApply = bf531__apply_db;
    stReg.pfDelete = bf531__del_db;
    stReg.pfDigest = bf531__dig_db;
    stReg.pvCtx = &astProjCtx[u32I];
    CHECK(DM_OK == sync_register_entity(&stReg));
    pstEnt = sync__find_entity(apcProj13[u32I]);
    CHECK(NULL != pstEnt);
    CHECK(DM_TRUE == sync__entity_is_project_scoped(pstEnt));
  }
  for (u32I = 0u; u32I < 9u; u32I++)
  {
    bf_sync_entity_reg_st stReg;
    bf__sync_entity_st *pstEnt = NULL;
    memset(&stReg, 0, sizeof(stReg));
    bf_str_copy(astGlobCtx[u32I].acType, sizeof(astGlobCtx[u32I].acType), apcGlob9[u32I]);
    stReg.pcEntityType = apcGlob9[u32I];
    stReg.u32SchemaVer = 1u;
    stReg.bProjectScoped = DM_FALSE;
    stReg.pfSerialize = bf531__ser_db;
    stReg.pfApply = bf531__apply_db;
    stReg.pfDelete = bf531__del_db;
    stReg.pfDigest = bf531__dig_db;
    stReg.pvCtx = &astGlobCtx[u32I];
    CHECK(DM_OK == sync_register_entity(&stReg));
    pstEnt = sync__find_entity(apcGlob9[u32I]);
    CHECK(NULL != pstEnt);
    CHECK(DM_FALSE == sync__entity_is_project_scoped(pstEnt));
  }

  /* TC-L1-27 Gate 1 (real-time send): all 13 proj_secret puts + deletes emit 0 frames */
  for (u32I = 0u; u32I < 13u; u32I++)
  {
    char acUid[64];
    char acJson[160];
    if (0 == strcmp(apcProj13[u32I], "proj"))
    {
      bf_str_copy(acUid, sizeof(acUid), "proj_secret");
      bf_str_copy(acJson, sizeof(acJson), "{\"name\":\"Secret\"}");
    }
    else
    {
      (void)snprintf(acUid, sizeof(acUid), "sec_%s_1", apcProj13[u32I]);
      (void)snprintf(acJson, sizeof(acJson), "{\"proj_uid\":\"proj_secret\",\"v\":1}");
    }
    bf_str_copy(astProjCtx[u32I].acLiveUid, sizeof(astProjCtx[u32I].acLiveUid), acUid);
    bf_str_copy(astProjCtx[u32I].acLivePayload, sizeof(astProjCtx[u32I].acLivePayload), acJson);
    CHECK(DM_OK == sync_notify_change(apcProj13[u32I], acUid, acJson));
  }
  CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));
  CHECK(0u == stCap.u32DeltaCnt);

  /* Private deletes for proj_secret must NOT emit tombstones (P8-Q1=A) */
  for (u32I = 0u; u32I < 13u; u32I++)
  {
    CHECK(DM_OK == sync_notify_delete(apcProj13[u32I], astProjCtx[u32I].acLiveUid));
  }
  CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));
  CHECK(0u == stCap.u32DeltaCnt);

  /* Global entities & proj_open entities emit normally */
  CHECK(DM_OK == sync_notify_change("proj", "proj_open", "{\"name\":\"Open\"}"));
  CHECK(DM_OK ==
        sync_notify_change("msg", "open_msg_1", "{\"proj_uid\":\"proj_open\",\"t\":\"hi\"}"));
  CHECK(DM_OK == sync_notify_change("acct_asset", "asset_1", "{\"name\":\"mcp1\"}"));
  CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));
  CHECK(stCap.u32DeltaCnt >= 1u);
  CHECK(NULL != strstr(stCap.acLastDelta, "proj_open"));
  CHECK(NULL != strstr(stCap.acLastDelta, "open_msg_1"));
  CHECK(NULL != strstr(stCap.acLastDelta, "asset_1"));
  CHECK(NULL == strstr(stCap.acLastDelta, "proj_secret"));

  /* TC-L1-27 Gate 2 (catchup oplog_req): proj_secret live items produce 0 emitted items */
  stCap.u32DeltaCnt = 0u;
  stCap.acLastDelta[0] = '\0';
  sync__tr_submit_oplog_req("peer-b", "{\"since_ms\":0}", 14u);
  for (u32I = 0u; u32I < 16u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  sync_drain_main_pending();
  CHECK(0u == stCap.u32DeltaCnt);

  /* TC-L1-27 Gate 3 (inbound apply): proj_secret put/del blocked, proj_open allowed */
  stApply.pcPeer = "peer-b";
  stApply.pcJson =
      "{\"type\":\"delta\",\"epoch\":20,\"origin_dev\":\"peer-b\",\"seq\":50,"
      "\"items\":["
      "{\"entity_type\":\"msg\",\"uid\":\"sec_msg_rx\",\"op\":\"put\",\"deleted_ms\":0,"
      "\"payload\":{\"proj_uid\":\"proj_secret\",\"body\":\"leak\"}},"
      "{\"entity_type\":\"sec_gate_pending\",\"uid\":\"sec_todo_rx\",\"op\":\"put\","
      "\"deleted_ms\":0,\"payload\":{\"proj_uid\":\"proj_secret\",\"title\":\"gate\"}},"
      "{\"entity_type\":\"msg\",\"uid\":\"sec_msg_1\",\"op\":\"del\",\"deleted_ms\":1234,"
      "\"payload\":{}},"
      "{\"entity_type\":\"msg\",\"uid\":\"open_msg_rx\",\"op\":\"put\",\"deleted_ms\":0,"
      "\"payload\":{\"proj_uid\":\"proj_open\",\"body\":\"ok\"}}"
      "]}";
  CHECK(DM_OK == test__run_on_db(job__apply_delta, &stApply));
  CHECK(1u == g_stSync.u32LastDeltaApplied);
  CHECK(1u == astProjCtx[5].u32ApplyCount);  /* only open_msg_rx applied */
  CHECK(0u == astProjCtx[5].u32DelCount);    /* sec_msg_1 del blocked */
  CHECK(0u == astProjCtx[12].u32ApplyCount); /* sec_gate_pending blocked */

  /* TC-L1-28: re-enabling proj_secret allows subsequent sync immediately */
  CHECK(DM_OK == test__run_on_db(job__bf531_enable_secret_db, NULL));
  stCap.u32DeltaCnt = 0u;
  CHECK(DM_OK ==
        sync_notify_change("msg", "sec_msg_after_open", "{\"proj_uid\":\"proj_secret\",\"v\":2}"));
  CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));
  CHECK(stCap.u32DeltaCnt >= 1u);
  CHECK(NULL != strstr(stCap.acLastDelta, "sec_msg_after_open"));

  test__teardown();
  printf("[PASS] TC-BF531 22_entities_privacy_three_gates\n");
  return 0;
}

/* ---------------- BF-611: 同步三项 P0/伴随缺陷回归（TC-BF611-01 ~ TC-BF611-06） ----------------
 */

static int tc_bf611_01_follower_never_emits_digest(void)
{
  bf__sync_tx_frame_st *pstNode = NULL;
  uint32 u32I = 0u;

  test__setup("dev-follower-611");
  bf_svc_sync_set_epoch(3u, DM_FALSE);
  bf_svc_sync_set_primary("dev-primary");
  CHECK(DM_OK == sync_peer_register("dev-primary", NULL, DM_TRUE, test__peer_tx, &g_stEnv.stWire));
  sync_peer_set_authed("dev-primary", DM_TRUE);

  CHECK(DM_OK == sync_trigger_reconcile("remote_epoch_sync"));
  for (u32I = 0u; u32I < 8u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  sync_drain_main_pending();
  CHECK(0u == g_stEnv.stWire.u32DeltaCnt);
  CHECK(0u == g_stEnv.stWire.u32ChanFrames[BF_CHAN_ID_SYNC - 1u]);

  /* DB 作业入口与主线程派发二次兜底均不得发出 BF_SYNC_OP_DIGEST */
  CHECK(DM_OK == test__run_on_db(job__run_reconcile_sender, NULL));
  sync_drain_main_pending();
  CHECK(0u == g_stEnv.stWire.u32ChanFrames[BF_CHAN_ID_SYNC - 1u]);

  pstNode = sync__tx_frame_new(NULL, BF_SYNC_OP_DIGEST, 1u, "{\"type\":\"digest\"}", 17u, DM_FALSE);
  CHECK(NULL != pstNode);
  sync__tx_queue_append_and_wake(pstNode, pstNode);
  sync_drain_main_pending();
  CHECK(0u == g_stEnv.stWire.u32ChanFrames[BF_CHAN_ID_SYNC - 1u]);

  test__teardown();
  printf("[PASS] TC-BF611-01 follower_never_emits_digest\n");
  return 0;
}

static int tc_bf611_02_primary_rejects_any_digest(void)
{
  bf_sync_digest_st stEmpty;
  bf_sync_digest_st stPartial;
  rec_arg_st stRec;
  bf_sync_stats_st stStats;
  seed_hash_arg_st stSeed;
  const char *apcOne[1] = {"P0"};
  const char *pcEmptyJson =
      "{\"type\":\"digest\",\"epoch\":3,\"entity_type\":\"chat_proj\","
      "\"sha256_hex\":\"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\","
      "\"live_count\":0,\"truncated\":false,\"live_uids\":[]}";
  int64 i64Now = 0;
  uint32 u32I = 0u;

  test__setup("dev-primary-611");
  bf_svc_sync_set_epoch(3u, DM_TRUE);
  bf_svc_sync_set_primary("dev-primary-611");
  i64Now = sync__now_ms();

  for (u32I = 0u; u32I < 10u; u32I++)
  {
    char acUid[16];
    snprintf(acUid, sizeof(acUid), "P%u", (unsigned)u32I);
    CHECK(NULL != test__proj_upsert(acUid, acUid, "/tmp/p", i64Now - 600000LL));
    stSeed.pcUid = acUid;
    stSeed.pcType = "chat_proj";
    CHECK(DM_OK == test__run_on_db(job__seed_hash, &stSeed));
  }

  /* 1. 线协议入口 sync__tr_submit_digest_rx 零 DB 提交拒收 */
  sync__tr_submit_digest_rx("dev-follower", pcEmptyJson, (uint32)strlen(pcEmptyJson));
  CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));

  /* 2. DB 对账引擎直接拒收空摘要与非空摘要 */
  CHECK(DM_OK == test__compute_digest_uids("chat_proj", NULL, 0u, &stEmpty));
  stEmpty.u64Epoch = 3u;
  memset(&stRec, 0, sizeof(stRec));
  stRec.pcPeer = "dev-follower";
  stRec.pstPrimary = &stEmpty;
  CHECK(DM_PERM == test__run_on_db(job__reconcile, &stRec));
  dm_free_tag(stEmpty.pcLiveUidsJson);

  CHECK(DM_OK == test__compute_digest_uids("chat_proj", apcOne, 1u, &stPartial));
  stPartial.u64Epoch = 3u;
  memset(&stRec, 0, sizeof(stRec));
  stRec.pcPeer = "dev-follower";
  stRec.pstPrimary = &stPartial;
  CHECK(DM_PERM == test__run_on_db(job__reconcile, &stRec));
  dm_free_tag(stPartial.pcLiveUidsJson);

  sync_get_stats(&stStats);
  CHECK(stStats.u64DigestRejected >= 3u);
  for (u32I = 0u; u32I < 10u; u32I++)
  {
    char acUid[16];
    snprintf(acUid, sizeof(acUid), "P%u", (unsigned)u32I);
    CHECK(NULL != test__proj_find(acUid));
  }

  test__teardown();
  printf("[PASS] TC-BF611-02 primary_rejects_any_digest\n");
  return 0;
}

static int tc_bf611_03_follower_rejects_nonprimary_and_stale_epoch(void)
{
  bf_sync_digest_st stEmpty;
  rec_arg_st stRec;
  bf_sync_stats_st stStats;
  seed_hash_arg_st stSeed;
  const char *pcEp5 =
      "{\"type\":\"digest\",\"epoch\":5,\"entity_type\":\"chat_proj\","
      "\"sha256_hex\":\"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\","
      "\"live_count\":0,\"truncated\":false,\"live_uids\":[]}";
  const char *pcEp4 =
      "{\"type\":\"digest\",\"epoch\":4,\"entity_type\":\"chat_proj\","
      "\"sha256_hex\":\"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\","
      "\"live_count\":0,\"truncated\":false,\"live_uids\":[]}";
  const char *pcEp0 =
      "{\"type\":\"digest\",\"epoch\":0,\"entity_type\":\"chat_proj\","
      "\"sha256_hex\":\"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855\","
      "\"live_count\":0,\"truncated\":false,\"live_uids\":[]}";
  int64 i64Now = 0;
  uint32 u32I = 0u;

  test__setup("dev-follower-611");
  bf_svc_sync_set_epoch(5u, DM_FALSE);
  bf_svc_sync_set_primary("dev-primary");
  i64Now = sync__now_ms();

  for (u32I = 0u; u32I < 4u; u32I++)
  {
    char acUid[16];
    snprintf(acUid, sizeof(acUid), "Q%u", (unsigned)u32I);
    CHECK(NULL != test__proj_upsert(acUid, acUid, "/tmp/q", i64Now - 600000LL));
    stSeed.pcUid = acUid;
    stSeed.pcType = "chat_proj";
    CHECK(DM_OK == test__run_on_db(job__seed_hash, &stSeed));
  }

  /* 1. 非主来源 epoch=5 */
  sync__tr_submit_digest_rx("dev-other-follower", pcEp5, (uint32)strlen(pcEp5));
  /* 2. 主来源低 epoch=4 */
  sync__tr_submit_digest_rx("dev-primary", pcEp4, (uint32)strlen(pcEp4));
  /* 3. 主来源零 epoch=0 */
  sync__tr_submit_digest_rx("dev-primary", pcEp0, (uint32)strlen(pcEp0));
  CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));

  /* DB 引擎直调复核非主来源与低 epoch */
  CHECK(DM_OK == test__compute_digest_uids("chat_proj", NULL, 0u, &stEmpty));
  stEmpty.u64Epoch = 5u;
  memset(&stRec, 0, sizeof(stRec));
  stRec.pcPeer = "dev-other-follower";
  stRec.pstPrimary = &stEmpty;
  CHECK(DM_PERM == test__run_on_db(job__reconcile, &stRec));

  stEmpty.u64Epoch = 4u;
  stRec.pcPeer = "dev-primary";
  CHECK(BF_CLUSTER_E_STALE_EPOCH == test__run_on_db(job__reconcile, &stRec));
  dm_free_tag(stEmpty.pcLiveUidsJson);

  sync_get_stats(&stStats);
  CHECK(stStats.u64DigestRejected >= 5u);
  CHECK(stStats.u64StaleEpochRejected >= 3u);
  for (u32I = 0u; u32I < 4u; u32I++)
  {
    char acUid[16];
    snprintf(acUid, sizeof(acUid), "Q%u", (unsigned)u32I);
    CHECK(NULL != test__proj_find(acUid));
  }

  test__teardown();
  printf("[PASS] TC-BF611-03 follower_rejects_nonprimary_and_stale_epoch\n");
  return 0;
}

static int tc_bf611_04_empty_digest_guard_and_tombstone_delete(void)
{
  bf_sync_digest_st stEmpty;
  rec_arg_st stRec;
  bf_sync_stats_st stStats;
  seed_hash_arg_st stSeed;
  seed_tomb_arg_st stTomb;
  int64 i64Now = 0;
  uint32 u32I = 0u;

  test__setup("dev-follower-611");
  bf_svc_sync_set_epoch(7u, DM_FALSE);
  bf_svc_sync_set_primary("dev-primary");
  i64Now = sync__now_ms();

  for (u32I = 0u; u32I < 4u; u32I++)
  {
    char acUid[16];
    snprintf(acUid, sizeof(acUid), "E%u", (unsigned)u32I);
    CHECK(NULL != test__proj_upsert(acUid, acUid, "/tmp/e", i64Now - 600000LL));
    stSeed.pcUid = acUid;
    stSeed.pcType = "chat_proj";
    CHECK(DM_OK == test__run_on_db(job__seed_hash, &stSeed));
  }

  CHECK(DM_OK == test__compute_digest_uids("chat_proj", NULL, 0u, &stEmpty));
  stEmpty.u64Epoch = 7u;

  /* 1. 无墓碑空摘要：硬禁止删库，置 u32Missing=1 触发反拉，4 条全部存活 */
  memset(&stRec, 0, sizeof(stRec));
  stRec.pcPeer = "dev-primary";
  stRec.pstPrimary = &stEmpty;
  CHECK(DM_OK == test__run_on_db(job__reconcile, &stRec));
  CHECK(0u == stRec.u32Deleted);
  CHECK(1u == stRec.u32Missing);
  CHECK(stRec.u32Protected >= 4u);
  sync_get_stats(&stStats);
  CHECK(stStats.u64EmptyDigestBlocked >= 4u);
  for (u32I = 0u; u32I < 4u; u32I++)
  {
    char acUid[16];
    snprintf(acUid, sizeof(acUid), "E%u", (unsigned)u32I);
    CHECK(NULL != test__proj_find(acUid));
  }

  /* 2. 写入 4 条合法墓碑后再应用同一空摘要：4 条干净收敛为 0 */
  for (u32I = 0u; u32I < 4u; u32I++)
  {
    char acUid[16];
    snprintf(acUid, sizeof(acUid), "E%u", (unsigned)u32I);
    stTomb.pcType = "chat_proj";
    stTomb.pcUid = acUid;
    stTomb.i64DeletedMs = i64Now - 1000LL;
    stTomb.u64Epoch = 7u;
    CHECK(DM_OK == test__run_on_db(job__seed_tombstone, &stTomb));
  }
  memset(&stRec, 0, sizeof(stRec));
  stRec.pcPeer = "dev-primary";
  stRec.pstPrimary = &stEmpty;
  CHECK(DM_OK == test__run_on_db(job__reconcile, &stRec));
  CHECK(4u == stRec.u32Deleted);
  for (u32I = 0u; u32I < 4u; u32I++)
  {
    char acUid[16];
    snprintf(acUid, sizeof(acUid), "E%u", (unsigned)u32I);
    CHECK(NULL == test__proj_find(acUid));
  }

  dm_free_tag(stEmpty.pcLiveUidsJson);
  test__teardown();
  printf("[PASS] TC-BF611-04 empty_digest_guard_and_tombstone_delete\n");
  return 0;
}

typedef struct bf611_bad_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  bool_t bSent;
  bool_t bClosed;
  char acScratch[256];
} bf611_bad_cli_st;

static void bf611__bad_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  bf611_bad_cli_st *pstC = (bf611_bad_cli_st *)pstH->data;
  (void)uSug;
  pstB->base = pstC->acScratch;
  pstB->len = sizeof(pstC->acScratch);
}

static void bf611__bad_closed(dm_io dm_handle_st *pstH)
{
  bf611_bad_cli_st *pstC = (bf611_bad_cli_st *)pstH->data;
  if (NULL != pstC)
  {
    pstC->bClosed = DM_TRUE;
  }
}

static void bf611__bad_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                            dm_in const dm_buf_st *pstB)
{
  bf611_bad_cli_st *pstC = (bf611_bad_cli_st *)pstS->data;
  (void)pstB;
  if ((NULL != pstC) && (nRead < 0) && !dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    dm_close((dm_handle_st *)&pstC->stTcp, bf611__bad_closed);
  }
}

static void bf611__bad_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  bf611_bad_cli_st *pstC = (bf611_bad_cli_st *)pstReq->data;
  char acPubHex[DM_CRYPTO_ED25519_PUB_LEN * 2u + 1u];
  char acBadSig[DM_CRYPTO_ED25519_SIG_LEN * 2u + 1u];
  char acHello[512];
  int iLen = 0;

  if ((NULL == pstC) || (iStatus < 0))
  {
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, bf611__bad_alloc, bf611__bad_read);
  test__hex_encode(pstC->au8Pub, sizeof(pstC->au8Pub), acPubHex);
  memset(acBadSig, 'f', DM_CRYPTO_ED25519_SIG_LEN * 2u);
  acBadSig[DM_CRYPTO_ED25519_SIG_LEN * 2u] = '\0';
  iLen = snprintf(acHello, sizeof(acHello),
                  "{\"proto_ver\":3,\"device_id\":\"mock-peer-1\",\"name\":\"Bad\","
                  "\"os\":\"macos\",\"device_form_factor\":\"desktop\",\"role\":\"follower\","
                  "\"role_tier\":20,\"cluster_epoch\":7,\"primary_device_id\":\"dev-primary-hb\","
                  "\"ed25519_pub\":\"%s\",\"nonce\":\"bad-nonce\",\"sig_hex\":\"%s\","
                  "\"sync_port\":0}",
                  acPubHex, acBadSig);
  (void)sync__tr_send_stream_framed(&pstC->stTcp, BF_CHAN_ID_CTRL, BF_SYNC_OP_HELLO, 1u, acHello,
                                    (uint32)iLen);
  pstC->bSent = DM_TRUE;
}

static uint32 g_u32Bf611PeerLost = 0u;

static void bf611__on_peer_lost(dm_in const char *pcPeerID, dm_in const char *pcReason,
                                dm_io void *pvUser)
{
  (void)pcPeerID;
  (void)pcReason;
  (void)pvUser;
  g_u32Bf611PeerLost++;
}

static int bf611__big_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                             dm_out char **ppcJsonOut, dm_io void *pvCtx)
{
  (void)pstDb;
  (void)pvCtx;
  if (0 == strcmp(pcUid, "big_1"))
  {
    size_t uPad = 270u * 1024u;
    char *pcBuf = (char *)dm_malloc_tag(uPad + 32u, DM_MEM_TAG_SCENARIO);
    if (NULL == pcBuf)
    {
      return DM_ALLOC;
    }
    memcpy(pcBuf, "{\"blob\":\"", 9u);
    memset(pcBuf + 9u, 'A', uPad);
    memcpy(pcBuf + 9u + uPad, "\"}", 3u);
    *ppcJsonOut = pcBuf;
    return DM_OK;
  }
  *ppcJsonOut = sync__dup_str("{\"ok\":true}");
  return (NULL != *ppcJsonOut) ? DM_OK : DM_ALLOC;
}

static int bf611__big_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                             dm_io void *pvCtx)
{
  (void)pstDb;
  (void)pvCtx;
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), "big_ent");
  pstOut->u32LiveCount = 3u;
  pstOut->pcLiveUidsJson = sync__dup_str("[\"big_1\",\"ok_1\",\"ok_2\"]");
  return (NULL != pstOut->pcLiveUidsJson) ? DM_OK : DM_ALLOC;
}

static int tc_bf611_05_back_to_back_frames_oversized_and_bad_hello(void)
{
  test_mock_peer_ctx_st stMock;
  bf611_bad_cli_st stBad;
  bf_svc_sync_transport_hooks_st stHooks;
  bf_sync_stats_st stStats;
  bf_sync_entity_reg_st stBigReg;
  test_wire_cap_st stCap;
  struct sockaddr_in stAddr;
  uint16 u16SrvPort = 0u;
  uint32 u32I = 0u;
  uint32 u32Guard = 0u;

  memset(&stMock, 0, sizeof(stMock));
  memset(&stBad, 0, sizeof(stBad));
  memset(&stHooks, 0, sizeof(stHooks));
  g_pstMockPeer = &stMock;
  g_u32Bf611PeerLost = 0u;
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stMock.au8SrvPriv, stMock.au8SrvPub));
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stMock.au8CliPriv, stMock.au8CliPub));
  memcpy(stBad.au8Pub, stMock.au8CliPub, sizeof(stBad.au8Pub));

  test__setup("srv-dev");
  bf_svc_sync_set_epoch(7u, DM_TRUE);
  bf_svc_sync_set_primary("dev-primary-hb");
  stHooks.pfBuildHello = test__srv_build_hello;
  stHooks.pfVerifyPeer = test__srv_verify_peer;
  stHooks.pfOnPeerLost = bf611__on_peer_lost;
  stHooks.pvUser = &stMock;
  CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stHooks));
  u16SrvPort = bf_svc_sync_transport_port();
  CHECK(u16SrvPort > 0u);

  CHECK(0 == dm_tcp_init(dm_default_loop(), &stMock.stCliTcp));
  stMock.stCliTcp.data = &stMock;
  stMock.stConn.data = &stMock;
  memset(&stAddr, 0, sizeof(stAddr));
  (void)dm_ip4_addr("127.0.0.1", (int)u16SrvPort, &stAddr);
  CHECK(0 == dm_tcp_connect(&stMock.stConn, &stMock.stCliTcp, (const struct sockaddr *)&stAddr,
                            test__mock_peer_on_connect));
  while ((DM_FALSE == bf_svc_sync_is_direct_peer("mock-peer-1")) && (u32Guard++ < 300u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  CHECK(DM_TRUE == bf_svc_sync_is_direct_peer("mock-peer-1"));

  /* 1. 背靠背连续发 5 帧 ~255 KiB SYNC + 1 帧 512 KiB RPC：0 断连且全部收齐 */
  {
    size_t uSyncLen = 255u * 1024u;
    size_t uRpcLen = 512u * 1024u;
    char *pcBigSync = (char *)dm_malloc_tag(uSyncLen + 256u, DM_MEM_TAG_SCENARIO);
    uint8 *pu8BigRpc = (uint8 *)dm_calloc_tag(1u, uRpcLen, DM_MEM_TAG_SCENARIO);
    CHECK((NULL != pcBigSync) && (NULL != pu8BigRpc));
    for (u32I = 0u; u32I < 5u; u32I++)
    {
      int iP = snprintf(pcBigSync, 200u,
                        "{\"type\":\"delta\",\"epoch\":7,\"origin_dev\":\"mock-peer-1\","
                        "\"seq\":%u,\"items\":[],\"pad\":\"",
                        (unsigned)(100u + u32I));
      CHECK(iP > 0);
      memset(pcBigSync + iP, 'X', uSyncLen - (size_t)iP - 2u);
      pcBigSync[uSyncLen - 2u] = '"';
      pcBigSync[uSyncLen - 1u] = '}';
      CHECK(DM_OK == sync__tr_send_stream_framed(&stMock.stCliTcp, BF_CHAN_ID_SYNC,
                                                 BF_SYNC_OP_DELTA, 100u + u32I, pcBigSync,
                                                 (uint32)uSyncLen));
    }
    CHECK(DM_OK == sync__tr_send_stream_framed(&stMock.stCliTcp, BF_CHAN_ID_RPC, BF_SYNC_RPC_OP_REQ,
                                               1u, pu8BigRpc, (uint32)uRpcLen));
    dm_free_tag(pcBigSync);
    dm_free_tag(pu8BigRpc);

    u32Guard = 0u;
    while (u32Guard++ < 600u)
    {
      sync_get_stats(&stStats);
      if ((stStats.astChans[BF_CHAN_ID_SYNC - 1u].u64RxFrames >= 5u) &&
          (stStats.astChans[BF_CHAN_ID_RPC - 1u].u64RxFrames >= 1u))
      {
        break;
      }
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
    sync_get_stats(&stStats);
    CHECK(stStats.astChans[BF_CHAN_ID_SYNC - 1u].u64RxFrames >= 5u);
    CHECK(stStats.astChans[BF_CHAN_ID_RPC - 1u].u64RxFrames >= 1u);
    CHECK(0u == g_u32Bf611PeerLost);
    CHECK(DM_TRUE == bf_svc_sync_is_direct_peer("mock-peer-1"));
  }

  /* 2. 同 device_id 坏签名 HELLO：严禁关闭已有活连接或污染 astPeers */
  CHECK(0 == dm_tcp_init(dm_default_loop(), &stBad.stTcp));
  stBad.stTcp.data = &stBad;
  stBad.stConn.data = &stBad;
  CHECK(0 == dm_tcp_connect(&stBad.stConn, &stBad.stTcp, (const struct sockaddr *)&stAddr,
                            bf611__bad_on_connect));
  u32Guard = 0u;
  while ((DM_FALSE == stBad.bClosed) && (u32Guard++ < 300u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  CHECK((DM_TRUE == stBad.bSent) && (DM_TRUE == stBad.bClosed));
  CHECK(0u == g_u32Bf611PeerLost);
  CHECK(DM_TRUE == bf_svc_sync_is_direct_peer("mock-peer-1"));
  CHECK(1u == bf_svc_sync_transport_ping_all());

  dm_close((dm_handle_st *)&stMock.stCliTcp, test__mock_peer_on_closed);
  while (DM_FALSE == stMock.bClosed)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  bf_svc_sync_transport_stop();

  /* 3. 单条 270 KiB 超大原始项：sync_flush_now 与 oplog_pull 均前置跳过，2 条正常项完整发出 */
  memset(&stCap, 0, sizeof(stCap));
  memset(&stBigReg, 0, sizeof(stBigReg));
  stBigReg.pcEntityType = "big_ent";
  stBigReg.u32SchemaVer = 1u;
  stBigReg.pfSerialize = bf611__big_ser_db;
  stBigReg.pfDigest = bf611__big_dig_db;
  CHECK(DM_OK == sync_register_entity(&stBigReg));
  CHECK(DM_OK == sync_peer_register("peer-cap", NULL, DM_TRUE, test__peer_tx, &stCap));
  sync_peer_set_authed("peer-cap", DM_TRUE);

  CHECK(DM_OK == sync_notify_change("big_ent", "big_1", NULL));
  CHECK(DM_OK == sync_notify_change("big_ent", "ok_1", NULL));
  CHECK(DM_OK == sync_notify_change("big_ent", "ok_2", NULL));
  CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));
  CHECK(stCap.u32DeltaCnt >= 1u);
  CHECK(NULL != strstr(stCap.acLastDelta, "ok_1"));
  CHECK(NULL != strstr(stCap.acLastDelta, "ok_2"));
  CHECK(NULL == strstr(stCap.acLastDelta, "big_1"));

  stCap.u32DeltaCnt = 0u;
  stCap.acLastDelta[0] = '\0';
  sync__tr_submit_oplog_req("peer-cap", "{\"since_ms\":0}", 14u);
  for (u32I = 0u; u32I < 24u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  sync_drain_main_pending();
  CHECK(stCap.u32DeltaCnt >= 1u);
  CHECK(NULL != strstr(stCap.acLastDelta, "ok_1"));
  CHECK(NULL != strstr(stCap.acLastDelta, "ok_2"));
  CHECK(NULL == strstr(stCap.acLastDelta, "big_1"));

  dm_crypto_zero(stMock.au8SrvPriv, sizeof(stMock.au8SrvPriv));
  dm_crypto_zero(stMock.au8CliPriv, sizeof(stMock.au8CliPriv));
  g_pstMockPeer = NULL;
  test__teardown();
  printf("[PASS] TC-BF611-05 back_to_back_frames_oversized_and_bad_hello\n");
  return 0;
}

typedef struct bf611_probe_srv
{
  dm_tcp_st stSrv;
  uint16 u16SinkPort;
  uint32 u32Served;
  bool_t bClosed;
} bf611_probe_srv_st;

typedef struct bf611_probe_cli
{
  dm_tcp_st stTcp;
  dm_write_st stWr;
  char acResp[256];
} bf611_probe_cli_st;

static void bf611__probe_cli_closed(dm_io dm_handle_st *pstH)
{
  bf611_probe_cli_st *pstC = (bf611_probe_cli_st *)pstH->data;
  if (NULL != pstC)
  {
    dm_free_tag(pstC);
  }
}

static void bf611__probe_cli_written(dm_io dm_write_st *pstReq, dm_in int iStatus)
{
  bf611_probe_cli_st *pstC = (bf611_probe_cli_st *)pstReq->data;
  (void)iStatus;
  if ((NULL != pstC) && !dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    dm_close((dm_handle_st *)&pstC->stTcp, bf611__probe_cli_closed);
  }
}

static void bf611__probe_srv_accept(dm_io dm_stream_st *pstSrv, dm_in int iStatus)
{
  bf611_probe_srv_st *pstS = (bf611_probe_srv_st *)pstSrv->data;
  bf611_probe_cli_st *pstC = NULL;
  char acBody[128];
  int iBL = 0;
  int iRL = 0;
  dm_buf_st stBuf;

  if ((iStatus < 0) || (NULL == pstS))
  {
    return;
  }
  pstC = (bf611_probe_cli_st *)dm_calloc_tag(1u, sizeof(*pstC), DM_MEM_TAG_UV_TCP);
  if (NULL == pstC)
  {
    return;
  }
  if ((0 != dm_tcp_init(dm_default_loop(), &pstC->stTcp)) ||
      (0 != dm_accept(pstSrv, (dm_stream_st *)&pstC->stTcp)))
  {
    dm_free_tag(pstC);
    return;
  }
  pstC->stTcp.data = pstC;
  pstC->stWr.data = pstC;
  iBL = snprintf(acBody, sizeof(acBody), "{\"device_id\":\"dev_new\",\"sync_port\":%u}",
                 (unsigned)pstS->u16SinkPort);
  iRL = snprintf(pstC->acResp, sizeof(pstC->acResp),
                 "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                 "Content-Length: %d\r\nConnection: close\r\n\r\n%s",
                 iBL, acBody);
  pstS->u32Served++;
  stBuf = dm_buf_init(pstC->acResp, (unsigned int)iRL);
  if (0 !=
      dm_write(&pstC->stWr, (dm_stream_st *)&pstC->stTcp, &stBuf, 1u, bf611__probe_cli_written))
  {
    dm_close((dm_handle_st *)&pstC->stTcp, bf611__probe_cli_closed);
  }
}

static void bf611__probe_srv_closed(dm_io dm_handle_st *pstH)
{
  bf611_probe_srv_st *pstS = (bf611_probe_srv_st *)pstH->data;
  if (NULL != pstS)
  {
    pstS->bClosed = DM_TRUE;
  }
}

static int tc_bf611_06_remove_peer_and_probe_id_mismatch(void)
{
  bf_svc_sync_transport_hooks_st stHooks;
  dm_tcp_st *pstSink = NULL;
  bf611_probe_srv_st stProbeSrv;
  struct sockaddr_in stAddr;
  struct sockaddr_storage stBound;
  int iLen = (int)sizeof(stBound);
  uint16 u16SinkPort = 0u;
  uint16 u16ProbePort = 0u;
  uint32 u32I = 0u;

  memset(&stHooks, 0, sizeof(stHooks));
  memset(&stProbeSrv, 0, sizeof(stProbeSrv));
  test__setup("srv-bf611-06");
  CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stHooks));

  pstSink = (dm_tcp_st *)dm_calloc_tag(1u, sizeof(dm_tcp_st), DM_MEM_TAG_UV_TCP);
  CHECK(NULL != pstSink);
  g_u32SinkAccepted = 0u;
  CHECK(0 == dm_tcp_init(dm_default_loop(), pstSink));
  memset(&stAddr, 0, sizeof(stAddr));
  (void)dm_ip4_addr("127.0.0.1", 0, &stAddr);
  CHECK(0 == dm_tcp_bind(pstSink, (const struct sockaddr *)&stAddr, 0u));
  CHECK(0 == dm_listen((dm_stream_st *)pstSink, 16, test__sink_on_accept));
  memset(&stBound, 0, sizeof(stBound));
  CHECK(0 == dm_tcp_getsockname(pstSink, (struct sockaddr *)&stBound, &iLen));
  u16SinkPort =
      (uint16)dm_frame_rd16((const uint8 *)&((const struct sockaddr_in *)&stBound)->sin_port);

  /* 1. ensure_peer 后立即 remove_peer：清零 target、关在途连接，后续 tick 0 拨号 */
  CHECK(DM_OK == bf_svc_sync_transport_ensure_peer("ghost_old", "127.0.0.1", u16SinkPort, 0u));
  bf_svc_sync_transport_remove_peer("ghost_old");
  for (u32I = 0u; u32I < 16u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  g_u32SinkAccepted = 0u;
  for (u32I = 0u; u32I < 16u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  CHECK(0u == g_u32SinkAccepted);

  /* 2. HTTP /cluster/peer-info 返回 device_id="dev_new" != "dev_old_bound"：禁止拨号 sink */
  stProbeSrv.u16SinkPort = u16SinkPort;
  CHECK(0 == dm_tcp_init(dm_default_loop(), &stProbeSrv.stSrv));
  stProbeSrv.stSrv.data = &stProbeSrv;
  memset(&stAddr, 0, sizeof(stAddr));
  (void)dm_ip4_addr("127.0.0.1", 0, &stAddr);
  CHECK(0 == dm_tcp_bind(&stProbeSrv.stSrv, (const struct sockaddr *)&stAddr, 0u));
  CHECK(0 == dm_listen((dm_stream_st *)&stProbeSrv.stSrv, 8, bf611__probe_srv_accept));
  memset(&stBound, 0, sizeof(stBound));
  iLen = (int)sizeof(stBound);
  CHECK(0 == dm_tcp_getsockname(&stProbeSrv.stSrv, (struct sockaddr *)&stBound, &iLen));
  u16ProbePort =
      (uint16)dm_frame_rd16((const uint8 *)&((const struct sockaddr_in *)&stBound)->sin_port);

  CHECK(DM_OK == bf_svc_sync_transport_ensure_peer("dev_old_bound", "127.0.0.1", 0u, u16ProbePort));
  for (u32I = 0u; (0u == stProbeSrv.u32Served) && (u32I < 200u); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  CHECK(stProbeSrv.u32Served >= 1u);
  for (u32I = 0u; u32I < 24u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  CHECK(0u == g_u32SinkAccepted);

  dm_close((dm_handle_st *)&stProbeSrv.stSrv, bf611__probe_srv_closed);
  while (DM_FALSE == stProbeSrv.bClosed)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  dm_close((dm_handle_st *)pstSink, test__sink_free_closed);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  bf_svc_sync_transport_stop();
  test__teardown();
  printf("[PASS] TC-BF611-06 remove_peer_and_probe_id_mismatch\n");
  return 0;
}

extern bool_t bf_svc_sync_transport_tick_armed(void);

typedef struct bf670_client_conn
{
  dm_tcp_st stTcp;
  dm_connect_st stReq;
  bool_t bConnected;
  bool_t bClosed;
} bf670_client_conn_st;

static void bf670__cli_on_close(dm_io dm_handle_st *pstH)
{
  bf670_client_conn_st *pstC = (bf670_client_conn_st *)pstH->data;
  if (NULL != pstC)
  {
    pstC->bClosed = DM_TRUE;
  }
}

static void bf670__cli_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  bf670_client_conn_st *pstC = (bf670_client_conn_st *)pstReq->data;
  if ((NULL != pstC) && (0 == iStatus))
  {
    pstC->bConnected = DM_TRUE;
  }
}

static int test_bf670_transport_lazy_tick(void)
{
  bf_svc_sync_transport_hooks_st stHooks;
  bf670_client_conn_st stCli;
  struct sockaddr_in stAddr;
  uint16 u16Port = 0u;
  uint32 u32I = 0u;

  memset(&stHooks, 0, sizeof(stHooks));
  memset(&stCli, 0, sizeof(stCli));
  test__setup("srv-bf670-lazy");

  /* 1. 0-peer standalone start: tick timer must stay disarmed */
  CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stHooks));
  CHECK(DM_FALSE == bf_svc_sync_transport_tick_armed());
  u16Port = bf_svc_sync_transport_port();
  CHECK(u16Port > 0u);

  /* 2. ensure_peer (incl. backoff early-return repeat): 0->1 arms tick timer */
  CHECK(DM_OK == bf_svc_sync_transport_ensure_peer("peer_lazy_1", "127.0.0.1", 1u, 0u));
  CHECK(DM_TRUE == bf_svc_sync_transport_tick_armed());
  CHECK(DM_OK == bf_svc_sync_transport_ensure_peer("peer_lazy_1", "127.0.0.1", 1u, 0u));
  CHECK(DM_TRUE == bf_svc_sync_transport_tick_armed());

  /* 3. remove_peer: 1->0 disarms tick timer */
  bf_svc_sync_transport_remove_peer("peer_lazy_1");
  for (u32I = 0u; u32I < 16u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  CHECK(DM_FALSE == bf_svc_sync_transport_tick_armed());

  /* 4. inbound TCP accept arms tick timer; closing conn disarms tick timer */
  CHECK(0 == dm_tcp_init(dm_default_loop(), &stCli.stTcp));
  stCli.stTcp.data = &stCli;
  stCli.stReq.data = &stCli;
  memset(&stAddr, 0, sizeof(stAddr));
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  CHECK(0 == dm_tcp_connect(&stCli.stReq, &stCli.stTcp, (const struct sockaddr *)&stAddr,
                            bf670__cli_on_connect));
  for (u32I = 0u; (u32I < 200u) && (DM_FALSE == bf_svc_sync_transport_tick_armed()); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  CHECK(DM_TRUE == stCli.bConnected);
  CHECK(DM_TRUE == bf_svc_sync_transport_tick_armed());

  dm_close((dm_handle_st *)&stCli.stTcp, bf670__cli_on_close);
  for (u32I = 0u; (u32I < 200u) &&
                  ((DM_FALSE == stCli.bClosed) || (DM_TRUE == bf_svc_sync_transport_tick_armed()));
       u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  CHECK(DM_TRUE == stCli.bClosed);
  CHECK(DM_FALSE == bf_svc_sync_transport_tick_armed());

  /* 5. stop while armed disarms cleanly with 0B leak */
  CHECK(DM_OK == bf_svc_sync_transport_ensure_peer("peer_lazy_2", "127.0.0.1", 1u, 0u));
  CHECK(DM_TRUE == bf_svc_sync_transport_tick_armed());
  bf_svc_sync_transport_stop();
  CHECK(DM_FALSE == bf_svc_sync_transport_tick_armed());

  test__teardown();
  printf("[PASS] TC-BF670 transport lazy tick start/stop\n");
  return 0;
}

typedef struct bf680_rpc_cap
{
  uint32 u32TxCount;
  char acLastHop[64];
  uint32 u32TimeoutCnt;
  uint32 u32StateErrCnt;
} bf680_rpc_cap_st;

static int bf680_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                         dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf680_rpc_cap_st *pstC = (bf680_rpc_cap_st *)pvUser;

  (void)u8ChanID;
  (void)pu8Frame;
  (void)u32Len;
  if (NULL != pstC)
  {
    pstC->u32TxCount++;
    bf_str_copy(pstC->acLastHop, sizeof(pstC->acLastHop), (NULL != pcPeerID) ? pcPeerID : "");
  }
  return DM_OK;
}

static void bf680_on_rpc_resp(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                              dm_io void *pvUser)
{
  bf680_rpc_cap_st *pstC = (bf680_rpc_cap_st *)pvUser;

  (void)pcRespJson;
  (void)uRespLen;
  if (NULL != pstC)
  {
    if (DM_TIMEOUT == iRc)
    {
      pstC->u32TimeoutCnt++;
    }
    else if (DM_LINK_ERR_STATE == iRc)
    {
      pstC->u32StateErrCnt++;
    }
  }
}

static int tc_bf680_l2_rpc_primitives(void)
{
  bf680_rpc_cap_st stCap;
  char acPrimary[64];

  memset(&stCap, 0, sizeof(stCap));
  test__setup("dev-bf680-node");

  /* TC-BF680-L2-01: resolve_primary matrix */
  bf_svc_sync_set_epoch(1u, DM_TRUE);
  bf_svc_sync_set_primary("dev-bf680-node");
  CHECK(DM_FALSE == bf_svc_sync_rpc_resolve_primary(acPrimary, sizeof(acPrimary)));

  bf_svc_sync_set_epoch(1u, DM_FALSE);
  bf_svc_sync_set_primary("dev-bf680-node"); /* Standalone */
  CHECK(DM_FALSE == bf_svc_sync_rpc_resolve_primary(acPrimary, sizeof(acPrimary)));

  bf_svc_sync_set_primary("");
  CHECK(DM_FALSE == bf_svc_sync_rpc_resolve_primary(acPrimary, sizeof(acPrimary)));

  bf_svc_sync_set_primary("dev-bf680-primary");
  CHECK(DM_TRUE == bf_svc_sync_rpc_resolve_primary(acPrimary, sizeof(acPrimary)));
  CHECK(0 == strcmp(acPrimary, "dev-bf680-primary"));

  /* TC-BF680-L2-02: call_peer_checked checks stopped BEFORE hop lookup -> DM_INVALID */
  CHECK(DM_INVALID == bf_svc_sync_rpc_call_peer_checked("dev-bf680-offline", 6401u, 0u, "{}", 2u,
                                                        1000u, bf680_on_rpc_resp, &stCap));

  CHECK(DM_OK == bf_svc_sync_transport_start(0u, NULL));
  /* Self-loop rejected with DM_INVALID */
  CHECK(DM_INVALID == bf_svc_sync_rpc_call_peer_checked("dev-bf680-node", 6401u, 0u, "{}", 2u,
                                                        1000u, bf680_on_rpc_resp, &stCap));
  CHECK(DM_INVALID == bf_svc_sync_rpc_call_peer_checked("local", 6401u, 0u, "{}", 2u, 1000u,
                                                        bf680_on_rpc_resp, &stCap));

  /* TC-BF680-L2-03: offline -> DM_NOT_FOUND; star-relay -> routes via Primary + timeout */
  CHECK(DM_NOT_FOUND == bf_svc_sync_rpc_call_peer_checked("dev-bf680-peer-b", 6401u, 0u, "{}", 2u,
                                                          1000u, bf680_on_rpc_resp, &stCap));
  CHECK(DM_OK == sync_peer_register("dev-bf680-primary", NULL, DM_TRUE, bf680_peer_tx, &stCap));
  sync_peer_set_authed("dev-bf680-primary", DM_TRUE);
  CHECK(DM_OK == bf_svc_sync_rpc_call_peer_checked("dev-bf680-peer-b", 6401u, 0u, "{}", 2u, 25u,
                                                   bf680_on_rpc_resp, &stCap));
  CHECK(1u == stCap.u32TxCount);
  CHECK(0 == strcmp(stCap.acLastHop, "dev-bf680-primary"));
  {
    uint64 u64End = (uint64)bf_now_mono_ms() + 80u;
    while ((0u == stCap.u32TimeoutCnt) && ((uint64)bf_now_mono_ms() < u64End))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    }
  }
  CHECK(1u == stCap.u32TimeoutCnt);

  /* TC-BF680-L2-04: Primary -> DM_UNSUPPORTED */
  bf_svc_sync_set_epoch(2u, DM_TRUE);
  bf_svc_sync_set_primary("dev-bf680-node");
  CHECK(DM_UNSUPPORTED ==
        bf_svc_sync_rpc_call_primary(6401u, 0u, "{}", 2u, 1000u, bf680_on_rpc_resp, &stCap));

  /* TC-BF680-L2-06: BF_CROLE_STANDALONE (bIsPrimary=0 && primary==local) -> DM_UNSUPPORTED */
  bf_svc_sync_set_epoch(2u, DM_FALSE);
  bf_svc_sync_set_primary("dev-bf680-node");
  CHECK(DM_UNSUPPORTED ==
        bf_svc_sync_rpc_call_primary(6401u, 0u, "{}", 2u, 1000u, bf680_on_rpc_resp, &stCap));

  /* TC-BF680-L2-05: Follower unknown/offline primary -> DM_NOT_FOUND; authed -> DM_OK */
  bf_svc_sync_set_primary("");
  CHECK(DM_NOT_FOUND ==
        bf_svc_sync_rpc_call_primary(6401u, 0u, "{}", 2u, 1000u, bf680_on_rpc_resp, &stCap));
  bf_svc_sync_set_primary("dev-bf680-offline-pri");
  CHECK(DM_NOT_FOUND ==
        bf_svc_sync_rpc_call_primary(6401u, 0u, "{}", 2u, 1000u, bf680_on_rpc_resp, &stCap));
  bf_svc_sync_set_primary("dev-bf680-primary");
  CHECK(DM_OK ==
        bf_svc_sync_rpc_call_primary(6401u, 0u, "{}", 2u, 5000u, bf680_on_rpc_resp, &stCap));
  CHECK(2u == stCap.u32TxCount);

  bf_svc_sync_transport_stop();
  CHECK(1u == stCap.u32StateErrCnt);
  test__teardown();
  printf("[PASS] TC-BF680-L2-01..06 L2 sync_rpc primitives\n");
  return 0;
}

/* ---------------- RC3 Track 3A: sync_entity_hash 联合主键迁移 + bot/mem_bot 共存收敛
 * ---------------- */

typedef struct rc3_coexist_ctx
{
  uint32 u32BotApplies;
  uint32 u32MemApplies;
} rc3_coexist_ctx_st;

static int rc3__bot_apply(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_in const char *pcJson,
                          dm_io void *pvCtx)
{
  rc3_coexist_ctx_st *pstC = (rc3_coexist_ctx_st *)pvCtx;
  dm_stmt_st *pstS = NULL;
  int iRc =
      dm_db_prep(pstDb, "INSERT OR REPLACE INTO test_mock_proj(uid, name) VALUES(?1, ?2);", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  (void)dm_db_bind_text(pstS, 2, pcJson, -1);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  if (DM_OK == iRc)
  {
    pstC->u32BotApplies++;
  }
  return iRc;
}

static int rc3__mem_apply(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_in const char *pcJson,
                          dm_io void *pvCtx)
{
  rc3_coexist_ctx_st *pstC = (rc3_coexist_ctx_st *)pvCtx;
  dm_stmt_st *pstS = NULL;
  char acRowKey[96];
  int iRc = DM_OK;

  (void)snprintf(acRowKey, sizeof(acRowKey), "mem:%s", pcUid);
  iRc =
      dm_db_prep(pstDb, "INSERT OR REPLACE INTO test_mock_proj(uid, name) VALUES(?1, ?2);", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, acRowKey, -1);
  (void)dm_db_bind_text(pstS, 2, pcJson, -1);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  if (DM_OK == iRc)
  {
    pstC->u32MemApplies++;
  }
  return iRc;
}

static int job__rc3_verify_v1_upgrade_and_coexist(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  char acBotHex[DM_SHA256_HEX_SIZE];
  char acMemHex[DM_SHA256_HEX_SIZE];
  char acLegacyHex[DM_SHA256_HEX_SIZE];
  bool_t bFoundBot = DM_FALSE;
  bool_t bFoundMem = DM_FALSE;
  bool_t bFoundLegacy = DM_FALSE;
  int iRc = DM_OK;

  (void)pvUser;
  /* 1. 模拟旧库 v1（单列 entity_uid PRIMARY KEY）含存量数据，验证 append-only v2 迁移无损升级 */
  iRc = dm_db_exec(pstDb, "DROP TABLE IF EXISTS sync_entity_hash;"
                          "CREATE TABLE sync_entity_hash ("
                          "  entity_uid     TEXT    PRIMARY KEY,"
                          "  entity_type    TEXT    NOT NULL,"
                          "  payload_sha256 TEXT    NOT NULL,"
                          "  updated_ms     INTEGER NOT NULL"
                          ");"
                          "INSERT INTO sync_entity_hash (entity_uid, entity_type, payload_sha256, "
                          "updated_ms) VALUES ('legacy_u1', 'bot', 'aaaa', 100);"
                          "UPDATE dm_schema_version SET ver = 1 WHERE mod = 'svc_sync';");
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = sync__schema_migrate(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = sync__hash_get_db(pstDb, "bot", "legacy_u1", acLegacyHex, &bFoundLegacy);
  if ((DM_OK != iRc) || (DM_TRUE != bFoundLegacy) || (0 != strcmp(acLegacyHex, "aaaa")))
  {
    return DM_FAILD;
  }

  /* 2. 同 UID 下 bot 与 mem_bot 双行共存、互不覆盖，单类型删除不误伤另一类型 */
  iRc = sync__hash_upsert_db(pstDb, "bot", "bot_shared_uid", "1111", 200);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = sync__hash_upsert_db(pstDb, "mem_bot", "bot_shared_uid", "2222", 201);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)sync__hash_get_db(pstDb, "bot", "bot_shared_uid", acBotHex, &bFoundBot);
  (void)sync__hash_get_db(pstDb, "mem_bot", "bot_shared_uid", acMemHex, &bFoundMem);
  if ((DM_TRUE != bFoundBot) || (DM_TRUE != bFoundMem) || (0 != strcmp(acBotHex, "1111")) ||
      (0 != strcmp(acMemHex, "2222")))
  {
    return DM_FAILD;
  }
  iRc = sync__hash_delete_db(pstDb, "bot", "bot_shared_uid");
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)sync__hash_get_db(pstDb, "bot", "bot_shared_uid", acBotHex, &bFoundBot);
  (void)sync__hash_get_db(pstDb, "mem_bot", "bot_shared_uid", acMemHex, &bFoundMem);
  if ((DM_FALSE != bFoundBot) || (DM_TRUE != bFoundMem) || (0 != strcmp(acMemHex, "2222")))
  {
    return DM_FAILD;
  }
  return sync__hash_delete_db(pstDb, "mem_bot", "bot_shared_uid");
}

static int tc_rc3_composite_pk_bot_and_mem_bot_coexist(void)
{
  bf_sync_entity_reg_st stBotReg;
  bf_sync_entity_reg_st stMemReg;
  rc3_coexist_ctx_st stCtx;
  apply_arg_st stApply;
  bf_sync_stats_st stStats1;
  bf_sync_stats_st stStats2;
  uint32 u32BeforeFrames = 0u;
  static const char s_acDelta[] =
      "{\"type\":\"delta\",\"epoch\":30,\"seq\":1,\"items\":["
      "{\"entity_type\":\"bot\",\"uid\":\"bot_uid_shared_42\",\"op\":\"put\","
      "\"payload\":{\"bot_uid\":\"bot_uid_shared_42\",\"name\":\"worker-1\"}},"
      "{\"entity_type\":\"mem_bot\",\"uid\":\"bot_uid_shared_42\",\"op\":\"put\","
      "\"payload\":{\"bot_uid\":\"bot_uid_shared_42\",\"content\":\"private memory\"}}"
      "]}";

  memset(&stCtx, 0, sizeof(stCtx));
  test__setup("dev-rc3-follower");
  bf_svc_sync_set_epoch(30u, DM_FALSE);
  bf_svc_sync_set_primary("dev-rc3-primary");
  CHECK(DM_OK ==
        sync_peer_register("dev-rc3-primary", NULL, DM_TRUE, test__peer_tx, &g_stEnv.stWire));
  sync_peer_set_authed("dev-rc3-primary", DM_TRUE);

  /* 1. 验证 v1 -> v2 迁移保留存量行 + 同 UID 双类型隔离 */
  CHECK(DM_OK == test__run_on_db(job__rc3_verify_v1_upgrade_and_coexist, NULL));

  /* 2. 注册同 UID 的 bot 与 mem_bot：首帧双落库，重放收敛至 changed=0 且 0 重复 apply */
  memset(&stBotReg, 0, sizeof(stBotReg));
  stBotReg.pcEntityType = "bot";
  stBotReg.u32SchemaVer = 1u;
  stBotReg.pfApply = rc3__bot_apply;
  stBotReg.pvCtx = &stCtx;
  CHECK(DM_OK == sync_register_entity(&stBotReg));

  memset(&stMemReg, 0, sizeof(stMemReg));
  stMemReg.pcEntityType = "mem_bot";
  stMemReg.u32SchemaVer = 1u;
  stMemReg.pfApply = rc3__mem_apply;
  stMemReg.pvCtx = &stCtx;
  CHECK(DM_OK == sync_register_entity(&stMemReg));

  stApply.pcPeer = "dev-rc3-primary";
  stApply.pcJson = s_acDelta;
  CHECK(DM_OK == test__run_on_db(job__apply_delta, &stApply));
  CHECK(1u == stCtx.u32BotApplies);
  CHECK(1u == stCtx.u32MemApplies);

  /* 3. 再次应用同一帧：联合主键命中各自哈希，bot/mem_bot 均 0 次再写入（收敛 changed=0） */
  u32BeforeFrames = g_stEnv.stWire.u32DeltaCnt;
  CHECK(DM_OK == test__run_on_db(job__apply_delta, &stApply));
  CHECK(1u == stCtx.u32BotApplies);
  CHECK(1u == stCtx.u32MemApplies);
  CHECK(u32BeforeFrames == g_stEnv.stWire.u32DeltaCnt);

  /* 4. 发送端同 UID 双向通知 + flush：相同内容二次通知双双命中哈希（0 帧发出） */
  CHECK(DM_OK == sync_notify_change("bot", "bot_uid_shared_42",
                                    "{\"bot_uid\":\"bot_uid_shared_42\",\"name\":\"worker-1\"}"));
  CHECK(DM_OK ==
        sync_notify_change("mem_bot", "bot_uid_shared_42",
                           "{\"bot_uid\":\"bot_uid_shared_42\",\"content\":\"private memory\"}"));
  sync_get_stats(&stStats1);
  CHECK(DM_OK == test__run_on_db(job__flush_all, NULL));
  sync_get_stats(&stStats2);
  CHECK(stStats2.u64HashSkipped == (stStats1.u64HashSkipped + 2u));
  CHECK(u32BeforeFrames == g_stEnv.stWire.u32DeltaCnt);

  test__teardown();
  printf(
      "[PASS] TC-RC3 sync_entity_hash composite PK migration & bot/mem_bot coexist (changed=0)\n");
  return 0;
}

static int rc3__slow_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                              dm_in const char *pcJson, dm_io void *pvCtx)
{
  (void)pstDb;
  (void)pcUid;
  (void)pcJson;
  (void)pvCtx;
  dm_sleep(25u);
  return DM_OK;
}

static int rc3__noop_ext_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pstDb;
  (void)pvUser;
  return DM_OK;
}

static void rc3__noop_ext_done(dm_in int iRc, dm_io void *pvUser)
{
  int *piDone = (int *)pvUser;
  (void)iRc;
  if (NULL != piDone)
  {
    (*piDone)++;
  }
}

static int tc_rc3_pace_no_self_yield(void)
{
  bf_sync_entity_reg_st stReg;
  uint32 u32OtherQ = 99u;
  uint32 u32DelaySelf = 99u;
  uint32 u32DelayExt = 0u;
  int iExtDone = 0;
  int iI = 0;
  static const char s_acSlowDelta[] =
      "{\"type\":\"delta\",\"epoch\":31,\"seq\":1,\"items\":["
      "{\"entity_type\":\"slow_ent\",\"uid\":\"s1\",\"op\":\"put\",\"payload\":{\"k\":1}}]}";
  static const char s_acSlowDelta2[] =
      "{\"type\":\"delta\",\"epoch\":31,\"seq\":2,\"items\":["
      "{\"entity_type\":\"slow_ent\",\"uid\":\"s2\",\"op\":\"put\",\"payload\":{\"k\":2}}]}";

  test__setup("dev-rc3-pace");
  bf_svc_sync_set_epoch(31u, DM_FALSE);
  bf_svc_sync_set_primary("dev-rc3-pri");
  CHECK(DM_OK == sync_peer_register("dev-rc3-pri", NULL, DM_TRUE, test__peer_tx, &g_stEnv.stWire));
  sync_peer_set_authed("dev-rc3-pri", DM_TRUE);

  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "slow_ent";
  stReg.u32SchemaVer = 1u;
  stReg.pfApply = rc3__slow_apply_db;
  CHECK(DM_OK == sync_register_entity(&stReg));

  /* 1. 连续投递 2 条 sync RX delta：仅 sync 自有 in-flight 作业，绝不自让路 */
  sync__tr_submit_delta_rx("dev-rc3-pri", s_acSlowDelta, (uint32)strlen(s_acSlowDelta));
  sync__tr_submit_delta_rx("dev-rc3-pri", s_acSlowDelta2, (uint32)strlen(s_acSlowDelta2));
  u32DelaySelf = sync__pace_delay_ms(&u32OtherQ);
  CHECK(0u == u32OtherQ);
  CHECK(0u == u32DelaySelf);

  /* 2. 再投递外部交互 DB 作业：非 sync 队列 > 0，BF-639 HOL 让路生效 */
  for (iI = 0; iI < 4; iI++)
  {
    CHECK(DM_OK == dm_db_submit(rc3__noop_ext_job, rc3__noop_ext_done, &iExtDone));
  }
  u32DelayExt = sync__pace_delay_ms(&u32OtherQ);
  CHECK(u32OtherQ >= 1u);
  CHECK(u32DelayExt >= 20u);

  while (iExtDone < 4)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  test__teardown();
  printf("[PASS] TC-RC3 sync__pace_delay_ms no_self_yield=0ms ext_yield=%ums\n",
         (unsigned)u32DelayExt);
  return 0;
}

typedef struct bf904_sched_ctx
{
  uint32 u32ApplyCnt;
  uint32 u32DeleteCnt;
  char acLastDeletedUid[64];
} bf904_sched_ctx_st;

static int bf904__sched_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                               dm_out char **ppcJsonOut, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  char acBuf[256];
  int iRc = DM_OK;
  (void)pvCtx;

  iRc = dm_db_prep(pstDb, "SELECT proj_uid, expr FROM test_bf904_sched WHERE sched_uid=?1;", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  (void)snprintf(acBuf, sizeof(acBuf), "{\"sched_uid\":\"%s\",\"proj_uid\":\"%s\",\"expr\":\"%s\"}",
                 pcUid, dm_db_col_text(pstS, 0), dm_db_col_text(pstS, 1));
  dm_db_finalize(pstS);
  *ppcJsonOut = sync__dup_str(acBuf);
  return (NULL != *ppcJsonOut) ? DM_OK : DM_ALLOC;
}

static int bf904__sched_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                 dm_in const char *pcJson, dm_io void *pvCtx)
{
  bf904_sched_ctx_st *pstC = (bf904_sched_ctx_st *)pvCtx;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;
  (void)pcJson;

  iRc = dm_db_prep(pstDb,
                   "INSERT OR REPLACE INTO test_bf904_sched(sched_uid, proj_uid, expr) "
                   "VALUES(?1, 'proj_bf904_en', '*/10 * * * *');",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  if ((DM_OK == iRc) && (NULL != pstC))
  {
    pstC->u32ApplyCnt++;
  }
  return iRc;
}

static int bf904__sched_del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  bf904_sched_ctx_st *pstC = (bf904_sched_ctx_st *)pvCtx;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "DELETE FROM test_bf904_sched WHERE sched_uid=?1;", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  if ((DM_OK == iRc) && (NULL != pstC))
  {
    pstC->u32DeleteCnt++;
    snprintf(pstC->acLastDeletedUid, sizeof(pstC->acLastDeletedUid), "%s", pcUid);
  }
  return iRc;
}

static int bf904__sched_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                               dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  char aacUids[8][64];
  const char *apcPtrs[8];
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;
  (void)pvCtx;

  iRc = dm_db_prep(pstDb, "SELECT sched_uid FROM test_bf904_sched ORDER BY sched_uid;", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while ((DM_DB_ROW == (iRc = dm_db_step(pstS))) && (u32Cnt < 8u))
  {
    snprintf(aacUids[u32Cnt], sizeof(aacUids[u32Cnt]), "%s", dm_db_col_text(pstS, 0));
    apcPtrs[u32Cnt] = aacUids[u32Cnt];
    u32Cnt++;
  }
  dm_db_finalize(pstS);
  return test__compute_digest_uids("task_schedule", apcPtrs, u32Cnt, pstOut);
}

static bool_t bf904__sched_resolve_proj_uid(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                            dm_in const char *pcJsonOpt, dm_out char *pcOut,
                                            dm_in size_t uCap, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  bool_t bFound = DM_FALSE;
  (void)pcJsonOpt;
  (void)pvCtx;

  if (DM_OK !=
      dm_db_prep(pstDb, "SELECT proj_uid FROM test_bf904_sched WHERE sched_uid=?1;", &pstS))
  {
    return DM_FALSE;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    snprintf(pcOut, uCap, "%s", dm_db_col_text(pstS, 0));
    bFound = ('\0' != pcOut[0]) ? DM_TRUE : DM_FALSE;
  }
  dm_db_finalize(pstS);
  return bFound;
}

static int job__bf904_seed_and_atomic_delete(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bool_t bTomb = DM_FALSE;
  bool_t bHash = DM_FALSE;
  char acHex[DM_SHA256_HEX_SIZE];
  int iRc = DM_OK;
  (void)pvUser;

  iRc = dm_db_exec(pstDb, "CREATE TABLE IF NOT EXISTS test_bf904_sched("
                          "sched_uid TEXT PRIMARY KEY, proj_uid TEXT NOT NULL, expr TEXT NOT NULL);"
                          "CREATE TABLE IF NOT EXISTS dev_proj_sync_policy("
                          "proj_uid TEXT PRIMARY KEY, sync_enabled INTEGER NOT NULL);"
                          "INSERT OR REPLACE INTO dev_proj_sync_policy VALUES('proj_bf904_en', 1);"
                          "INSERT OR REPLACE INTO test_bf904_sched VALUES"
                          "('sched_bf904_del', 'proj_bf904_en', '*/10 * * * *'),"
                          "('sched_bf904_live', 'proj_bf904_en', '*/15 * * * *');");
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = sync__hash_upsert_db(pstDb, "task_schedule", "sched_bf904_del",
                             "1111111111111111111111111111111111111111111111111111111111111111",
                             sync__now_ms());
  if (DM_OK != iRc)
  {
    return iRc;
  }

  /* 1. 验证 rollback 安全：无嵌套 BEGIN/COMMIT */
  if (DM_OK != dm_db_begin(pstDb))
  {
    return DM_FAILD;
  }
  if (DM_OK != sync_record_delete_tombstone_db(pstDb, "task_schedule", "sched_bf904_rb"))
  {
    dm_db_rollback(pstDb);
    return DM_FAILD;
  }
  dm_db_rollback(pstDb);
  (void)sync__tombstone_exists_db(pstDb, "task_schedule", "sched_bf904_rb", &bTomb);
  if (DM_FALSE != bTomb)
  {
    return DM_FAILD;
  }

  /* 2. 在调用方活跃事务内删行 + 原子写 sync_tombstone + 删 sync_entity_hash */
  if (DM_OK != dm_db_begin(pstDb))
  {
    return DM_FAILD;
  }
  iRc = dm_db_exec(pstDb, "DELETE FROM test_bf904_sched WHERE sched_uid='sched_bf904_del';");
  if (DM_OK == iRc)
  {
    iRc = sync_record_delete_tombstone_db(pstDb, "task_schedule", "sched_bf904_del");
  }
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  iRc = dm_db_commit(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)sync__tombstone_exists_db(pstDb, "task_schedule", "sched_bf904_del", &bTomb);
  (void)sync__hash_get_db(pstDb, "task_schedule", "sched_bf904_del", acHex, &bHash);
  return ((DM_TRUE == bTomb) && (DM_FALSE == bHash)) ? DM_OK : DM_FAILD;
}

static int job__bf904_verify_primary_state(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bool_t bTomb = DM_FALSE;
  dm_stmt_st *pstS = NULL;
  int iCnt = -1;
  int iRc = DM_OK;
  (void)pvUser;

  (void)sync__tombstone_exists_db(pstDb, "task_schedule", "sched_bf904_del", &bTomb);
  iRc = dm_db_prep(
      pstDb, "SELECT COUNT(*) FROM test_bf904_sched WHERE sched_uid='sched_bf904_del';", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    iCnt = dm_db_col_int(pstS, 0);
  }
  dm_db_finalize(pstS);
  return ((DM_TRUE == bTomb) && (0 == iCnt)) ? DM_OK : DM_FAILD;
}

static int job__bf904_seed_primary_live(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pvUser;
  return dm_db_exec(pstDb,
                    "CREATE TABLE IF NOT EXISTS test_bf904_sched("
                    "sched_uid TEXT PRIMARY KEY, proj_uid TEXT NOT NULL, expr TEXT NOT NULL);"
                    "INSERT OR REPLACE INTO test_bf904_sched VALUES"
                    "('sched_bf904_del', 'proj_bf904_en', '*/10 * * * *');");
}

static int job__bf904_no_table_noop(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pvUser;
  return sync_record_delete_tombstone_db(pstDb, "task_schedule", "sched_no_tbl");
}

static int tc_bf904_durable_tombstone_and_tombstones_only_reconnect(void)
{
  bf_sync_entity_reg_st stSchedReg;
  bf904_sched_ctx_st stCtx;
  oplog_arg_st stPull;
  apply_arg_st stApply;
  char acTombDelta[8192];
  uint32 u32Guard = 0u;
  static const char s_acTombReq[] =
      "{\"since_ms\":0,\"need_snapshot\":false,\"tombstones_only\":true}";
  static const char s_acNoSnapReq[] = "{\"since_ms\":0,\"need_snapshot\":false}";
  static const char s_acStalePut[] =
      "{\"type\":\"delta\",\"epoch\":40,\"seq\":99,\"items\":["
      "{\"entity_type\":\"task_schedule\",\"uid\":\"sched_bf904_del\",\"op\":\"put\","
      "\"payload\":{\"sched_uid\":\"sched_bf904_del\",\"proj_uid\":\"proj_bf904_en\","
      "\"expr\":\"*/10 * * * *\"}}]}";

  /* 0. 独立未建 sync_tombstone 表库：优雅返回 DM_OK；非法参数返回 DM_INVALID */
  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(":memory:"));
  dm_set_init_phase(DM_FALSE);
  CHECK(DM_INVALID == sync_record_delete_tombstone_db(NULL, "task_schedule", "u1"));
  CHECK(DM_OK == test__run_on_db(job__bf904_no_table_noop, NULL));
  dm_db_close();

  /* 1. Follower 离线删定时任务并原子落库 sync_tombstone */
  memset(&stCtx, 0, sizeof(stCtx));
  test__setup("dev-bf904-follower");
  bf_svc_sync_set_epoch(40u, DM_FALSE);
  bf_svc_sync_set_primary("dev-bf904-primary");
  CHECK(DM_OK ==
        sync_peer_register("dev-bf904-primary", NULL, DM_TRUE, test__peer_tx, &g_stEnv.stWire));
  sync_peer_set_authed("dev-bf904-primary", DM_TRUE);

  memset(&stSchedReg, 0, sizeof(stSchedReg));
  stSchedReg.pcEntityType = "task_schedule";
  stSchedReg.u32SchemaVer = 1u;
  stSchedReg.bProjectScoped = DM_TRUE;
  stSchedReg.pfSerialize = bf904__sched_ser_db;
  stSchedReg.pfApply = bf904__sched_apply_db;
  stSchedReg.pfDelete = bf904__sched_del_db;
  stSchedReg.pfDigest = bf904__sched_dig_db;
  stSchedReg.pfResolveProjUid = bf904__sched_resolve_proj_uid;
  stSchedReg.pvCtx = &stCtx;
  CHECK(DM_OK == sync_register_entity(&stSchedReg));

  CHECK(DM_OK == test__run_on_db(job__bf904_seed_and_atomic_delete, NULL));

  /* 2. 验证 sync_oplog_pull_db 与 proj_gate 在本地行已删后绝不丢弃启用项目的 task_schedule 墓碑 */
  memset(&stPull, 0, sizeof(stPull));
  stPull.pcPeer = "dev-bf904-primary";
  stPull.i64Since = 0;
  stPull.i64Now = sync__now_ms();
  CHECK(DM_OK == test__run_on_db(job__oplog_pull, &stPull));
  CHECK(NULL != stPull.pcResp);
  CHECK(NULL != strstr(stPull.pcResp, "sched_bf904_del"));
  dm_free_tag(stPull.pcResp);

  /* 3. Primary 重连发 tombstones_only=true 请求 -> Follower 仅发 del 帧，绝不发 live put */
  sync__tr_submit_oplog_req("dev-bf904-primary", s_acTombReq, (uint32)strlen(s_acTombReq));
  while ((0u == g_stEnv.stWire.u32DeltaCnt) && (u32Guard++ < 200u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    sync_drain_main_pending();
  }
  CHECK(1u == g_stEnv.stWire.u32DeltaCnt);
  snprintf(acTombDelta, sizeof(acTombDelta), "%s", g_stEnv.stWire.acLastDelta);
  CHECK(NULL != strstr(acTombDelta, "\"entity_type\":\"task_schedule\""));
  CHECK(NULL != strstr(acTombDelta, "\"uid\":\"sched_bf904_del\""));
  CHECK(NULL != strstr(acTombDelta, "\"op\":\"del\""));
  CHECK(NULL == strstr(acTombDelta, "\"op\":\"put\""));
  CHECK(NULL == strstr(acTombDelta, "sched_bf904_live"));

  /* 3b. need_snapshot=false 同样仅下发墓碑、跳过活行快照 */
  u32Guard = 0u;
  sync__tr_submit_oplog_req("dev-bf904-primary", s_acNoSnapReq, (uint32)strlen(s_acNoSnapReq));
  while ((g_stEnv.stWire.u32DeltaCnt < 2u) && (u32Guard++ < 200u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    sync_drain_main_pending();
  }
  CHECK(2u == g_stEnv.stWire.u32DeltaCnt);
  CHECK(NULL == strstr(g_stEnv.stWire.acLastDelta, "\"op\":\"put\""));
  CHECK(NULL == strstr(g_stEnv.stWire.acLastDelta, "sched_bf904_live"));
  test__teardown();

  /* 4. Primary 收到 Follower 墓碑 delta -> 调用 pfDelete、写入墓碑、且永不复活 deleted sched_uid */
  memset(&stCtx, 0, sizeof(stCtx));
  test__setup("dev-bf904-primary");
  bf_svc_sync_set_epoch(40u, DM_TRUE);
  bf_svc_sync_set_primary("dev-bf904-primary");
  CHECK(DM_OK ==
        sync_peer_register("dev-bf904-follower", NULL, DM_TRUE, test__peer_tx, &g_stEnv.stWire));
  sync_peer_set_authed("dev-bf904-follower", DM_TRUE);
  CHECK(DM_OK == sync_register_entity(&stSchedReg));
  CHECK(DM_OK == test__run_on_db(job__bf904_seed_primary_live, NULL));

  stApply.pcPeer = "dev-bf904-follower";
  stApply.pcJson = acTombDelta;
  CHECK(DM_OK == test__run_on_db(job__apply_delta, &stApply));
  CHECK(1u == stCtx.u32DeleteCnt);
  CHECK(0 == strcmp(stCtx.acLastDeletedUid, "sched_bf904_del"));
  CHECK(DM_OK == test__run_on_db(job__bf904_verify_primary_state, NULL));

  /* 重放滞后 put 帧：命中 Primary 墓碑，pfApply=0，绝不复活 sched_bf904_del */
  stApply.pcPeer = "dev-bf904-follower";
  stApply.pcJson = s_acStalePut;
  CHECK(DM_OK == test__run_on_db(job__apply_delta, &stApply));
  CHECK(0u == stCtx.u32ApplyCnt);
  CHECK(DM_OK == test__run_on_db(job__bf904_verify_primary_state, NULL));

  test__teardown();
  printf("[PASS] TC-BF904 durable_tombstone & tombstones_only_reconnect_reconcile\n");
  return 0;
}

static int bf880__voice_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                               dm_io void *pvCtx)
{
  (void)pstDb;
  (void)pvCtx;
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), "voice_asr_cfg");
  bf_str_copy(pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex),
              "1111111111111111111111111111111111111111111111111111111111111111");
  pstOut->u32LiveCount = 1u;
  pstOut->pcLiveUidsJson = sync__dup_str("[\"default\"]");
  return (NULL != pstOut->pcLiveUidsJson) ? DM_OK : DM_ALLOC;
}

static int bf880__voice_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_out char **ppcOut,
                               dm_io void *pvCtx)
{
  (void)pstDb;
  (void)pcUid;
  (void)pvCtx;
  *ppcOut = sync__dup_str("{\"enabled\":true,\"proxy_device_id\":\"dev-bf880-fol\"}");
  return (NULL != *ppcOut) ? DM_OK : DM_ALLOC;
}

typedef struct bf880_rec_arg
{
  uint32 u32Missing;
  uint32 u32Deleted;
  uint32 u32Protected;
  bool_t bHashFoundAfter;
} bf880_rec_arg_st;

static int job__bf880_reconcile_empty_primary(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf880_rec_arg_st *pstA = (bf880_rec_arg_st *)pvUser;
  bf_sync_digest_st stEmptyPrim;
  char acSha[DM_SHA256_HEX_SIZE];
  int iRc = DM_OK;

  /* Seed pre-existing sync_entity_hash row to verify backfill clears hash so flush won't skip */
  iRc = sync__hash_upsert_db(pstDb, "voice_asr_cfg", "default",
                             "1111111111111111111111111111111111111111111111111111111111111111",
                             1796800000000LL);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  memset(&stEmptyPrim, 0, sizeof(stEmptyPrim));
  bf_str_copy(stEmptyPrim.acEntityType, sizeof(stEmptyPrim.acEntityType), "voice_asr_cfg");
  bf_str_copy(stEmptyPrim.acSha256Hex, sizeof(stEmptyPrim.acSha256Hex),
              "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  stEmptyPrim.u64Epoch = 7u;
  stEmptyPrim.u32LiveCount = 0u;
  stEmptyPrim.pcLiveUidsJson = "[]";
  iRc = sync_reconcile_apply_digest_db(pstDb, "dev-bf880-pri", &stEmptyPrim, &pstA->u32Missing,
                                       &pstA->u32Deleted, &pstA->u32Protected);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)sync__hash_get_db(pstDb, "voice_asr_cfg", "default", acSha, &pstA->bHashFoundAfter);
  return DM_OK;
}

static int tc_bf880_empty_primary_singleton_backfill(void)
{
  bf_sync_entity_reg_st stReg;
  bf880_rec_arg_st stArg;

  test__setup("dev-bf880-fol");
  bf_svc_sync_set_epoch(7u, DM_FALSE);
  bf_svc_sync_set_primary("dev-bf880-pri");

  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "voice_asr_cfg";
  stReg.u32SchemaVer = 1u;
  stReg.bPrimaryAuthoritative = DM_FALSE;
  stReg.pfSerialize = bf880__voice_ser_db;
  stReg.pfDelete = NULL;
  stReg.pfDigest = bf880__voice_dig_db;
  stReg.bProjectScoped = DM_FALSE;
  CHECK(DM_OK == sync_register_entity(&stReg));

  memset(&stArg, 0, sizeof(stArg));
  CHECK(DM_OK == test__run_on_db(job__bf880_reconcile_empty_primary, &stArg));
  CHECK(0u == stArg.u32Missing);
  CHECK(0u == stArg.u32Deleted);
  CHECK(1u == stArg.u32Protected);
  CHECK(0u == g_stSync.stStats.u64EmptyDigestBlocked);
  CHECK(DM_FALSE == stArg.bHashFoundAfter);
  CHECK(sync_dirty_count() >= 1u);

  test__teardown();
  printf("[PASS] TC-BF880 empty_primary_singleton_backfill (0 empty_del_blocked, dirty>=1)\n");
  return 0;
}

int main(int argc, char **argv)
{
  const char *pcCase = NULL;
  int iRc = 0;

  if ((argc >= 2) && (0 == strncmp(argv[1], "--case=", 7u)))
  {
    pcCase = argv[1] + 7u;
  }

  dm_mem_tag_init();
  dm_log_set_level(DM_LOG_LEVEL_ERROR);

  if ((NULL == pcCase) || (0 == strcmp(pcCase, "debounce_100ms_and_no_echo")))
  {
    iRc |= tc_svc_009_debounce_and_no_echo();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "strip_work_dir_and_stale_epoch")))
  {
    iRc |= tc_svc_010_strip_work_dir_and_stale_epoch();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "tombstone_30d_and_snapshot_req")))
  {
    iRc |= tc_svc_011_tombstone_30d_and_snapshot_req();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "reconcile_60s_bf258_guard")))
  {
    iRc |= tc_svc_012_reconcile_bf258_guard();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "4_channel_isolation")))
  {
    iRc |= tc_svc_013_and_033_channels_auth_wire();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "redteam_regressions")))
  {
    iRc |= tc_redteam_p0_p1_p2_regressions();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf382_triangle_anti_loop")))
  {
    iRc |= tc_bf382_triangle_anti_loop_and_noop_guard();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf445_reconcile_600")))
  {
    iRc |= tc_bf445_reconcile_600_and_truncated();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf445_star_routing")))
  {
    iRc |= tc_bf445_star_routing_and_async_flush();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf445_transport_50x")))
  {
    iRc |= tc_bf445_transport_hb_alt_direct_and_50x_lifecycle();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf531_privacy_gates")))
  {
    iRc |= tc_bf531_22_entities_privacy_three_gates();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf611_01")))
  {
    iRc |= tc_bf611_01_follower_never_emits_digest();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf611_02")))
  {
    iRc |= tc_bf611_02_primary_rejects_any_digest();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf611_03")))
  {
    iRc |= tc_bf611_03_follower_rejects_nonprimary_and_stale_epoch();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf611_04")))
  {
    iRc |= tc_bf611_04_empty_digest_guard_and_tombstone_delete();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf611_05")))
  {
    iRc |= tc_bf611_05_back_to_back_frames_oversized_and_bad_hello();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf611_06")))
  {
    iRc |= tc_bf611_06_remove_peer_and_probe_id_mismatch();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf670_lazy_tick")))
  {
    iRc |= test_bf670_transport_lazy_tick();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf680_l2_rpc")))
  {
    iRc |= tc_bf680_l2_rpc_primitives();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "rc3_composite_pk")))
  {
    iRc |= tc_rc3_composite_pk_bot_and_mem_bot_coexist();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "rc3_pace_no_self_yield")))
  {
    iRc |= tc_rc3_pace_no_self_yield();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf904_tombstone_reconnect")))
  {
    iRc |= tc_bf904_durable_tombstone_and_tombstones_only_reconnect();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "bf880_singleton_backfill")))
  {
    iRc |= tc_bf880_empty_primary_singleton_backfill();
  }

  (void)dm_loop_close(dm_default_loop());
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", dm_mem_leaked_bytes());
    return 1;
  }
  printf("[PASS] test_svc_sync all checks passed (leaked_bytes=%zu)\n", dm_mem_leaked_bytes());
  return iRc;
}
