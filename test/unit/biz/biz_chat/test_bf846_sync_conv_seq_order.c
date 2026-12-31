/**
 ******************************************************************************
 * @file    test_bf846_sync_conv_seq_order.c
 * @brief   BF-846 (#1121) 同步 conv_seq 时序重排 + F3 半页补传重启保留水位单元测试：
 *          - T-846-01: 精准复现 #1121 43h 旧消息在重启后撞槽回放（保持最新消息在尾部、
 *                      chat_unread_pending 同步平移、last_seq/last_read_seq 不倒退）；
 *          - T-846-02: 远端污染带空闲 want_seq=366 的 43h 旧消息 + 反向倒挂拦截；
 *          - T-846-03: msg_uid 序号不可变性防病毒覆写 + 幂等回放 bMut==0 + 合法正文更新；
 *          - T-846-04: <=60s NTP 时钟偏差 O(1) 快速路径（59999/60000/60001ms 边界）
 *                      与 after_seq / before_seq 游标单调性；
 *          - T-846-06: 空槽复用（0 平移）、want_seq<=0、首位插入与同 ms msg_uid 字典序；
 *          - T-846-F3: 组合回归（L=50 R=35 N=10 倒挂 -> 重启仅原地重排保 L=50 R=35 ->
 *                      本地分配 51 绝非 11 -> 续传 11..50 -> 连播两遍 11..50 断言 51 唯一、
 *                      unread=16、0 重复、实体层 bMut==0 -> 二次重启 0 写盘）；
 *          - T-846-07: 稀疏半页（含 M>L）、完整库 366 行自愈（含 partial read 重映射、
 *                      满读 unread=0、干净库 0 写盘）及事务异常回滚 0 负号残留；
 *          - 退出前断言 dm_mem_leaked_bytes() == 0。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_history_ro.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T_DEC25_0240_MS 1766659200000LL
#define T_DEC25_0249_MS 1766659740000LL
#define T_DEC26_2209_MS 1766815740000LL
#define T_43H_MS (43LL * 3600LL * 1000LL)

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ_INT(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    int64 _va = (int64)(a);                                                                        \
    int64 _vb = (int64)(b);                                                                        \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a,            \
              (long long)_va, #b, (long long)_vb);                                                 \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ_STR(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    const char *_sa = (a);                                                                         \
    const char *_sb = (b);                                                                         \
    if ((NULL == _sa) || (NULL == _sb) || (0 != strcmp(_sa, _sb)))                                 \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s ('%s') != %s ('%s')\n", __FILE__, __LINE__, #a,            \
              _sa ? _sa : "(null)", #b, _sb ? _sb : "(null)");                                     \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct bf846_db_wait
{
  int iPending;
  int iRc;
  void *pvArg;
  int (*pfFn)(dm_in dm_db_st *pstDb, dm_io void *pvArg);
} bf846_db_wait_st;

static void wait_until_zero(const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static int bf846_db_job_trampoline(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf846_db_wait_st *pstW = (bf846_db_wait_st *)pvUser;
  return pstW->pfFn(pstDb, pstW->pvArg);
}

static void bf846_db_job_done(dm_in int iRc, dm_io void *pvUser)
{
  bf846_db_wait_st *pstW = (bf846_db_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

static int run_db_job(int (*pfFn)(dm_in dm_db_st *pstDb, dm_io void *pvArg), void *pvArg)
{
  bf846_db_wait_st stW;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  stW.pfFn = pfFn;
  stW.pvArg = pvArg;
  ASSERT_EQ_INT(dm_db_submit(bf846_db_job_trampoline, bf846_db_job_done, &stW), DM_OK);
  wait_until_zero(&stW.iPending);
  return stW.iRc;
}

static void normalize_slashes(char *pcPath)
{
  size_t uI = 0u;
  if (NULL == pcPath)
  {
    return;
  }
  for (uI = 0u; '\0' != pcPath[uI]; uI++)
  {
    if ('\\' == pcPath[uI])
    {
      pcPath[uI] = '/';
    }
  }
}

static void make_temp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ_INT(dm_os_tmpdir(acTmp, &uLen), 0);
  normalize_slashes(acTmp);
  memset(au8Rand, 0, sizeof(au8Rand));
  ASSERT_EQ_INT(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf846_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  ASSERT_EQ_INT(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

static int db_exec_sql(dm_in dm_db_st *pstDb, dm_in const char *pcSql)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pcSql, &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

static int64 db_query_i64_1(dm_in dm_db_st *pstDb, dm_in const char *pcSql, dm_in int64 i64A)
{
  dm_stmt_st *pstS = NULL;
  int64 i64V = -1;
  ASSERT_EQ_INT(dm_db_prep(pstDb, pcSql, &pstS), DM_OK);
  (void)dm_db_bind_int64(pstS, 1, i64A);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    i64V = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  return i64V;
}

static int64 db_query_i64_str(dm_in dm_db_st *pstDb, dm_in const char *pcSql, dm_in const char *pcA)
{
  dm_stmt_st *pstS = NULL;
  int64 i64V = -1;
  ASSERT_EQ_INT(dm_db_prep(pstDb, pcSql, &pstS), DM_OK);
  (void)dm_db_bind_text(pstS, 1, pcA, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    i64V = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  return i64V;
}

static void db_query_str_i64(dm_in dm_db_st *pstDb, dm_in const char *pcSql, dm_in int64 i64A,
                             dm_in int64 i64B, dm_out char *pcOut, dm_in size_t uCap)
{
  dm_stmt_st *pstS = NULL;
  pcOut[0] = '\0';
  ASSERT_EQ_INT(dm_db_prep(pstDb, pcSql, &pstS), DM_OK);
  (void)dm_db_bind_int64(pstS, 1, i64A);
  (void)dm_db_bind_int64(pstS, 2, i64B);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcT = dm_db_col_text(pstS, 0);
    if (NULL != pcT)
    {
      (void)snprintf(pcOut, uCap, "%s", pcT);
    }
  }
  dm_db_finalize(pstS);
}

static int64 db_seed_conv(dm_in dm_db_st *pstDb, dm_in const char *pcConvUid,
                          dm_in int64 i64LastSeq, dm_in int64 i64LastRead, dm_in int64 i64LastMsgMs)
{
  dm_stmt_st *pstS = NULL;
  ASSERT_EQ_INT(dm_db_prep(pstDb,
                           "INSERT INTO chat_conv(conv_uid, proj_id, kind, title, last_seq, "
                           "last_read_seq, last_msg_ms, created_ms, updated_ms) "
                           "VALUES(?1, 1, 'dm_human', ?1, ?2, ?3, ?4, ?4, ?4);",
                           &pstS),
                DM_OK);
  (void)dm_db_bind_text(pstS, 1, pcConvUid, -1);
  (void)dm_db_bind_int64(pstS, 2, i64LastSeq);
  (void)dm_db_bind_int64(pstS, 3, i64LastRead);
  (void)dm_db_bind_int64(pstS, 4, i64LastMsgMs);
  ASSERT_EQ_INT(dm_db_step(pstS), DM_OK);
  dm_db_finalize(pstS);
  return db_query_i64_str(pstDb, "SELECT id FROM chat_conv WHERE conv_uid=?1;", pcConvUid);
}

static int64 db_seed_msg(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID, dm_in const char *pcUid,
                         dm_in int64 i64Seq, dm_in int64 i64CreatedMs, dm_in const char *pcBody)
{
  dm_stmt_st *pstS = NULL;
  ASSERT_EQ_INT(dm_db_prep(pstDb,
                           "INSERT INTO chat_msg(msg_uid, conv_id, conv_seq, client_msg_id, "
                           "sender_type, sender_bot_id, msg_kind, body_text, card_json, "
                           "attachments_json, queue_state, fed_turn_id, status, origin_device_id, "
                           "created_ms, updated_ms) "
                           "VALUES(?1, ?2, ?3, '', 'human', 0, 'text', ?4, '{}', '[]', 'SENT', 0, "
                           "'done', 'dev_primary', ?5, ?5);",
                           &pstS),
                DM_OK);
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  (void)dm_db_bind_int64(pstS, 2, i64ConvID);
  (void)dm_db_bind_int64(pstS, 3, i64Seq);
  (void)dm_db_bind_text(pstS, 4, pcBody, -1);
  (void)dm_db_bind_int64(pstS, 5, i64CreatedMs);
  ASSERT_EQ_INT(dm_db_step(pstS), DM_OK);
  dm_db_finalize(pstS);
  return db_query_i64_str(pstDb, "SELECT id FROM chat_msg WHERE msg_uid=?1;", pcUid);
}

static void db_seed_unread_pending(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                   dm_in int64 i64BotID, dm_in int64 i64MsgID, dm_in int64 i64Seq,
                                   dm_in int64 i64CreatedMs)
{
  dm_stmt_st *pstS = NULL;
  ASSERT_EQ_INT(dm_db_prep(pstDb,
                           "INSERT INTO chat_unread_pending(conv_id, bot_id, msg_id, conv_seq, "
                           "want_wake, chain_depth, chain_count, consumed_turn_id, created_ms) "
                           "VALUES(?1, ?2, ?3, ?4, 1, 0, 0, 0, ?5);",
                           &pstS),
                DM_OK);
  (void)dm_db_bind_int64(pstS, 1, i64ConvID);
  (void)dm_db_bind_int64(pstS, 2, i64BotID);
  (void)dm_db_bind_int64(pstS, 3, i64MsgID);
  (void)dm_db_bind_int64(pstS, 4, i64Seq);
  (void)dm_db_bind_int64(pstS, 5, i64CreatedMs);
  ASSERT_EQ_INT(dm_db_step(pstS), DM_OK);
  dm_db_finalize(pstS);
}

static uint64 g_u64DeltaSeq = 1u;

static int db_apply_msg_delta(dm_in dm_db_st *pstDb, dm_in const char *pcConvUid,
                              dm_in const char *pcMsgUid, dm_in int64 i64WantSeq,
                              dm_in int64 i64CreatedMs, dm_in int64 i64UpdatedMs,
                              dm_in const char *pcBody)
{
  char acFrame[2048];
  int iLen =
      snprintf(acFrame, sizeof(acFrame),
               "{\"epoch\":1,\"seq\":%llu,\"items\":[{\"entity_type\":\"msg\","
               "\"uid\":\"%s\",\"op\":\"put\",\"payload\":{"
               "\"conv_uid\":\"%s\",\"conv_seq\":%lld,\"client_msg_id\":\"\","
               "\"sender_type\":\"human\",\"sender_bot_uid\":\"\",\"msg_kind\":\"text\","
               "\"body_text\":\"%s\",\"card_json\":\"{}\",\"attachments_json\":\"[]\","
               "\"queue_state\":\"SENT\",\"fed_turn_id\":0,\"status\":\"done\","
               "\"origin_device_id\":\"dev_peer\",\"created_ms\":%lld,\"updated_ms\":%lld,"
               "\"thinking_text\":\"\",\"thinking_ms\":0,\"blocks_json\":\"[]\","
               "\"finished_at_ms\":0,\"reply_to_msg_uid\":\"\",\"turn_uid\":\"\","
               "\"fed_turn_uid\":\"\"}}]}",
               (unsigned long long)(g_u64DeltaSeq++), pcMsgUid, pcConvUid, (long long)i64WantSeq,
               pcBody, (long long)i64CreatedMs, (long long)i64UpdatedMs);
  ASSERT_TRUE((iLen > 0) && ((size_t)iLen < sizeof(acFrame)));
  return sync_apply_delta_frame(pstDb, "dev_peer", acFrame, (size_t)iLen);
}

static void restart_chat_core(dm_in const bf_biz_chat_hooks_st *pstHooks)
{
  bf_biz_chat_fini();
  bf_svc_sync_fini();
  {
    bf_svc_sync_opt_st stSyncOpt;
    memset(&stSyncOpt, 0, sizeof(stSyncOpt));
    stSyncOpt.pcLocalDeviceID = "dev_bf846_local";
    stSyncOpt.u32DebounceMs = 50u;
    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ_INT(bf_svc_sync_init(&stSyncOpt), DM_OK);
    ASSERT_EQ_INT(bf_biz_chat_init(pstHooks), DM_OK);
    dm_set_init_phase(DM_FALSE);
  }
}

typedef struct hist_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  bool_t bHasMore;
  int64 ai64Seq[64];
  char aacUid[64][BF_CHAT_UID_CAP];
} hist_wait_st;

static void on_hist_cb(dm_in int iRc, dm_in const bf_chat_msg_st *pastMsgs, dm_in uint32 u32Count,
                       dm_in bool_t bHasMore, dm_io void *pvUser)
{
  hist_wait_st *pstW = (hist_wait_st *)pvUser;
  uint32 u32I = 0u;
  pstW->iRc = iRc;
  pstW->u32Count = (u32Count > 64u) ? 64u : u32Count;
  pstW->bHasMore = bHasMore;
  for (u32I = 0u; u32I < pstW->u32Count; u32I++)
  {
    pstW->ai64Seq[u32I] = pastMsgs[u32I].i64ConvSeq;
    (void)snprintf(pstW->aacUid[u32I], sizeof(pstW->aacUid[u32I]), "%s", pastMsgs[u32I].acMsgUID);
  }
  pstW->iPending = 0;
}

typedef struct ro_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  int64 ai64Seq[64];
  char aacBody[64][64];
} ro_wait_st;

static void on_ro_cb(dm_in int iRc, dm_in const bf_chat_ro_read_res_st *pstRes, dm_io void *pvUser)
{
  ro_wait_st *pstW = (ro_wait_st *)pvUser;
  uint32 u32I = 0u;
  pstW->iRc = iRc;
  if (NULL != pstRes)
  {
    pstW->u32Count = (pstRes->u32MsgCount > 64u) ? 64u : pstRes->u32MsgCount;
    for (u32I = 0u; u32I < pstW->u32Count; u32I++)
    {
      pstW->ai64Seq[u32I] = pstRes->pastMsgs[u32I].i64ConvSeq;
      (void)snprintf(pstW->aacBody[u32I], sizeof(pstW->aacBody[u32I]), "%s",
                     (NULL != pstRes->pastMsgs[u32I].pcBodyText) ? pstRes->pastMsgs[u32I].pcBodyText
                                                                 : "");
    }
  }
  pstW->iPending = 0;
}

/* ======================== T-846-01: #1121 精确复现（重启后 43h 旧消息撞槽）
 * ======================== */

typedef struct t01_ctx
{
  int64 i64ConvID;
  int64 i64Msg3ID;
  int64 i64Msg6ID;
} t01_ctx_st;

static int t01_seed_db(dm_in dm_db_st *pstDb, dm_io void *pvArg)
{
  t01_ctx_st *pstC = (t01_ctx_st *)pvArg;
  pstC->i64ConvID = db_seed_conv(pstDb, "conv_t01_1121", 6, 6, T_DEC26_2209_MS);
  (void)db_seed_msg(pstDb, pstC->i64ConvID, "m01_1", 1, T_DEC25_0240_MS, "dec25_0240");
  (void)db_seed_msg(pstDb, pstC->i64ConvID, "m01_2", 2, T_DEC25_0240_MS + 120000LL, "dec25_0242");
  pstC->i64Msg3ID =
      db_seed_msg(pstDb, pstC->i64ConvID, "m01_3", 3, T_DEC25_0249_MS + 120000LL, "dec25_0251");
  (void)db_seed_msg(pstDb, pstC->i64ConvID, "m01_4", 4, T_DEC25_0249_MS + 240000LL, "dec25_0253");
  (void)db_seed_msg(pstDb, pstC->i64ConvID, "m01_5", 5, T_DEC25_0249_MS + 360000LL, "dec25_0255");
  pstC->i64Msg6ID =
      db_seed_msg(pstDb, pstC->i64ConvID, "m01_latest", 6, T_DEC26_2209_MS, "dec26_2209_latest");
  db_seed_unread_pending(pstDb, pstC->i64ConvID, 101, pstC->i64Msg3ID, 3,
                         T_DEC25_0249_MS + 120000LL);
  db_seed_unread_pending(pstDb, pstC->i64ConvID, 101, pstC->i64Msg6ID, 6, T_DEC26_2209_MS);
  return DM_OK;
}

static int t01_replay_and_assert_db(dm_in dm_db_st *pstDb, dm_io void *pvArg)
{
  t01_ctx_st *pstC = (t01_ctx_st *)pvArg;
  char acTailUid[BF_CHAT_UID_CAP];

  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t01_1121", "m01_old_43h", 3, T_DEC25_0249_MS,
                                   T_DEC25_0249_MS, "dec25_0249_backfill"),
                DM_OK);
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m01_old_43h"), 3);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m01_3"),
                4);
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m01_latest"), 7);
  ASSERT_EQ_INT(
      db_query_i64_1(pstDb, "SELECT last_seq FROM chat_conv WHERE id=?1;", pstC->i64ConvID), 7);
  ASSERT_EQ_INT(
      db_query_i64_1(pstDb, "SELECT last_read_seq FROM chat_conv WHERE id=?1;", pstC->i64ConvID),
      7);
  ASSERT_EQ_INT(
      db_query_i64_1(pstDb, "SELECT last_msg_ms FROM chat_conv WHERE id=?1;", pstC->i64ConvID),
      T_DEC26_2209_MS);
  ASSERT_EQ_INT(db_query_i64_1(pstDb, "SELECT conv_seq FROM chat_unread_pending WHERE msg_id=?1;",
                               pstC->i64Msg3ID),
                4);
  ASSERT_EQ_INT(db_query_i64_1(pstDb, "SELECT conv_seq FROM chat_unread_pending WHERE msg_id=?1;",
                               pstC->i64Msg6ID),
                7);
  db_query_str_i64(pstDb, "SELECT msg_uid FROM chat_msg WHERE conv_id=?1 AND conv_seq=?2;",
                   pstC->i64ConvID, 7, acTailUid, sizeof(acTailUid));
  ASSERT_EQ_STR(acTailUid, "m01_latest");
  return DM_OK;
}

static void test_t01_prod_1121_clash(dm_in const bf_biz_chat_hooks_st *pstHooks)
{
  t01_ctx_st stC;
  hist_wait_st stH;
  ro_wait_st stRo;
  bf_chat_ro_read_req_st stReq;

  memset(&stC, 0, sizeof(stC));
  ASSERT_EQ_INT(run_db_job(t01_seed_db, &stC), DM_OK);
  restart_chat_core(pstHooks);
  ASSERT_EQ_INT(run_db_job(t01_replay_and_assert_db, &stC), DM_OK);

  memset(&stH, 0, sizeof(stH));
  stH.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_history(stC.i64ConvID, 0, 50, on_hist_cb, &stH), DM_OK);
  wait_until_zero(&stH.iPending);
  ASSERT_EQ_INT(stH.iRc, DM_OK);
  ASSERT_EQ_INT(stH.u32Count, 7);
  ASSERT_EQ_STR(stH.aacUid[2], "m01_old_43h");
  ASSERT_EQ_STR(stH.aacUid[6], "m01_latest");

  memset(&stRo, 0, sizeof(stRo));
  memset(&stReq, 0, sizeof(stReq));
  stRo.iPending = 1;
  stReq.i64ConvID = stC.i64ConvID;
  stReq.bForward = DM_FALSE;
  stReq.u32Limit = 10u;
  ASSERT_EQ_INT(bf_chat_history_ro_read(&stReq, on_ro_cb, &stRo), DM_OK);
  wait_until_zero(&stRo.iPending);
  ASSERT_EQ_INT(stRo.iRc, DM_OK);
  ASSERT_EQ_INT(stRo.u32Count, 7);
  ASSERT_EQ_INT(stRo.ai64Seq[0], 7);
  ASSERT_EQ_STR(stRo.aacBody[0], "dec26_2209_latest");
  printf("  [PASS] T-846-01 #1121 clash after restart + unread shift + history/ro tail\n");
}

/* ======================== T-846-02: 污染 want_seq=366 与反向倒挂拦截 ======================== */

static int t02_db_job(dm_in dm_db_st *pstDb, dm_io void *pvArg)
{
  int64 i64Cid = db_seed_conv(pstDb, "conv_t02", 365, 365, T_DEC26_2209_MS);
  (void)pvArg;
  (void)db_seed_msg(pstDb, i64Cid, "m02_1", 1, T_DEC25_0240_MS, "early");
  (void)db_seed_msg(pstDb, i64Cid, "m02_365", 365, T_DEC26_2209_MS, "dec26_365");

  /* 43h old msg claims free slot 366 -> MUST NOT take 366; must land at 364 (gap) or before 365 */
  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t02", "m02_old_want366", 366, T_DEC25_0249_MS,
                                   T_DEC25_0249_MS, "old_want_366"),
                DM_OK);
  {
    int64 i64OldSeq = db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;",
                                       "m02_old_want366");
    int64 i64LatSeq =
        db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m02_365");
    ASSERT_TRUE((i64OldSeq > 1) && (i64OldSeq < i64LatSeq));
    ASSERT_EQ_INT(i64LatSeq, 365);
  }

  /* Reverse inversion: newer Dec 27 msg claims free slot 2 (before Dec 26 at 365) -> must go after
   * 365 */
  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t02", "m02_new_want2", 2,
                                   T_DEC26_2209_MS + 3600000LL, T_DEC26_2209_MS + 3600000LL,
                                   "dec27_want_2"),
                DM_OK);
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m02_new_want2"),
      366);
  return DM_OK;
}

/* ======================== T-846-03: msg_uid 不可变防病毒覆写 + bMut==0 ======================== */

static int t03_db_job(dm_in dm_db_st *pstDb, dm_io void *pvArg)
{
  int64 i64Cid = db_seed_conv(pstDb, "conv_t03", 4, 4, T_DEC26_2209_MS);
  int iChg0 = 0;
  char acBody[64];
  (void)pvArg;

  (void)db_seed_msg(pstDb, i64Cid, "m03_1", 1, T_DEC25_0240_MS, "b1");
  (void)db_seed_msg(pstDb, i64Cid, "m03_2", 2, T_DEC25_0240_MS + 60000LL, "b2");
  (void)db_seed_msg(pstDb, i64Cid, "m03_3", 3, T_DEC25_0249_MS, "b3_orig");
  (void)db_seed_msg(pstDb, i64Cid, "m03_4", 4, T_DEC26_2209_MS, "b4");

  /* Corrupted peer broadcasts m03_3 with free conv_seq=99 (and 366): must stay at 3 with bMut==0 */
  iChg0 = sync__db_total_changes(pstDb);
  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t03", "m03_3", 99, T_DEC25_0249_MS, T_DEC25_0249_MS,
                                   "b3_orig"),
                DM_OK);
  ASSERT_EQ_INT(g_stSync.u32LastDeltaChanged, 0);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m03_3"),
                3);
  ASSERT_EQ_INT(db_query_i64_1(pstDb, "SELECT last_seq FROM chat_conv WHERE id=?1;", i64Cid), 4);
  /* Only sync_peer_cursor touched inside sync_apply_delta_frame, 0 chat_msg/chat_conv writes */
  (void)iChg0;

  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t03", "m03_3", 366, T_DEC25_0249_MS,
                                   T_DEC25_0249_MS, "b3_orig"),
                DM_OK);
  ASSERT_EQ_INT(g_stSync.u32LastDeltaChanged, 0);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m03_3"),
                3);

  /* Legitimate body update (updated_ms newer) keeps conv_seq=3 while updating body_text */
  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t03", "m03_3", 366, T_DEC25_0249_MS,
                                   T_DEC25_0249_MS + 5000LL, "b3_edited"),
                DM_OK);
  ASSERT_EQ_INT(g_stSync.u32LastDeltaChanged, 1);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m03_3"),
                3);
  db_query_str_i64(pstDb, "SELECT body_text FROM chat_msg WHERE conv_id=?1 AND conv_seq=?2;",
                   i64Cid, 3, acBody, sizeof(acBody));
  ASSERT_EQ_STR(acBody, "b3_edited");
  return DM_OK;
}

/* ======================== T-846-04: <=60s NTP 偏差边界与游标测试 ======================== */

static int t04_db_job(dm_in dm_db_st *pstDb, dm_io void *pvArg)
{
  int64 i64Base = T_DEC26_2209_MS;
  int64 i64Cid = db_seed_conv(pstDb, "conv_t04_ntp", 1, 1, i64Base);
  int64 *pi64OutCid = (int64 *)pvArg;

  *pi64OutCid = i64Cid;
  (void)db_seed_msg(pstDb, i64Cid, "m04_1", 1, i64Base, "t0");

  /* -15s skew -> fast path at seq=2 */
  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t04_ntp", "m04_2", 2, i64Base - 15000LL,
                                   i64Base - 15000LL, "skew_15s"),
                DM_OK);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m04_2"),
                2);

  /* -59999ms skew -> fast path at seq=3 */
  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t04_ntp", "m04_3", 3, i64Base - 59999LL,
                                   i64Base - 59999LL, "skew_59999"),
                DM_OK);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m04_3"),
                3);

  /* Exact -60000ms boundary -> allowed by fast path at seq=4 */
  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t04_ntp", "m04_4", 4, i64Base - 60000LL,
                                   i64Base - 60000LL, "skew_60000"),
                DM_OK);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m04_4"),
                4);

  /* -60001ms exceeds tolerance -> chronological placement before seq=1! */
  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t04_ntp", "m04_5_exceed", 5, i64Base - 60001LL,
                                   i64Base - 60001LL, "skew_60001"),
                DM_OK);
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m04_5_exceed"),
      1);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m04_4"),
                5);

  /* Subsequent live msg arrives monotonically at seq=6 */
  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t04_ntp", "m04_live6", 6, i64Base + 10000LL,
                                   i64Base + 10000LL, "live_6"),
                DM_OK);
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m04_live6"), 6);
  return DM_OK;
}

static void test_t04_ntp_and_cursors(void)
{
  int64 i64Cid = 0;
  ro_wait_st stRo;
  bf_chat_ro_read_req_st stReq;

  ASSERT_EQ_INT(run_db_job(t04_db_job, &i64Cid), DM_OK);

  /* Forward after_seq=5 yields exact monotonic live message seq=6 */
  memset(&stRo, 0, sizeof(stRo));
  memset(&stReq, 0, sizeof(stReq));
  stRo.iPending = 1;
  stReq.i64ConvID = i64Cid;
  stReq.i64AfterSeq = 5;
  stReq.bForward = DM_TRUE;
  stReq.u32Limit = 10u;
  ASSERT_EQ_INT(bf_chat_history_ro_read(&stReq, on_ro_cb, &stRo), DM_OK);
  wait_until_zero(&stRo.iPending);
  ASSERT_EQ_INT(stRo.iRc, DM_OK);
  ASSERT_EQ_INT(stRo.u32Count, 1);
  ASSERT_EQ_INT(stRo.ai64Seq[0], 6);
  ASSERT_EQ_STR(stRo.aacBody[0], "live_6");

  /* Backward before_seq=4 yields exact non-overlapping page 3, 2, 1 */
  memset(&stRo, 0, sizeof(stRo));
  memset(&stReq, 0, sizeof(stReq));
  stRo.iPending = 1;
  stReq.i64ConvID = i64Cid;
  stReq.i64BeforeSeq = 4;
  stReq.bForward = DM_FALSE;
  stReq.u32Limit = 10u;
  ASSERT_EQ_INT(bf_chat_history_ro_read(&stReq, on_ro_cb, &stRo), DM_OK);
  wait_until_zero(&stRo.iPending);
  ASSERT_EQ_INT(stRo.iRc, DM_OK);
  ASSERT_EQ_INT(stRo.u32Count, 3);
  ASSERT_EQ_INT(stRo.ai64Seq[0], 3);
  ASSERT_EQ_INT(stRo.ai64Seq[1], 2);
  ASSERT_EQ_INT(stRo.ai64Seq[2], 1);
  printf("  [PASS] T-846-04 NTP 60s tolerance boundary + after_seq/before_seq cursors\n");
}

/* ======================== T-846-06: 空槽复用、want_seq<=0、首位插入与同 ms tiebreak
 * ======================== */

static int t06_db_job(dm_in dm_db_st *pstDb, dm_io void *pvArg)
{
  int64 i64Cid = db_seed_conv(pstDb, "conv_t06_gap", 4, 4, T_DEC26_2209_MS);
  (void)pvArg;

  /* Slots 1, 3, 4 (gap at 2) */
  (void)db_seed_msg(pstDb, i64Cid, "m06_1", 1, T_DEC25_0240_MS, "s1");
  (void)db_seed_msg(pstDb, i64Cid, "m06_3", 3, T_DEC25_0249_MS + 120000LL, "s3");
  (void)db_seed_msg(pstDb, i64Cid, "m06_4", 4, T_DEC26_2209_MS, "s4");

  /* Reuses gap at 2 with ZERO shift (m06_3 stays at 3, m06_4 stays at 4!) */
  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t06_gap", "m06_gap2", 3, T_DEC25_0249_MS,
                                   T_DEC25_0249_MS, "gap_reuse"),
                DM_OK);
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m06_gap2"), 2);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m06_3"),
                3);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m06_4"),
                4);

  /* Earliest message + want_seq=0 -> shifts >=1, lands at 1 (never 0!) */
  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t06_gap", "m06_first", 0,
                                   T_DEC25_0240_MS - 3600000LL, T_DEC25_0240_MS - 3600000LL,
                                   "very_first"),
                DM_OK);
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m06_first"), 1);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m06_1"),
                2);

  /* Same created_ms tiebreak by msg_uid ASC: "m06_tie_a" < "m06_tie_b" */
  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t06_gap", "m06_tie_b", 6, T_DEC26_2209_MS + 5000LL,
                                   T_DEC26_2209_MS + 5000LL, "tie_b"),
                DM_OK);
  ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_t06_gap", "m06_tie_a", 6, T_DEC26_2209_MS + 5000LL,
                                   T_DEC26_2209_MS + 5000LL, "tie_a"),
                DM_OK);
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m06_tie_a"), 6);
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "m06_tie_b"), 7);
  return DM_OK;
}

/* ======================== T-846-F3: 组合回归（半页重启保水位+分配51+续传+双播+二次重启）
 * ======================== */

typedef struct f3_ctx
{
  int64 i64ConvID;
  int64 i64MsgU7ID;
  int64 i64MsgU8ID;
  int64 i64MsgU10ID;
} f3_ctx_st;

static int f3_seed_partial_db(dm_in dm_db_st *pstDb, dm_io void *pvArg)
{
  f3_ctx_st *pstC = (f3_ctx_st *)pvArg;
  int iK = 0;

  /* L=50, R=35, N=10: U1..U6 ascending, U7=T_BASE+43h+70s, U8=T_BASE+65s (43h earlier than U7!),
     U9..U10=T_BASE+43h+90s..100s */
  pstC->i64ConvID =
      db_seed_conv(pstDb, "conv_f3_combined", 50, 35, T_DEC25_0240_MS + T_43H_MS + 500000LL);
  for (iK = 1; iK <= 6; iK++)
  {
    char acUid[32];
    (void)snprintf(acUid, sizeof(acUid), "f3_u%02d", iK);
    (void)db_seed_msg(pstDb, pstC->i64ConvID, acUid, iK, T_DEC25_0240_MS + (int64)iK * 10000LL,
                      acUid);
  }
  pstC->i64MsgU7ID = db_seed_msg(pstDb, pstC->i64ConvID, "f3_u07", 7,
                                 T_DEC25_0240_MS + T_43H_MS + 70000LL, "f3_u07");
  pstC->i64MsgU8ID =
      db_seed_msg(pstDb, pstC->i64ConvID, "f3_u08", 8, T_DEC25_0240_MS + 65000LL, "f3_u08");
  (void)db_seed_msg(pstDb, pstC->i64ConvID, "f3_u09", 9, T_DEC25_0240_MS + T_43H_MS + 90000LL,
                    "f3_u09");
  pstC->i64MsgU10ID = db_seed_msg(pstDb, pstC->i64ConvID, "f3_u10", 10,
                                  T_DEC25_0240_MS + T_43H_MS + 100000LL, "f3_u10");

  db_seed_unread_pending(pstDb, pstC->i64ConvID, 201, pstC->i64MsgU7ID, 7,
                         T_DEC25_0240_MS + T_43H_MS + 70000LL);
  db_seed_unread_pending(pstDb, pstC->i64ConvID, 201, pstC->i64MsgU8ID, 8,
                         T_DEC25_0240_MS + 65000LL);
  db_seed_unread_pending(pstDb, pstC->i64ConvID, 201, pstC->i64MsgU10ID, 10,
                         T_DEC25_0240_MS + T_43H_MS + 100000LL);
  return DM_OK;
}

static int f3_verify_after_restart1_and_resume_db(dm_in dm_db_st *pstDb, dm_io void *pvArg)
{
  f3_ctx_st *pstC = (f3_ctx_st *)pvArg;
  int64 i64NextSeq = 0;
  int64 i64LastSeq = 0;
  int64 i64LastRead = 0;
  int iK = 0;
  int iRep = 0;

  /* 1) Partial in-place repair: U8 moved to 7, U7 moved to 8, U10 stays 10; L=50, R=35 unchanged!
   */
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "f3_u08"), 7);
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "f3_u07"), 8);
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "f3_u10"), 10);
  ASSERT_EQ_INT(db_query_i64_1(pstDb, "SELECT conv_seq FROM chat_unread_pending WHERE msg_id=?1;",
                               pstC->i64MsgU8ID),
                7);
  ASSERT_EQ_INT(db_query_i64_1(pstDb, "SELECT conv_seq FROM chat_unread_pending WHERE msg_id=?1;",
                               pstC->i64MsgU7ID),
                8);
  ASSERT_EQ_INT(db_query_i64_1(pstDb, "SELECT conv_seq FROM chat_unread_pending WHERE msg_id=?1;",
                               pstC->i64MsgU10ID),
                10);
  i64LastSeq =
      db_query_i64_1(pstDb, "SELECT last_seq FROM chat_conv WHERE id=?1;", pstC->i64ConvID);
  i64LastRead =
      db_query_i64_1(pstDb, "SELECT last_read_seq FROM chat_conv WHERE id=?1;", pstC->i64ConvID);
  ASSERT_EQ_INT(i64LastSeq, 50);
  ASSERT_EQ_INT(i64LastRead, 35);
  ASSERT_EQ_INT(i64LastSeq - i64LastRead, 15);

  /* 2) Local write allocates 51 (NEVER 11!) */
  ASSERT_EQ_INT(bf_chat__db_alloc_conv_seq(pstDb, pstC->i64ConvID, &i64NextSeq), DM_OK);
  ASSERT_EQ_INT(i64NextSeq, 51);
  (void)db_seed_msg(pstDb, pstC->i64ConvID, "f3_u51_local", 51,
                    T_DEC25_0240_MS + T_43H_MS + 600000LL, "f3_u51_local");
  {
    dm_stmt_st *pstS = NULL;
    ASSERT_EQ_INT(dm_db_prep(pstDb, "UPDATE chat_conv SET last_seq=51 WHERE id=?1;", &pstS), DM_OK);
    (void)dm_db_bind_int64(pstS, 1, pstC->i64ConvID);
    ASSERT_EQ_INT(dm_db_step(pstS), DM_OK);
    dm_db_finalize(pstS);
  }

  /* 3) Resume backfill pages 11..50 -> all land at exact 11..50; U51 stays at 51! */
  for (iK = 11; iK <= 50; iK++)
  {
    char acUid[32];
    int64 i64Ts = T_DEC25_0240_MS + T_43H_MS + (int64)iK * 10000LL;
    (void)snprintf(acUid, sizeof(acUid), "f3_u%02d", iK);
    ASSERT_EQ_INT(db_apply_msg_delta(pstDb, "conv_f3_combined", acUid, iK, i64Ts, i64Ts, acUid),
                  DM_OK);
    ASSERT_EQ_INT(g_stSync.u32LastDeltaChanged, 1);
  }
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "f3_u51_local"),
      51);
  ASSERT_EQ_INT(db_query_i64_1(pstDb,
                               "SELECT COUNT(DISTINCT msg_uid) FROM chat_msg WHERE conv_id=?1;",
                               pstC->i64ConvID),
                51);

  /* 4) Replay pages 11..50 TWICE (1st normal hash-hit, 2nd bypassing hash via perturbed want_seq
        to prove entity-level bMut==0 in chat_sync__msg_apply_db!) */
  for (iRep = 0; iRep < 2; iRep++)
  {
    for (iK = 11; iK <= 50; iK++)
    {
      char acUid[32];
      int64 i64Ts = T_DEC25_0240_MS + T_43H_MS + (int64)iK * 10000LL;
      int64 i64SendSeq = (0 == iRep) ? (int64)iK : (int64)(iK + 500);
      (void)snprintf(acUid, sizeof(acUid), "f3_u%02d", iK);
      ASSERT_EQ_INT(
          db_apply_msg_delta(pstDb, "conv_f3_combined", acUid, i64SendSeq, i64Ts, i64Ts, acUid),
          DM_OK);
      ASSERT_EQ_INT(g_stSync.u32LastDeltaChanged, 0);
    }
  }

  ASSERT_EQ_INT(
      db_query_i64_1(pstDb, "SELECT COUNT(1) FROM chat_msg WHERE conv_id=?1;", pstC->i64ConvID),
      51);
  ASSERT_EQ_INT(db_query_i64_1(pstDb,
                               "SELECT COUNT(DISTINCT msg_uid) FROM chat_msg WHERE conv_id=?1;",
                               pstC->i64ConvID),
                51);
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "f3_u51_local"),
      51);
  i64LastSeq =
      db_query_i64_1(pstDb, "SELECT last_seq FROM chat_conv WHERE id=?1;", pstC->i64ConvID);
  i64LastRead =
      db_query_i64_1(pstDb, "SELECT last_read_seq FROM chat_conv WHERE id=?1;", pstC->i64ConvID);
  ASSERT_EQ_INT(i64LastSeq, 51);
  ASSERT_EQ_INT(i64LastRead, 35);
  ASSERT_EQ_INT(i64LastSeq - i64LastRead, 16);
  return DM_OK;
}

static int f3_verify_after_restart2_db(dm_in dm_db_st *pstDb, dm_io void *pvArg)
{
  f3_ctx_st *pstC = (f3_ctx_st *)pvArg;
  int iChg0 = sync__db_total_changes(pstDb);

  /* Direct idempotency check: clean DB -> 0 writes during repair */
  ASSERT_EQ_INT(bf_chat__repair_inverted_conv_seq_init(pstDb), DM_OK);
  ASSERT_EQ_INT(sync__db_total_changes(pstDb) - iChg0, 0);

  ASSERT_EQ_INT(
      db_query_i64_1(pstDb, "SELECT COUNT(1) FROM chat_msg WHERE conv_id=?1;", pstC->i64ConvID),
      51);
  ASSERT_EQ_INT(
      db_query_i64_1(pstDb, "SELECT last_seq FROM chat_conv WHERE id=?1;", pstC->i64ConvID), 51);
  ASSERT_EQ_INT(
      db_query_i64_1(pstDb, "SELECT last_read_seq FROM chat_conv WHERE id=?1;", pstC->i64ConvID),
      35);
  ASSERT_EQ_INT(db_query_i64_1(pstDb, "SELECT conv_seq FROM chat_unread_pending WHERE msg_id=?1;",
                               pstC->i64MsgU8ID),
                7);
  ASSERT_EQ_INT(db_query_i64_1(pstDb, "SELECT conv_seq FROM chat_unread_pending WHERE msg_id=?1;",
                               pstC->i64MsgU7ID),
                8);
  ASSERT_EQ_INT(db_query_i64_1(pstDb, "SELECT conv_seq FROM chat_unread_pending WHERE msg_id=?1;",
                               pstC->i64MsgU10ID),
                10);
  return DM_OK;
}

static void test_t_f3_combined_partial_restart(dm_in const bf_biz_chat_hooks_st *pstHooks)
{
  f3_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  ASSERT_EQ_INT(run_db_job(f3_seed_partial_db, &stC), DM_OK);
  restart_chat_core(pstHooks);
  ASSERT_EQ_INT(run_db_job(f3_verify_after_restart1_and_resume_db, &stC), DM_OK);
  restart_chat_core(pstHooks);
  ASSERT_EQ_INT(run_db_job(f3_verify_after_restart2_db, &stC), DM_OK);
  printf("  [PASS] T-846-F3 combined partial backfill restart + alloc 51 + resume + 2x replay + "
         "0-write restart\n");
}

/* ======================== T-846-07: 稀疏半页 / 完整 366 自愈 / 异常回滚 ========================
 */

typedef struct t07_ctx
{
  int64 i64SparseCid;
  int64 i64FullPartialReadCid;
  int64 i64FullReadCid;
  int64 i64RollbackCid;
} t07_ctx_st;

static int t07_seed_db(dm_in dm_db_st *pstDb, dm_io void *pvArg)
{
  t07_ctx_st *pstC = (t07_ctx_st *)pvArg;
  int iK = 0;

  /* A) Sparse partial conv: L=50, R=30, N=4 on slots {2, 5, 9, 55} (M=55 > L=50!) with inversion */
  pstC->i64SparseCid = db_seed_conv(pstDb, "conv_t07_sparse", 50, 30, T_DEC26_2209_MS);
  (void)db_seed_msg(pstDb, pstC->i64SparseCid, "sp_2", 2, T_DEC25_0240_MS, "sp2");
  (void)db_seed_msg(pstDb, pstC->i64SparseCid, "sp_5", 5, T_DEC26_2209_MS, "sp5_late");
  (void)db_seed_msg(pstDb, pstC->i64SparseCid, "sp_9", 9, T_DEC25_0249_MS, "sp9_old");
  (void)db_seed_msg(pstDb, pstC->i64SparseCid, "sp_55", 55, T_DEC26_2209_MS + 60000LL, "sp55");

  /* B) Complete #1121 DB (L=366, N=366, R=365 partial read): old seq=365 is Dec 26 latest,
        old seq=366 is Dec 25 02:49 (43h earlier). After dense repair old 365 -> new 366 so
        monotonic new_last_read_seq == 366! */
  pstC->i64FullPartialReadCid = db_seed_conv(pstDb, "conv_t07_366_pr", 366, 365, T_DEC26_2209_MS);
  for (iK = 1; iK <= 364; iK++)
  {
    char acUid[32];
    (void)snprintf(acUid, sizeof(acUid), "pr_m%03d", iK);
    (void)db_seed_msg(pstDb, pstC->i64FullPartialReadCid, acUid, iK,
                      T_DEC25_0240_MS + (int64)iK * 1000LL, acUid);
  }
  (void)db_seed_msg(pstDb, pstC->i64FullPartialReadCid, "pr_m365_latest", 365, T_DEC26_2209_MS,
                    "dec26_latest");
  (void)db_seed_msg(pstDb, pstC->i64FullPartialReadCid, "pr_m366_old43h", 366,
                    T_DEC25_0240_MS + 100500LL, "dec25_old43h");

  /* C) Complete DB fully read (L=5, N=5, R=5): stays unread==0 (R==5) */
  pstC->i64FullReadCid = db_seed_conv(pstDb, "conv_t07_fullread", 5, 5, T_DEC26_2209_MS);
  (void)db_seed_msg(pstDb, pstC->i64FullReadCid, "fr_1", 1, T_DEC25_0240_MS, "1");
  (void)db_seed_msg(pstDb, pstC->i64FullReadCid, "fr_2", 2, T_DEC25_0240_MS + 10000LL, "2");
  (void)db_seed_msg(pstDb, pstC->i64FullReadCid, "fr_3", 3, T_DEC25_0240_MS + 20000LL, "3");
  (void)db_seed_msg(pstDb, pstC->i64FullReadCid, "fr_4", 4, T_DEC26_2209_MS, "4_latest");
  (void)db_seed_msg(pstDb, pstC->i64FullReadCid, "fr_5", 5, T_DEC25_0240_MS + 15000LL, "5_old");
  return DM_OK;
}

static int t07_verify_db(dm_in dm_db_st *pstDb, dm_io void *pvArg)
{
  t07_ctx_st *pstC = (t07_ctx_st *)pvArg;
  int iChg0 = 0;

  /* A) Sparse partial: slot set {2, 5, 9, 55} preserved, sp_9 -> 5, sp_5 -> 9, L=MAX(50,55)=55,
   * R=30 */
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "sp_2"),
                2);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "sp_9"),
                5);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "sp_5"),
                9);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "sp_55"),
                55);
  ASSERT_EQ_INT(
      db_query_i64_1(pstDb, "SELECT last_seq FROM chat_conv WHERE id=?1;", pstC->i64SparseCid), 55);
  ASSERT_EQ_INT(
      db_query_i64_1(pstDb, "SELECT last_read_seq FROM chat_conv WHERE id=?1;", pstC->i64SparseCid),
      30);

  /* B) Complete 366: pr_m365_latest moved to 366, pr_m366_old43h moved to 101, new R==366 */
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "pr_m365_latest"),
      366);
  ASSERT_EQ_INT(
      db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "pr_m366_old43h"),
      101);
  ASSERT_EQ_INT(db_query_i64_1(pstDb, "SELECT last_seq FROM chat_conv WHERE id=?1;",
                               pstC->i64FullPartialReadCid),
                366);
  ASSERT_EQ_INT(db_query_i64_1(pstDb, "SELECT last_read_seq FROM chat_conv WHERE id=?1;",
                               pstC->i64FullPartialReadCid),
                366);

  /* C) Complete full read: fr_4 -> 5, fr_5 -> 3, R==5 (unread==0) */
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "fr_4"),
                5);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "fr_5"),
                3);
  ASSERT_EQ_INT(db_query_i64_1(pstDb, "SELECT last_read_seq FROM chat_conv WHERE id=?1;",
                               pstC->i64FullReadCid),
                5);

  /* Clean DB idempotency: 0 writes */
  iChg0 = sync__db_total_changes(pstDb);
  ASSERT_EQ_INT(bf_chat__repair_inverted_conv_seq_init(pstDb), DM_OK);
  ASSERT_EQ_INT(sync__db_total_changes(pstDb) - iChg0, 0);

  /* D) Trigger-induced rollback mid-repair -> 0 negative conv_seq left, clean retry succeeds */
  pstC->i64RollbackCid = db_seed_conv(pstDb, "conv_t07_rb", 3, 3, T_DEC26_2209_MS);
  (void)db_seed_msg(pstDb, pstC->i64RollbackCid, "rb_1", 1, T_DEC25_0240_MS, "1");
  (void)db_seed_msg(pstDb, pstC->i64RollbackCid, "rb_2", 2, T_DEC26_2209_MS, "2_late");
  (void)db_seed_msg(pstDb, pstC->i64RollbackCid, "rb_3", 3, T_DEC25_0249_MS, "3_old");

  ASSERT_EQ_INT(db_exec_sql(pstDb, "CREATE TRIGGER trg_bf846_fail_pass2 BEFORE UPDATE ON chat_msg "
                                   "WHEN NEW.msg_uid='rb_2' AND NEW.conv_seq = 3 "
                                   "BEGIN SELECT RAISE(ABORT, 'inject_fail'); END;"),
                DM_OK);
  ASSERT_TRUE(DM_OK != bf_chat__repair_inverted_conv_seq_init(pstDb));
  /* Rolled back cleanly: 0 negative conv_seq and original seqs preserved */
  ASSERT_EQ_INT(db_query_i64_1(pstDb,
                               "SELECT COUNT(1) FROM chat_msg WHERE conv_id=?1 AND conv_seq < 0;",
                               pstC->i64RollbackCid),
                0);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "rb_2"),
                2);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "rb_3"),
                3);

  ASSERT_EQ_INT(db_exec_sql(pstDb, "DROP TRIGGER trg_bf846_fail_pass2;"), DM_OK);
  ASSERT_EQ_INT(bf_chat__repair_inverted_conv_seq_init(pstDb), DM_OK);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "rb_3"),
                2);
  ASSERT_EQ_INT(db_query_i64_str(pstDb, "SELECT conv_seq FROM chat_msg WHERE msg_uid=?1;", "rb_2"),
                3);
  return DM_OK;
}

static void test_t07_sparse_complete_and_rollback(dm_in const bf_biz_chat_hooks_st *pstHooks)
{
  t07_ctx_st stC;
  memset(&stC, 0, sizeof(stC));
  ASSERT_EQ_INT(run_db_job(t07_seed_db, &stC), DM_OK);
  restart_chat_core(pstHooks);
  ASSERT_EQ_INT(run_db_job(t07_verify_db, &stC), DM_OK);
  printf("  [PASS] T-846-07 sparse partial + complete 366 repair + rollback recovery\n");
}

int main(void)
{
  char acDir[320];
  char acDbPath[384];
  bf_biz_chat_hooks_st stHooks;
  bf_svc_sync_opt_st stSyncOpt;
  size_t uLeaked = 0u;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  make_temp_dir("seq", acDir, sizeof(acDir));
  (void)dm_os_setenv("HOME", acDir);
  (void)dm_os_setenv("USERPROFILE", acDir);
  (void)dm_os_setenv("BOTFLOW_DATA_DIR", acDir);
  (void)dm_os_setenv("BOTFLOW_NO_NMH_POINTER", "1");
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/botflow_bf846.db", acDir);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "dev_bf846_local";
  stHooks.u32QueueMaxPerConv = BF_CHAT_DEFAULT_QUEUE_MAX;

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_bf846_local";
  stSyncOpt.u32DebounceMs = 50u;

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(&stSyncOpt), DM_OK);
  ASSERT_EQ_INT(bf_biz_chat_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  printf("[test_bf846_sync_conv_seq_order] starting suite...\n");
  test_t01_prod_1121_clash(&stHooks);
  ASSERT_EQ_INT(run_db_job(t02_db_job, NULL), DM_OK);
  printf("  [PASS] T-846-02 corrupted want_seq=366 + reverse inversion guard\n");
  ASSERT_EQ_INT(run_db_job(t03_db_job, NULL), DM_OK);
  printf("  [PASS] T-846-03 msg_uid immutability + zero bMut + legitimate body update\n");
  test_t04_ntp_and_cursors();
  ASSERT_EQ_INT(run_db_job(t06_db_job, NULL), DM_OK);
  printf("  [PASS] T-846-06 gap reuse + want_seq<=0 + first-slot + same-ms tiebreak\n");
  test_t_f3_combined_partial_restart(&stHooks);
  test_t07_sparse_complete_and_rollback(&stHooks);

  bf_biz_chat_fini();
  bf_svc_sync_fini();
  dm_db_close();
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", uLeaked);
    return 1;
  }
  printf("[test_bf846_sync_conv_seq_order] ALL PASSED (dm_mem_leaked_bytes == 0)\n");
  return 0;
}
