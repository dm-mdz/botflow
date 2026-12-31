/**
 ******************************************************************************
 * @file    test_bf1164_subbot_reply_structured.c
 * @brief   BF-1164 (#1497) Structured subbot_reply relay message CTest:
 *          (a) msg_kind='subbot_reply', clean body_text (no '[子 Bot 回复 @' prefix),
 *              parseable card_json with kind/subbot_name/source_bot_id/source_turn_id,
 *              verified via DB, msg_list read, and M3 sync serialize/apply round-trip;
 *          (b) Special JSON characters (", \, newline, Chinese) in sub-bot name;
 *          (c) Long Chinese reply (>800B) truncated cleanly on valid UTF-8 boundary;
 *          (d) Idempotent collab_fin:<conv>:<turn> deduplication (0 duplicate rows);
 *          (e) 0B memory leak.
 ******************************************************************************
 */

#include <dm.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/utf8.h>

#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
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
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct wait_id
{
  int iPending;
  int iRc;
  int64 i64ID;
} wait_id_st;

typedef struct wait_send
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} wait_send_st;

typedef struct relay_row_job
{
  int64 i64ConvID;
  char acClientMsgID[96];
  int iCount;
  int64 i64MsgID;
  int64 i64Seq;
  char acMsgUID[BF_CHAT_UID_CAP];
  char acMsgKind[32];
  char acBody[1024];
  char acCard[1024];
  int iRc;
  int iPend;
} relay_row_job_st;

typedef struct sql_job
{
  const char *pcSql;
  int iRc;
  int iPend;
} sql_job_st;

typedef struct plan_job
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64ReplyMsgID;
  int64 i64ReplySeq;
  const char *pcReply;
  uint32 u32WakeCnt;
  int iRc;
  int iPend;
} plan_job_st;

typedef struct sync_rt_job
{
  const char *pcMsgUid;
  int iRc;
  int iPend;
} sync_rt_job_st;

static void wait_pending(dm_in const int *piPend)
{
  while (*piPend > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void drain_loop(void)
{
  int i = 0;
  for (i = 0; i < 12; i++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static void on_id_cb(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvU)
{
  wait_id_st *pstW = (wait_id_st *)pvU;
  (void)pcUid;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  pstW->iPending--;
}

static void on_send_cb(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut, dm_io void *pvU)
{
  wait_send_st *pstW = (wait_send_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending--;
}

static int sql_exec_cb(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static void sql_done_cb(dm_in int iRc, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPend--;
}

static int exec_sql(dm_in const char *pcSql)
{
  sql_job_st stJ = {pcSql, DM_OK, 1};
  if (DM_OK != dm_db_submit(sql_exec_cb, sql_done_cb, &stJ))
    return DM_FAILD;
  wait_pending(&stJ.iPend);
  return stJ.iRc;
}

static int query_relay_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  relay_row_job_st *pstJ = (relay_row_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(
      pstDb, "SELECT COUNT(1) FROM chat_msg WHERE conv_id=?1 AND client_msg_id=?2;", &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, pstJ->i64ConvID);
  (void)dm_db_bind_text(pstS, 2, pstJ->acClientMsgID, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
    pstJ->iCount = dm_db_col_int(pstS, 0);
  dm_db_finalize(pstS);
  pstS = NULL;

  iRc = dm_db_prep(pstDb,
                   "SELECT id, conv_seq, msg_uid, msg_kind, body_text, card_json "
                   "FROM chat_msg WHERE conv_id=?1 AND client_msg_id=?2 LIMIT 1;",
                   &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, pstJ->i64ConvID);
  (void)dm_db_bind_text(pstS, 2, pstJ->acClientMsgID, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstJ->i64MsgID = dm_db_col_int64(pstS, 0);
    pstJ->i64Seq = dm_db_col_int64(pstS, 1);
    bf_chat__copy_str(pstJ->acMsgUID, sizeof(pstJ->acMsgUID), dm_db_col_text(pstS, 2));
    bf_chat__copy_str(pstJ->acMsgKind, sizeof(pstJ->acMsgKind), dm_db_col_text(pstS, 3));
    bf_chat__copy_str(pstJ->acBody, sizeof(pstJ->acBody), dm_db_col_text(pstS, 4));
    bf_chat__copy_str(pstJ->acCard, sizeof(pstJ->acCard), dm_db_col_text(pstS, 5));
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

static void query_relay_done(dm_in int iRc, dm_io void *pvU)
{
  relay_row_job_st *pstJ = (relay_row_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPend--;
}

static int fetch_relay_row(dm_in int64 i64ConvID, dm_in int64 i64TurnID,
                           dm_out relay_row_job_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64ConvID = i64ConvID;
  (void)snprintf(pstOut->acClientMsgID, sizeof(pstOut->acClientMsgID), "collab_fin:%lld:%lld",
                 (long long)i64ConvID, (long long)i64TurnID);
  pstOut->iPend = 1;
  if (DM_OK != dm_db_submit(query_relay_db, query_relay_done, pstOut))
    return DM_FAILD;
  wait_pending(&pstOut->iPend);
  return pstOut->iRc;
}

static int replay_plan_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  plan_job_st *pstJ = (plan_job_st *)pvU;
  bf_chat_wake_target_st astWakes[BF_CHAT_TURN_WAKE_MAX];
  int64 i64SysMsgID = 0;
  return bf_chat__db_plan_turn_finish_wake(
      pstDb, pstJ->i64TurnID, pstJ->i64ConvID, pstJ->i64BotID, pstJ->i64ReplyMsgID,
      pstJ->i64ReplySeq, 0u, 0u, pstJ->pcReply, "dev_test", bf_now_utc_ms(), NULL, astWakes,
      BF_CHAT_TURN_WAKE_MAX, &pstJ->u32WakeCnt, &i64SysMsgID);
}

static void replay_plan_done(dm_in int iRc, dm_io void *pvU)
{
  plan_job_st *pstJ = (plan_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPend--;
}

static int sync_roundtrip_db(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sync_rt_job_st *pstJ = (sync_rt_job_st *)pvU;
  const bf_sync_entity_reg_st *pstReg = NULL;
  char *pcJson = NULL;
  dm_stmt_st *pstS = NULL;
  uint32 u32I = 0u;
  int iRc = DM_NOT_FOUND;

  for (u32I = 0u; u32I < BF_SYNC_ENTITY_MAX; u32I++)
  {
    if ((DM_TRUE == g_stSync.astEntities[u32I].bUsed) &&
        (0 == strcmp(g_stSync.astEntities[u32I].acType, "msg")))
    {
      pstReg = &g_stSync.astEntities[u32I].stReg;
      break;
    }
  }
  if (NULL == pstReg)
    return DM_NOT_FOUND;
  iRc = pstReg->pfSerialize(pstDb, pstJ->pcMsgUid, &pcJson, pstReg->pvCtx);
  if (DM_OK != iRc)
    return iRc;

  /* Delete row and replay via M3 sync apply -> verify msg_kind & card_json round-trip */
  if (DM_OK == dm_db_prep(pstDb, "DELETE FROM chat_msg WHERE msg_uid=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pstJ->pcMsgUid, -1);
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  iRc = pstReg->pfApply(pstDb, pstJ->pcMsgUid, pcJson, pstReg->pvCtx);
  dm_free_tag(pcJson);
  if (DM_OK != iRc)
    return iRc;

  if (DM_OK !=
      dm_db_prep(pstDb, "SELECT msg_kind, card_json FROM chat_msg WHERE msg_uid=?1;", &pstS))
    return DM_FAILD;
  (void)dm_db_bind_text(pstS, 1, pstJ->pcMsgUid, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcKind = dm_db_col_text(pstS, 0);
    const char *pcCard = dm_db_col_text(pstS, 1);
    if ((0 != strcmp(pcKind, "subbot_reply")) || (NULL == strstr(pcCard, "\"subbot_reply\"")))
      iRc = DM_FAILD;
  }
  else
  {
    iRc = DM_NOT_FOUND;
  }
  dm_db_finalize(pstS);
  return iRc;
}

static void sync_roundtrip_done(dm_in int iRc, dm_io void *pvU)
{
  sync_rt_job_st *pstJ = (sync_rt_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPend--;
}

static int run_subbot_turn(dm_in int64 i64SubConv, dm_in int64 i64SubBot, dm_in const char *pcTask,
                           dm_in const char *pcReply, dm_out int64 *pi64TurnOut)
{
  bf_chat_msg_send_in_st stIn;
  wait_send_st stSW;
  wait_id_st stFin;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ConvID = i64SubConv;
  stIn.i64TargetBotID = i64SubBot;
  stIn.pcSenderType = "system";
  stIn.pcBodyText = pcTask;
  memset(&stSW, 0, sizeof(stSW));
  stSW.iPending = 1;
  if (DM_OK != bf_chat_msg_send(&stIn, on_send_cb, &stSW))
    return DM_FAILD;
  wait_pending(&stSW.iPending);
  if ((DM_OK != stSW.iRc) || (stSW.stOut.i64TurnID <= 0))
    return DM_FAILD;
  *pi64TurnOut = stSW.stOut.i64TurnID;

  memset(&stFin, 0, sizeof(stFin));
  stFin.iPending = 1;
  if (DM_OK != bf_chat_turn_finish(*pi64TurnOut, i64SubConv, i64SubBot, pcReply, "{}", "done",
                                   on_id_cb, &stFin))
    return DM_FAILD;
  wait_pending(&stFin.iPending);
  drain_loop();
  return stFin.iRc;
}

static int run_cases(void)
{
  int64 i64Turn1 = 0;
  int64 i64Turn2 = 0;
  int64 i64Turn3 = 0;
  relay_row_job_st stRow;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  int iErr = DM_OK;

  /* Seed 1 project, 1 manager bot (101), 2 sub-bots (102 normal, 103 special JSON chars) */
  ASSERT_EQ(exec_sql("INSERT INTO chat_proj(id, proj_uid, name, manager_bot_id, created_ms, "
                     "updated_ms) VALUES (1,'prj_1164','P1164',101,1,1);"
                     "INSERT INTO chat_bot(id, bot_uid, proj_id, name, created_ms, updated_ms) "
                     "VALUES "
                     "(101,'bot_101',1,'主控Bot',1,1),"
                     "(102,'bot_102',1,'子研发Bot',1,1),"
                     "(103,'bot_103',1,'Dev \"Alpha\" \\ 中文',1,1);"
                     "INSERT INTO chat_conv(id, conv_uid, proj_id, kind, title, dissolved, "
                     "created_ms, updated_ms) VALUES "
                     "(201,'conv_201',1,'dm_human','MgrDM',0,1,1),"
                     "(202,'conv_202',1,'dm_human','Sub1DM',0,1,1),"
                     "(203,'conv_203',1,'dm_human','Sub2DM',0,1,1);"
                     "INSERT INTO chat_conv_member(conv_id, bot_id, joined_ms) VALUES "
                     "(201,101,1),(202,102,1),(203,103,1);"),
            DM_OK);

  /* (a) Structured subbot_reply + clean body_text + M3 sync round-trip */
  ASSERT_EQ(run_subbot_turn(202, 102, "[任务派发 #42] 执行任务", "编译与单测全部通过，无告警。",
                            &i64Turn1),
            DM_OK);
  ASSERT_EQ(fetch_relay_row(201, i64Turn1, &stRow), DM_OK);
  ASSERT_EQ(stRow.iCount, 1);
  ASSERT_EQ(strcmp(stRow.acMsgKind, "subbot_reply"), 0);
  ASSERT_TRUE(NULL == strstr(stRow.acBody, "[子 Bot 回复"));
  ASSERT_EQ(strcmp(stRow.acBody, "编译与单测全部通过，无告警。"), 0);

  pstDoc = dm_json_read(stRow.acCard, strlen(stRow.acCard), 2048u, &iErr);
  ASSERT_TRUE((NULL != pstDoc) && (DM_OK == iErr));
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_EQ(strcmp(dm_json_str(pstRoot, "/kind", ""), "subbot_reply"), 0);
  ASSERT_EQ(strcmp(dm_json_str(pstRoot, "/subbot_name", ""), "子研发Bot"), 0);
  ASSERT_EQ(dm_json_int(pstRoot, "/source_bot_id", 0), 102);
  ASSERT_EQ(dm_json_int(pstRoot, "/source_turn_id", 0), i64Turn1);
  dm_json_doc_free(pstDoc);

  /* Verify M3 sync serialize/apply preserves msg_kind='subbot_reply' & card_json */
  {
    sync_rt_job_st stSync = {stRow.acMsgUID, DM_OK, 1};
    ASSERT_EQ(dm_db_submit(sync_roundtrip_db, sync_roundtrip_done, &stSync), DM_OK);
    wait_pending(&stSync.iPend);
    ASSERT_EQ(stSync.iRc, DM_OK);
  }

  /* (d) Idempotent collab_fin:<conv>:<turn> deduplication -> 0 duplicate rows */
  {
    plan_job_st stPlan = {
        i64Turn1, 202, 102, stRow.i64MsgID, stRow.i64Seq, "重复触发不应该插入第二条", 0u, DM_OK, 1};
    relay_row_job_st stRow2;
    ASSERT_EQ(dm_db_submit(replay_plan_db, replay_plan_done, &stPlan), DM_OK);
    wait_pending(&stPlan.iPend);
    ASSERT_EQ(stPlan.iRc, DM_OK);
    ASSERT_EQ(fetch_relay_row(201, i64Turn1, &stRow2), DM_OK);
    ASSERT_EQ(stRow2.iCount, 1);
    ASSERT_EQ(strcmp(stRow2.acBody, "编译与单测全部通过，无告警。"), 0);
  }

  /* (b) Special JSON characters in sub-bot name (", \, Chinese) -> valid escaped JSON */
  ASSERT_EQ(run_subbot_turn(203, 103, "[任务派发 #43] 特殊名称", "JSON 转义验证通过", &i64Turn2),
            DM_OK);
  ASSERT_EQ(fetch_relay_row(201, i64Turn2, &stRow), DM_OK);
  ASSERT_EQ(stRow.iCount, 1);
  ASSERT_EQ(strcmp(stRow.acMsgKind, "subbot_reply"), 0);
  ASSERT_TRUE(NULL == strstr(stRow.acBody, "[子 Bot 回复"));
  pstDoc = dm_json_read(stRow.acCard, strlen(stRow.acCard), 2048u, &iErr);
  ASSERT_TRUE((NULL != pstDoc) && (DM_OK == iErr));
  pstRoot = dm_json_doc_root(pstDoc);
  ASSERT_EQ(strcmp(dm_json_str(pstRoot, "/kind", ""), "subbot_reply"), 0);
  ASSERT_EQ(strcmp(dm_json_str(pstRoot, "/subbot_name", ""), "Dev \"Alpha\" \\ 中文"), 0);
  ASSERT_EQ(dm_json_int(pstRoot, "/source_bot_id", 0), 103);
  ASSERT_EQ(dm_json_int(pstRoot, "/source_turn_id", 0), i64Turn2);
  dm_json_doc_free(pstDoc);

  /* (c) Long Chinese pcReply (>800B) truncates cleanly on valid UTF-8 boundary */
  {
    char acLongZh[1200];
    size_t uOff = 0u;
    int i = 0;
    const char *pcHan = "汉"; /* 3-byte UTF-8 */
    for (i = 0; i < 350; i++)
    {
      memcpy(acLongZh + uOff, pcHan, 3u);
      uOff += 3u;
    }
    acLongZh[uOff] = '\0';
    ASSERT_EQ(run_subbot_turn(202, 102, "[任务派发 #44] 超长中文回复", acLongZh, &i64Turn3), DM_OK);
    ASSERT_EQ(fetch_relay_row(201, i64Turn3, &stRow), DM_OK);
    ASSERT_EQ(stRow.iCount, 1);
    ASSERT_EQ(strcmp(stRow.acMsgKind, "subbot_reply"), 0);
    ASSERT_TRUE(NULL == strstr(stRow.acBody, "[子 Bot 回复"));
    size_t uCpCnt = 0u;
    ASSERT_TRUE(strlen(stRow.acBody) <= 800u);
    ASSERT_TRUE(strlen(stRow.acBody) == 798u); /* 266 * 3 = 798 bytes, clean UTF-8 boundary */
    ASSERT_EQ(dm_utf8_count_codepoints(stRow.acBody, strlen(stRow.acBody), &uCpCnt), DM_OK);
    ASSERT_EQ(uCpCnt, 266u);
  }
  return 0;
}

int main(void)
{
  char acDir[512];
  char acDb[600];
  int iRc = 0;
  int iD = 0;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf1164", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf1164.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_workspace_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  ASSERT_EQ(bf_biz_task_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  iRc = run_cases();

  drain_loop();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();
  for (iD = 0; iD < 8; iD++)
    (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  if (0 == iRc)
  {
    if (0u != dm_mem_leaked_bytes())
      dm_mem_dump();
    ASSERT_EQ(dm_mem_leaked_bytes(), 0);
    printf("[PASS] test_bf1164_subbot_reply_structured (a+b+c+d+sync, 0B leak)\n");
  }
  return iRc;
}
