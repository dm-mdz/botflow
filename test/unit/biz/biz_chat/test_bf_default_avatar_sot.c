/**
 ******************************************************************************
 * @file    test_bf_default_avatar_sot.c
 * @brief   Default Bot Avatar Single-Source-of-Truth 专项单测：
 *          - bf_chat_bot_create 传入 NULL / "" / 空白 / "{}" / " { } " 均落库
 *            BF_CHAT_DEFAULT_AVATAR_JSON 且推送携带同一规范 JSON；
 *          - bf_chat_bot_create 传入自定义 plush JSON 保持原样；
 *          - bf_chat_bot_update(BF_BOT_UPD_AVATAR) 传入 "{}" 或 "" 规范回写默认值；
 *          - 启动回填（bf_biz_chat_init）幂等修复存量 '' / '{}' / ' { } ' 行，
 *            推进 updated_ms 并仅对被回填行触发 sync 通知；二次启动 0 行变更、0 sync；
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

#define ASSERT_EQ_STR(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    const char *_sa = (a);                                                                         \
    const char *_sb = (b);                                                                         \
    if ((NULL == _sa) || (NULL == _sb) || (0 != strcmp(_sa, _sb)))                                 \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__, _sa ? _sa : "(null)",    \
              _sb ? _sb : "(null)");                                                               \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static void wait_until_zero(dm_in const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void make_temp_dir(dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ_INT(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8Rand, 0, sizeof(au8Rand));
  ASSERT_EQ_INT(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf_avatar_sot_%u_%02x%02x%02x%02x", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  ASSERT_EQ_INT(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

typedef struct sync_spy
{
  uint32 u32Count;
  char aacUids[16][BF_CHAT_UID_CAP];
  char acLastPushJson[2048];
} sync_spy_st;

static sync_spy_st g_stSpy;

static int on_sync_change_spy(dm_in const char *pcEntityType, dm_in const char *pcUid,
                              dm_in const char *pcJsonOpt, dm_io void *pvUser)
{
  (void)pcJsonOpt;
  (void)pvUser;
  if ((NULL != pcEntityType) && (0 == strcmp(pcEntityType, "bot")) && (NULL != pcUid))
  {
    if (g_stSpy.u32Count < 16u)
    {
      (void)snprintf(g_stSpy.aacUids[g_stSpy.u32Count], sizeof(g_stSpy.aacUids[0]), "%s", pcUid);
    }
    g_stSpy.u32Count++;
  }
  return DM_OK;
}

static int on_push_emit_spy(dm_in uint16 u16TopicID, dm_in const char *pcKey,
                            dm_in const char *pcJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)pcKey;
  (void)u32Len;
  (void)pvUser;
  if ((BF_CHAT_TOPIC_BOT == u16TopicID) && (NULL != pcJson))
  {
    (void)snprintf(g_stSpy.acLastPushJson, sizeof(g_stSpy.acLastPushJson), "%s", pcJson);
  }
  return DM_OK;
}

static bool_t spy_saw_uid(dm_in const char *pcUid)
{
  uint32 u32I = 0u;
  uint32 u32Lim = (g_stSpy.u32Count < 16u) ? g_stSpy.u32Count : 16u;
  for (u32I = 0u; u32I < u32Lim; u32I++)
  {
    if (0 == strcmp(g_stSpy.aacUids[u32I], pcUid))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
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

typedef struct raw_seed_job
{
  int iPending;
  int iRc;
  int64 i64LegacyTs;
  const char *pcCustomAvatar;
} raw_seed_job_st;

static int seed_legacy_bots_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  raw_seed_job_st *pstJ = (raw_seed_job_st *)pvUser;
  const char *const apcSqls[] = {
      "INSERT INTO chat_bot "
      "(bot_uid, proj_id, role_id, group_id, name, role_name, avatar_json, pinned, hidden, "
      " sort_order, handoff_summary, exec_device_id, bind_epoch, created_ms, updated_ms) "
      "VALUES ('uid-legacy-empty-obj', 99, 0, 0, 'Manager', '', '{}', 0, 0, 0, 1, 'dev-win', 1, "
      "        1700000000000, 1700000000000);",
      "INSERT INTO chat_bot "
      "(bot_uid, proj_id, role_id, group_id, name, role_name, avatar_json, pinned, hidden, "
      " sort_order, handoff_summary, exec_device_id, bind_epoch, created_ms, updated_ms) "
      "VALUES ('uid-legacy-blank', 99, 0, 0, 'BlankBot', '', '   ', 0, 0, 0, 1, 'dev-win', 1, "
      "        1700000000000, 1700000000000);",
      "INSERT INTO chat_bot "
      "(bot_uid, proj_id, role_id, group_id, name, role_name, avatar_json, pinned, hidden, "
      " sort_order, handoff_summary, exec_device_id, bind_epoch, created_ms, updated_ms) "
      "VALUES ('uid-legacy-spaced-obj', 99, 0, 0, 'SpacedBot', '', ' { \t\n } ', 0, 0, 0, 1, "
      "        'dev-win', 1, 1700000000000, 1700000000000);",
  };
  dm_stmt_st *pstS = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  for (u32I = 0u; (DM_OK == iRc) && (u32I < (uint32)ARRAY_SIZE(apcSqls)); u32I++)
  {
    iRc = dm_db_exec(pstDb, apcSqls[u32I]);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(
        pstDb,
        "INSERT INTO chat_bot "
        "(bot_uid, proj_id, role_id, group_id, name, role_name, avatar_json, pinned, hidden, "
        " sort_order, handoff_summary, exec_device_id, bind_epoch, created_ms, updated_ms) "
        "VALUES ('uid-custom-kept', 99, 0, 0, 'CustomBot', '', ?1, 0, 0, 0, 1, 'dev-win', 1, "
        "        ?2, ?2);",
        &pstS);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstS, 1, pstJ->pcCustomAvatar, -1);
      (void)dm_db_bind_int64(pstS, 2, pstJ->i64LegacyTs);
      iRc = dm_db_step(pstS);
      dm_db_finalize(pstS);
    }
  }
  return iRc;
}

static void on_seed_done(dm_in int iRc, dm_io void *pvUser)
{
  raw_seed_job_st *pstJ = (raw_seed_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

typedef struct check_row_job
{
  int iPending;
  int iRc;
  const char *pcUid;
  char acAvatarOut[512];
  int64 i64UpdatedMsOut;
} check_row_job_st;

static int read_bot_row_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  check_row_job_st *pstJ = (check_row_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc =
      dm_db_prep(pstDb, "SELECT avatar_json, updated_ms FROM chat_bot WHERE bot_uid=?1;", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pstJ->pcUid, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    (void)snprintf(pstJ->acAvatarOut, sizeof(pstJ->acAvatarOut), "%s", dm_db_col_text(pstS, 0));
    pstJ->i64UpdatedMsOut = dm_db_col_int64(pstS, 1);
    iRc = DM_OK;
  }
  else
  {
    iRc = DM_NOT_FOUND;
  }
  dm_db_finalize(pstS);
  return iRc;
}

static void on_check_row_done(dm_in int iRc, dm_io void *pvUser)
{
  check_row_job_st *pstJ = (check_row_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static void query_row_by_uid(dm_in const char *pcUid, dm_out char *pcAvatar, dm_in size_t uCap,
                             dm_out int64 *pi64UpdatedMs)
{
  check_row_job_st stQ;
  memset(&stQ, 0, sizeof(stQ));
  stQ.iPending = 1;
  stQ.pcUid = pcUid;
  ASSERT_EQ_INT(dm_db_submit(read_bot_row_db, on_check_row_done, &stQ), DM_OK);
  wait_until_zero(&stQ.iPending);
  ASSERT_EQ_INT(stQ.iRc, DM_OK);
  (void)snprintf(pcAvatar, uCap, "%s", stQ.acAvatarOut);
  *pi64UpdatedMs = stQ.i64UpdatedMsOut;
}

int main(void)
{
  char acDir[512];
  char acDbPath[576];
  bf_biz_chat_hooks_st stHooks;
  const char *pcCustomAvatar =
      "{\"kind\":\"plush\",\"plush\":{\"shape\":\"hexagon\",\"color\":\"#FF8A3D\","
      "\"eyes\":\"sparkle\",\"eyewear\":\"round\",\"accessories\":[\"beanie\"],"
      "\"accessoryColors\":{\"beanie\":\"#2B3A67\"}}}";
  const char *const apcEmptyInputs[] = {NULL, "", "   \t\r\n ", "{}", " { \n } "};
  uint32 u32I = 0u;
  int64 i64BotID = 0;
  char acAvatar[512];
  int64 i64Updated1 = 0;
  int64 i64Updated2 = 0;
  size_t uLeaked = 0u;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);
  make_temp_dir(acDir, sizeof(acDir));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/avatar_sot.db", acDir);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "dev-win";
  stHooks.pfSyncChange = on_sync_change_spy;
  stHooks.pfPushEmit = on_push_emit_spy;
  ASSERT_EQ_INT(bf_biz_chat_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 1. bf_chat_bot_create normalizes NULL / "" / whitespace / "{}" / " { } " */
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(apcEmptyInputs); u32I++)
  {
    bf_chat_bot_create_in_st stIn;
    bot_create_wait_st stCW;
    bot_get_wait_st stGW;

    memset(&g_stSpy, 0, sizeof(g_stSpy));
    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ProjID = 1;
    stIn.pcName = "Manager";
    stIn.pcVendor = "agy";
    stIn.pcAvatarJson = apcEmptyInputs[u32I];

    memset(&stCW, 0, sizeof(stCW));
    stCW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_create(&stIn, on_bot_create, &stCW), DM_OK);
    wait_until_zero(&stCW.iPending);
    ASSERT_EQ_INT(stCW.iRc, DM_OK);
    i64BotID = stCW.stOut.i64BotID;

    memset(&stGW, 0, sizeof(stGW));
    stGW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_get(i64BotID, on_bot_get, &stGW), DM_OK);
    wait_until_zero(&stGW.iPending);
    ASSERT_EQ_INT(stGW.iRc, DM_OK);
    ASSERT_EQ_STR(stGW.stBot.acAvatarJson, BF_CHAT_DEFAULT_AVATAR_JSON);
    ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPushJson, "\\\"shape\\\":\\\"cloud\\\""));
    ASSERT_TRUE(NULL != strstr(g_stSpy.acLastPushJson, "\\\"color\\\":\\\"#4D8DFF\\\""));
  }

  /* 2. Custom avatar preserved on create; update with "{}" normalizes back to canonical default */
  {
    bf_chat_bot_create_in_st stIn;
    bot_create_wait_st stCW;
    bot_get_wait_st stGW;
    bf_chat_bot_update_in_st stUpd;

    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ProjID = 1;
    stIn.pcName = "CustomLead";
    stIn.pcVendor = "codex";
    stIn.pcAvatarJson = pcCustomAvatar;
    memset(&stCW, 0, sizeof(stCW));
    stCW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_create(&stIn, on_bot_create, &stCW), DM_OK);
    wait_until_zero(&stCW.iPending);
    ASSERT_EQ_INT(stCW.iRc, DM_OK);

    memset(&stGW, 0, sizeof(stGW));
    stGW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_get(stCW.stOut.i64BotID, on_bot_get, &stGW), DM_OK);
    wait_until_zero(&stGW.iPending);
    ASSERT_EQ_INT(stGW.iRc, DM_OK);
    ASSERT_EQ_STR(stGW.stBot.acAvatarJson, pcCustomAvatar);

    memset(&stUpd, 0, sizeof(stUpd));
    stUpd.i64BotID = stCW.stOut.i64BotID;
    stUpd.u32BotMask = BF_BOT_UPD_AVATAR;
    stUpd.pcAvatarJson = "{}";
    memset(&stGW, 0, sizeof(stGW));
    stGW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_update(&stUpd, on_bot_get, &stGW), DM_OK);
    wait_until_zero(&stGW.iPending);
    ASSERT_EQ_INT(stGW.iRc, DM_OK);
    ASSERT_EQ_STR(stGW.stBot.acAvatarJson, BF_CHAT_DEFAULT_AVATAR_JSON);
  }

  /* 3. Startup idempotent backfill migrates legacy rows, bumps updated_ms, emits sync once */
  {
    raw_seed_job_st stSeed;
    memset(&stSeed, 0, sizeof(stSeed));
    stSeed.iPending = 1;
    stSeed.i64LegacyTs = 1700000000000LL;
    stSeed.pcCustomAvatar = pcCustomAvatar;
    ASSERT_EQ_INT(dm_db_submit(seed_legacy_bots_db, on_seed_done, &stSeed), DM_OK);
    wait_until_zero(&stSeed.iPending);
    ASSERT_EQ_INT(stSeed.iRc, DM_OK);

    /* Restart chat module -> backfill runs once */
    bf_biz_chat_fini();
    memset(&g_stSpy, 0, sizeof(g_stSpy));
    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ_INT(bf_biz_chat_init(&stHooks), DM_OK);
    dm_set_init_phase(DM_FALSE);

    ASSERT_EQ_INT((int64)g_stSpy.u32Count, 3);
    ASSERT_TRUE(DM_TRUE == spy_saw_uid("uid-legacy-empty-obj"));
    ASSERT_TRUE(DM_TRUE == spy_saw_uid("uid-legacy-blank"));
    ASSERT_TRUE(DM_TRUE == spy_saw_uid("uid-legacy-spaced-obj"));
    ASSERT_TRUE(DM_FALSE == spy_saw_uid("uid-custom-kept"));

    query_row_by_uid("uid-legacy-empty-obj", acAvatar, sizeof(acAvatar), &i64Updated1);
    ASSERT_EQ_STR(acAvatar, BF_CHAT_DEFAULT_AVATAR_JSON);
    ASSERT_TRUE(i64Updated1 > 1700000000000LL);

    query_row_by_uid("uid-legacy-blank", acAvatar, sizeof(acAvatar), &i64Updated2);
    ASSERT_EQ_STR(acAvatar, BF_CHAT_DEFAULT_AVATAR_JSON);
    ASSERT_TRUE(i64Updated2 > 1700000000000LL);

    query_row_by_uid("uid-legacy-spaced-obj", acAvatar, sizeof(acAvatar), &i64Updated2);
    ASSERT_EQ_STR(acAvatar, BF_CHAT_DEFAULT_AVATAR_JSON);
    ASSERT_TRUE(i64Updated2 > 1700000000000LL);

    query_row_by_uid("uid-custom-kept", acAvatar, sizeof(acAvatar), &i64Updated2);
    ASSERT_EQ_STR(acAvatar, pcCustomAvatar);
    ASSERT_EQ_INT(i64Updated2, 1700000000000LL);

    /* Second restart -> 100% idempotent: 0 sync notifications, updated_ms untouched */
    bf_biz_chat_fini();
    memset(&g_stSpy, 0, sizeof(g_stSpy));
    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ_INT(bf_biz_chat_init(&stHooks), DM_OK);
    dm_set_init_phase(DM_FALSE);
    ASSERT_EQ_INT((int64)g_stSpy.u32Count, 0);

    query_row_by_uid("uid-legacy-empty-obj", acAvatar, sizeof(acAvatar), &i64Updated2);
    ASSERT_EQ_STR(acAvatar, BF_CHAT_DEFAULT_AVATAR_JSON);
    ASSERT_EQ_INT(i64Updated2, i64Updated1);
  }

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
  printf("[test_bf_default_avatar_sot] ALL PASSED (dm_mem_leaked_bytes == 0)\n");
  return 0;
}
