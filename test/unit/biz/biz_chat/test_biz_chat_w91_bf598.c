/**
 ******************************************************************************
 * @file    test_biz_chat_w91_bf598.c
 * @brief   W9.1 BF-598 专项单测（TC-W91-598-C1 / C2）：
 *          - Migration #7 覆盖索引 idx_chat_turn_bot_done 存在性校验；
 *          - 同 Bot 跨 dm_human / dm_bot / named_group 取最大 done.finished_ms，
 *            严格排除 aborted / error 与他 Bot 回合污染；
 *          - 新 Bot 无 done 回合返回 0；
 *          - 空正文 done 回合写入 finished_ms 并同步推进 push_presence_set，
 *            后续 aborted 回合绝不覆盖此前权威完成时间；
 *          - 退出断言 dm_mem_leaked_bytes() == 0。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "biz/chat/bf_biz_chat.h"
#include "svc/push/bf_svc_push.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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

static void wait_until_zero(const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void make_temp_dir(char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ_INT(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8Rand, 0, sizeof(au8Rand));
  ASSERT_EQ_INT(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf_w91_bf598_%u_%02x%02x%02x%02x", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  ASSERT_EQ_INT(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

typedef struct bot_create_wait
{
  int iPending;
  int iRc;
  bf_chat_bot_create_out_st stOut;
} bot_create_wait_st;

static void on_bot_create(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                          dm_io void *pvUser)
{
  bot_create_wait_st *pstW = (bot_create_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct id_wait
{
  int iPending;
  int iRc;
  int64 i64ID;
} id_wait_st;

static void on_id(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvUser)
{
  id_wait_st *pstW = (id_wait_st *)pvUser;
  (void)pcUid;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  pstW->iPending = 0;
}

typedef struct bot_get_wait
{
  int iPending;
  int iRc;
  bf_chat_bot_st stBot;
} bot_get_wait_st;

static void on_bot_get(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot, dm_io void *pvUser)
{
  bot_get_wait_st *pstW = (bot_get_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstBot)
  {
    pstW->stBot = *pstBot;
  }
  pstW->iPending = 0;
}

typedef struct bot_list_wait
{
  int iPending;
  int iRc;
  uint32 u32Count;
  bf_chat_bot_st astBots[8];
} bot_list_wait_st;

static void on_bot_list(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots, dm_in uint32 u32Count,
                        dm_io void *pvUser)
{
  bot_list_wait_st *pstW = (bot_list_wait_st *)pvUser;
  uint32 u32Cp = (u32Count < 8u) ? u32Count : 8u;
  pstW->iRc = iRc;
  pstW->u32Count = u32Count;
  if ((NULL != pastBots) && (u32Cp > 0u))
  {
    memcpy(pstW->astBots, pastBots, u32Cp * sizeof(bf_chat_bot_st));
  }
  pstW->iPending = 0;
}

typedef struct send_wait
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} send_wait_st;

static void on_send(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut, dm_io void *pvUser)
{
  send_wait_st *pstW = (send_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct seed_turns_job
{
  int iPending;
  int iRc;
  int64 i64ProjID;
  int64 i64BotA;
  int64 i64BotB;
  int64 i64DmHumanConv;
  int64 i64DmBotConv;
  int64 i64GroupConv;
  bool_t bIdxFound;
} seed_turns_job_st;

static int insert_one_turn(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_in int64 i64ProjID,
                           dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in const char *pcStatus,
                           dm_in int64 i64FinMs)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(
      pstDb,
      "INSERT INTO chat_turn (turn_uid, proj_id, conv_id, bot_id, exec_device_id, bind_epoch, "
      " trigger_by, chain_depth, chain_count, status, started_ms, finished_ms) "
      "VALUES (?1, ?2, ?3, ?4, 'dev_local', 1, 'human', 0, 0, ?5, ?6, ?7);",
      &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  (void)dm_db_bind_int64(pstS, 2, i64ProjID);
  (void)dm_db_bind_int64(pstS, 3, i64ConvID);
  (void)dm_db_bind_int64(pstS, 4, i64BotID);
  (void)dm_db_bind_text(pstS, 5, pcStatus, -1);
  (void)dm_db_bind_int64(pstS, 6, i64FinMs - 100);
  (void)dm_db_bind_int64(pstS, 7, i64FinMs);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  return iRc;
}

static int seed_turns_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  seed_turns_job_st *pstJ = (seed_turns_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT COUNT(*) FROM sqlite_master "
                          "WHERE type='index' AND name='idx_chat_turn_bot_done';",
                          &pstS))
  {
    if ((DM_DB_ROW == dm_db_step(pstS)) && (dm_db_col_int(pstS, 0) >= 1))
    {
      pstJ->bIdxFound = DM_TRUE;
    }
    dm_db_finalize(pstS);
  }

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = insert_one_turn(pstDb, "u_dmh_done_1000", pstJ->i64ProjID, pstJ->i64DmHumanConv,
                        pstJ->i64BotA, "done", 1000);
  if (DM_OK == iRc)
  {
    iRc = insert_one_turn(pstDb, "u_dmb_done_5000", pstJ->i64ProjID, pstJ->i64DmBotConv,
                          pstJ->i64BotA, "done", 5000);
  }
  if (DM_OK == iRc)
  {
    iRc = insert_one_turn(pstDb, "u_grp_done_3000", pstJ->i64ProjID, pstJ->i64GroupConv,
                          pstJ->i64BotA, "done", 3000);
  }
  if (DM_OK == iRc)
  {
    iRc = insert_one_turn(pstDb, "u_dmh_aborted_9000", pstJ->i64ProjID, pstJ->i64DmHumanConv,
                          pstJ->i64BotA, "aborted", 9000);
  }
  if (DM_OK == iRc)
  {
    iRc = insert_one_turn(pstDb, "u_dmb_error_9500", pstJ->i64ProjID, pstJ->i64DmBotConv,
                          pstJ->i64BotA, "error", 9500);
  }
  if (DM_OK == iRc)
  {
    iRc = insert_one_turn(pstDb, "u_other_bot_done_12000", pstJ->i64ProjID, pstJ->i64GroupConv,
                          pstJ->i64BotB, "done", 12000);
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

static void seed_turns_db_done(dm_in int iRc, dm_io void *pvUser)
{
  seed_turns_job_st *pstJ = (seed_turns_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int64 create_bot_sync(int64 i64ProjID, const char *pcName, int64 *pi64DmConvOut)
{
  bf_chat_bot_create_in_st stIn;
  bot_create_wait_st stW;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ProjID = i64ProjID;
  stIn.pcName = pcName;
  stIn.pcRole = "coder";
  stIn.pcVendor = "agy";
  stIn.pcExecDeviceID = "dev_local";
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stIn, on_bot_create, &stW), DM_OK);
  wait_until_zero(&stW.iPending);
  ASSERT_EQ_INT(stW.iRc, DM_OK);
  if (NULL != pi64DmConvOut)
  {
    *pi64DmConvOut = stW.stOut.i64DmConvID;
  }
  return stW.stOut.i64BotID;
}

static void test_bf598_c1_cross_conv_max_done(int64 i64ProjID)
{
  int64 i64DmHumanA = 0;
  int64 i64BotA = create_bot_sync(i64ProjID, "BotA", &i64DmHumanA);
  int64 i64BotB = create_bot_sync(i64ProjID, "BotB", NULL);
  int64 ai64Members[2] = {i64BotA, i64BotB};
  bf_chat_conv_create_in_st stCIn;
  id_wait_st stIdW;
  int64 i64DmBotConv = 0;
  int64 i64GroupConv = 0;
  seed_turns_job_st stSeed;
  bot_get_wait_st stGetW;
  bot_list_wait_st stListW;
  uint32 u32I = 0u;
  bool_t bFoundA = DM_FALSE;
  bool_t bFoundB = DM_FALSE;

  memset(&stCIn, 0, sizeof(stCIn));
  stCIn.i64ProjID = i64ProjID;
  stCIn.pcKind = "dm_bot";
  stCIn.pcTitle = "AB";
  stCIn.pi64MemberBotIDs = ai64Members;
  stCIn.u32MemberCount = 2u;
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  i64DmBotConv = stIdW.i64ID;

  stCIn.pcKind = "named_group";
  stCIn.pcTitle = "Grp598";
  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_create(&stCIn, on_id, &stIdW), DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);
  i64GroupConv = stIdW.i64ID;

  memset(&stSeed, 0, sizeof(stSeed));
  stSeed.iPending = 1;
  stSeed.i64ProjID = i64ProjID;
  stSeed.i64BotA = i64BotA;
  stSeed.i64BotB = i64BotB;
  stSeed.i64DmHumanConv = i64DmHumanA;
  stSeed.i64DmBotConv = i64DmBotConv;
  stSeed.i64GroupConv = i64GroupConv;
  ASSERT_EQ_INT(dm_db_submit(seed_turns_db_job, seed_turns_db_done, &stSeed), DM_OK);
  wait_until_zero(&stSeed.iPending);
  ASSERT_EQ_INT(stSeed.iRc, DM_OK);
  ASSERT_TRUE(DM_TRUE == stSeed.bIdxFound);

  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_get(i64BotA, on_bot_get, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, DM_OK);
  ASSERT_EQ_INT(stGetW.stBot.i64LastCompletedAtMs, 5000);

  memset(&stListW, 0, sizeof(stListW));
  stListW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_list(i64ProjID, DM_FALSE, on_bot_list, &stListW), DM_OK);
  wait_until_zero(&stListW.iPending);
  ASSERT_EQ_INT(stListW.iRc, DM_OK);
  for (u32I = 0u; (u32I < stListW.u32Count) && (u32I < 8u); u32I++)
  {
    if (stListW.astBots[u32I].i64ID == i64BotA)
    {
      ASSERT_EQ_INT(stListW.astBots[u32I].i64LastCompletedAtMs, 5000);
      bFoundA = DM_TRUE;
    }
    else if (stListW.astBots[u32I].i64ID == i64BotB)
    {
      ASSERT_EQ_INT(stListW.astBots[u32I].i64LastCompletedAtMs, 12000);
      bFoundB = DM_TRUE;
    }
  }
  ASSERT_TRUE((DM_TRUE == bFoundA) && (DM_TRUE == bFoundB));
  printf("  [PASS] TC-W91-598-C1: idx_chat_turn_bot_done & cross-conv MAX(done.finished_ms)\n");
}

static void test_bf598_c2_new_bot_and_empty_done_turn(int64 i64ProjID)
{
  int64 i64DmConv = 0;
  int64 i64BotC = create_bot_sync(i64ProjID, "BotC", &i64DmConv);
  bot_get_wait_st stGetW;
  bf_chat_msg_send_in_st stMIn;
  send_wait_st stSendW;
  id_wait_st stIdW;
  bf_push_presence_st stPres;
  int64 i64FirstDoneMs = 0;

  /* 新 Bot 无任何 done 回合 -> 0 */
  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_get(i64BotC, on_bot_get, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, DM_OK);
  ASSERT_EQ_INT(stGetW.stBot.i64LastCompletedAtMs, 0);

  /* 空正文 done 回合（纯工具执行结束）-> 仍写入 finished_ms 并通过 push_presence_set 更新 */
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64DmConv;
  stMIn.pcSenderType = "human";
  stMIn.pcBodyText = "run silent tool";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  ASSERT_TRUE(stSendW.stOut.i64TurnID > 0);

  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stSendW.stOut.i64TurnID, i64DmConv, i64BotC, "", "{}", "done",
                                    on_id, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);

  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_get(i64BotC, on_bot_get, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, DM_OK);
  i64FirstDoneMs = stGetW.stBot.i64LastCompletedAtMs;
  ASSERT_TRUE(i64FirstDoneMs > 0);

  memset(&stPres, 0, sizeof(stPres));
  ASSERT_EQ_INT(push_presence_get(i64BotC, &stPres), DM_OK);
  ASSERT_EQ_INT(stPres.eState, BF_BOT_ST_IDLE);
  ASSERT_EQ_INT(stPres.i64LastCompletedAtMs, i64FirstDoneMs);

  /* 后续 aborted 回合绝不覆盖此前 done 完成时间 */
  dm_sleep(5u);
  memset(&stMIn, 0, sizeof(stMIn));
  stMIn.i64ConvID = i64DmConv;
  stMIn.pcSenderType = "human";
  stMIn.pcBodyText = "cancel next";
  memset(&stSendW, 0, sizeof(stSendW));
  stSendW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_msg_send(&stMIn, on_send, &stSendW), DM_OK);
  wait_until_zero(&stSendW.iPending);
  ASSERT_EQ_INT(stSendW.iRc, DM_OK);
  ASSERT_TRUE(stSendW.stOut.i64TurnID > 0);

  memset(&stIdW, 0, sizeof(stIdW));
  stIdW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_turn_finish(stSendW.stOut.i64TurnID, i64DmConv, i64BotC, "cancelled", "{}",
                                    "aborted", on_id, &stIdW),
                DM_OK);
  wait_until_zero(&stIdW.iPending);
  ASSERT_EQ_INT(stIdW.iRc, DM_OK);

  memset(&stGetW, 0, sizeof(stGetW));
  stGetW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_get(i64BotC, on_bot_get, &stGetW), DM_OK);
  wait_until_zero(&stGetW.iPending);
  ASSERT_EQ_INT(stGetW.iRc, DM_OK);
  ASSERT_EQ_INT(stGetW.stBot.i64LastCompletedAtMs, i64FirstDoneMs);

  memset(&stPres, 0, sizeof(stPres));
  ASSERT_EQ_INT(push_presence_get(i64BotC, &stPres), DM_OK);
  ASSERT_EQ_INT(stPres.i64LastCompletedAtMs, i64FirstDoneMs);
  printf("  [PASS] TC-W91-598-C2: new bot=0, empty-body done & aborted non-overwrite\n");
}

int main(void)
{
  char acDir[320];
  char acDbPath[384];
  bf_biz_chat_hooks_st stHooks;
  size_t uLeaked = 0u;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  make_temp_dir(acDir, sizeof(acDir));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/bf598.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "dev_local";
  ASSERT_EQ_INT(bf_biz_chat_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  test_bf598_c1_cross_conv_max_done(59801);
  test_bf598_c2_new_bot_and_empty_done_turn(59802);

  bf_biz_chat_fini();
  bf_svc_push_fini();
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
  printf("[test_biz_chat_w91_bf598] ALL PASSED (dm_mem_leaked_bytes == 0)\n");
  return 0;
}
