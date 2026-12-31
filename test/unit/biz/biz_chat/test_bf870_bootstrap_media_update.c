/**
 ******************************************************************************
 * @file    test_bf870_bootstrap_media_update.c
 * @brief   Train-3 BF-870 + P2-W2-2 unit tests:
 *          - TC-BF870-01: 5939 workspace.bootstrap_snapshot 1-RTT canonical fields;
 *          - TC-BF870-02: 5940 bot.dynamic.list & 5941 bot.library.list cursor paging;
 *          - TC-BF870-03: 6445 app.update.check (6h cache + offline_skipped) &
 *            6401 dev.node.list deterministic sort + capabilities + vendor_states;
 *          - TC-BF870-04: 5911 authoritative attachments[] enrichment, 4880 mobile
 *            DM_ROLE_MOBILE refresh (retry_after_ms/probed_at_ms/items[]/TOPIC_ACCT),
 *            and 6147 follower WS forward guard.
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "common/bf_jbuf.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include "../../common/bf_test_db_fixture.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define t870_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define t870_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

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

static uint32 g_u32AcctPushCnt = 0u;

static void t870__pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    t870_sleep_ms(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int t870__push_spy(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                          dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  (void)u64ConnID;
  (void)pvJson;
  (void)u32Len;
  (void)pvUser;
  if ((uint16)BF_TOPIC_ACCT == u16TopicID)
    g_u32AcctPushCnt++;
  return DM_OK;
}

typedef struct t870_sql_ctx
{
  const char *pcSql;
  int iPending;
  int iRc;
} t870_sql_ctx_st;

static int t870__sql_job(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  t870_sql_ctx_st *pstC = (t870_sql_ctx_st *)pvU;
  return dm_db_exec(pstDb, pstC->pcSql);
}

static void t870__sql_done(dm_in int iRc, dm_io void *pvU)
{
  t870_sql_ctx_st *pstC = (t870_sql_ctx_st *)pvU;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

static int t870__exec_sql(dm_in const char *pcSql)
{
  t870_sql_ctx_st stC = {.pcSql = pcSql, .iPending = 1, .iRc = DM_FAILD};
  int iRc = dm_db_submit(t870__sql_job, t870__sql_done, &stC);
  if (DM_OK != iRc)
    return iRc;
  while (0 != stC.iPending)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    t870_sleep_ms(2u);
  }
  return stC.iRc;
}

typedef struct t870_rpc_wait
{
  int iPending;
  int iRc;
  char *pcJson;
  size_t uLen;
} t870_rpc_wait_st;

static void t870__on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                              dm_io void *pvU)
{
  t870_rpc_wait_st *pstW = (t870_rpc_wait_st *)pvU;
  pstW->iRc = iRc;
  if ((NULL != pcJson) && (uLen > 0u))
  {
    pstW->pcJson = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pstW->pcJson)
    {
      memcpy(pstW->pcJson, pcJson, uLen);
      pstW->pcJson[uLen] = '\0';
      pstW->uLen = uLen;
    }
  }
  pstW->iPending = 0;
}

static int t870__call_rpc(dm_in uint32 u32Role, dm_in uint32 u32LinkID, dm_in const char *pcReq,
                          dm_out dm_json_doc_t **ppstDocOut)
{
  t870_rpc_wait_st stW;
  int iRc = DM_OK;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  if (NULL != ppstDocOut)
    *ppstDocOut = NULL;
  iRc = bf_api_local_rpc_dispatch_async(
      u32Role, 0u, u32LinkID, pcReq, (NULL != pcReq) ? strlen(pcReq) : 0u, t870__on_rpc_done, &stW);
  if (DM_OK != iRc)
  {
    if (NULL != stW.pcJson)
      dm_free_tag(stW.pcJson);
    return iRc;
  }
  while (0 != stW.iPending)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    t870_sleep_ms(2u);
  }
  iRc = stW.iRc;
  if ((DM_OK == iRc) && (NULL != ppstDocOut) && (NULL != stW.pcJson))
    *ppstDocOut = dm_json_read(stW.pcJson, stW.uLen, 0u, NULL);
  if (NULL != stW.pcJson)
    dm_free_tag(stW.pcJson);
  return iRc;
}

static int t870__init_env(dm_in const char *pcDbPath, dm_in bf_cluster_role_et eRole)
{
  bf_svc_push_hooks_st stPushH;
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_workspace_hooks_st stWsH;
  bf_biz_chat_hooks_st stChatH;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;

  dm_set_init_phase(DM_TRUE);
  if (DM_OK != dm_db_open(pcDbPath))
    goto fail;
  if (DM_OK != bf_svc_sched_init(DM_TRUE, 1u))
    goto fail;
  memset(&stPushH, 0, sizeof(stPushH));
  stPushH.pfSend = t870__push_spy;
  if (DM_OK != bf_svc_push_init(&stPushH))
    goto fail;
  (void)bf_svc_push_sub_add_local_only(77u, 0xFFFFFFFFu);
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_primary";
  (void)bf_svc_sync_init(&stSyncOpt);
  bf_svc_sync_set_epoch(7u, (BF_CROLE_PRIMARY == eRole) ? DM_TRUE : DM_FALSE);
  (void)bf_svc_usage_init(NULL);
  memset(&stWsH, 0, sizeof(stWsH));
  stWsH.pcLocalDeviceID = "dev_primary";
  stWsH.pcLocalOs = dm_os_platform_tag();
  if (DM_OK != bf_biz_workspace_init(&stWsH))
    goto fail;
  memset(&stChatH, 0, sizeof(stChatH));
  stChatH.pcLocalDeviceID = "dev_primary";
  if (DM_OK != bf_biz_chat_init(&stChatH))
    goto fail;
  if (DM_OK != bf_biz_task_init_with_defaults(NULL, NULL))
    goto fail;
  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_primary";
  stClOpt.pcLocalName = "PrimaryMac";
  stClOpt.pcLocalOs = "macos";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.eInitialRole = eRole;
  if (DM_OK != bf_biz_cluster_init(&stClOpt))
    goto fail;
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_primary";
  if (DM_OK != bf_api_local_rpc_init(&stRpcOpt))
    goto fail;
  dm_set_init_phase(DM_FALSE);
  return DM_OK;
fail:
  dm_set_init_phase(DM_FALSE);
  return DM_FAILD;
}

static void t870__fini_env(void)
{
  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_usage_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  t870__pump_ms(10u);
}

static int tc_bf870_01_bootstrap_dynamic_library(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  char acSql[3072];
  int64 i64Now = bf_now_utc_ms();
  bf_push_presence_set_st stPres;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;

  CHECK_EQ(bf_test_db_fixture_make_dir("bf870_01", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/t870_01.sqlite", acDir);
  CHECK_EQ(t870__init_env(acDb, BF_CROLE_PRIMARY), DM_OK);

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id,proj_uid,name,stage,description,stages_json,manager_bot_id,"
      "created_ms,updated_ms) VALUES(1,'prj_870','P870','S4','desc','[{\"name\":\"S4\"}]',10,"
      "%lld,%lld);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,role_name,org_role,exec_device_id,created_ms,"
      "updated_ms) VALUES(10,'bot_870',1,'Bot870','R1','worker','dev_primary',%lld,%lld);"
      "INSERT INTO chat_bot_device_binding(bot_id,device_id,vendor,model,updated_ms) "
      "VALUES(10,'dev_primary','agy','neon',%lld);"
      "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,last_seq,last_msg_ms,created_ms,"
      "updated_ms) VALUES(100,'conv_870',1,'dm_human','DM870',3,%lld,%lld,%lld);"
      "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES(100,10,%lld);"
      "INSERT INTO chat_unread_pending(conv_id,bot_id,msg_id,conv_seq,want_wake,"
      "consumed_turn_id,created_ms) VALUES(100,10,501,1,0,0,%lld);"
      "INSERT INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,msg_kind,"
      "body_text,attachments_json,queue_state,status,origin_device_id,created_ms,updated_ms) "
      "VALUES "
      "(501,'m1',100,1,'human',0,'text','img1','[{\"attach_id\":11,\"sha256\":\"aa11\","
      "\"name\":\"shot1.png\",\"mime_type\":\"image/png\",\"size_bytes\":1024}]','SENT','done',"
      "'dev_primary',%lld,%lld),"
      "(502,'m2',100,2,'bot',10,'text','pdf1','[{\"attach_id\":12,\"sha256\":\"bb22\","
      "\"name\":\"spec.pdf\",\"mime_type\":\"application/pdf\",\"size_bytes\":2048,"
      "\"source_device_id\":\"dev_peer\"}]','SENT','done','dev_peer',%lld,%lld),"
      "(503,'m3',100,3,'bot',10,'text','img2','[{\"attach_id\":13,\"token\":\"tok99\","
      "\"name\":\"shot2.jpg\",\"mime_type\":\"image/jpeg\",\"size_bytes\":512}]','SENT','done',"
      "'dev_primary',%lld,%lld);"
      "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,status,"
      "reply_msg_id,started_ms,finished_ms) VALUES "
      "(701,'t1',1,100,10,'dev_primary','done',502,%lld,%lld),"
      "(702,'t2',1,100,10,'dev_primary','done',503,%lld,%lld),"
      "(703,'t3',1,100,10,'dev_primary','streaming',0,%lld,0);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)(i64Now - 3000), (long long)(i64Now - 3000), (long long)(i64Now - 2000),
      (long long)(i64Now - 2000), (long long)(i64Now - 1000), (long long)(i64Now - 1000),
      (long long)(i64Now - 5000), (long long)(i64Now - 4000), (long long)(i64Now - 3000),
      (long long)(i64Now - 2000), (long long)(i64Now - 500));
  CHECK_EQ(t870__exec_sql(acSql), DM_OK);

  memset(&stPres, 0, sizeof(stPres));
  stPres.i64BotID = 10;
  stPres.eState = BF_BOT_ST_STARTING;
  CHECK_EQ(push_presence_set(&stPres), DM_OK);
  stPres.eState = BF_BOT_ST_STREAMING;
  CHECK_EQ(push_presence_set(&stPres), DM_OK);

  /* 5939 workspace.bootstrap_snapshot */
  CHECK_EQ(t870__call_rpc(DM_ROLE_MOBILE, BF_RPC_WORKSPACE_BOOTSTRAP_SNAPSHOT, "{}", &pstDoc),
           DM_OK);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK(dm_json_int(pstR, "/server_now_ms", 0) > 0);
  CHECK(0 == strcmp(dm_json_str(pstR, "/local_device_id", ""), "dev_primary"));
  CHECK_EQ(dm_json_arr_size(dm_json_obj_get(pstR, "projects")), 1u);
  CHECK_EQ(dm_json_arr_size(dm_json_obj_get(pstR, "bots")), 1u);
  CHECK(0 == strcmp(dm_json_str(pstR, "/bots/0/effective_status", ""), "streaming"));
  CHECK(0 == strcmp(dm_json_str(pstR, "/bots/0/org_role", ""), "worker"));
  CHECK_EQ(dm_json_arr_size(dm_json_obj_get(pstR, "convs")), 1u);
  CHECK_EQ(dm_json_int(pstR, "/unread_counts/100", 0), 1);
  CHECK_EQ(dm_json_arr_size(dm_json_obj_get(pstR, "active_turns")), 1u);
  CHECK_EQ(dm_json_arr_size(dm_json_obj_get(pstR, "quota_cache")), 3u);
  dm_json_doc_free(pstDoc);

  /* 5940 bot.dynamic.list cursor pagination */
  CHECK_EQ(
      t870__call_rpc(DM_ROLE_UI, BF_RPC_BOT_DYNAMIC_LIST, "{\"bot_id\":10,\"limit\":2}", &pstDoc),
      DM_OK);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_arr_size(dm_json_obj_get(pstR, "items")), 2u);
  CHECK_EQ(dm_json_bool(pstR, "/has_more", DM_FALSE), DM_TRUE);
  {
    int64 i64CurTs = dm_json_int(pstR, "/next_cursor/before_ts_ms", 0);
    int64 i64CurId = dm_json_int(pstR, "/next_cursor/before_id", 0);
    char acReq[160];
    CHECK(i64CurTs > 0);
    CHECK(i64CurId > 0);
    dm_json_doc_free(pstDoc);
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"bot_id\":10,\"before_ts_ms\":%lld,\"before_id\":%lld,\"limit\":2}",
                   (long long)i64CurTs, (long long)i64CurId);
    CHECK_EQ(t870__call_rpc(DM_ROLE_UI, BF_RPC_BOT_DYNAMIC_LIST, acReq, &pstDoc), DM_OK);
    CHECK(NULL != pstDoc);
    pstR = dm_json_doc_root(pstDoc);
    CHECK_EQ(dm_json_arr_size(dm_json_obj_get(pstR, "items")), 1u);
    CHECK_EQ(dm_json_bool(pstR, "/has_more", DM_TRUE), DM_FALSE);
    dm_json_doc_free(pstDoc);
  }

  /* 5941 bot.library.list category=image & file + authoritative preview_url/thumb_url */
  CHECK_EQ(t870__call_rpc(DM_ROLE_MOBILE, BF_RPC_BOT_LIBRARY_LIST,
                          "{\"bot_id\":10,\"category\":\"image\",\"limit\":1}", &pstDoc),
           DM_OK);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_arr_size(dm_json_obj_get(pstR, "items")), 1u);
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/preview_url", ""), "/file/tok99"));
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/thumb_url", ""), "/file/tok99?thumb=1"));
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/file_ext", ""), "jpg"));
  CHECK_EQ(dm_json_bool(pstR, "/items/0/can_inline_preview", DM_FALSE), DM_TRUE);
  CHECK_EQ(dm_json_bool(pstR, "/has_more", DM_FALSE), DM_TRUE);
  dm_json_doc_free(pstDoc);

  CHECK_EQ(t870__call_rpc(DM_ROLE_MOBILE, BF_RPC_BOT_LIBRARY_LIST,
                          "{\"bot_id\":10,\"category\":\"file\",\"limit\":10}", &pstDoc),
           DM_OK);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_arr_size(dm_json_obj_get(pstR, "items")), 1u);
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/preview_url", "x"), ""));
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/thumb_url", "x"), ""));
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/sha256", ""), "bb22"));
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/file_ext", ""), "pdf"));
  CHECK_EQ(dm_json_bool(pstR, "/items/0/is_local", DM_TRUE), DM_FALSE);
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/source_device_id", ""), "dev_peer"));
  dm_json_doc_free(pstDoc);

  /* 5911 chat.msg.history authoritative attachments[] enrichment end-to-end */
  CHECK_EQ(t870__call_rpc(DM_ROLE_MOBILE, BF_RPC_CHAT_MSG_HISTORY, "{\"conv_id\":100,\"limit\":10}",
                          &pstDoc),
           DM_OK);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_arr_size(dm_json_obj_get(pstR, "items")), 3u);
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/attachments/0/preview_url", "x"), ""));
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/attachments/0/thumb_url", "x"), ""));
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/attachments/0/sha256", ""), "aa11"));
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/0/attachments/0/file_ext", ""), "png"));
  CHECK_EQ(dm_json_bool(pstR, "/items/0/attachments/0/is_local", DM_FALSE), DM_TRUE);
  CHECK_EQ(dm_json_bool(pstR, "/items/0/attachments/0/can_inline_preview", DM_FALSE), DM_TRUE);
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/1/attachments/0/preview_url", "x"), ""));
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/1/attachments/0/thumb_url", "x"), ""));
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/1/attachments/0/source_device_id", ""), "dev_peer"));
  CHECK_EQ(dm_json_bool(pstR, "/items/1/attachments/0/is_local", DM_TRUE), DM_FALSE);
  CHECK(0 == strcmp(dm_json_str(pstR, "/items/2/attachments/0/preview_url", ""), "/file/tok99"));
  CHECK(0 ==
        strcmp(dm_json_str(pstR, "/items/2/attachments/0/thumb_url", ""), "/file/tok99?thumb=1"));
  dm_json_doc_free(pstDoc);

  t870__fini_env();
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

static int tc_bf870_02_update_nodes_quota_and_6147_fwd(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  bf_cluster_node_st stN;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int64 i64Chk1 = 0;

  CHECK_EQ(bf_test_db_fixture_make_dir("bf870_02", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/t870_02.sqlite", acDir);
  g_u32AcctPushCnt = 0u;
  CHECK_EQ(t870__init_env(acDb, BF_CROLE_PRIMARY), DM_OK);

  /* 6445 app.update.check: 3.1.0 + 6h cache + offline_skipped */
  CHECK_EQ(t870__call_rpc(DM_ROLE_MOBILE, BF_RPC_APP_UPDATE_CHECK, "{}", &pstDoc), DM_OK);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK(0 == strcmp(dm_json_str(pstR, "/current_version", ""), "3.1.0"));
  CHECK_EQ(dm_json_bool(pstR, "/offline_skipped", DM_FALSE), DM_TRUE);
  CHECK(dm_json_int(pstR, "/cooldown_remaining_ms", 0) > 0);
  i64Chk1 = dm_json_int(pstR, "/checked_at_ms", 0);
  CHECK(i64Chk1 > 0);
  dm_json_doc_free(pstDoc);

  CHECK_EQ(t870__call_rpc(DM_ROLE_UI, BF_RPC_APP_UPDATE_CHECK, "{\"force\":false}", &pstDoc),
           DM_OK);
  CHECK(NULL != pstDoc);
  CHECK_EQ(dm_json_int(dm_json_doc_root(pstDoc), "/checked_at_ms", 0), i64Chk1);
  dm_json_doc_free(pstDoc);

  /* 6401 dev.node.list deterministic anti-flap sort + capabilities + vendor_states */
  CHECK_EQ(bf_cluster_local_harnesses_update(
               "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\",\"bin\":\"agy\"}]"),
           DM_OK);
  memset(&stN, 0, sizeof(stN));
  bf_str_copy(stN.acDeviceID, sizeof(stN.acDeviceID), "dev_z_desk");
  bf_str_copy(stN.acName, sizeof(stN.acName), "ZetaPC");
  bf_str_copy(stN.acOs, sizeof(stN.acOs), "windows");
  bf_str_copy(stN.acFormFactor, sizeof(stN.acFormFactor), "desktop");
  stN.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stN.bOnline = DM_TRUE;
  bf_str_copy(stN.acHarnessesJson, sizeof(stN.acHarnessesJson),
              "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\",\"bin\":\"agy\"},"
              "{\"vendor\":\"codex\",\"enabled\":true,\"status\":\"ok\",\"bin\":\"codex\"}]");
  CHECK_EQ(bf_cluster_node_upsert(&stN), DM_OK);

  memset(&stN, 0, sizeof(stN));
  bf_str_copy(stN.acDeviceID, sizeof(stN.acDeviceID), "dev_a_desk");
  bf_str_copy(stN.acName, sizeof(stN.acName), "AlphaPC");
  bf_str_copy(stN.acOs, sizeof(stN.acOs), "linux");
  bf_str_copy(stN.acFormFactor, sizeof(stN.acFormFactor), "desktop");
  stN.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stN.bOnline = DM_TRUE;
  bf_str_copy(stN.acHarnessesJson, sizeof(stN.acHarnessesJson),
              "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\",\"bin\":\"agy\"}]");
  CHECK_EQ(bf_cluster_node_upsert(&stN), DM_OK);

  memset(&stN, 0, sizeof(stN));
  bf_str_copy(stN.acDeviceID, sizeof(stN.acDeviceID), "dev_off_srv");
  bf_str_copy(stN.acName, sizeof(stN.acName), "OfflineSrv");
  bf_str_copy(stN.acOs, sizeof(stN.acOs), "linux");
  bf_str_copy(stN.acFormFactor, sizeof(stN.acFormFactor), "desktop");
  stN.u32RoleTier = BF_ROLE_TIER_SERVER;
  stN.bOnline = DM_FALSE;
  CHECK_EQ(bf_cluster_node_upsert(&stN), DM_OK);

  CHECK_EQ(t870__call_rpc(DM_ROLE_MOBILE, BF_RPC_DEV_NODE_LIST, "{}", &pstDoc), DM_OK);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK(dm_json_int(pstR, "/server_now_ms", 0) > 0);
  CHECK(dm_json_arr_size(dm_json_obj_get(pstR, "nodes")) >= 4u);
  /* Primary first, then online AlphaPC before ZetaPC, offline OfflineSrv last */
  CHECK(0 == strcmp(dm_json_str(pstR, "/nodes/0/device_id", ""), "dev_primary"));
  CHECK_EQ(dm_json_bool(pstR, "/nodes/0/is_primary", DM_FALSE), DM_TRUE);
  CHECK_EQ(dm_json_bool(pstR, "/nodes/0/capabilities/can_remote_desk", DM_FALSE), DM_TRUE);
  CHECK(0 == strcmp(dm_json_str(pstR, "/nodes/1/device_id", ""), "dev_a_desk"));
  CHECK(0 == strcmp(dm_json_str(pstR, "/nodes/1/vendor_states/0/vendor", ""), "agy"));
  CHECK(0 == strcmp(dm_json_str(pstR, "/nodes/2/device_id", ""), "dev_z_desk"));
  CHECK(0 == strcmp(dm_json_str(pstR, "/nodes/3/device_id", ""), "dev_off_srv"));
  CHECK(0 == strcmp(dm_json_str(pstR, "/nodes/3/connection_state", ""), "offline"));
  CHECK_EQ(dm_json_bool(pstR, "/nodes/3/capabilities/can_exec", DM_TRUE), DM_FALSE);
  dm_json_doc_free(pstDoc);

  /* 4880 acct.quota.probe mobile DM_ROLE_MOBILE refresh */
  CHECK_EQ(t870__call_rpc(DM_ROLE_MOBILE, BF_RPC_ACCT_QUOTA_PROBE, "{\"vendor\":\"agy\"}", &pstDoc),
           DM_OK);
  CHECK(NULL != pstDoc);
  pstR = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_bool(pstR, "/ok", DM_FALSE), DM_TRUE);
  CHECK(0 == strcmp(dm_json_str(pstR, "/vendor", ""), "agy"));
  CHECK(0 == strcmp(dm_json_str(pstR, "/device_id", ""), "dev_primary"));
  CHECK(dm_json_int(pstR, "/probed_at_ms", 0) > 0);
  CHECK(dm_json_int(pstR, "/retry_after_ms", -1) >= 0);
  CHECK_EQ(dm_json_arr_size(dm_json_obj_get(pstR, "items")), 1u);
  dm_json_doc_free(pstDoc);

  t870__fini_env();

  /* 6147 task.submit Follower WS forward guard (offline Primary -> BF_CLUSTER_E_DEVICE_OFFLINE) */
  CHECK_EQ(t870__init_env(acDb, BF_CROLE_FOLLOWER_SYNCED), DM_OK);
  {
    int iFwdRc = t870__call_rpc(
        DM_ROLE_UI, BF_RPC_TASK_SUBMIT,
        "{\"task_id\":99,\"task_uid\":\"tsk_99\",\"note\":\"done\",\"raw_metrics\":{\"ok\":1},"
        "\"blindspots\":[\"none\"]}",
        &pstDoc);
    CHECK_EQ(iFwdRc, BF_CLUSTER_E_DEVICE_OFFLINE);
    if (NULL != pstDoc)
      dm_json_doc_free(pstDoc);
  }
  t870__fini_env();
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

static int tc_bf870_03_bf971_no_phantom_media_urls(void)
{
  static const char s_acInput[] =
      "[{\"attach_id\":77,\"sha256\":\"cafebabe\",\"name\":\"shot.png\","
      "\"path\":\"/ws/shot.png\",\"mime_type\":\"image/png\",\"size_bytes\":2048},"
      "{\"attach_id\":42,\"sha256\":\"deadbeef\",\"name\":\"legacy.png\","
      "\"mime_type\":\"image/png\",\"preview_url\":\"/file/blob/deadbeef\","
      "\"thumb_url\":\"/file/attach/42?thumb=1\"},"
      "{\"attach_id\":43,\"name\":\"repaired.png\",\"mime_type\":\"image/png\","
      "\"token\":\"tok_real\",\"preview_url\":\"/file/blob/old\",\"thumb_url\":\"/file/attach/"
      "43\"},"
      "{\"attach_id\":13,\"token\":\"tok99\",\"name\":\"shot2.jpg\","
      "\"mime_type\":\"image/jpeg\",\"size_bytes\":512}]";
  bf_jbuf_st stJ;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstArr = NULL;

  CHECK_EQ(bf_jbuf_init(&stJ, 2048u, BF_MEM_TAG_HTTP), DM_OK);
  CHECK_EQ(bf_chat_append_enriched_attachments_json(&stJ, s_acInput, "dev_primary"), DM_OK);
  CHECK(NULL != stJ.pcBuf);
  pstDoc = dm_json_read(stJ.pcBuf, stJ.uLen, 0u, NULL);
  CHECK(NULL != pstDoc);
  pstArr = dm_json_doc_root(pstDoc);
  CHECK_EQ(dm_json_arr_size(pstArr), 4u);

  /* (i) Tokenless image with sha256+attach_id+path emits "" URLs while preserving metadata */
  CHECK_EQ(dm_json_int(pstArr, "/0/attach_id", 0), 77);
  CHECK(0 == strcmp(dm_json_str(pstArr, "/0/sha256", ""), "cafebabe"));
  CHECK(0 == strcmp(dm_json_str(pstArr, "/0/path", ""), "/ws/shot.png"));
  CHECK(0 == strcmp(dm_json_str(pstArr, "/0/preview_url", "x"), ""));
  CHECK(0 == strcmp(dm_json_str(pstArr, "/0/thumb_url", "x"), ""));
  CHECK_EQ(dm_json_bool(pstArr, "/0/can_inline_preview", DM_FALSE), DM_TRUE);

  /* (ii) Legacy persisted /file/blob/<sha> and /file/attach/<id> URLs are sanitized to "" */
  CHECK(0 == strcmp(dm_json_str(pstArr, "/1/preview_url", "x"), ""));
  CHECK(0 == strcmp(dm_json_str(pstArr, "/1/thumb_url", "x"), ""));

  /* (ii-b) Legacy phantom URLs with an explicit CSPRNG token recover cleanly to /file/<token> */
  CHECK(0 == strcmp(dm_json_str(pstArr, "/2/preview_url", ""), "/file/tok_real"));
  CHECK(0 == strcmp(dm_json_str(pstArr, "/2/thumb_url", ""), "/file/tok_real?thumb=1"));

  /* (iii) Explicit CSPRNG token continues emitting /file/tok99 and /file/tok99?thumb=1 */
  CHECK(0 == strcmp(dm_json_str(pstArr, "/3/preview_url", ""), "/file/tok99"));
  CHECK(0 == strcmp(dm_json_str(pstArr, "/3/thumb_url", ""), "/file/tok99?thumb=1"));

  dm_json_doc_free(pstDoc);
  bf_jbuf_fini(&stJ);
  CHECK_EQ(dm_mem_leaked_bytes(), 0u);
  return 0;
}

static const dm_json_val_t *t870__find_conv_by_id(dm_in const dm_json_val_t *pstArr,
                                                  dm_in int64 i64ConvID)
{
  uint32 u32I = 0u;
  uint32 u32N = (NULL != pstArr) ? (uint32)dm_json_arr_size(pstArr) : 0u;

  for (u32I = 0u; u32I < u32N; u32I++)
  {
    const dm_json_val_t *pstItem = dm_json_arr_get(pstArr, u32I);
    if ((NULL != pstItem) && (dm_json_int(pstItem, "/id", 0) == i64ConvID))
      return pstItem;
  }
  return NULL;
}

static int t870__assert_conv_parity(dm_in const dm_json_val_t *pstBootConv,
                                    dm_in const dm_json_val_t *pstListConv,
                                    dm_in bool_t bExpectPinned, dm_in bool_t bExpectCrossProj,
                                    dm_in uint32 u32ExpectMembers)
{
  const dm_json_val_t *pstBootIds = NULL;
  const dm_json_val_t *pstListIds = NULL;
  const dm_json_val_t *pstBootMems = NULL;
  const dm_json_val_t *pstListMems = NULL;
  uint32 u32I = 0u;

  CHECK(NULL != pstBootConv);
  CHECK(NULL != pstListConv);
  CHECK_EQ(dm_json_bool(pstBootConv, "/pinned", !bExpectPinned), bExpectPinned);
  CHECK_EQ(dm_json_bool(pstListConv, "/pinned", !bExpectPinned), bExpectPinned);
  CHECK_EQ(dm_json_bool(pstBootConv, "/cross_project", !bExpectCrossProj), bExpectCrossProj);
  CHECK_EQ(dm_json_bool(pstListConv, "/cross_project", !bExpectCrossProj), bExpectCrossProj);

  pstBootIds = dm_json_obj_get(pstBootConv, "member_bot_ids");
  pstListIds = dm_json_obj_get(pstListConv, "member_bot_ids");
  CHECK(NULL != pstBootIds);
  CHECK(NULL != pstListIds);
  CHECK_EQ(dm_json_arr_size(pstBootIds), u32ExpectMembers);
  CHECK_EQ(dm_json_arr_size(pstListIds), u32ExpectMembers);
  for (u32I = 0u; u32I < u32ExpectMembers; u32I++)
  {
    const dm_json_val_t *pstBId = dm_json_arr_get(pstBootIds, u32I);
    const dm_json_val_t *pstLId = dm_json_arr_get(pstListIds, u32I);
    CHECK(NULL != pstBId);
    CHECK(NULL != pstLId);
    CHECK_EQ(dm_json_int(pstBId, "", 0), dm_json_int(pstLId, "", -1));
  }

  pstBootMems = dm_json_obj_get(pstBootConv, "members");
  pstListMems = dm_json_obj_get(pstListConv, "members");
  CHECK(NULL != pstBootMems);
  CHECK(NULL != pstListMems);
  CHECK_EQ(dm_json_arr_size(pstBootMems), u32ExpectMembers);
  CHECK_EQ(dm_json_arr_size(pstListMems), u32ExpectMembers);
  for (u32I = 0u; u32I < u32ExpectMembers; u32I++)
  {
    const dm_json_val_t *pstBM = dm_json_arr_get(pstBootMems, u32I);
    const dm_json_val_t *pstLM = dm_json_arr_get(pstListMems, u32I);
    CHECK(NULL != pstBM);
    CHECK(NULL != pstLM);
    CHECK_EQ(dm_json_int(pstBM, "/bot_id", 0), dm_json_int(pstLM, "/bot_id", -1));
    CHECK(0 == strcmp(dm_json_str(pstBM, "/name", "x"), dm_json_str(pstLM, "/name", "y")));
    CHECK(0 ==
          strcmp(dm_json_str(pstBM, "/role_name", "x"), dm_json_str(pstLM, "/role_name", "y")));
    CHECK_EQ(dm_json_int(pstBM, "/proj_id", 0), dm_json_int(pstLM, "/proj_id", -1));
    CHECK(0 ==
          strcmp(dm_json_str(pstBM, "/proj_name", "x"), dm_json_str(pstLM, "/proj_name", "y")));
    CHECK_EQ(dm_json_bool(pstBM, "/cross_project", DM_FALSE),
             dm_json_bool(pstLM, "/cross_project", DM_TRUE));
  }
  return 0;
}

static int tc_bf870_04_bf1021_bootstrap_conv_members_parity(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  char acSql[3072];
  int64 i64Now = bf_now_utc_ms();
  dm_json_doc_t *pstBootDoc = NULL;
  dm_json_doc_t *pstBootAllDoc = NULL;
  dm_json_doc_t *pstListDoc = NULL;
  const dm_json_val_t *pstBootConvs = NULL;
  const dm_json_val_t *pstBootAllConvs = NULL;
  const dm_json_val_t *pstListItems = NULL;
  const dm_json_val_t *pstBootGrp = NULL;
  const dm_json_val_t *pstBootAllGrp = NULL;
  const dm_json_val_t *pstListGrp = NULL;
  const dm_json_val_t *pstBootDm = NULL;
  const dm_json_val_t *pstBootAllDm = NULL;
  const dm_json_val_t *pstListDm = NULL;

  CHECK_EQ(bf_test_db_fixture_make_dir("bf1021_04", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/t1021_04.sqlite", acDir);
  CHECK_EQ(t870__init_env(acDb, BF_CROLE_PRIMARY), DM_OK);

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id,proj_uid,name,stage,description,stages_json,manager_bot_id,"
      "created_ms,updated_ms) VALUES "
      "(1,'prj_alpha','ProjAlpha','S4','d1','[]',10,%lld,%lld),"
      "(2,'prj_beta','ProjBeta','S4','d2','[]',30,%lld,%lld);"
      "INSERT INTO chat_role(id,role_uid,proj_id,name,created_ms,updated_ms) "
      "VALUES(501,'rol_alpha',1,'RoleFromTable',%lld,%lld);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,role_id,name,role_name,org_role,exec_device_id,"
      "created_ms,updated_ms) VALUES "
      "(10,'bot_10',1,501,'BotAlpha','IgnoredFallback','worker','dev_primary',%lld,%lld),"
      "(20,'bot_20',1,0,'BotLocal','FallbackRole','worker','dev_primary',%lld,%lld),"
      "(30,'bot_30',2,0,'BotCross','CrossRole','foreman','dev_primary',%lld,%lld);"
      "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,pinned,dissolved,last_seq,"
      "last_msg_ms,created_ms,updated_ms) VALUES "
      "(200,'conv_grp_1021',1,'named_group','Cross Group',1,0,5,%lld,%lld,%lld),"
      "(201,'conv_dm_1021',1,'dm_human','Alpha DM',0,0,2,%lld,%lld,%lld);"
      "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES "
      "(200,30,%lld),(200,10,%lld),(200,20,%lld),(201,10,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)(i64Now - 1000), (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now);
  CHECK_EQ(t870__exec_sql(acSql), DM_OK);

  CHECK_EQ(t870__call_rpc(DM_ROLE_MOBILE, BF_RPC_WORKSPACE_BOOTSTRAP_SNAPSHOT, "{\"proj_id\":1}",
                          &pstBootDoc),
           DM_OK);
  CHECK_EQ(
      t870__call_rpc(DM_ROLE_MOBILE, BF_RPC_WORKSPACE_BOOTSTRAP_SNAPSHOT, "{}", &pstBootAllDoc),
      DM_OK);
  CHECK_EQ(t870__call_rpc(DM_ROLE_UI, BF_RPC_CHAT_CONV_LIST, "{\"proj_id\":1}", &pstListDoc),
           DM_OK);
  CHECK(NULL != pstBootDoc);
  CHECK(NULL != pstBootAllDoc);
  CHECK(NULL != pstListDoc);

  pstBootConvs = dm_json_obj_get(dm_json_doc_root(pstBootDoc), "convs");
  pstBootAllConvs = dm_json_obj_get(dm_json_doc_root(pstBootAllDoc), "convs");
  pstListItems = dm_json_obj_get(dm_json_doc_root(pstListDoc), "items");

  pstBootGrp = t870__find_conv_by_id(pstBootConvs, 200);
  pstBootAllGrp = t870__find_conv_by_id(pstBootAllConvs, 200);
  pstListGrp = t870__find_conv_by_id(pstListItems, 200);
  pstBootDm = t870__find_conv_by_id(pstBootConvs, 201);
  pstBootAllDm = t870__find_conv_by_id(pstBootAllConvs, 201);
  pstListDm = t870__find_conv_by_id(pstListItems, 201);

  CHECK_EQ(t870__assert_conv_parity(pstBootGrp, pstListGrp, DM_TRUE, DM_TRUE, 3u), 0);
  CHECK_EQ(t870__assert_conv_parity(pstBootAllGrp, pstListGrp, DM_TRUE, DM_TRUE, 3u), 0);
  CHECK_EQ(t870__assert_conv_parity(pstBootDm, pstListDm, DM_FALSE, DM_FALSE, 1u), 0);
  CHECK_EQ(t870__assert_conv_parity(pstBootAllDm, pstListDm, DM_FALSE, DM_FALSE, 1u), 0);

  /* Concrete value assertions on ordered member_bot_ids & members[] metadata */
  CHECK_EQ(dm_json_int(pstBootGrp, "/member_bot_ids/0", 0), 10);
  CHECK_EQ(dm_json_int(pstBootGrp, "/member_bot_ids/1", 0), 20);
  CHECK_EQ(dm_json_int(pstBootGrp, "/member_bot_ids/2", 0), 30);
  CHECK(0 == strcmp(dm_json_str(pstBootGrp, "/members/0/name", ""), "BotAlpha"));
  CHECK(0 == strcmp(dm_json_str(pstBootGrp, "/members/0/role_name", ""), "RoleFromTable"));
  CHECK(0 == strcmp(dm_json_str(pstBootGrp, "/members/0/proj_name", ""), "ProjAlpha"));
  CHECK_EQ(dm_json_bool(pstBootGrp, "/members/0/cross_project", DM_TRUE), DM_FALSE);
  CHECK(0 == strcmp(dm_json_str(pstBootGrp, "/members/1/role_name", ""), "FallbackRole"));
  CHECK_EQ(dm_json_bool(pstBootGrp, "/members/1/cross_project", DM_TRUE), DM_FALSE);
  CHECK_EQ(dm_json_int(pstBootGrp, "/members/2/bot_id", 0), 30);
  CHECK(0 == strcmp(dm_json_str(pstBootGrp, "/members/2/name", ""), "BotCross"));
  CHECK(0 == strcmp(dm_json_str(pstBootGrp, "/members/2/role_name", ""), "CrossRole"));
  CHECK_EQ(dm_json_int(pstBootGrp, "/members/2/proj_id", 0), 2);
  CHECK(0 == strcmp(dm_json_str(pstBootGrp, "/members/2/proj_name", ""), "ProjBeta"));
  CHECK_EQ(dm_json_bool(pstBootGrp, "/members/2/cross_project", DM_FALSE), DM_TRUE);

  dm_json_doc_free(pstBootDoc);
  dm_json_doc_free(pstBootAllDoc);
  dm_json_doc_free(pstListDoc);
  t870__fini_env();
  (void)dm_fs_rm_rf(acDir);
  CHECK_EQ(dm_mem_leaked_bytes(), 0u);
  return 0;
}

static const dm_json_val_t *t870__find_bot_by_id(dm_in const dm_json_val_t *pstArr,
                                                 dm_in int64 i64BotID)
{
  size_t uN = dm_json_arr_size(pstArr);
  size_t uI = 0u;
  for (uI = 0u; uI < uN; uI++)
  {
    const dm_json_val_t *pstIt = dm_json_arr_get(pstArr, uI);
    if (dm_json_int(pstIt, "/id", 0) == i64BotID)
      return pstIt;
  }
  return NULL;
}

static int tc_bf870_05_bf1030_bootstrap_avatar_json_parity(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  char acSql[2048];
  int64 i64Now = bf_now_utc_ms();
  dm_json_doc_t *pstBootDoc = NULL;
  dm_json_doc_t *pstBootAllDoc = NULL;
  dm_json_doc_t *pstSnapDoc = NULL;
  const dm_json_val_t *pstBootBots = NULL;
  const dm_json_val_t *pstBootAllBots = NULL;
  const dm_json_val_t *pstSnapBots = NULL;
  const dm_json_val_t *pstBootB10 = NULL;
  const dm_json_val_t *pstBootAllB10 = NULL;
  const dm_json_val_t *pstSnapB10 = NULL;
  const dm_json_val_t *pstBootB20 = NULL;
  const char *pcCustomAvatar =
      "{\"schema\":\"plush_v1\",\"animal\":\"fox\",\"palette\":\"coral\",\"vest\":\"amber\"}";

  CHECK_EQ(bf_test_db_fixture_make_dir("bf870_05", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/t870_05.sqlite", acDir);
  CHECK_EQ(t870__init_env(acDb, BF_CROLE_PRIMARY), DM_OK);

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id,proj_uid,name,stage,description,stages_json,manager_bot_id,"
      "created_ms,updated_ms) VALUES(1,'prj_1030','P1030','S4','d','[]',10,%lld,%lld);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,role_name,avatar_json,org_role,"
      "exec_device_id,created_ms,updated_ms) VALUES "
      "(10,'bot_1030_custom',1,'BotFox','BE','%s','worker','dev_primary',%lld,%lld),"
      "(20,'bot_1030_empty',1,'BotDefault','FE','{}','worker','dev_primary',%lld,%lld);",
      (long long)i64Now, (long long)i64Now, pcCustomAvatar, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now);
  CHECK_EQ(t870__exec_sql(acSql), DM_OK);

  CHECK_EQ(t870__call_rpc(DM_ROLE_MOBILE, BF_RPC_WORKSPACE_BOOTSTRAP_SNAPSHOT, "{\"proj_id\":1}",
                          &pstBootDoc),
           DM_OK);
  CHECK_EQ(
      t870__call_rpc(DM_ROLE_MOBILE, BF_RPC_WORKSPACE_BOOTSTRAP_SNAPSHOT, "{}", &pstBootAllDoc),
      DM_OK);
  CHECK_EQ(t870__call_rpc(DM_ROLE_UI, BF_RPC_CHAT_SNAPSHOT, "{}", &pstSnapDoc), DM_OK);
  CHECK(NULL != pstBootDoc);
  CHECK(NULL != pstBootAllDoc);
  CHECK(NULL != pstSnapDoc);

  pstBootBots = dm_json_obj_get(dm_json_doc_root(pstBootDoc), "bots");
  pstBootAllBots = dm_json_obj_get(dm_json_doc_root(pstBootAllDoc), "bots");
  pstSnapBots = dm_json_obj_get(dm_json_doc_root(pstSnapDoc), "bots");

  pstBootB10 = t870__find_bot_by_id(pstBootBots, 10);
  pstBootAllB10 = t870__find_bot_by_id(pstBootAllBots, 10);
  pstSnapB10 = t870__find_bot_by_id(pstSnapBots, 10);
  pstBootB20 = t870__find_bot_by_id(pstBootBots, 20);
  CHECK(NULL != pstBootB10);
  CHECK(NULL != pstBootAllB10);
  CHECK(NULL != pstSnapB10);
  CHECK(NULL != pstBootB20);

  /* Custom avatar_json: exact 1:1 parity between 5939 bootstrap_snapshot and chat.snapshot */
  CHECK(0 == strcmp(dm_json_str(pstBootB10, "/avatar_json", ""), pcCustomAvatar));
  CHECK(0 == strcmp(dm_json_str(pstBootAllB10, "/avatar_json", ""), pcCustomAvatar));
  CHECK(0 == strcmp(dm_json_str(pstBootB10, "/avatar_json", ""),
                    dm_json_str(pstSnapB10, "/avatar_json", "MISMATCH")));

  /* Empty '{}' row normalized via bf_chat__normalize_avatar_json to BF_CHAT_DEFAULT_AVATAR_JSON */
  CHECK(0 == strcmp(dm_json_str(pstBootB20, "/avatar_json", ""), BF_CHAT_DEFAULT_AVATAR_JSON));

  dm_json_doc_free(pstBootDoc);
  dm_json_doc_free(pstBootAllDoc);
  dm_json_doc_free(pstSnapDoc);
  t870__fini_env();
  (void)dm_fs_rm_rf(acDir);
  CHECK_EQ(dm_mem_leaked_bytes(), 0u);
  return 0;
}

int main(void)
{
  if (0 != tc_bf870_01_bootstrap_dynamic_library())
    return 1;
  if (0 != tc_bf870_02_update_nodes_quota_and_6147_fwd())
    return 1;
  if (0 != tc_bf870_03_bf971_no_phantom_media_urls())
    return 1;
  if (0 != tc_bf870_04_bf1021_bootstrap_conv_members_parity())
    return 1;
  if (0 != tc_bf870_05_bf1030_bootstrap_avatar_json_parity())
    return 1;
  (void)printf("[PASS] test_bf870_bootstrap_media_update (5/5)\n");
  return 0;
}
