/**
 ******************************************************************************
 * @file    test_bf659_bf660_handoff.c
 * @brief   BF-659 (session_handoff card_json 零截断与合法对象校验 + 6144B Preamble 安全裁剪)
 *          与 BF-660 (静默退场非人类暂缓 + handoff_done 跨会话排空 + 竞态/人类抢占 DFX)
 *          L1 回归单测（6 场景 + 0B 内存泄漏）。
 ******************************************************************************
 */

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/screen.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define bf659_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf659_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

typedef void (*bf_dfx_log_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                   dm_io void *pvUser);
extern void bf_dfx_log_set_sink(dm_in bf_dfx_log_sink_fn pfSink, dm_io void *pvUser);

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ(a, b)                                                                            \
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

static void pump_until(dm_in const int *piPending, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while ((0 != *piPending) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf659_sleep_ms(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf659_sleep_ms(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

typedef struct dfx_cap
{
  uint32 u32Count;
  char aacLines[16][512];
} dfx_cap_st;

static void on_dfx_line(dm_in dm_log_level_et eLevel, dm_in const char *pcLine, dm_io void *pvUser)
{
  dfx_cap_st *pstC = (dfx_cap_st *)pvUser;
  (void)eLevel;
  if ((NULL != pstC) && (NULL != pcLine) && (pstC->u32Count < 16u))
  {
    bf_str_copy(pstC->aacLines[pstC->u32Count], sizeof(pstC->aacLines[0]), pcLine);
    pstC->u32Count++;
  }
}

static bool_t dfx_has(dm_in const dfx_cap_st *pstC, dm_in const char *pcNeedle1,
                      dm_in const char *pcNeedle2)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < pstC->u32Count; u32I++)
  {
    if ((NULL != strstr(pstC->aacLines[u32I], pcNeedle1)) &&
        ((NULL == pcNeedle2) || (NULL != strstr(pstC->aacLines[u32I], pcNeedle2))))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

typedef struct handoff_wait
{
  int iPending;
  int iRc;
  bf_chat_handoff_trigger_out_st stOut;
} handoff_wait_st;

static void on_handoff_done(dm_in int iRc, dm_in const bf_chat_handoff_trigger_out_st *pstOut,
                            dm_io void *pvUser)
{
  handoff_wait_st *pstW = (handoff_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

typedef struct send_wait
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} send_wait_st;

static void on_send_done(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                         dm_io void *pvUser)
{
  send_wait_st *pstW = (send_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

typedef struct db_check_msg
{
  int iPending;
  int64 i64MsgID;
  char acMsgUid[BF_CHAT_UID_CAP];
  char acCard[8192];
  int iRc;
} db_check_msg_st;

static int db_read_msg_card(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  db_check_msg_st *pstC = (db_check_msg_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "SELECT msg_uid, card_json FROM chat_msg WHERE id=?1;", &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, pstC->i64MsgID);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    bf_str_copy(pstC->acMsgUid, sizeof(pstC->acMsgUid), dm_db_col_text(pstS, 0));
    bf_str_copy(pstC->acCard, sizeof(pstC->acCard), dm_db_col_text(pstS, 1));
    iRc = DM_OK;
  }
  else
  {
    iRc = DM_NOT_FOUND;
  }
  dm_db_finalize(pstS);
  return iRc;
}

static void db_read_msg_card_done(dm_in int iRc, dm_io void *pvUser)
{
  db_check_msg_st *pstC = (db_check_msg_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

typedef struct sync_ser_apply_job
{
  int iPending;
  int iRc;
  char acMsgUid[BF_CHAT_UID_CAP];
  char acNewUid[BF_CHAT_UID_CAP];
  char acCardAfterBad[8192];
  char acCardNewRow[256];
  size_t uSerCardLen;
  bool_t bSerCardValid;
} sync_ser_apply_job_st;

static const bf__sync_entity_st *find_msg_entity(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_SYNC_ENTITY_MAX; u32I++)
  {
    if ((DM_TRUE == g_stSync.astEntities[u32I].bUsed) &&
        (0 == strcmp(g_stSync.astEntities[u32I].acType, "msg")))
    {
      return &g_stSync.astEntities[u32I];
    }
  }
  return NULL;
}

static int db_run_sync_ser_apply(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sync_ser_apply_job_st *pstJ = (sync_ser_apply_job_st *)pvUser;
  const bf__sync_entity_st *pstEnt = find_msg_entity();
  char *pcSer = NULL;
  dm_json_doc_t *pstDoc = NULL;
  dm_json_doc_t *pstCardDoc = NULL;
  int iErr = DM_OK;
  int iRc = DM_OK;
  dm_stmt_st *pstS = NULL;

  if (NULL == pstEnt)
    return DM_NOT_FOUND;
  iRc = pstEnt->stReg.pfSerialize(pstDb, pstJ->acMsgUid, &pcSer, pstEnt->stReg.pvCtx);
  if ((DM_OK != iRc) || (NULL == pcSer))
    return (DM_OK != iRc) ? iRc : DM_FAILD;
  pstDoc = dm_json_read(pcSer, strlen(pcSer), BF_SYNC_FRAME_MAX, &iErr);
  if (NULL != pstDoc)
  {
    const char *pcCard = dm_json_str(dm_json_doc_root(pstDoc), "/card_json", "");
    pstJ->uSerCardLen = strlen(pcCard);
    pstCardDoc = dm_json_read(pcCard, pstJ->uSerCardLen, 0u, &iErr);
    if (NULL != pstCardDoc)
    {
      pstJ->bSerCardValid = DM_TRUE;
      dm_json_doc_free(pstCardDoc);
    }
    dm_json_doc_free(pstDoc);
  }
  dm_free_tag(pcSer);

  /* 注入 511B 截断残片、标量与 NULL 到既有 msg_uid，不得破坏原合法 card_json */
  {
    const char *apcBad[3] = {
        "{\"msg_uid\":\"%s\",\"conv_uid\":\"conv-bf659-a\",\"conv_seq\":1,"
        "\"sender_type\":\"system\",\"msg_kind\":\"session_handoff\",\"body_text\":\"x\","
        "\"card_json\":\"{\\\"kind\\\":\\\"handoff\\\",\\\"summary\\\":\\\"truncated_511\","
        "\"status\":\"done\",\"updated_ms\":9999999999999}",
        "{\"msg_uid\":\"%s\",\"conv_uid\":\"conv-bf659-a\",\"conv_seq\":1,"
        "\"sender_type\":\"system\",\"msg_kind\":\"session_handoff\",\"body_text\":\"x\","
        "\"card_json\":\"12345\",\"status\":\"done\",\"updated_ms\":9999999999999}",
        "{\"msg_uid\":\"%s\",\"conv_uid\":\"conv-bf659-a\",\"conv_seq\":1,"
        "\"sender_type\":\"system\",\"msg_kind\":\"session_handoff\",\"body_text\":\"x\","
        "\"status\":\"done\",\"updated_ms\":9999999999999}"};
    char acPayload[1024];
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < 3u; u32I++)
    {
      (void)snprintf(acPayload, sizeof(acPayload), apcBad[u32I], pstJ->acMsgUid);
      iRc = pstEnt->stReg.pfApply(pstDb, pstJ->acMsgUid, acPayload, pstEnt->stReg.pvCtx);
      if (DM_OK != iRc)
        return iRc;
    }
    /* 新行注入残片应安全落盘 "{}" */
    (void)snprintf(acPayload, sizeof(acPayload), apcBad[0], pstJ->acNewUid);
    iRc = pstEnt->stReg.pfApply(pstDb, pstJ->acNewUid, acPayload, pstEnt->stReg.pvCtx);
    if (DM_OK != iRc)
      return iRc;
  }

  if (DM_OK == dm_db_prep(pstDb, "SELECT card_json FROM chat_msg WHERE msg_uid=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pstJ->acMsgUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
      bf_str_copy(pstJ->acCardAfterBad, sizeof(pstJ->acCardAfterBad), dm_db_col_text(pstS, 0));
    dm_db_finalize(pstS);
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT card_json FROM chat_msg WHERE msg_uid=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pstJ->acNewUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
      bf_str_copy(pstJ->acCardNewRow, sizeof(pstJ->acCardNewRow), dm_db_col_text(pstS, 0));
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

static void db_run_sync_ser_apply_done(dm_in int iRc, dm_io void *pvUser)
{
  sync_ser_apply_job_st *pstJ = (sync_ser_apply_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

typedef struct seed_job
{
  int iPending;
  int iRc;
} seed_job_st;

static int db_seed_fixture(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pvUser;
  int64 i64Now = bf_now_utc_ms();
  char acSql[2048];
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id, proj_uid, name, created_ms, updated_ms) "
      "VALUES(1, 'proj-bf659', 'BF659Proj', %lld, %lld);"
      "INSERT INTO chat_bot(id, bot_uid, proj_id, name, exec_device_id, created_ms, updated_ms) "
      "VALUES(10, 'bot-bf659-a', 1, 'CoreA', 'dev-local', %lld, %lld),"
      "(11, 'bot-bf659-peer', 1, 'PeerB', 'dev-local', %lld, %lld);"
      "INSERT INTO chat_conv(id, conv_uid, proj_id, kind, title, created_ms, updated_ms) "
      "VALUES(100, 'conv-bf659-a', 1, 'dm_human', 'ConvA', %lld, %lld),"
      "(101, 'conv-bf659-b', 1, 'dm_bot', 'ConvB', %lld, %lld);"
      "INSERT INTO chat_conv_member(conv_id, bot_id, joined_ms) "
      "VALUES(100, 10, %lld), (101, 10, %lld), (101, 11, %lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now);
  return dm_db_exec(pstDb, acSql);
}

static void db_seed_done(dm_in int iRc, dm_io void *pvUser)
{
  seed_job_st *pstJ = (seed_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static bool_t g_bMockRetiring = DM_FALSE;
static int64 g_i64MockRetireBot = 0;
static uint32 g_u32DispatchCnt = 0u;
static int64 g_i64LastDispatchedConv = 0;

static bool_t mock_bot_is_retiring(dm_in int64 i64BotID)
{
  return ((DM_TRUE == g_bMockRetiring) && (i64BotID == g_i64MockRetireBot)) ? DM_TRUE : DM_FALSE;
}

static void on_dispatch_spy(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvUser)
{
  (void)pvUser;
  if (NULL != pstOut)
  {
    g_u32DispatchCnt++;
    g_i64LastDispatchedConv = pstOut->i64ConvID;
  }
}

static bool_t is_valid_utf8(dm_in const char *pcS, dm_in size_t uLen)
{
  size_t uI = 0u;
  while (uI < uLen)
  {
    unsigned char u8C = (unsigned char)pcS[uI];
    if (u8C < 0x80u)
    {
      uI += 1u;
    }
    else if ((u8C & 0xE0u) == 0xC0u)
    {
      if ((uI + 1u >= uLen) || (((unsigned char)pcS[uI + 1u] & 0xC0u) != 0x80u))
        return DM_FALSE;
      uI += 2u;
    }
    else if ((u8C & 0xF0u) == 0xE0u)
    {
      if ((uI + 2u >= uLen) || (((unsigned char)pcS[uI + 1u] & 0xC0u) != 0x80u) ||
          (((unsigned char)pcS[uI + 2u] & 0xC0u) != 0x80u))
        return DM_FALSE;
      uI += 3u;
    }
    else if ((u8C & 0xF8u) == 0xF0u)
    {
      if ((uI + 3u >= uLen) || (((unsigned char)pcS[uI + 1u] & 0xC0u) != 0x80u) ||
          (((unsigned char)pcS[uI + 2u] & 0xC0u) != 0x80u) ||
          (((unsigned char)pcS[uI + 3u] & 0xC0u) != 0x80u))
        return DM_FALSE;
      uI += 4u;
    }
    else
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

int main(void)
{
  char acDir[256];
  char acDb[320];
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stHooks;
  bf_api_acp_hooks_st stAcp;
  dfx_cap_st stDfx;
  seed_job_st stSeed;
  int64 i64HandoffMsgID = 0;
  char acHandoffUid[BF_CHAT_UID_CAP] = "";
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  (void)snprintf(acDir, sizeof(acDir), "/tmp/bf659_660_test_%d", (int)getpid());
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755u), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/chat.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(
      bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-local", .u32DebounceMs = 50u}),
      DM_OK);
  memset(&stWs, 0, sizeof(stWs));
  stWs.pcLocalDeviceID = "dev-local";
  stWs.pcLocalOs = dm_os_platform_tag();
  stWs.pcBackupDir = acDir;
  bf_ws_wire_default_hooks(&stWs);
  ASSERT_EQ(bf_biz_workspace_init(&stWs), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "dev-local";
  bf_chat_wire_default_hooks(&stHooks);
  stHooks.pfOnDispatch = on_dispatch_spy;
  ASSERT_EQ(bf_biz_chat_init(&stHooks), DM_OK);
  memset(&stAcp, 0, sizeof(stAcp));
  stAcp.pcDataDir = acDir;
  ASSERT_EQ(bf_api_acp_init(&stAcp), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stDfx, 0, sizeof(stDfx));
  bf_dfx_log_set_sink(on_dfx_line, &stDfx);

  memset(&stSeed, 0, sizeof(stSeed));
  stSeed.iPending = 1;
  ASSERT_EQ(dm_db_submit(db_seed_fixture, db_seed_done, &stSeed), DM_OK);
  pump_until(&stSeed.iPending, 2000u);
  ASSERT_EQ(stSeed.iRc, DM_OK);
  bf_chat__cache_upsert(10, "bot-bf659-a", 1, "dev-local", 1, "codex");
  bf_chat__cache_upsert(11, "bot-bf659-peer", 1, "dev-local", 1, "codex");

  /* TC-BF659-01: 3,500B 含中文与引号 session_handoff 落库 card_json 100% 合法对象 JSON */
  {
    char acSum[3600];
    size_t uPos = 0u;
    bf_chat_handoff_trigger_in_st stIn;
    handoff_wait_st stW;
    db_check_msg_st stChk;
    dm_json_doc_t *pstDoc = NULL;
    int iErr = DM_OK;

    while (uPos + 80u < 3500u)
    {
      int iN = snprintf(acSum + uPos, sizeof(acSum) - uPos,
                        "阶段记录 \"%u\"：中文交接摘要 S3 R2 PASS 保持完整引号与结构。\n",
                        (unsigned)uPos);
      if (iN <= 0)
        break;
      uPos += (size_t)iN;
    }
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64BotID = 10;
    stIn.i64ConvID = 100;
    stIn.pcReasonOpt = "manual";
    stIn.pcModeOpt = "self_write";
    stIn.pcSelfSummaryOpt = acSum;
    stIn.bManual = DM_TRUE;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_handoff_trigger(&stIn, on_handoff_done, &stW), DM_OK);
    pump_until(&stW.iPending, 3000u);
    ASSERT_EQ(stW.iRc, DM_OK);
    ASSERT_TRUE(stW.stOut.i64MsgID > 0);
    i64HandoffMsgID = stW.stOut.i64MsgID;

    memset(&stChk, 0, sizeof(stChk));
    stChk.iPending = 1;
    stChk.i64MsgID = i64HandoffMsgID;
    ASSERT_EQ(dm_db_submit(db_read_msg_card, db_read_msg_card_done, &stChk), DM_OK);
    pump_until(&stChk.iPending, 2000u);
    ASSERT_EQ(stChk.iRc, DM_OK);
    ASSERT_TRUE(strlen(stChk.acCard) > 2500u);
    pstDoc = dm_json_read(stChk.acCard, strlen(stChk.acCard), 0u, &iErr);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_EQ(strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/kind", ""), "handoff"), 0);
    ASSERT_TRUE(strlen(dm_json_str(dm_json_doc_root(pstDoc), "/summary", "")) > 2400u);
    dm_json_doc_free(pstDoc);
    bf_str_copy(acHandoffUid, sizeof(acHandoffUid), stChk.acMsgUid);
    ASSERT_TRUE(DM_TRUE == dfx_has(&stDfx, "HANDOFF_COMMIT", "mode="));
  }

  /* TC-BF659-02: M3 msg_ser >2300B 零截断 + msg_apply 拒收 NULL/标量/511B 残片 */
  {
    sync_ser_apply_job_st stSJ;
    dm_json_doc_t *pstDoc = NULL;
    int iErr = DM_OK;

    memset(&stSJ, 0, sizeof(stSJ));
    stSJ.iPending = 1;
    bf_str_copy(stSJ.acMsgUid, sizeof(stSJ.acMsgUid), acHandoffUid);
    bf_str_copy(stSJ.acNewUid, sizeof(stSJ.acNewUid), "msg-bf659-bad-new");
    ASSERT_EQ(dm_db_submit(db_run_sync_ser_apply, db_run_sync_ser_apply_done, &stSJ), DM_OK);
    pump_until(&stSJ.iPending, 3000u);
    ASSERT_EQ(stSJ.iRc, DM_OK);
    ASSERT_TRUE(stSJ.uSerCardLen > 2300u);
    ASSERT_EQ(stSJ.bSerCardValid, DM_TRUE);
    ASSERT_TRUE(strlen(stSJ.acCardAfterBad) > 2300u);
    pstDoc = dm_json_read(stSJ.acCardAfterBad, strlen(stSJ.acCardAfterBad), 0u, &iErr);
    ASSERT_TRUE(NULL != pstDoc);
    dm_json_doc_free(pstDoc);
    ASSERT_EQ(strcmp(stSJ.acCardNewRow, "{}"), 0);
  }

  /* TC-BF659-03: 跨 4096B 摘要与 6144B [RECOVERY_SUMMARY] 0 非法 UTF-8 / 0 单词腰斩 */
  {
    char acLong[4600];
    size_t uPos = 0u;
    size_t uTrim = 0u;
    char *pcPre = NULL;
    size_t uPreLen = 0u;
    bf_chat_handoff_trigger_in_st stIn;
    handoff_wait_st stW;

    while (uPos + 40u < 4088u)
    {
      int iN = snprintf(acLong + uPos, sizeof(acLong) - uPos, "项目进展记录条目-%04u 中文验证。\n",
                        (unsigned)uPos);
      if (iN <= 0)
        break;
      uPos += (size_t)iN;
    }
    (void)snprintf(acLong + uPos, sizeof(acLong) - uPos, "Final verdict S3 R2 PASS complete!");
    uTrim = bf_handoff__safe_trim_boundary(acLong, strlen(acLong), uPos + 23u);
    ASSERT_TRUE(DM_TRUE == is_valid_utf8(acLong, uTrim));
    /* 不得把 "S3 R2 PASS" 腰斩为 "S3 R2 PAS" */
    ASSERT_TRUE((uTrim <= uPos + 23u) &&
                ((uTrim < 3u) || (0 != memcmp(acLong + uTrim - 3u, "PAS", 3u))));

    memset(&stIn, 0, sizeof(stIn));
    stIn.i64BotID = 10;
    stIn.i64ConvID = 100;
    stIn.pcReasonOpt = "manual";
    stIn.pcModeOpt = "self_write";
    stIn.pcSelfSummaryOpt = acLong;
    stIn.bManual = DM_TRUE;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ(bf_chat_handoff_trigger(&stIn, on_handoff_done, &stW), DM_OK);
    pump_until(&stW.iPending, 3000u);
    ASSERT_EQ(stW.iRc, DM_OK);

    pcPre = (char *)dm_malloc_tag(BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u, DM_MEM_TAG_SCENARIO);
    ASSERT_TRUE(NULL != pcPre);
    ASSERT_EQ(bf_chat_take_postcompact_preamble(10, 100, pcPre, BF_CHAT_RECOVERY_PREAMBLE_MAX + 1u,
                                                &uPreLen),
              DM_OK);
    ASSERT_TRUE(uPreLen > 3200u);
    ASSERT_TRUE(uPreLen <= BF_CHAT_RECOVERY_PREAMBLE_MAX);
    ASSERT_TRUE(DM_TRUE == is_valid_utf8(pcPre, uPreLen));
    ASSERT_TRUE(NULL == strstr(pcPre, "S3 R2 PAS\n"));
    dm_free_tag(pcPre);
  }

  /* TC-BF660-01: bBotRetiring=TRUE 期间跨会话 conv_B dm_bot 暂缓合并，handoff_done 跨会话排空 */
  {
    bf_chat_msg_send_in_st stSend;
    send_wait_st stSW;
    bf_chat_handoff_trigger_in_st stIn;
    handoff_wait_st stHW;

    bf_chat_set_bot_retiring_hook(mock_bot_is_retiring);
    g_i64MockRetireBot = 10;
    g_bMockRetiring = DM_TRUE;
    g_u32DispatchCnt = 0u;
    g_i64LastDispatchedConv = 0;

    memset(&stSend, 0, sizeof(stSend));
    stSend.i64ConvID = 101;
    stSend.pcSenderType = "bot";
    stSend.i64SenderBotID = 11;
    stSend.pcBodyText = "cross-conv dm_bot wake during silent retire";
    memset(&stSW, 0, sizeof(stSW));
    stSW.iPending = 1;
    ASSERT_EQ(bf_chat_msg_send(&stSend, on_send_done, &stSW), DM_OK);
    pump_until(&stSW.iPending, 3000u);
    ASSERT_EQ(stSW.iRc, DM_OK);
    pump_ms(30u);
    /* 静默退场期间不得触发派发或打断 */
    ASSERT_EQ(g_u32DispatchCnt, 0u);

    /* 静默摘要完成 -> 清除退场态并触发 handoff_done(bAllowAny=TRUE) 自动跨会话排空 conv_B(101) */
    g_bMockRetiring = DM_FALSE;
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64BotID = 10;
    stIn.i64ConvID = 100;
    stIn.pcReasonOpt = "compact_red";
    stIn.pcModeOpt = "passive_retire";
    stIn.pcSelfSummaryOpt = "silent retire summary complete";
    memset(&stHW, 0, sizeof(stHW));
    stHW.iPending = 1;
    ASSERT_EQ(bf_chat_handoff_trigger(&stIn, on_handoff_done, &stHW), DM_OK);
    pump_until(&stHW.iPending, 3000u);
    ASSERT_EQ(stHW.iRc, DM_OK);
    pump_ms(80u);
    ASSERT_TRUE(g_u32DispatchCnt >= 1u);
    ASSERT_EQ(g_i64LastDispatchedConv, 101);
    bf_chat_mailbox_mark_idle(10, 0);
  }

  /* TC-BF660-02 & TC-BF660-03: 竞态 nonhuman_race_fallback 与 dm_human human_interrupt 锚点 */
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[0];
    bf_chat_rt_snap_st stSnap;
    bf_chat_mb_admit_out_st stAdmit;

    bf_chat_set_bot_retiring_hook(bf_acp_bot_is_retiring);
    memset(pstS, 0, sizeof(*pstS));
    pstS->bUsed = DM_TRUE;
    pstS->u32SlotID = 1u;
    pstS->i64BotID = 10;
    pstS->i64ConvID = 100;
    pstS->bSilentRetireTurn = DM_TRUE;
    bf_str_copy(pstS->acRetireReason, sizeof(pstS->acRetireReason), "compact_red");

    /* 主线程快照采样 bBotRetiring=TRUE；人类发话(HUMAN_SEND)必须放行 LAUNCH */
    bf_chat__snap_capture(&stSnap, 10);
    ASSERT_EQ(bf_chat__snap_bot_retiring(&stSnap, 10), DM_TRUE);
    ASSERT_EQ(bf_chat_mailbox_admit_db(NULL, &stSnap, 10, 100, BF_MB_INTENT_SYSTEM_WAKEUP, NULL,
                                       bf_now_utc_ms(), &stAdmit),
              DM_OK);
    ASSERT_EQ(stAdmit.eAction, BF_MB_ACT_COALESCE_UNREAD);
    ASSERT_EQ(bf_chat_mailbox_admit_db(NULL, &stSnap, 10, 100, BF_MB_INTENT_HUMAN_SEND, NULL,
                                       bf_now_utc_ms(), &stAdmit),
              DM_OK);
    ASSERT_EQ(stAdmit.eAction, BF_MB_ACT_LAUNCH);

    /* TC-BF660-02: 非人类竞态穿透 -> nonhuman_race_fallback 安全清槽 */
    stDfx.u32Count = 0u;
    bf_acp_handoff_on_runner_start(10, 101, "dm_bot");
    ASSERT_EQ(pstS->bSilentRetireTurn, DM_FALSE);
    ASSERT_TRUE(DM_TRUE == dfx_has(&stDfx, "HANDOFF_FALLBACK", "cause=nonhuman_race_fallback"));
    pump_ms(50u);

    /* TC-BF660-03: 人类抢占 -> human_interrupt + HANDOFF_FALLBACK DFX */
    pstS->bUsed = DM_TRUE;
    pstS->bSilentRetireTurn = DM_TRUE;
    stDfx.u32Count = 0u;
    bf_acp_handoff_on_runner_start(10, 100, "dm_human");
    ASSERT_EQ(pstS->bSilentRetireTurn, DM_FALSE);
    ASSERT_TRUE(DM_TRUE == dfx_has(&stDfx, "HANDOFF_FALLBACK", "cause=human_interrupt"));
    pump_ms(50u);
    pstS->bUsed = DM_FALSE;
  }

  bf_dfx_log_set_sink(NULL, NULL);
  bf_api_acp_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  pump_ms(30u);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
    dm_mem_dump();
  ASSERT_EQ(uLeaked, 0u);
  (void)printf("[PASS] test_bf659_bf660_handoff (6/6 TCs, leaked_bytes=%zu)\n", uLeaked);
  return 0;
}
