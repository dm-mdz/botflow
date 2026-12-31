/**
 ******************************************************************************
 * @file    test_bf845_rturn_dispatch_rca.c
 * @brief   BF-845 + F1 (6409->6410 bind_epoch) + F2 (unified once-per-turn fault
 *          guard) L1 CTest covering LLD R2.1 §§2, 3, 6.1-6.2 & Matrix R2 §§2.1, 4.1.
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include "../../common/bf_test_rpc_sync.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define bf845_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf845_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

extern int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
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
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, \
                    #b, _vb);                                                                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

static void wait_zero(const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void pump_ms(uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf845_sleep_ms(2u);
  }
}

typedef struct bf845_sql_ctx
{
  const char *pcSql;
  int64 i64Param1;
  char acText[512];
  int iPending;
  int iRc;
} bf845_sql_ctx_st;

static int sql__exec_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf845_sql_ctx_st *pstC = (bf845_sql_ctx_st *)pvUser;
  return dm_db_exec(pstDb, pstC->pcSql);
}

static int sql__query_str_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf845_sql_ctx_st *pstC = (bf845_sql_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstC->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (pstC->i64Param1 > 0)
    (void)dm_db_bind_int64(pstS, 1, pstC->i64Param1);
  if (DM_DB_ROW == dm_db_step(pstS))
    bf_str_copy(pstC->acText, sizeof(pstC->acText), dm_db_col_text(pstS, 0));
  dm_db_finalize(pstS);
  return DM_OK;
}

static void sql__done(dm_in int iRc, dm_io void *pvUser)
{
  bf845_sql_ctx_st *pstC = (bf845_sql_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

static int exec_sql_sync(const char *pcSql)
{
  bf845_sql_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.pcSql = pcSql;
  stC.iPending = 1;
  if (DM_OK != dm_db_submit(sql__exec_db, sql__done, &stC))
    return DM_IO;
  wait_zero(&stC.iPending);
  return stC.iRc;
}

static int query_str_sync(const char *pcSql, int64 i64Param1, char *pcOut, size_t uCap)
{
  bf845_sql_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  stC.pcSql = pcSql;
  stC.i64Param1 = i64Param1;
  stC.iPending = 1;
  if (DM_OK != dm_db_submit(sql__query_str_db, sql__done, &stC))
    return DM_IO;
  wait_zero(&stC.iPending);
  bf_str_copy(pcOut, uCap, stC.acText);
  return stC.iRc;
}

/* Captured Channel-2 frames & push events */
static uint32 g_u32Rpc6409Calls = 0u;
static uint32 g_u32Rpc6410Calls = 0u;
static uint32 g_u32Rpc6432Calls = 0u;
static char g_acLast6409Json[4096];
static char g_acLast6410Json[4096];
static char g_acLast6432Json[4096];
static uint32 g_u32PushTermCnt = 0u;
static char g_acLastPushTerm[2048];
static uint32 g_u32IncomingExecCnt = 0u;
static int64 g_i64LastIncomingEpoch = -1;
static int64 g_i64CurrentBotEpoch = 1;

static int test__bot_get_info(dm_in int64 i64BotID, dm_out bf_cluster_bot_info_st *pstOut,
                              dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL == pstOut)
    return DM_INVALID;
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64BotID = i64BotID;
  bf_str_copy(pstOut->acVendor, sizeof(pstOut->acVendor), "agy");
  bf_str_copy(pstOut->acExecDeviceID, sizeof(pstOut->acExecDeviceID), "dev_mac_exec");
  pstOut->i64BindEpoch = g_i64CurrentBotEpoch;
  return DM_OK;
}

static int test__sync_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                              dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  dm_frame_head_st stH;
  uint32 u32HeadBytes = 0u;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;

  (void)pcPeerID;
  (void)u8ChanID;
  (void)pvUser;
  if ((NULL == pu8Frame) || (u32Len < DM_FRAME_HEAD))
    return DM_OK;
  memset(&stH, 0, sizeof(stH));
  if (DM_OK != dm_frame_get(pu8Frame, &stH))
    return DM_OK;
  u32HeadBytes = (uint32)stH.u8Hlen * 4u;
  if ((u32HeadBytes >= u32Len) || (BF_SYNC_RPC_OP_REQ != stH.u.stNotify.u16TopicID))
    return DM_OK;
  pu8Pay = pu8Frame + u32HeadBytes;
  u32PayLen = u32Len - u32HeadBytes;
  if (u32PayLen >= 10u)
  {
    uint32 u32LinkID = ((uint32)pu8Pay[4] << 24u) | ((uint32)pu8Pay[5] << 16u) |
                       ((uint32)pu8Pay[6] << 8u) | (uint32)pu8Pay[7];
    uint32 u32Off = 10u + (uint32)pu8Pay[8] + (uint32)pu8Pay[9];
    const char *pcBody = (u32Off <= u32PayLen) ? (const char *)(pu8Pay + u32Off) : "";
    size_t uBodyLen = (u32Off <= u32PayLen) ? (size_t)(u32PayLen - u32Off) : 0u;
    if (6409u == u32LinkID)
    {
      size_t uCp =
          (uBodyLen < sizeof(g_acLast6409Json) - 1u) ? uBodyLen : (sizeof(g_acLast6409Json) - 1u);
      g_u32Rpc6409Calls++;
      memcpy(g_acLast6409Json, pcBody, uCp);
      g_acLast6409Json[uCp] = '\0';
    }
    else if (6410u == u32LinkID)
    {
      size_t uCp =
          (uBodyLen < sizeof(g_acLast6410Json) - 1u) ? uBodyLen : (sizeof(g_acLast6410Json) - 1u);
      g_u32Rpc6410Calls++;
      memcpy(g_acLast6410Json, pcBody, uCp);
      g_acLast6410Json[uCp] = '\0';
    }
    else if (6432u == u32LinkID)
    {
      size_t uCp =
          (uBodyLen < sizeof(g_acLast6432Json) - 1u) ? uBodyLen : (sizeof(g_acLast6432Json) - 1u);
      g_u32Rpc6432Calls++;
      memcpy(g_acLast6432Json, pcBody, uCp);
      g_acLast6432Json[uCp] = '\0';
    }
  }
  return DM_OK;
}

static int test__push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                           dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)pvUser;
  if (((uint16)BF_TOPIC_TURN_STREAM == u16TopicID) && (NULL != pvJson) && (u32Len > 0u) &&
      (NULL != strstr((const char *)pvJson, "\"kind\":\"error\"")))
  {
    size_t uCp =
        (u32Len < sizeof(g_acLastPushTerm) - 1u) ? u32Len : (sizeof(g_acLastPushTerm) - 1u);
    memcpy(g_acLastPushTerm, pvJson, uCp);
    g_acLastPushTerm[uCp] = '\0';
    g_u32PushTermCnt++;
  }
  return DM_OK;
}

static void test__on_local_exec(dm_in const bf_cluster_rturn_exec_st *pstReq, dm_io void *pvUser)
{
  (void)pstReq;
  (void)pvUser;
  g_u32IncomingExecCnt++;
}

static int test__on_rpc_rturn_epoch(dm_in const char *pcOrig, dm_in int64 i64Turn,
                                    dm_in int64 i64Conv, dm_in int64 i64Bot, dm_in int64 i64Epoch,
                                    dm_in const char *pcBotUid, dm_in const char *pcConvUid,
                                    dm_in const char *pcPrompt, dm_in const char *pcAttach,
                                    dm_io void *pvUser)
{
  (void)pvUser;
  g_i64LastIncomingEpoch = i64Epoch;
  return bf_cluster_rturn_on_incoming_epoch(pcOrig, i64Turn, i64Conv, i64Bot, i64Epoch, pcBotUid,
                                            pcConvUid, pcPrompt, pcAttach, test__on_local_exec,
                                            NULL);
}

static int call_rpc(uint32 u32Role, uint32 u32LinkID, const char *pcReq, char *pcRespOut,
                    size_t uCap)
{
  bf_api_rpc_resp_st stResp;
  int iRc = DM_OK;
  memset(&stResp, 0, sizeof(stResp));
  iRc = bf_api_local_rpc_dispatch(u32Role, 0u, u32LinkID, pcReq, strlen(pcReq), &stResp);
  if ((NULL != pcRespOut) && (uCap > 0u))
    bf_str_copy(pcRespOut, uCap, (NULL != stResp.pcJson) ? stResp.pcJson : "");
  bf_api_local_rpc_resp_free(&stResp);
  return iRc;
}

static int assert_pure_zh_no_raw_english(const char *pcMsg)
{
  CHECK(NULL != pcMsg);
  CHECK('\0' != pcMsg[0]);
  CHECK(NULL == strstr(pcMsg, "[Remote Device Error]"));
  CHECK(NULL == strstr(pcMsg, "-100002"));
  CHECK(NULL == strstr(pcMsg, "dev_"));
  CHECK(NULL == strstr(pcMsg, "[VENDOR_COOLDOWN]"));
  CHECK(NULL == strstr(pcMsg, "[REMOTE_TURN_SILENCE_TIMEOUT]"));
  return 0;
}

/* ========================================================================== */
/* TC-1: Broken UTF-8 prompt/attach/steer sanitization -> NO false -100002    */
/* ========================================================================== */
static int tc_bf845_utf8_sanitize_and_dispatch(void)
{
  bf_chat_dispatch_out_st stDisp;
  char acBadPrompt[128];
  char acBadAttach[128];
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;

  /* Valid Chinese + truncated 3-byte UTF-8 (E4 B8) + lone 80 + surrogate ED A0 80 */
  (void)snprintf(acBadPrompt, sizeof(acBadPrompt),
                 "视频项目路径\xE4\xB8"
                 "_\x80_\xED\xA0\x80_完成");
  (void)snprintf(acBadAttach, sizeof(acBadAttach),
                 "[{\"name\":\"附件\xE4\xB8\",\"path\":\"D:/视频\xED\xA0\x80.mp4\"}]");

  g_u32Rpc6409Calls = 0u;
  g_acLast6409Json[0] = '\0';
  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.i64TurnID = 7001;
  stDisp.i64ConvID = 201;
  stDisp.i64BotID = 21;
  stDisp.i64BindEpoch = 1;
  bf_str_copy(stDisp.acTurnUID, sizeof(stDisp.acTurnUID), "tu_7001");
  bf_str_copy(stDisp.acExecDeviceID, sizeof(stDisp.acExecDeviceID), "dev_mac_exec");
  stDisp.pcMergedPrompt = acBadPrompt;
  stDisp.pcDedupAttachJson = acBadAttach;

  CHECK_EQ(DM_TRUE, bf_cluster_rturn_dispatch(&stDisp, NULL));
  pump_ms(60u);
  CHECK_EQ(1u, g_u32Rpc6409Calls);
  pstDoc = dm_json_read(g_acLast6409Json, strlen(g_acLast6409Json), 16384u, &iErr);
  CHECK(NULL != pstDoc);
  CHECK_EQ(1, dm_json_int(dm_json_doc_root(pstDoc), "/bind_epoch", 0));
  dm_json_doc_free(pstDoc);

  /* Also verify bf_cluster_rturn_steer sanitizes broken UTF-8 cleanly */
  g_u32Rpc6432Calls = 0u;
  CHECK_EQ(DM_OK, bf_cluster_rturn_steer("tu_7001", 7001, 21, "bot_uid_21", acBadPrompt,
                                         acBadAttach, NULL));
  CHECK_EQ(1u, g_u32Rpc6432Calls);
  pstDoc = dm_json_read(g_acLast6432Json, strlen(g_acLast6432Json), 16384u, &iErr);
  CHECK(NULL != pstDoc);
  dm_json_doc_free(pstDoc);

  bf_cluster_rturn_on_reconciled(7001);
  return 0;
}

/* ========================================================================== */
/* TC-2: BF-662 Pure-Chinese mapping across all 10 conditions                 */
/* ========================================================================== */
static int tc_bf845_pure_chinese_mapping(void)
{
  char acBuf[256];

  bf_cluster_rturn_format_user_err_zh(DM_ALLOC, "REMOTE_DISPATCH_FAILED", 0u, acBuf, sizeof(acBuf));
  CHECK_EQ(0, assert_pure_zh_no_raw_english(acBuf));
  CHECK(NULL != strstr(acBuf, "消息编码异常或系统内存不足"));

  bf_cluster_rturn_format_user_err_zh(DM_OVERFLOW, "REMOTE_DISPATCH_FAILED", 0u, acBuf,
                                      sizeof(acBuf));
  CHECK_EQ(0, assert_pure_zh_no_raw_english(acBuf));
  CHECK(NULL != strstr(acBuf, "内容过长"));

  bf_cluster_rturn_format_user_err_zh(DM_NOT_FOUND, "PEER_OFFLINE", 0u, acBuf, sizeof(acBuf));
  CHECK_EQ(0, assert_pure_zh_no_raw_english(acBuf));
  CHECK(NULL != strstr(acBuf, "离线或未连通"));

  bf_cluster_rturn_format_user_err_zh(DM_TIMEOUT, "REMOTE_DISPATCH_FAILED", 0u, acBuf,
                                      sizeof(acBuf));
  CHECK_EQ(0, assert_pure_zh_no_raw_english(acBuf));
  CHECK(NULL != strstr(acBuf, "超时"));

  bf_cluster_rturn_format_user_err_zh(DM_BUSY, "REMOTE_DISPATCH_FAILED", 0u, acBuf, sizeof(acBuf));
  CHECK_EQ(0, assert_pure_zh_no_raw_english(acBuf));
  CHECK(NULL != strstr(acBuf, "繁忙"));

  bf_cluster_rturn_format_user_err_zh(DM_PERM, "REMOTE_DISPATCH_FAILED", 0u, acBuf, sizeof(acBuf));
  CHECK_EQ(0, assert_pure_zh_no_raw_english(acBuf));
  CHECK(NULL != strstr(acBuf, "远程执行权限"));

  bf_cluster_rturn_format_user_err_zh(DM_IO, "REMOTE_UID_MISSING", 0u, acBuf, sizeof(acBuf));
  CHECK_EQ(0, assert_pure_zh_no_raw_english(acBuf));
  CHECK(NULL != strstr(acBuf, "尚未同步完成"));

  bf_cluster_rturn_format_user_err_zh(DM_NOT_FOUND, "REMOTE_SYNC_MISSING", 0u, acBuf,
                                      sizeof(acBuf));
  CHECK_EQ(0, assert_pure_zh_no_raw_english(acBuf));
  CHECK(NULL != strstr(acBuf, "尚未同步完成"));

  bf_cluster_rturn_format_user_err_zh(DM_TIMEOUT, "REMOTE_TURN_SILENCE_TIMEOUT", 0u, acBuf,
                                      sizeof(acBuf));
  CHECK_EQ(0, assert_pure_zh_no_raw_english(acBuf));
  CHECK(NULL != strstr(acBuf, "长时间未返回输出"));

  bf_cluster_rturn_format_user_err_zh(DM_BUSY, "VENDOR_COOLDOWN", 45u, acBuf, sizeof(acBuf));
  CHECK_EQ(0, assert_pure_zh_no_raw_english(acBuf));
  CHECK(NULL != strstr(acBuf, "45 秒"));

  bf_cluster_rturn_format_user_err_zh(DM_FAILD, "UNKNOWN_VENDOR_503", 0u, acBuf, sizeof(acBuf));
  CHECK_EQ(0, assert_pure_zh_no_raw_english(acBuf));
  CHECK(NULL != strstr(acBuf, "派发任务失败"));
  return 0;
}

/* ========================================================================== */
/* TC-3: F1 Real 6409 -> 6410 Original bind_epoch Matrix (F1-1..F1-4 + M:280) */
/* ========================================================================== */
static int tc_f1_6409_to_6410_bind_epoch_matrix(void)
{
  char acResp[512];
  char acStatus[64];
  bf_cluster_rturn_finish_in_st stRf;
  uint32 u32I = 0u;

  /* F1-1: 6409(E=1) arrives -> bot switches to E+1=2 -> 6410 MUST emit E=1 & Origin rejects -209004
   */
  g_i64CurrentBotEpoch = 1;
  g_u32IncomingExecCnt = 0u;
  g_i64LastIncomingEpoch = -1;
  CHECK_EQ(DM_OK,
           call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_DISPATCH,
                    "{\"origin_device_id\":\"dev_origin_f1\",\"turn_id\":7101,\"conv_id\":201,"
                    "\"bot_id\":21,\"bind_epoch\":1,\"bot_uid\":\"bot_uid_21\","
                    "\"conv_uid\":\"conv_uid_201\",\"exec_device_id\":\"dev_pri_845\","
                    "\"prompt\":\"f1-1\"}",
                    acResp, sizeof(acResp)));
  CHECK(NULL != strstr(acResp, "\"accepted\":true"));
  CHECK_EQ(1, g_i64LastIncomingEpoch);
  pump_ms(60u);
  CHECK_EQ(1u, g_u32IncomingExecCnt);

  /* Advance current bot bind_epoch to E+1=2 BEFORE finish */
  g_i64CurrentBotEpoch = 2;
  g_u32Rpc6410Calls = 0u;
  g_acLast6410Json[0] = '\0';
  memset(&stRf, 0, sizeof(stRf));
  stRf.pcOriginDeviceID = "dev_origin_f1";
  stRf.i64OriginTurnID = 7101;
  stRf.i64OriginConvID = 201;
  stRf.i64OriginBotID = 21;
  stRf.pcStatus = "done";
  stRf.pcReplyText = "delayed old reply";
  stRf.pcThinkingText = "";
  stRf.pcUsageJson = "{}";
  bf_cluster_rturn_finish(&stRf, NULL);
  CHECK_EQ(1u, g_u32Rpc6410Calls);
  CHECK(NULL != strstr(g_acLast6410Json, "\"bind_epoch\":1"));
  CHECK(NULL == strstr(g_acLast6410Json, "\"bind_epoch\":2"));

  /* Feed exact 6410 into Origin -> MUST reject with BF_CLUSTER_E_STALE_EPOCH (-209004)! */
  CHECK_EQ(BF_CLUSTER_E_STALE_EPOCH, call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_RECONCILE,
                                              g_acLast6410Json, acResp, sizeof(acResp)));
  CHECK_EQ(BF_CLUSTER_E_STALE_EPOCH, -209004);
  pump_ms(40u);
  CHECK_EQ(DM_OK, query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 7101, acStatus,
                                 sizeof(acStatus)));
  CHECK_EQ(0, strcmp(acStatus, "streaming"));

  /* F1-2: Normal 6409(E=2) -> 6410 emits E=2 -> Origin accepts DM_OK */
  CHECK_EQ(DM_OK,
           call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_DISPATCH,
                    "{\"origin_device_id\":\"dev_origin_f1\",\"turn_id\":7102,\"conv_id\":201,"
                    "\"bot_id\":21,\"bind_epoch\":2,\"bot_uid\":\"bot_uid_21\","
                    "\"conv_uid\":\"conv_uid_201\",\"exec_device_id\":\"dev_pri_845\","
                    "\"prompt\":\"f1-2\"}",
                    acResp, sizeof(acResp)));
  pump_ms(60u);
  g_u32Rpc6410Calls = 0u;
  g_acLast6410Json[0] = '\0';
  stRf.i64OriginTurnID = 7102;
  stRf.pcReplyText = "current epoch ok";
  bf_cluster_rturn_finish(&stRf, NULL);
  CHECK_EQ(1u, g_u32Rpc6410Calls);
  CHECK(NULL != strstr(g_acLast6410Json, "\"bind_epoch\":2"));
  CHECK_EQ(DM_OK, call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_RECONCILE, g_acLast6410Json, acResp,
                           sizeof(acResp)));
  CHECK(NULL != strstr(acResp, "\"reconciled\":true"));

  /* F1-2b: 500ms DB retry REMOTE_SYNC_MISSING preserves E=2 and pure Chinese */
  g_u32Rpc6410Calls = 0u;
  g_acLast6410Json[0] = '\0';
  CHECK_EQ(DM_OK,
           call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_DISPATCH,
                    "{\"origin_device_id\":\"dev_origin_f1\",\"turn_id\":7105,\"conv_id\":201,"
                    "\"bot_id\":21,\"bind_epoch\":2,\"bot_uid\":\"bot_uid_21\","
                    "\"conv_uid\":\"conv_never_synced\",\"exec_device_id\":\"dev_pri_845\","
                    "\"prompt\":\"f1-2b\"}",
                    acResp, sizeof(acResp)));
  pump_ms(620u);
  CHECK_EQ(1u, g_u32Rpc6410Calls);
  CHECK(NULL != strstr(g_acLast6410Json, "\"bind_epoch\":2"));
  CHECK(NULL != strstr(g_acLast6410Json, "\"error_code\":\"REMOTE_SYNC_MISSING\""));
  CHECK(NULL == strstr(g_acLast6410Json, "[Remote Device Error]"));

  /* F1-3 + Matrix:280: Duplicate 6409 w/ spoofed epoch=99 keeps E=1; 2nd finish DROPPED! */
  CHECK_EQ(DM_OK,
           call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_DISPATCH,
                    "{\"origin_device_id\":\"dev_origin_f1\",\"turn_id\":7103,\"conv_id\":201,"
                    "\"bot_id\":21,\"bind_epoch\":1,\"bot_uid\":\"bot_uid_21\","
                    "\"conv_uid\":\"conv_uid_201\",\"exec_device_id\":\"dev_pri_845\","
                    "\"prompt\":\"f1-3\"}",
                    acResp, sizeof(acResp)));
  CHECK_EQ(DM_OK,
           call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_DISPATCH,
                    "{\"origin_device_id\":\"dev_origin_f1\",\"turn_id\":7103,\"conv_id\":201,"
                    "\"bot_id\":21,\"bind_epoch\":99,\"bot_uid\":\"bot_uid_21\","
                    "\"conv_uid\":\"conv_uid_201\",\"exec_device_id\":\"dev_pri_845\","
                    "\"prompt\":\"f1-3-dup\"}",
                    acResp, sizeof(acResp)));
  CHECK(NULL != strstr(acResp, "\"dedup\":true"));
  pump_ms(60u);
  g_u32Rpc6410Calls = 0u;
  g_acLast6410Json[0] = '\0';
  stRf.i64OriginTurnID = 7103;
  stRf.i64BindEpoch = 0;
  bf_cluster_rturn_finish(&stRf, NULL);
  CHECK_EQ(1u, g_u32Rpc6410Calls);
  CHECK(NULL != strstr(g_acLast6410Json, "\"bind_epoch\":1"));
  /* Second duplicate finish (missing slot & i64BindEpoch==0) -> MUST DROP (Matrix:280)! */
  bf_cluster_rturn_finish(&stRf, NULL);
  CHECK_EQ(1u, g_u32Rpc6410Calls);

  /* F1-4: Valid legacy 6409 omitting bind_epoch (slot found w/ E==0) -> omits bind_epoch in 6410 */
  CHECK_EQ(DM_OK,
           call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_DISPATCH,
                    "{\"origin_device_id\":\"dev_origin_f1\",\"turn_id\":7104,\"conv_id\":201,"
                    "\"bot_id\":21,\"bot_uid\":\"bot_uid_21\",\"conv_uid\":\"conv_uid_201\","
                    "\"exec_device_id\":\"dev_pri_845\",\"prompt\":\"f1-4-legacy\"}",
                    acResp, sizeof(acResp)));
  pump_ms(60u);
  g_u32Rpc6410Calls = 0u;
  g_acLast6410Json[0] = '\0';
  stRf.i64OriginTurnID = 7104;
  stRf.i64BindEpoch = 0;
  bf_cluster_rturn_finish(&stRf, NULL);
  CHECK_EQ(1u, g_u32Rpc6410Calls);
  CHECK(NULL == strstr(g_acLast6410Json, "bind_epoch"));
  CHECK_EQ(DM_OK, call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_RECONCILE, g_acLast6410Json, acResp,
                           sizeof(acResp)));
  CHECK(NULL != strstr(acResp, "\"reconciled\":true"));

  /* C3 (Matrix:280): 33rd concurrent E>0 inbound via REAL 6409 MUST return DM_BUSY,
   * NOT accepted=true, with 0 execution; after slot release, retry succeeds and executes! */
  g_u32IncomingExecCnt = 0u;
  for (u32I = 0u; u32I < 32u; u32I++)
  {
    char acReq[384];
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"origin_device_id\":\"dev_full\",\"turn_id\":%lld,\"conv_id\":201,"
                   "\"bot_id\":21,\"bind_epoch\":5,\"bot_uid\":\"bot_uid_21\","
                   "\"conv_uid\":\"conv_uid_201\",\"exec_device_id\":\"dev_pri_845\","
                   "\"prompt\":\"fill-%u\"}",
                   (long long)(9000 + (int64)u32I), (unsigned)u32I);
    CHECK_EQ(DM_OK,
             call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_DISPATCH, acReq, acResp, sizeof(acResp)));
    CHECK(NULL != strstr(acResp, "\"accepted\":true"));
  }
  pump_ms(80u);
  CHECK_EQ(32u, g_u32IncomingExecCnt);

  /* 33rd simultaneous turn via real 6409 -> explicit DM_BUSY error, NOT accepted=true, 0 exec! */
  CHECK_EQ(DM_BUSY, call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_DISPATCH,
                             "{\"origin_device_id\":\"dev_full\",\"turn_id\":9099,\"conv_id\":201,"
                             "\"bot_id\":21,\"bind_epoch\":5,\"bot_uid\":\"bot_uid_21\","
                             "\"conv_uid\":\"conv_uid_201\",\"exec_device_id\":\"dev_pri_845\","
                             "\"prompt\":\"overflow-33\"}",
                             acResp, sizeof(acResp)));
  CHECK(NULL == strstr(acResp, "\"accepted\":true"));
  CHECK_EQ(DM_FALSE, bf_cluster_rturn_is_in_flight("dev_full", 9099));
  pump_ms(60u);
  CHECK_EQ(32u, g_u32IncomingExecCnt);

  /* Release 1 slot -> retry 33rd turn 9099 via real 6409 -> accepted=true and executes! */
  bf_cluster_rturn_in_release("dev_full", 9000);
  CHECK_EQ(DM_OK, call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_DISPATCH,
                           "{\"origin_device_id\":\"dev_full\",\"turn_id\":9099,\"conv_id\":201,"
                           "\"bot_id\":21,\"bind_epoch\":5,\"bot_uid\":\"bot_uid_21\","
                           "\"conv_uid\":\"conv_uid_201\",\"exec_device_id\":\"dev_pri_845\","
                           "\"prompt\":\"retry-33\"}",
                           acResp, sizeof(acResp)));
  CHECK(NULL != strstr(acResp, "\"accepted\":true"));
  CHECK_EQ(DM_TRUE, bf_cluster_rturn_is_in_flight("dev_full", 9099));
  pump_ms(60u);
  CHECK_EQ(33u, g_u32IncomingExecCnt);

  bf_cluster_rturn_in_release("dev_full", 9099);
  for (u32I = 1u; u32I < 32u; u32I++)
  {
    bf_cluster_rturn_in_release("dev_full", 9000 + (int64)u32I);
  }
  pump_ms(40u);
  return 0;
}

/* ========================================================================== */
/* TC-4: F2 Unified Once-Per-Turn Fault Guard + Late 6410 + All-Code Blocking */
/* ========================================================================== */
static int tc_f2_unified_fault_once_and_late_6410(void)
{
  bf_chat_dispatch_out_st stDisp;
  bf_push_presence_st stPres;
  char acResp[512];
  char acStatus[64];
  char acBody[512];
  int64 i64T = 0;

  /* F2-1: REMOTE_UID_MISSING -> BF_BOT_ST_ERROR + DOING->BLOCKED once + pure Chinese */
  CHECK_EQ(DM_OK,
           exec_sql_sync(
               "INSERT OR REPLACE INTO "
               "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
               "VALUES(7201,'tu_7201',1,99999,21,'streaming',1000,0);"
               "INSERT OR REPLACE INTO "
               "task_item(id,task_uid,proj_id,assignee_bot_id,title,status,created_ms,updated_ms) "
               "VALUES(901,'tk_f2_1',1,21,'Task F2-1','DOING',1000,1000);"));
  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.i64TurnID = 7201;
  stDisp.i64ConvID = 99999; /* missing conv_uid -> REMOTE_UID_MISSING */
  stDisp.i64BotID = 21;
  stDisp.i64BindEpoch = 2;
  bf_str_copy(stDisp.acExecDeviceID, sizeof(stDisp.acExecDeviceID), "dev_mac_exec");
  stDisp.pcMergedPrompt = "uid missing";
  CHECK_EQ(DM_TRUE, bf_cluster_rturn_dispatch(&stDisp, NULL));
  pump_ms(100u);
  CHECK_EQ(DM_TRUE, bf_cluster_rturn_is_faulted(7201));
  CHECK_EQ(DM_FALSE, bf_cluster_rturn_claim_fault_once(7201));
  CHECK_EQ(DM_OK, push_presence_get(21, &stPres));
  CHECK_EQ(BF_BOT_ST_ERROR, stPres.eState);
  CHECK_EQ(DM_OK, query_str_sync("SELECT status FROM task_item WHERE id=?1;", 901, acStatus,
                                 sizeof(acStatus)));
  CHECK_EQ(0, strcmp(acStatus, "BLOCKED"));
  CHECK_EQ(0, assert_pure_zh_no_raw_english(g_acLastPushTerm));

  /* F2-2: Post-ACK PEER_OFFLINE (backfilled proj_id) + late 6410 done/error + stale precedence */
  g_i64CurrentBotEpoch = 2;
  CHECK_EQ(DM_OK,
           exec_sql_sync(
               "INSERT OR REPLACE INTO "
               "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
               "VALUES(7202,'tu_7202',1,201,21,'streaming',1000,0);"
               "INSERT OR REPLACE INTO "
               "task_item(id,task_uid,proj_id,assignee_bot_id,title,status,created_ms,updated_ms) "
               "VALUES(902,'tk_f2_2',1,21,'Task F2-2','DOING',1000,1000);"));
  memset(&stDisp, 0, sizeof(stDisp));
  stDisp.i64TurnID = 7202;
  stDisp.i64ConvID = 201;
  stDisp.i64BotID = 21;
  stDisp.i64BindEpoch = 2;
  bf_str_copy(stDisp.acExecDeviceID, sizeof(stDisp.acExecDeviceID), "dev_mac_exec");
  stDisp.pcMergedPrompt = "post ack peer lost";
  CHECK_EQ(DM_TRUE, bf_cluster_rturn_dispatch(&stDisp, NULL));
  pump_ms(60u);
  CHECK_EQ(DM_TRUE, bf_cluster_rturn_has_active());

  bf_cluster_rturn_on_peer_lost("dev_mac_exec");
  pump_ms(100u);
  CHECK_EQ(DM_TRUE, bf_cluster_rturn_is_faulted(7202));
  CHECK_EQ(DM_OK, push_presence_get(21, &stPres));
  CHECK_EQ(BF_BOT_ST_ERROR, stPres.eState);
  CHECK_EQ(DM_OK, query_str_sync("SELECT status FROM task_item WHERE id=?1;", 902, acStatus,
                                 sizeof(acStatus)));
  CHECK_EQ(0, strcmp(acStatus, "BLOCKED"));
  CHECK_EQ(DM_OK, query_str_sync("SELECT body_text FROM chat_msg WHERE turn_id=?1 ORDER BY id DESC "
                                 "LIMIT 1;",
                                 7202, acBody, sizeof(acBody)));
  CHECK_EQ(0, assert_pure_zh_no_raw_english(acBody));

  /* Late 6410 done (valid epoch=2) -> already_faulted=true, turn stays error */
  CHECK_EQ(DM_OK, call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_RECONCILE,
                           "{\"turn_id\":7202,\"conv_id\":201,\"bot_id\":21,\"bind_epoch\":2,"
                           "\"status\":\"done\",\"reply_text\":\"late done\"}",
                           acResp, sizeof(acResp)));
  CHECK(NULL != strstr(acResp, "\"already_faulted\":true"));
  CHECK(NULL != strstr(acResp, "\"reconciled\":false"));
  pump_ms(40u);
  CHECK_EQ(DM_OK, query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 7202, acStatus,
                                 sizeof(acStatus)));
  CHECK_EQ(0, strcmp(acStatus, "error"));

  /* Late 6410 error (valid epoch=2) -> already_faulted=true */
  CHECK_EQ(DM_OK, call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_RECONCILE,
                           "{\"turn_id\":7202,\"conv_id\":201,\"bot_id\":21,\"bind_epoch\":2,"
                           "\"status\":\"error\",\"error_code\":\"REMOTE_SYNC_MISSING\","
                           "\"reply_text\":\"late err\"}",
                           acResp, sizeof(acResp)));
  CHECK(NULL != strstr(acResp, "\"already_faulted\":true"));

  /* Stale bind_epoch=1 on faulted turn 7202 MUST still return -209004 BEFORE already_faulted! */
  CHECK_EQ(BF_CLUSTER_E_STALE_EPOCH,
           call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_RECONCILE,
                    "{\"turn_id\":7202,\"conv_id\":201,\"bot_id\":21,\"bind_epoch\":1,"
                    "\"status\":\"done\",\"reply_text\":\"stale+faulted\"}",
                    acResp, sizeof(acResp)));

  /* Live 6410 error with REMOTE_SYNC_MISSING & arbitrary vendor error -> blocks DOING + pure Zh */
  CHECK_EQ(DM_OK,
           exec_sql_sync(
               "INSERT OR REPLACE INTO "
               "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
               "VALUES(7203,'tu_7203',1,201,21,'streaming',1000,0);"
               "INSERT OR REPLACE INTO "
               "task_item(id,task_uid,proj_id,assignee_bot_id,title,status,created_ms,updated_ms) "
               "VALUES(903,'tk_f2_3',1,21,'Task F2-3','DOING',1000,1000);"));
  CHECK_EQ(DM_OK, call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_RECONCILE,
                           "{\"turn_id\":7203,\"conv_id\":201,\"bot_id\":21,\"bind_epoch\":2,"
                           "\"status\":\"error\",\"error_code\":\"CUSTOM_VENDOR_503\","
                           "\"reply_text\":\"[Remote Device Error] raw english 503\"}",
                           acResp, sizeof(acResp)));
  pump_ms(80u);
  CHECK_EQ(DM_TRUE, bf_cluster_rturn_is_faulted(7203));
  CHECK_EQ(DM_OK, query_str_sync("SELECT status FROM task_item WHERE id=?1;", 903, acStatus,
                                 sizeof(acStatus)));
  CHECK_EQ(0, strcmp(acStatus, "BLOCKED"));
  CHECK_EQ(DM_OK, query_str_sync("SELECT body_text FROM chat_msg WHERE turn_id=?1 ORDER BY id DESC "
                                 "LIMIT 1;",
                                 7203, acBody, sizeof(acBody)));
  CHECK_EQ(0, assert_pure_zh_no_raw_english(acBody));

  /* 32-slot fault ring wraparound + C2 real post-eviction 6410 replay guard */
  for (i64T = 8001; i64T <= 8040; i64T++)
  {
    CHECK_EQ(DM_TRUE, bf_cluster_rturn_claim_fault_once(i64T));
    CHECK_EQ(DM_FALSE, bf_cluster_rturn_claim_fault_once(i64T));
  }
  CHECK_EQ(DM_TRUE, bf_cluster_rturn_is_faulted(8040));
  CHECK_EQ(DM_FALSE, bf_cluster_rturn_is_faulted(8001));
  /* Verify turn 7202 is genuinely evicted from the 32-entry volatile fault ring */
  CHECK_EQ(DM_FALSE, bf_cluster_rturn_is_faulted(7202));

  /* C2 (Matrix:152/162/176): newer DOING task on same bot_id=21 + IDLE presence + active cooldown.
   * Replaying same-epoch (E=2) 6410 done AND error for evicted turn 7202 MUST produce ZERO side
   * effects (no ring re-claim, no cooldown clear/mark, no presence overwrite, newer DOING intact,
   * original error terminal intact, already_faulted=true)! */
  {
    bf_push_presence_set_st stIdleSet;
    memset(&stIdleSet, 0, sizeof(stIdleSet));
    stIdleSet.i64BotID = 21;
    stIdleSet.eState = BF_BOT_ST_IDLE;
    stIdleSet.pcExecDeviceID = "dev_mac_exec";
    (void)push_presence_set(&stIdleSet);
  }
  bf_cluster_cooldown_mark("dev_mac_exec", "agy", "QUOTA_EXHAUSTED", "active", 300000u, 0,
                           "default_ttl");
  CHECK_EQ(DM_OK,
           exec_sql_sync(
               "INSERT OR REPLACE INTO "
               "task_item(id,task_uid,proj_id,assignee_bot_id,title,status,created_ms,updated_ms) "
               "VALUES(904,'tk_c2_newer',1,21,'Newer DOING Task C2','DOING',2000,2000);"));

  /* 1) Post-eviction same-epoch 6410 done replay -> already_faulted=true, cooldown NOT cleared */
  CHECK_EQ(DM_OK, call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_RECONCILE,
                           "{\"turn_id\":7202,\"conv_id\":201,\"bot_id\":21,\"bind_epoch\":2,"
                           "\"exec_device_id\":\"dev_mac_exec\",\"vendor\":\"agy\","
                           "\"status\":\"done\",\"reply_text\":\"post-wrap late done\"}",
                           acResp, sizeof(acResp)));
  CHECK(NULL != strstr(acResp, "\"already_faulted\":true"));
  CHECK(NULL != strstr(acResp, "\"reconciled\":false"));
  CHECK_EQ(DM_TRUE, bf_cluster_cooldown_check("dev_mac_exec", "agy", NULL));
  CHECK_EQ(DM_FALSE, bf_cluster_rturn_is_faulted(7202));
  CHECK_EQ(DM_OK, query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 7202, acStatus,
                                 sizeof(acStatus)));
  CHECK_EQ(0, strcmp(acStatus, "error"));

  /* 2) Post-eviction same-epoch 6410 error replay -> already_faulted=true, presence stays IDLE,
   *    newer DOING task 904 stays DOING (NEVER faulted to BLOCKED!), ring NOT re-claimed! */
  CHECK_EQ(1u, bf_cluster_cooldown_clear("dev_mac_exec", "agy"));
  CHECK_EQ(DM_OK, call_rpc(DM_ROLE_PEER, BF_RPC_DEV_TURN_RECONCILE,
                           "{\"turn_id\":7202,\"conv_id\":201,\"bot_id\":21,\"bind_epoch\":2,"
                           "\"exec_device_id\":\"dev_mac_exec\",\"vendor\":\"agy\","
                           "\"status\":\"error\",\"error_code\":\"QUOTA_EXHAUSTED\","
                           "\"cooldown_sec\":600,\"reply_text\":\"post-wrap late error\"}",
                           acResp, sizeof(acResp)));
  CHECK(NULL != strstr(acResp, "\"already_faulted\":true"));
  CHECK(NULL != strstr(acResp, "\"reconciled\":false"));
  pump_ms(60u);
  CHECK_EQ(DM_FALSE, bf_cluster_rturn_is_faulted(7202));
  CHECK_EQ(DM_FALSE, bf_cluster_cooldown_check("dev_mac_exec", "agy", NULL));
  CHECK_EQ(DM_OK, push_presence_get(21, &stPres));
  CHECK_EQ(BF_BOT_ST_IDLE, stPres.eState);
  CHECK_EQ(DM_OK, query_str_sync("SELECT status FROM task_item WHERE id=?1;", 904, acStatus,
                                 sizeof(acStatus)));
  CHECK_EQ(0, strcmp(acStatus, "DOING"));
  CHECK_EQ(DM_OK, query_str_sync("SELECT status FROM chat_turn WHERE id=?1;", 7202, acStatus,
                                 sizeof(acStatus)));
  CHECK_EQ(0, strcmp(acStatus, "error"));
  return 0;
}

int main(void)
{
  char acTmp[256];
  char acDir[320];
  char acDbPath[384];
  size_t uTmpLen = sizeof(acTmp);
  bf_svc_push_hooks_st stPushHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_task_hooks_st stTaskHooks;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  int iRc = 0;

  memset(acTmp, 0, sizeof(acTmp));
  if (0 != dm_os_tmpdir(acTmp, &uTmpLen))
    bf_str_copy(acTmp, sizeof(acTmp), ".");
  (void)snprintf(acDir, sizeof(acDir), "%s/bf845_rca_%llu", acTmp, (unsigned long long)dm_hrtime());
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/bf845.db", acDir);
  CHECK_EQ(DM_OK, dm_fs_mkdir_p(acDir, 0700));
  (void)dm_os_setenv("HOME", acDir);
  (void)dm_os_setenv("USERPROFILE", acDir);
  (void)dm_os_setenv("BOTFLOW_DATA_DIR", acDir);

  dm_set_init_phase(DM_TRUE);
  CHECK_EQ(DM_OK, dm_db_open(acDbPath));
  CHECK_EQ(DM_OK, bf_svc_sched_init(DM_TRUE, 1u));
  CHECK_EQ(DM_OK, bf_svc_push_init(NULL));
  {
    bf_svc_sync_opt_st stSyncOpt;
    memset(&stSyncOpt, 0, sizeof(stSyncOpt));
    stSyncOpt.pcLocalDeviceID = "dev_pri_845";
    CHECK_EQ(DM_OK, bf_svc_sync_init(&stSyncOpt));
    bf_svc_sync_set_epoch(1u, DM_TRUE);
  }
  CHECK_EQ(DM_OK, bf_svc_sec_init(NULL));

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_pri_845";
  stWsHooks.pcLocalOs = "macos";
  CHECK_EQ(DM_OK, bf_biz_workspace_init(&stWsHooks));

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_pri_845";
  CHECK_EQ(DM_OK, bf_biz_chat_init(&stChatHooks));

  memset(&stTaskHooks, 0, sizeof(stTaskHooks));
  CHECK_EQ(DM_OK, bf_biz_task_init(&stTaskHooks));

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_pri_845";
  stClOpt.pcLocalName = "Primary845";
  stClOpt.pcLocalOs = "macos";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  stClOpt.pfBotGetInfo = test__bot_get_info;
  CHECK_EQ(DM_OK, bf_biz_cluster_init(&stClOpt));

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_pri_845";
  stRpcOpt.pfOnRemoteTurnDispatchEpoch = test__on_rpc_rturn_epoch;
  CHECK_EQ(DM_OK, bf_api_local_rpc_init(&stRpcOpt));

  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = test__push_send;
  CHECK_EQ(DM_OK, bf_svc_push_register_hooks(&stPushHooks));
  CHECK_EQ(DM_OK, bf_svc_push_sub_add(1001u, 0u));
  dm_set_init_phase(DM_FALSE);

  CHECK_EQ(DM_OK, bf_svc_sync_transport_start(0u, NULL));
  CHECK_EQ(DM_OK, sync_peer_register("dev_mac_exec", NULL, DM_TRUE, test__sync_peer_tx, NULL));
  sync_peer_set_authed("dev_mac_exec", DM_TRUE);
  CHECK_EQ(DM_OK, sync_peer_register("dev_origin_f1", NULL, DM_TRUE, test__sync_peer_tx, NULL));
  sync_peer_set_authed("dev_origin_f1", DM_TRUE);

  CHECK_EQ(
      DM_OK,
      exec_sql_sync(
          "INSERT OR REPLACE INTO chat_proj(id,proj_uid,name,manager_bot_id,created_ms,updated_ms) "
          "VALUES(1,'pj_845','Proj845',20,1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_bot(id,bot_uid,proj_id,name,role_name,exec_device_id,created_ms,updated_ms) "
          "VALUES(20,'bot_uid_20',1,'Mgr','manager','dev_pri_845',1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_bot(id,bot_uid,proj_id,name,role_name,exec_device_id,created_ms,updated_ms) "
          "VALUES(21,'bot_uid_21',1,'VidDir','worker','dev_mac_exec',1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_bot_device_binding(bot_id,device_id,vendor,model,effort,perm_mode,enabled,updated_"
          "ms) VALUES(21,'dev_mac_exec','agy','m','high','default',1,1000);"
          "INSERT OR REPLACE INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
          "VALUES(201,'conv_uid_201',1,'dm_human','VidDir DM',1000,1000);"
          "INSERT OR REPLACE INTO "
          "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
          "VALUES(7001,'tu_7001',1,201,21,'streaming',1000,0);"
          "INSERT OR REPLACE INTO "
          "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
          "VALUES(7101,'tu_7101',1,201,21,'streaming',1000,0);"
          "INSERT OR REPLACE INTO "
          "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
          "VALUES(7102,'tu_7102',1,201,21,'streaming',1000,0);"
          "INSERT OR REPLACE INTO "
          "chat_turn(id,turn_uid,proj_id,conv_id,bot_id,status,started_ms,finished_ms) "
          "VALUES(7104,'tu_7104',1,201,21,'streaming',1000,0);"));

  if (0 == iRc)
    iRc = tc_bf845_utf8_sanitize_and_dispatch();
  if (0 == iRc)
    iRc = tc_bf845_pure_chinese_mapping();
  if (0 == iRc)
    iRc = tc_f1_6409_to_6410_bind_epoch_matrix();
  if (0 == iRc)
    iRc = tc_f2_unified_fault_once_and_late_6410();

  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  /* Verify fini clears 32-slot fault ring */
  CHECK_EQ(DM_FALSE, bf_cluster_rturn_is_faulted(8040));
  sync_peer_remove("dev_mac_exec");
  sync_peer_remove("dev_origin_f1");
  bf_svc_sync_transport_stop();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  pump_ms(20u);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  if (0u != dm_mem_leaked_bytes())
  {
    (void)fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", dm_mem_leaked_bytes());
    iRc = 1;
  }
  if (0 == iRc)
  {
    (void)printf("[PASS] test_bf845_rturn_dispatch_rca (UTF-8 + BF-662 + F1-1..4 + F2-1..2, 0B "
                 "leaked)\n");
  }
  return iRc;
}
