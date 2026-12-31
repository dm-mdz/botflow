/**
 ******************************************************************************
 * @file    test_bf674_bf652_cluster_sync.c
 * @brief   BF-674 (R1-R4 #37899) + BF-652 (#33989) 单元测试：
 *          - TC-BF674-R1: 跨宿 (boot_epoch, presence_seq) 同源保真；clear_peer/sweep
 *            用栈拷贝发单调递增 epoch/seq + acPrevExec 且槽内 acExecDeviceID 清空；
 *          - TC-BF674-R2A: sync_apply_delta_frame 连续相同 SHA-256 短路 pfApply，
 *            pfAfterCommit/pfOnApplied 调用 == 0；
 *          - TC-BF674-R2B: 退役已 IDLE worker 免推，活跃退役转 IDLE 必带非空 bot_uid；
 *          - TC-BF674-R2C: digest pull 退避 3s->60s->180s->600s 且 changed>0 复位 3s；
 *          - TC-BF674-R3R4: 从机流帧恒置 msg_id=0 保真 msg_uid；chat.snapshot 滤孤儿槽；
 *          - TC-BF652-01: task_decision WHERE 守卫去重、OPEN->ANSWERED 补推 TOPIC_TASK+TODO、
 *            4 线程并发入队 TSan 零竞态、bf__pp_rx_task_or_todo 放宽 TODO 显式置 0 禁漏外机 ID。
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/task/bf_biz_task.h"
#include "biz/task/bf_biz_task_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void bf_svc_push_set_mono_ms(dm_in uint64 u64NowMonoMs);
extern int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);

#define T674_CHECK(cond)                                                                           \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct t674_push_cap
{
  uint32 u32Total;
  uint32 u32BotCnt;
  uint32 u32BotPresCnt;
  uint32 u32StreamCnt;
  uint32 u32TaskCnt;
  uint32 u32TodoCnt;
  char acLastBot[2048];
  char acLastBotPres[2048];
  char acLastStream[2048];
  char acLastTask[2048];
  char acLastTodo[2048];
} t674_push_cap_st;

static t674_push_cap_st g_stPushCap;

static void t674__copy_json(dm_out char *pcDst, dm_in size_t uCap, dm_in const void *pvJson,
                            dm_in uint32 u32Len)
{
  size_t uCopy = ((size_t)u32Len < (uCap - 1u)) ? (size_t)u32Len : (uCap - 1u);
  if ((NULL != pvJson) && (uCopy > 0u))
  {
    memcpy(pcDst, pvJson, uCopy);
  }
  pcDst[uCopy] = '\0';
}

static int t674__push_send_cb(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                              dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)pvUser;
  g_stPushCap.u32Total++;
  if (BF_TOPIC_BOT == u16TopicID)
  {
    g_stPushCap.u32BotCnt++;
    t674__copy_json(g_stPushCap.acLastBot, sizeof(g_stPushCap.acLastBot), pvJson, u32Len);
    if (NULL != strstr(g_stPushCap.acLastBot, "\"presence_seq\""))
    {
      g_stPushCap.u32BotPresCnt++;
      t674__copy_json(g_stPushCap.acLastBotPres, sizeof(g_stPushCap.acLastBotPres), pvJson, u32Len);
    }
  }
  else if (BF_TOPIC_TURN_STREAM == u16TopicID)
  {
    g_stPushCap.u32StreamCnt++;
    t674__copy_json(g_stPushCap.acLastStream, sizeof(g_stPushCap.acLastStream), pvJson, u32Len);
  }
  else if (BF_TOPIC_TASK == u16TopicID)
  {
    g_stPushCap.u32TaskCnt++;
    t674__copy_json(g_stPushCap.acLastTask, sizeof(g_stPushCap.acLastTask), pvJson, u32Len);
  }
  else if (BF_TOPIC_TODO == u16TopicID)
  {
    g_stPushCap.u32TodoCnt++;
    t674__copy_json(g_stPushCap.acLastTodo, sizeof(g_stPushCap.acLastTodo), pvJson, u32Len);
  }
  return DM_OK;
}

typedef struct t674_rpc_cap
{
  bool_t bDone;
  int iRc;
  char acJson[8192];
} t674_rpc_cap_st;

static void t674__rpc_done_cb(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                              dm_io void *pvUser)
{
  t674_rpc_cap_st *pstC = (t674_rpc_cap_st *)pvUser;
  if (NULL == pstC)
  {
    return;
  }
  pstC->bDone = DM_TRUE;
  pstC->iRc = iRc;
  t674__copy_json(pstC->acJson, sizeof(pstC->acJson), pcRespJson, (uint32)uRespLen);
}

static void t674__drain_loop(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < 32u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static int t674__json_u64(dm_in const char *pcJson, dm_in const char *pcPtr, dm_out uint64 *pu64Out)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  *pu64Out = dm_json_u64(dm_json_doc_root(pstDoc), pcPtr, 0u);
  dm_json_doc_free(pstDoc);
  return DM_OK;
}

static int t674__json_i64(dm_in const char *pcJson, dm_in const char *pcPtr, dm_out int64 *pi64Out)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  *pi64Out = dm_json_int(dm_json_doc_root(pstDoc), pcPtr, -999);
  dm_json_doc_free(pstDoc);
  return DM_OK;
}

/* TC-BF674-R1: remote (boot_epoch, seq) preserved; clear_peer & sweep emit monotonic IDLE +
 * acPrevExec while slot exec_device_id stays empty */
static int test_tc_bf674_r1_presence_monotonic(void)
{
  bf_push_presence_set_st stSet;
  bf_push_presence_st stCur;
  uint64 u64Ep = 0u;
  uint64 u64Seq = 0u;
  uint64 u64RemoteEp = push_get_boot_epoch() + 999999ull;

  memset(&g_stPushCap, 0, sizeof(g_stPushCap));
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 901;
  stSet.eState = BF_BOT_ST_STREAMING;
  stSet.pcBotUID = "bot_r1_901";
  stSet.pcExecDeviceID = "peer_primary_mac";
  bf_svc_push_set_mono_ms(100000u);
  T674_CHECK(DM_OK == push_presence_set_remote("peer_primary_mac", u64RemoteEp, 42u, &stSet));

  memset(&stCur, 0, sizeof(stCur));
  T674_CHECK(DM_OK == push_presence_get(901, &stCur));
  T674_CHECK(stCur.u64BootEpoch == u64RemoteEp);
  T674_CHECK(stCur.u64PresenceSeq == 42u);

  /* clear_peer emits monotonic IDLE (same higher epoch, seq=43) with acPrevExec, slot exec empty */
  memset(&g_stPushCap, 0, sizeof(g_stPushCap));
  T674_CHECK(1u == push_presence_clear_peer("peer_primary_mac"));
  T674_CHECK(g_stPushCap.u32BotCnt == 1u);
  T674_CHECK(DM_OK == t674__json_u64(g_stPushCap.acLastBot, "/boot_epoch", &u64Ep));
  T674_CHECK(DM_OK == t674__json_u64(g_stPushCap.acLastBot, "/presence_seq", &u64Seq));
  T674_CHECK(u64Ep == u64RemoteEp);
  T674_CHECK(u64Seq == 43u);
  T674_CHECK(NULL != strstr(g_stPushCap.acLastBot, "\"exec_device_id\":\"peer_primary_mac\""));
  T674_CHECK(DM_OK == push_presence_get(901, &stCur));
  T674_CHECK(BF_BOT_ST_IDLE == stCur.eState);
  T674_CHECK('\0' == stCur.acExecDeviceID[0]);

  /* sweep emits monotonic IDLE (seq=51) with acPrevExec, slot exec empty */
  T674_CHECK(DM_OK == push_presence_set_remote("peer_primary_mac", u64RemoteEp, 50u, &stSet));
  memset(&g_stPushCap, 0, sizeof(g_stPushCap));
  T674_CHECK(1u == push_presence_sweep(200000u));
  T674_CHECK(g_stPushCap.u32BotCnt == 1u);
  T674_CHECK(DM_OK == t674__json_u64(g_stPushCap.acLastBot, "/boot_epoch", &u64Ep));
  T674_CHECK(DM_OK == t674__json_u64(g_stPushCap.acLastBot, "/presence_seq", &u64Seq));
  T674_CHECK(u64Ep == u64RemoteEp);
  T674_CHECK(u64Seq == 51u);
  T674_CHECK(NULL != strstr(g_stPushCap.acLastBot, "\"exec_device_id\":\"peer_primary_mac\""));
  T674_CHECK(DM_OK == push_presence_get(901, &stCur));
  T674_CHECK('\0' == stCur.acExecDeviceID[0]);

  printf("[PASS] TC-BF674-R1 remote epoch/seq fidelity & monotonic IDLE stack copy\n");
  return 0;
}

static uint32 g_u32DummyApplyCnt = 0u;
static uint32 g_u32DummyAfterCommitCnt = 0u;
static uint32 g_u32OnAppliedCnt = 0u;

static int t674__dummy_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                dm_in const char *pcJson, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;
  (void)pvCtx;
  g_u32DummyApplyCnt++;
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO bf674_dummy(uid, body) VALUES(?1,?2) "
                   "ON CONFLICT(uid) DO UPDATE SET body=excluded.body;",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    (void)dm_db_bind_text(pstS, 2, pcJson, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  return iRc;
}

static void t674__dummy_after_commit(dm_in uint32 u32Cnt, dm_io void *pvCtx)
{
  (void)pvCtx;
  g_u32DummyAfterCommitCnt += u32Cnt;
}

static void t674__on_sync_applied(dm_in const char *pcKind, dm_in uint32 u32Applied,
                                  dm_io void *pvUser)
{
  (void)pcKind;
  (void)pvUser;
  g_u32OnAppliedCnt += u32Applied;
}

typedef struct t674_apply_ctx
{
  const char *pcPeer;
  const char *pcDelta;
  bool_t bDone;
  int iRc;
} t674_apply_ctx_st;

static int t674__apply_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  t674_apply_ctx_st *pstC = (t674_apply_ctx_st *)pvUser;
  return sync_apply_delta_frame(pstDb, pstC->pcPeer, pstC->pcDelta, strlen(pstC->pcDelta));
}

static void t674__apply_db_done(dm_in int iRc, dm_io void *pvUser)
{
  t674_apply_ctx_st *pstC = (t674_apply_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->bDone = DM_TRUE;
}

static int t674__run_apply_delta(dm_in const char *pcPeer, dm_in const char *pcDelta)
{
  t674_apply_ctx_st stCtx;
  int iRc = DM_OK;
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.pcPeer = pcPeer;
  stCtx.pcDelta = pcDelta;
  iRc = dm_db_submit(t674__apply_db_job, t674__apply_db_done, &stCtx);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while (DM_FALSE == stCtx.bDone)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  t674__drain_loop();
  sync_drain_main_pending();
  return stCtx.iRc;
}

/* TC-BF674-R2A: identical SHA-256 delta short-circuits pfApply and emits 0 after_commit */
static int test_tc_bf674_r2a_sha256_short_circuit(void)
{
  bf_sync_entity_reg_st stReg;
  const char *pcDelta =
      "{\"type\":\"delta\",\"epoch\":1,\"seq\":1,\"origin_dev\":\"peer_a\",\"items\":["
      "{\"op\":\"put\",\"entity_type\":\"bf674_dummy\",\"uid\":\"d_1\",\"deleted_ms\":0,"
      "\"payload\":{\"v\":1}}]}";

  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "bf674_dummy";
  stReg.u32SchemaVer = 1u;
  stReg.pfApply = t674__dummy_apply_db;
  stReg.pfAfterCommit = t674__dummy_after_commit;
  T674_CHECK(DM_OK == sync_register_entity(&stReg));

  g_u32DummyApplyCnt = 0u;
  g_u32DummyAfterCommitCnt = 0u;
  g_u32OnAppliedCnt = 0u;
  T674_CHECK(DM_OK == t674__run_apply_delta("peer_a", pcDelta));
  T674_CHECK(g_u32DummyApplyCnt == 1u);
  T674_CHECK(g_u32DummyAfterCommitCnt == 1u);
  T674_CHECK(g_u32OnAppliedCnt == 1u);

  /* Replay identical payload 5 times: SHA-256 matches -> 0 pfApply, 0 after_commit, 0 onApplied */
  g_u32DummyApplyCnt = 0u;
  g_u32DummyAfterCommitCnt = 0u;
  g_u32OnAppliedCnt = 0u;
  for (uint32 u32I = 0u; u32I < 5u; u32I++)
  {
    T674_CHECK(DM_OK == t674__run_apply_delta("peer_a", pcDelta));
  }
  T674_CHECK(g_u32DummyApplyCnt == 0u);
  T674_CHECK(g_u32DummyAfterCommitCnt == 0u);
  T674_CHECK(g_u32OnAppliedCnt == 0u);

  printf("[PASS] TC-BF674-R2A SHA-256 short-circuit & 0 after_commit on changed=0\n");
  return 0;
}

/* TC-BF674-R2B: retired ephemeral worker skips IDLE emit if absent/IDLE; emits with bot_uid if
 * previously active */
static int test_tc_bf674_r2b_retired_worker_presence(dm_in dm_db_st *pstDb)
{
  const char *pcRet1 =
      "{\"type\":\"delta\",\"epoch\":1,\"seq\":2,\"origin_dev\":\"peer_a\",\"items\":["
      "{\"op\":\"put\",\"entity_type\":\"bot\",\"uid\":\"bot_eph_r2b\",\"deleted_ms\":0,"
      "\"payload\":{\"proj_uid\":\"proj_652\",\"name\":\"Eph1\",\"ephemeral\":1,"
      "\"retired_ms\":5000,\"updated_ms\":5000}}]}";
  const char *pcRet2 =
      "{\"type\":\"delta\",\"epoch\":1,\"seq\":3,\"origin_dev\":\"peer_a\",\"items\":["
      "{\"op\":\"put\",\"entity_type\":\"bot\",\"uid\":\"bot_eph_r2b\",\"deleted_ms\":0,"
      "\"payload\":{\"proj_uid\":\"proj_652\",\"name\":\"Eph1\",\"ephemeral\":1,"
      "\"retired_ms\":5000,\"updated_ms\":6000}}]}";
  int64 i64BotID = 0;
  bf_push_presence_set_st stAct;
  bf_push_presence_st stCur;

  /* 1. Already absent/IDLE: applying retired ephemeral bot emits 0 presence events */
  memset(&g_stPushCap, 0, sizeof(g_stPushCap));
  T674_CHECK(DM_OK == t674__run_apply_delta("peer_a", pcRet1));
  T674_CHECK(0u == g_stPushCap.u32BotPresCnt);

  /* Lookup inserted bot id */
  dm_set_init_phase(DM_TRUE);
  {
    dm_stmt_st *pstS = NULL;
    T674_CHECK(DM_OK ==
               dm_db_prep(pstDb, "SELECT id FROM chat_bot WHERE bot_uid='bot_eph_r2b';", &pstS));
    T674_CHECK(DM_DB_ROW == dm_db_step(pstS));
    i64BotID = dm_db_col_int64(pstS, 0);
    dm_db_finalize(pstS);
  }
  dm_set_init_phase(DM_FALSE);
  T674_CHECK(i64BotID > 0);

  /* 2. Active STARTING -> retired delta emits IDLE with non-empty bot_uid */
  memset(&stAct, 0, sizeof(stAct));
  stAct.i64BotID = i64BotID;
  stAct.pcBotUID = "bot_eph_r2b";
  stAct.pcExecDeviceID = "dev_local_674";
  stAct.eState = BF_BOT_ST_STARTING;
  T674_CHECK(DM_OK == push_presence_set(&stAct));

  memset(&g_stPushCap, 0, sizeof(g_stPushCap));
  T674_CHECK(DM_OK == t674__run_apply_delta("peer_a", pcRet2));
  memset(&stCur, 0, sizeof(stCur));
  T674_CHECK(DM_OK == push_presence_get(i64BotID, &stCur));
  T674_CHECK(BF_BOT_ST_IDLE == stCur.eState);
  T674_CHECK(0 == strcmp(stCur.acBotUID, "bot_eph_r2b"));
  T674_CHECK(1u == g_stPushCap.u32BotPresCnt);
  T674_CHECK(NULL != strstr(g_stPushCap.acLastBotPres, "\"bot_uid\":\"bot_eph_r2b\""));
  T674_CHECK(NULL != strstr(g_stPushCap.acLastBotPres, "\"state_name\":\"IDLE\""));

  printf("[PASS] TC-BF674-R2B retired ephemeral worker IDLE dedup & bot_uid populated\n");
  return 0;
}

/* TC-BF674-R2C: digest pull backoff 3s->60s->180s->600s and reset to 3s on changed>0 */
static int test_tc_bf674_r2c_digest_backoff(void)
{
  sync__tr_catchup_reset();
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_bk", 10000u));
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at("peer_bk", 12999u));
  /* 1st noop delta -> backoff to 60s */
  sync__tr_digest_pull_on_delta_done("peer_bk", 0u);
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at("peer_bk", 69999u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_bk", 70000u));
  /* 2nd noop delta -> backoff to 180s */
  sync__tr_digest_pull_on_delta_done("peer_bk", 0u);
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at("peer_bk", 249999u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_bk", 250000u));
  /* 3rd noop delta -> backoff to 600s */
  sync__tr_digest_pull_on_delta_done("peer_bk", 0u);
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at("peer_bk", 849999u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_bk", 850000u));
  /* changed > 0 resets immediately to 3s */
  sync__tr_digest_pull_on_delta_done("peer_bk", 2u);
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at("peer_bk", 852999u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_bk", 853000u));

  sync__tr_catchup_reset();
  printf("[PASS] TC-BF674-R2C digest pull backoff 3s->60s->180s->600s & reset\n");
  return 0;
}

/* TC-BF674-R2D: active-cluster backoff hardening (bAwaitDelta gate, >=3 consec misses 180s->600s,
 * and on_converged reset to 3s) */
static int test_tc_bf674_r2d_active_cluster_backoff(void)
{
  uint32 u32I = 0u;

  /* 1. 10 realtime deltas while bAwaitDelta==FALSE must NOT reset 60s backoff -> escalates 180->600
   */
  sync__tr_catchup_reset();
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_act", 10000u));
  sync__tr_digest_pull_on_delta_done("peer_act", 0u);
  for (u32I = 0u; u32I < 10u; u32I++)
  {
    sync__tr_digest_pull_on_delta_done("peer_act", 2u);
  }
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at("peer_act", 69999u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_act", 70000u));
  sync__tr_digest_pull_on_delta_done("peer_act", 0u);
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at("peer_act", 249999u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_act", 250000u));
  sync__tr_digest_pull_on_delta_done("peer_act", 0u);
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at("peer_act", 849999u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_act", 850000u));

  /* 2. 3 consecutive miss pulls within 240s carrying changed>0 escalate to 180s -> 600s floor */
  sync__tr_catchup_reset();
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_act", 10000u));
  sync__tr_digest_pull_on_delta_done("peer_act", 2u); /* consec=1 < 3 -> 3s */
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at("peer_act", 12999u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_act", 13000u));
  sync__tr_digest_pull_on_delta_done("peer_act", 2u); /* consec=2 < 3 -> 3s */
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at("peer_act", 15999u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_act", 16000u));
  sync__tr_digest_pull_on_delta_done("peer_act", 2u); /* consec=3 >= 3 -> 180s */
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at("peer_act", 195999u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_act", 196000u));
  sync__tr_digest_pull_on_delta_done("peer_act", 2u); /* consec=4 >= 3 -> 600s */
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at("peer_act", 795999u));

  /* 3. Digest convergence immediately resets backoff and consec counter to 3s */
  sync__tr_digest_pull_on_converged("peer_act");
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_act", 199000u));
  sync__tr_digest_pull_on_delta_done("peer_act", 2u);
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at("peer_act", 201999u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at("peer_act", 202000u));

  sync__tr_catchup_reset();
  printf("[PASS] TC-BF674-R2D active-cluster bAwaitDelta gate, >=3 miss 180s->600s & converge\n");
  return 0;
}

/* TC-BF674-R2E: multi-entity reconcile slot preservation, 600s adaptive miss window (no 10m
 * bounce), dual-dirty partial convergence guard, and 30s stale bAwaitDelta fallback */
static int test_tc_bf674_r2e_multientity_reconcile_backoff(void)
{
  const char *pcPeer = "peer_r2e";

  /* 1. Same-round sibling convergence (+2ms) must NOT wipe bAwaitDelta -> noop 60s backoff holds */
  sync__tr_catchup_reset();
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at(pcPeer, 10000u));
  sync__tr_digest_pull_mark_entity_missing(pcPeer, "msg");
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "proj", 10002u);
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "bot", 10002u);
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "task", 10002u);
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "sec_gate", 10002u);
  sync__tr_digest_pull_on_delta_done(pcPeer, 0u);
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at(pcPeer, 69999u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at(pcPeer, 70000u));

  /* 2. Active cluster multi-entity 60s x3 -> 180s -> 600s, and +600s never bounces back to 3s */
  sync__tr_catchup_reset();
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at(pcPeer, 10000u));
  sync__tr_digest_pull_mark_entity_missing(pcPeer, "msg");
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "proj", 10002u);
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "bot", 10002u);
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "sec_gate", 10002u);
  sync__tr_digest_pull_on_delta_done(pcPeer, 22u);

  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at(pcPeer, 70000u));
  sync__tr_digest_pull_mark_entity_missing(pcPeer, "msg");
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "proj", 70002u);
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "bot", 70002u);
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "sec_gate", 70002u);
  sync__tr_digest_pull_on_delta_done(pcPeer, 22u);

  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at(pcPeer, 130000u));
  sync__tr_digest_pull_mark_entity_missing(pcPeer, "msg");
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "proj", 130002u);
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "bot", 130002u);
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "sec_gate", 130002u);
  sync__tr_digest_pull_on_delta_done(pcPeer, 22u); /* consec=3 -> 180s */

  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at(pcPeer, 190000u));
  sync__tr_digest_pull_mark_entity_missing(pcPeer, "msg");
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "proj", 190002u);
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "bot", 190002u);

  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at(pcPeer, 250000u));
  sync__tr_digest_pull_mark_entity_missing(pcPeer, "msg");
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "proj", 250002u);
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "bot", 250002u);

  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at(pcPeer, 310000u));
  sync__tr_digest_pull_mark_entity_missing(pcPeer, "msg");
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "proj", 310002u);
  sync__tr_digest_pull_on_delta_done(pcPeer, 22u); /* consec=4 -> 600s */
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at(pcPeer, 909999u));

  /* 5th pull at +600s stays inside adaptive 720s miss window -> stays locked at 600s */
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at(pcPeer, 910000u));
  sync__tr_digest_pull_mark_entity_missing(pcPeer, "msg");
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "proj", 910002u);
  sync__tr_digest_pull_on_delta_done(pcPeer, 22u); /* consec=5 -> 600s */
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at(pcPeer, 1509999u));

  /* 3. Dual dirty entities: partial converge preserves 600s; full converge restores 3s */
  sync__tr_digest_pull_mark_entity_missing(pcPeer, "task");
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "msg", 920000u);
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at(pcPeer, 925000u));
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "task", 926000u);
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at(pcPeer, 926001u));
  sync__tr_digest_pull_on_delta_done(pcPeer, 2u);
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at(pcPeer, 929000u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at(pcPeer, 929001u));

  /* 4. 0-delta stale bAwaitDelta guard: <30s protects in-flight delta, >=30s clears to 3s */
  sync__tr_catchup_reset();
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at(pcPeer, 10000u));
  sync__tr_digest_pull_mark_entity_missing(pcPeer, "msg");
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "msg", 10010u);
  sync__tr_digest_pull_on_delta_done(pcPeer, 0u);
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at(pcPeer, 69999u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at(pcPeer, 70000u));

  sync__tr_catchup_reset();
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at(pcPeer, 10000u));
  sync__tr_digest_pull_mark_entity_missing(pcPeer, "msg");
  sync__tr_digest_pull_on_entity_converged_at(pcPeer, "msg", 70000u);
  sync__tr_digest_pull_on_delta_done(pcPeer, 0u); /* stale bAwaitDelta already cleared -> ignored */
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at(pcPeer, 70001u));
  sync__tr_digest_pull_on_delta_done(pcPeer, 2u);
  T674_CHECK(DM_FALSE == sync__tr_digest_pull_allow_at(pcPeer, 73000u));
  T674_CHECK(DM_TRUE == sync__tr_digest_pull_allow_at(pcPeer, 73001u));

  sync__tr_catchup_reset();
  printf("[PASS] TC-BF674-R2E multi-entity backoff slot, 600s adaptive win & 30s stale guard\n");
  return 0;
}

/* TC-BF674-R3R4: remote stream zeroes msg_id keeping msg_uid; snapshot skips orphan empty-uid IDLE
 */
static int test_tc_bf674_r3r4_stream_msg_id_and_snapshot(void)
{
  bf_push_presence_set_st stOrphan;
  t674_rpc_cap_st stSnap;
  dm_json_doc_t *pstReq = NULL;
  int iErr = DM_OK;
  int64 i64MsgID = -1;
  uint32 u32I = 0u;

  /* Register local conv/bot UIDs for remote stream reception */
  memset(&g_stBfChatMgr.astBotUidCache[0], 0, sizeof(g_stBfChatMgr.astBotUidCache[0]));
  g_stBfChatMgr.astBotUidCache[0].bUsed = DM_TRUE;
  g_stBfChatMgr.astBotUidCache[0].i64BotID = 902;
  bf_str_copy(g_stBfChatMgr.astBotUidCache[0].acBotUID,
              sizeof(g_stBfChatMgr.astBotUidCache[0].acBotUID), "bot_r3_902");
  memset(&g_stBfChatMgr.astConvUidCache[0], 0, sizeof(g_stBfChatMgr.astConvUidCache[0]));
  g_stBfChatMgr.astConvUidCache[0].bUsed = DM_TRUE;
  g_stBfChatMgr.astConvUidCache[0].i64ConvID = 702;
  bf_str_copy(g_stBfChatMgr.astConvUidCache[0].acConvUID,
              sizeof(g_stBfChatMgr.astConvUidCache[0].acConvUID), "cnv_r3_702");

  memset(&g_stPushCap, 0, sizeof(g_stPushCap));
  {
    const char *pcFrame =
        "{\"kind\":\"delta\",\"conv_id\":888,\"bot_id\":999,\"msg_id\":123456,"
        "\"msg_uid\":\"msg_uid_keep_1\",\"turn_uid\":\"trn_uid_keep_1\","
        "\"_bf_bot_uid\":\"bot_r3_902\",\"_bf_conv_uid\":\"cnv_r3_702\",\"text\":\"hi\"}";
    bf__rpc_peer_push_on_remote_rx("peer_primary_mac", (uint16)BF_TOPIC_TURN_STREAM, pcFrame,
                                   (uint32)strlen(pcFrame));
  }
  T674_CHECK(g_stPushCap.u32StreamCnt == 1u);
  T674_CHECK(DM_OK == t674__json_i64(g_stPushCap.acLastStream, "/msg_id", &i64MsgID));
  T674_CHECK(i64MsgID == 0);
  T674_CHECK(NULL != strstr(g_stPushCap.acLastStream, "\"msg_uid\":\"msg_uid_keep_1\""));
  T674_CHECK(NULL != strstr(g_stPushCap.acLastStream, "\"turn_uid\":\"trn_uid_keep_1\""));

  /* R4: Insert orphan IDLE slot with empty bot_uid -> chat.snapshot must omit it */
  memset(&stOrphan, 0, sizeof(stOrphan));
  stOrphan.i64BotID = 9999;
  stOrphan.eState = BF_BOT_ST_IDLE;
  stOrphan.pcBotUID = "";
  T674_CHECK(DM_OK == push_presence_set(&stOrphan));

  pstReq = dm_json_read("{}", 2u, 1024u, &iErr);
  T674_CHECK(NULL != pstReq);
  memset(&stSnap, 0, sizeof(stSnap));
  T674_CHECK(DM_OK ==
             bf__rpc_dispatch_chat_snapshot(dm_json_doc_root(pstReq), t674__rpc_done_cb, &stSnap));
  dm_json_doc_free(pstReq);
  for (u32I = 0u; (u32I < 200u) && (DM_FALSE == stSnap.bDone); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  T674_CHECK(DM_TRUE == stSnap.bDone);
  T674_CHECK(NULL == strstr(stSnap.acJson, "\"bot_id\":9999"));

  memset(&g_stBfChatMgr.astBotUidCache[0], 0, sizeof(g_stBfChatMgr.astBotUidCache[0]));
  memset(&g_stBfChatMgr.astConvUidCache[0], 0, sizeof(g_stBfChatMgr.astConvUidCache[0]));
  printf("[PASS] TC-BF674-R3R4 remote stream msg_id=0 & snapshot orphan IDLE filter\n");
  return 0;
}

static void t674__dec_mt_worker(dm_io void *pvArg)
{
  uint32 u32Tid = *(const uint32 *)pvArg;
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < 200u; u32I++)
  {
    char acUid[48];
    (void)snprintf(acUid, sizeof(acUid), "dec_mt_%u_%u", (unsigned)u32Tid, (unsigned)u32I);
    task__dec_sync_q_push(acUid, 1, 1, 1, "mt-dec", "OPEN", "todo_mt", "");
  }
}

/* TC-BF652-01: task_decision WHERE guard, OPEN->ANSWERED push_emit_remote, 4-thread TSan ring,
 * and TODO zero-rewrite preventing foreign ID leaks */
static int test_tc_bf652_01_decision_and_todo_sync(void)
{
  const char *pcOpenDelta =
      "{\"type\":\"delta\",\"epoch\":1,\"seq\":10,\"origin_dev\":\"peer_m\",\"items\":["
      "{\"op\":\"put\",\"entity_type\":\"task_decision\",\"uid\":\"dec_652_1\",\"deleted_ms\":0,"
      "\"payload\":{\"proj_uid\":\"proj_652\",\"conv_uid\":\"\",\"bot_uid\":\"\","
      "\"title\":\"Need approval\",\"context_text\":\"ctx\",\"options_json\":\"[]\","
      "\"required\":1,\"status\":\"OPEN\",\"answer_opt\":\"\",\"answer_note\":\"\","
      "\"m4_todo_id\":\"todo_652_1\",\"expire_ms\":0,\"created_ms\":1000,\"updated_ms\":1000}}]}";
  const char *pcAnsDelta =
      "{\"type\":\"delta\",\"epoch\":1,\"seq\":11,\"origin_dev\":\"peer_m\",\"items\":["
      "{\"op\":\"put\",\"entity_type\":\"task_decision\",\"uid\":\"dec_652_1\",\"deleted_ms\":0,"
      "\"payload\":{\"proj_uid\":\"proj_652\",\"conv_uid\":\"\",\"bot_uid\":\"\","
      "\"title\":\"Need approval\",\"context_text\":\"ctx\",\"options_json\":\"[]\","
      "\"required\":1,\"status\":\"ANSWERED\",\"answer_opt\":\"allow\",\"answer_note\":\"ok\","
      "\"m4_todo_id\":\"todo_652_1\",\"expire_ms\":0,\"created_ms\":1000,\"updated_ms\":2000}}]}";
  dm_thread_t aTh[4];
  uint32 aIds[4] = {0u, 1u, 2u, 3u};
  int64 i64Proj = -1;
  int64 i64Bot = -1;
  int64 i64Conv = -1;

  /* 1. Initial OPEN delta emits TOPIC_TASK decision_created + TOPIC_TODO decision_todo_open */
  memset(&g_stPushCap, 0, sizeof(g_stPushCap));
  T674_CHECK(DM_OK == t674__run_apply_delta("peer_m", pcOpenDelta));
  T674_CHECK(g_stPushCap.u32TaskCnt == 1u);
  T674_CHECK(g_stPushCap.u32TodoCnt == 1u);
  T674_CHECK(NULL != strstr(g_stPushCap.acLastTask, "\"event\":\"decision_created\""));
  T674_CHECK(NULL != strstr(g_stPushCap.acLastTodo, "\"event\":\"decision_todo_open\""));

  /* 2. Replaying identical OPEN emits 0 notifications */
  memset(&g_stPushCap, 0, sizeof(g_stPushCap));
  T674_CHECK(DM_OK == t674__run_apply_delta("peer_m", pcOpenDelta));
  T674_CHECK(g_stPushCap.u32TaskCnt == 0u);
  T674_CHECK(g_stPushCap.u32TodoCnt == 0u);

  /* 3. Transition OPEN -> ANSWERED emits decision_answered + decision_todo_answered */
  memset(&g_stPushCap, 0, sizeof(g_stPushCap));
  T674_CHECK(DM_OK == t674__run_apply_delta("peer_m", pcAnsDelta));
  T674_CHECK(g_stPushCap.u32TaskCnt == 1u);
  T674_CHECK(g_stPushCap.u32TodoCnt == 1u);
  T674_CHECK(NULL != strstr(g_stPushCap.acLastTask, "\"event\":\"decision_answered\""));
  T674_CHECK(NULL != strstr(g_stPushCap.acLastTodo, "\"event\":\"decision_todo_answered\""));

  /* 4. Uncached BF_TOPIC_TODO is NOT dropped, and foreign IDs are explicitly zeroed (no leak!) */
  memset(&g_stPushCap, 0, sizeof(g_stPushCap));
  {
    const char *pcTodo =
        "{\"event\":\"decision_todo_open\",\"todo_id\":\"todo_uncached_9\",\"status\":\"pending\","
        "\"title\":\"Remote gate\",\"proj_id\":777,\"bot_id\":888,\"conv_id\":999,"
        "\"_bf_proj_uid\":\"proj_unknown\",\"_bf_bot_uid\":\"bot_unknown\","
        "\"_bf_conv_uid\":\"conv_unknown\"}";
    bf__rpc_peer_push_on_remote_rx("peer_m", (uint16)BF_TOPIC_TODO, pcTodo, (uint32)strlen(pcTodo));
  }
  T674_CHECK(g_stPushCap.u32TodoCnt == 1u);
  T674_CHECK(NULL != strstr(g_stPushCap.acLastTodo, "\"todo_id\":\"todo_uncached_9\""));
  T674_CHECK(DM_OK == t674__json_i64(g_stPushCap.acLastTodo, "/proj_id", &i64Proj));
  T674_CHECK(DM_OK == t674__json_i64(g_stPushCap.acLastTodo, "/bot_id", &i64Bot));
  T674_CHECK(DM_OK == t674__json_i64(g_stPushCap.acLastTodo, "/conv_id", &i64Conv));
  T674_CHECK(i64Proj == 0);
  T674_CHECK(i64Bot == 0);
  T674_CHECK(i64Conv == 0);

  /* 5. 4-thread concurrent ring push + main-thread drain (TSan race check) */
  for (uint32 u32I = 0u; u32I < 4u; u32I++)
  {
    T674_CHECK(0 == dm_thread_create(&aTh[u32I], t674__dec_mt_worker, &aIds[u32I]));
  }
  for (uint32 u32I = 0u; u32I < 4u; u32I++)
  {
    T674_CHECK(0 == dm_thread_join(&aTh[u32I]));
  }
  task__dec_sync_after_commit(1u, NULL);

  printf(
      "[PASS] TC-BF652-01 decision WHERE guard, OPEN->ANSWERED push, TODO zero-rewrite & TSan\n");
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDbPath[BF_TEST_DB_PATH_CAP + 64u];
  bf_svc_push_hooks_st stPushHooks;
  bf_svc_sync_opt_st stSyncOpt;
  dm_db_st *pstDb = NULL;
  size_t uLeak = 0u;
  int iRc = 0;

  dm_mem_tag_init();
  dm_set_loop_thread();
  (void)dm_log_init(NULL, "test_bf674_652", DM_LOG_LEVEL_WARN, 0, 0);
  dm_log_set_console(0);

  T674_CHECK(DM_OK == bf_test_db_fixture_make_dir("bf674_652", acDir, sizeof(acDir)));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/bf674_652.db", acDir);

  dm_set_init_phase(DM_TRUE);
  T674_CHECK(DM_OK == dm_db_open(acDbPath));
  pstDb = dm_db_init_handle();
  T674_CHECK(NULL != pstDb);
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_local_674";
  stSyncOpt.pfOnApplied = t674__on_sync_applied;
  T674_CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  T674_CHECK(DM_OK == bf_biz_workspace_init(NULL));
  T674_CHECK(DM_OK == bf_biz_chat_init(NULL));
  T674_CHECK(DM_OK == bf_biz_task_init(NULL));
  T674_CHECK(DM_OK == dm_db_exec(pstDb, "CREATE TABLE IF NOT EXISTS bf674_dummy("
                                        "uid TEXT PRIMARY KEY, body TEXT);"));
  T674_CHECK(DM_OK == dm_db_exec(pstDb, "INSERT OR IGNORE INTO chat_proj(id, proj_uid, name, "
                                        "created_ms, updated_ms) "
                                        "VALUES(51, 'proj_652', 'p652', 1, 1);"));
  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = t674__push_send_cb;
  T674_CHECK(DM_OK == bf_svc_push_init(&stPushHooks));
  bf_svc_push_set_mono_ms(100000u);
  T674_CHECK(DM_OK == bf_svc_push_sub_add(1u, 0xFFFFu));
  dm_set_init_phase(DM_FALSE);

  if (0 == iRc)
    iRc = test_tc_bf674_r1_presence_monotonic();
  if (0 == iRc)
    iRc = test_tc_bf674_r2a_sha256_short_circuit();
  if (0 == iRc)
    iRc = test_tc_bf674_r2b_retired_worker_presence(pstDb);
  if (0 == iRc)
    iRc = test_tc_bf674_r2c_digest_backoff();
  if (0 == iRc)
    iRc = test_tc_bf674_r2d_active_cluster_backoff();
  if (0 == iRc)
    iRc = test_tc_bf674_r2e_multientity_reconcile_backoff();
  if (0 == iRc)
    iRc = test_tc_bf674_r3r4_stream_msg_id_and_snapshot();
  if (0 == iRc)
    iRc = test_tc_bf652_01_decision_and_todo_sync();

  bf_svc_push_set_mono_ms(0u);
  bf_svc_push_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  dm_db_close();
  t674__drain_loop();
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);
  dm_log_close();

  if (0 != iRc)
  {
    return iRc;
  }
  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_bf674_bf652_cluster_sync (ALL 8/8, leaked=0)\n");
  return 0;
}
