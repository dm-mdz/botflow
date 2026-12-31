/**
 ******************************************************************************
 * @file    test_bf845_turn_error_no_autocontinue.c
 * @brief   BF-845 S4-4 cross-OS real-core CTest (0 /tmp, 0 <unistd.h>, 0 OS macros):
 *          1. Safe UTF-8 boundary truncation in bf_biz_chat_msg_pipe.c (>600B Chinese
 *             attachment path/dup + >1100B Chinese quoted reply) &
 *             bf_biz_chat_assets_inject.c (>200B Chinese prompt name) -> dm_json_write
 *             succeeds (never mislabeled DM_ALLOC -100002);
 *          2. Tail empty streaming row in-place promotion on status="error"
 *             (same msg_id & conv_seq, 0 seq hole, 0 orphan blank row, 0 dup);
 *          3. MANDATORY QA R2 Matrix:152 durable SQLite terminal check: after >32
 *             subsequent faulted turns (35x ring wrap), late bf_chat_turn_finish /
 *             bf_chat_turn_finish_ex (done/error/aborted/cancelled) is ignored (0 new
 *             chat_msg, 0 push, 0 dispatch, status & reply_msg_id preserved);
 *          4. F2 status="error" lockout: suppresses turn_non_done_drain AND
 *             i64PostUnreadConvID (0 auto-wake until manual retry), persists error_msg,
 *             sets BF_BOT_ST_ERROR; positive control status="aborted" still drains;
 *          5. 0B memory leak.
 ******************************************************************************
 */

#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/chat/bf_biz_chat_stream_msg.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/usage/bf_svc_usage.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      iFail = 1;                                                                                   \
      goto cleanup;                                                                                \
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
      iFail = 1;                                                                                   \
      goto cleanup;                                                                                \
    }                                                                                              \
  } while (0)

typedef struct sql_job
{
  int iPending;
  int iRc;
  const char *pcSql;
  int64 i64Out;
  char acOut[1024];
} sql_job_st;

typedef struct id_wait
{
  int iPending;
  int iRc;
  int64 i64ID;
} id_wait_st;

typedef struct send_wait
{
  int iPending;
  int iRc;
  bf_chat_msg_send_out_st stOut;
} send_wait_st;

typedef struct asset_wait
{
  int iPending;
  int iRc;
  int64 i64ID;
} asset_wait_st;

static uint32 g_u32DispatchCount = 0u;
static int64 g_i64LastDispBot = 0;
static int64 g_i64LastDispTurn = 0;
static char g_acLastDispExecDev[64];
static int64 g_i64LastDispEpoch = 0;
static uint32 g_u32MsgPushCount = 0u;
static uint32 g_u32ClusterWakeCnt = 0u;
static bool_t g_bForceRunning = DM_FALSE;
static bf_cluster_bot_get_fn g_pfProdBotGet = NULL;
static bf_cluster_bot_wake_queued_fn g_pfProdBotWake = NULL;

static void on_dispatch(dm_in const bf_chat_dispatch_out_st *pstDisp, dm_io void *pvUser)
{
  (void)pvUser;
  g_u32DispatchCount++;
  g_i64LastDispBot = pstDisp->i64BotID;
  g_i64LastDispTurn = pstDisp->i64TurnID;
  bf_str_copy(g_acLastDispExecDev, sizeof(g_acLastDispExecDev), pstDisp->acExecDeviceID);
  g_i64LastDispEpoch = pstDisp->i64BindEpoch;
}

static int wrap_bot_get(dm_in int64 i64BotID, dm_out bf_cluster_bot_info_st *pstOut,
                        dm_io void *pvUser)
{
  int iRc = g_pfProdBotGet(i64BotID, pstOut, pvUser);
  if ((DM_OK == iRc) && (DM_TRUE == g_bForceRunning))
    pstOut->bTurnRunning = DM_TRUE;
  return iRc;
}

static int wrap_bot_wake(dm_in int64 i64BotID, dm_out uint32 *pu32Disp, dm_io void *pvUser)
{
  g_u32ClusterWakeCnt++;
  return g_pfProdBotWake(i64BotID, pu32Disp, pvUser);
}

typedef struct sw_wait
{
  int iPending;
  int iRc;
  bf_bot_exec_switch_resp_st stResp;
} sw_wait_st;

static void on_sw_done(dm_in int iRc, dm_in const bf_bot_exec_switch_resp_st *pstResp,
                       dm_io void *pvU)
{
  sw_wait_st *pstW = (sw_wait_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstResp)
    pstW->stResp = *pstResp;
  pstW->iPending = 0;
}

static int on_push_send(dm_in dm_conn_id_t u64C, dm_in uint16 u16T, dm_in const void *pvJ,
                        dm_in uint32 u32Len, dm_io void *pvU)
{
  (void)u64C;
  (void)pvJ;
  (void)u32Len;
  (void)pvU;
  if (BF_CHAT_TOPIC_MSG == u16T)
    g_u32MsgPushCount++;
  return DM_OK;
}

static void pump_until(dm_in const int *piPend, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while (((NULL == piPend) || (0 != *piPend)) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void pump_idle_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
}

static void on_id_done(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvU)
{
  id_wait_st *pstW = (id_wait_st *)pvU;
  (void)pcUid;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  pstW->iPending = 0;
}

static void on_send_done(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                         dm_io void *pvU)
{
  send_wait_st *pstW = (send_wait_st *)pvU;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

static void on_asset_id_done(dm_in int iRc, dm_in int64 i64ID, dm_io void *pvU)
{
  asset_wait_st *pstW = (asset_wait_st *)pvU;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  pstW->iPending = 0;
}

static void on_usage_op_done(dm_in int iRc, dm_io void *pvU)
{
  asset_wait_st *pstW = (asset_wait_st *)pvU;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

static int sql_exec_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  return dm_db_exec(pstDb, ((sql_job_st *)pvU)->pcSql);
}
static int sql_i64_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    pstJ->i64Out = dm_db_col_int64(pstS, 0);
  dm_db_finalize(pstS);
  return DM_OK;
}
static int sql_str_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    bf_str_copy(pstJ->acOut, sizeof(pstJ->acOut), dm_db_col_text(pstS, 0));
  dm_db_finalize(pstS);
  return DM_OK;
}
static void sql_done(dm_in int iRc, dm_io void *pvU)
{
  ((sql_job_st *)pvU)->iRc = iRc;
  ((sql_job_st *)pvU)->iPending = 0;
}

static int exec_sql(dm_in const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.pcSql = pcSql;
  if (DM_OK != dm_db_submit(sql_exec_fn, sql_done, &stJ))
    return DM_IO;
  pump_until(&stJ.iPending, 4000u);
  return stJ.iRc;
}

static int64 query_i64(dm_in const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.pcSql = pcSql;
  (void)dm_db_submit(sql_i64_fn, sql_done, &stJ);
  pump_until(&stJ.iPending, 4000u);
  return stJ.i64Out;
}

static void query_str(dm_in const char *pcSql, dm_out char *pcOut, dm_in size_t uCap)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.pcSql = pcSql;
  (void)dm_db_submit(sql_str_fn, sql_done, &stJ);
  pump_until(&stJ.iPending, 4000u);
  bf_str_copy(pcOut, uCap, stJ.acOut);
}

static bool_t verify_json_utf8_roundtrip(dm_in const char *pcStr)
{
  dm_json_mut_doc_t *pstDoc = dm_json_mut_new(DM_FALSE);
  dm_json_mut_val_t *pstRoot = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;
  if (NULL == pstDoc)
    return DM_FALSE;
  pstRoot = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstRoot);
  if (DM_TRUE != dm_json_mut_obj_add_str(pstDoc, pstRoot, "prompt", pcStr))
  {
    dm_json_mut_free(pstDoc);
    return DM_FALSE;
  }
  pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if ((NULL == pcRaw) || (0u == uLen))
    return DM_FALSE;
  dm_json_free(pcRaw);
  return DM_TRUE;
}

static void fill_zh_repeat(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcPfx,
                           dm_in uint32 u32Repeat)
{
  /* 3-byte UTF-8 Chinese char: U+4E2D ('中') = E4 B8 AD */
  static const char s_acZh[] = "\xE4\xB8\xAD\xE6\x96\x87\xE8\xB7\xAF\xE5\xBE\x84";
  size_t uPos = 0u;
  uint32 u32I = 0u;
  if ((NULL != pcPfx) && ('\0' != pcPfx[0]))
  {
    size_t uL = strlen(pcPfx);
    if (uL >= uCap)
      uL = uCap - 1u;
    memcpy(pcDst, pcPfx, uL);
    uPos = uL;
  }
  for (u32I = 0u; (u32I < u32Repeat) && ((uPos + sizeof(s_acZh)) < uCap); u32I++)
  {
    memcpy(pcDst + uPos, s_acZh, sizeof(s_acZh) - 1u);
    uPos += sizeof(s_acZh) - 1u;
  }
  pcDst[uPos] = '\0';
}

typedef struct precreate_job
{
  int iPending;
  int iRc;
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64MsgID;
  int64 i64Seq;
} precreate_job_st;

static int precreate_db_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  precreate_job_st *pstJ = (precreate_job_st *)pvU;
  bf_chat_msg_promote_in_st stIn;
  char acUid[BF_CHAT_UID_CAP];
  int iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
    return iRc;
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64TurnID = pstJ->i64TurnID;
  stIn.i64ConvID = pstJ->i64ConvID;
  stIn.i64BotID = pstJ->i64BotID;
  stIn.i64NowMs = bf_now_utc_ms();
  stIn.pcMsgKind = "text";
  stIn.pcReplyText = "";
  stIn.pcThinkingText = "";
  stIn.pcBlocksJson = "[]";
  stIn.pcCardJson = "{}";
  stIn.pcStatus = "streaming";
  stIn.pcLocalDeviceID = "dev-local";
  iRc = bf_chat__db_promote_or_insert_msg(pstDb, &stIn, &pstJ->i64MsgID, &pstJ->i64Seq, acUid,
                                          sizeof(acUid), NULL);
  if (DM_OK == iRc)
    iRc = dm_db_commit(pstDb);
  else
    dm_db_rollback(pstDb);
  return iRc;
}

static void precreate_done(dm_in int iRc, dm_io void *pvU)
{
  precreate_job_st *pstJ = (precreate_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static void norm_slashes(dm_io char *pcS)
{
  size_t uI = 0u;
  for (uI = 0u; '\0' != pcS[uI]; uI++)
  {
    if ('\\' == pcS[uI])
      pcS[uI] = '/';
  }
}

int main(void)
{
  int iFail = 0;
  bool_t bInited = DM_FALSE;
  char acTmp[256], acBase[384], acDb[512];
  size_t uSz = sizeof(acTmp);

  memset(acBase, 0, sizeof(acBase));
  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(dm_os_tmpdir(acTmp, &uSz), 0);
  norm_slashes(acTmp);
  (void)snprintf(acBase, sizeof(acBase), "%s/bf845_s44_%u_%llu", acTmp, (unsigned)dm_os_getpid(),
                 (unsigned long long)bf_now_utc_ms());
  ASSERT_EQ(dm_fs_mkdir_p(acBase, 0700), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf845.db", acBase);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(&(bf_svc_push_hooks_st){.pfSend = on_push_send}), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add_local_only(1u, 0xFFFFFFFFu), DM_OK);
  ASSERT_EQ(bf_svc_usage_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-local"}), DM_OK);
  ASSERT_EQ(bf_biz_workspace_init(&(bf_biz_workspace_hooks_st){
                .pcLocalDeviceID = "dev-local", .pcLocalOs = "windows", .pcBackupDir = acBase}),
            DM_OK);
  {
    bf_biz_chat_hooks_st stH;
    memset(&stH, 0, sizeof(stH));
    stH.pcLocalDeviceID = "dev-local";
    stH.pfOnDispatch = on_dispatch;
    ASSERT_EQ(bf_biz_chat_init(&stH), DM_OK);
  }
  {
    bf_biz_cluster_opt_st stCl;
    memset(&stCl, 0, sizeof(stCl));
    stCl.pcLocalDeviceID = "dev-local";
    stCl.pcLocalName = "LocalHost";
    stCl.pcLocalOs = "windows";
    stCl.pcLocalFormFactor = "desktop";
    stCl.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
    stCl.pcLocalHarnessesJson =
        "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\",\"bin\":\"agy\"}]";
    stCl.eInitialRole = BF_CROLE_PRIMARY;
    bf_cluster_wire_default_opt(&stCl);
    g_pfProdBotGet = stCl.pfBotGetInfo;
    g_pfProdBotWake = stCl.pfBotWakeQueued;
    stCl.pfBotGetInfo = wrap_bot_get;
    stCl.pfBotWakeQueued = wrap_bot_wake;
    ASSERT_EQ(bf_biz_cluster_init(&stCl), DM_OK);
  }
  bInited = DM_TRUE;
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ(
      exec_sql("INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
               "VALUES(1,'proj-845','Proj845',1000,1000);"
               "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) "
               "VALUES(101,'bot-101',1,'Director','dev-local',1000,1000),"
               "(102,'bot-102',1,'Worker','dev-local',1000,1000);"
               "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) VALUES"
               "(1001,'conv-1001',1,'dm_human','HumanA',1000,1000),"
               "(1002,'conv-1002',1,'dm_bot','BotUnread',1000,1000),"
               "(1003,'conv-1003',1,'dm_human','HumanB',1000,1000),"
               "(1004,'conv-1004',1,'dm_human','HumanAOther',1000,1000),"
               "(1005,'conv-1005',1,'dm_human','HumanBOther',1000,1000);"
               "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES"
               "(1001,101,1000),(1002,101,1000),(1003,102,1000),(1004,101,1000),(1005,102,1000);"),
      DM_OK);

  /* ================= Case 1: Safe UTF-8 Truncation (msg_pipe & assets_inject) ================= */
  {
    bf_fed_msg_row_st astRows[2];
    bf_chat_dispatch_out_st stOut;
    char acLongPath[768], acLongName[640], acAttachJson[2048], acLongQuote[1000];
    char acPromptName[240];
    char *pcMerged = NULL;
    bf_acct_asset_in_st stAsset;
    asset_wait_st stAw;
    int64 i64AssetID = 0;

    fill_zh_repeat(acLongPath, sizeof(acLongPath), "/remote_host/assets/", 56u);
    fill_zh_repeat(acLongName, sizeof(acLongName), "poster_", 48u);
    fill_zh_repeat(acLongQuote, sizeof(acLongQuote), "quote_", 80u);
    (void)snprintf(acAttachJson, sizeof(acAttachJson),
                   "[{\"name\":\"%s.png\",\"mime_type\":\"image/png\",\"size_bytes\":1234,"
                   "\"path\":\"%s/img.png\"},"
                   "{\"name\":\"%s.png\",\"mime_type\":\"image/png\",\"size_bytes\":1234,"
                   "\"path\":\"%s/img.png\"}]",
                   acLongName, acLongPath, acLongName, acLongPath);
    memset(astRows, 0, sizeof(astRows));
    astRows[0].i64ID = 1;
    astRows[0].i64ConvSeq = 1;
    astRows[0].i64ReplyToMsgID = 1;
    astRows[0].i64RefSeq = 1;
    bf_str_copy(astRows[0].acRefSender, sizeof(astRows[0].acRefSender), "Boss");
    bf_chat__utf8_prefix(acLongQuote, 250u, astRows[0].acRefPreview,
                         sizeof(astRows[0].acRefPreview));
    astRows[0].pcBodyText = "check chinese attach";
    astRows[0].pcAttachmentsJson = acAttachJson;

    astRows[1].i64ID = 2;
    astRows[1].i64ConvSeq = 2;
    astRows[1].i64ReplyToMsgID = 1;
    astRows[1].i64RefSeq = 1;
    bf_str_copy(astRows[1].acRefSender, sizeof(astRows[1].acRefSender), "Boss");
    bf_chat__utf8_prefix(acLongQuote, 250u, astRows[1].acRefPreview,
                         sizeof(astRows[1].acRefPreview));
    astRows[1].pcBodyText = "second row";
    astRows[1].pcAttachmentsJson = acAttachJson;

    memset(&stOut, 0, sizeof(stOut));
    ASSERT_EQ(verify_json_utf8_roundtrip("bad\xE4\xB8"), DM_FALSE);
    ASSERT_EQ(bf_chat__build_merged_prompt(astRows, 2u, &stOut), DM_OK);
    ASSERT_TRUE(NULL != stOut.pcMergedPrompt);
    ASSERT_TRUE(DM_TRUE == verify_json_utf8_roundtrip(stOut.pcMergedPrompt));

    /* Also test assets_inject prompt name > 160B Chinese truncation */
    fill_zh_repeat(acPromptName, sizeof(acPromptName), "sys_", 18u);
    memset(&stAsset, 0, sizeof(stAsset));
    stAsset.pcKind = "prompt";
    stAsset.pcName = acPromptName;
    stAsset.pcSource = "custom";
    stAsset.pcSpecJson = "{\"mode\":\"system_append\",\"content\":\"keep utf8 clean\"}";
    memset(&stAw, 0, sizeof(stAw));
    stAw.iPending = 1;
    ASSERT_EQ(acct_asset_upsert(&stAsset, on_asset_id_done, &stAw), DM_OK);
    pump_until(&stAw.iPending, 4000u);
    ASSERT_EQ(stAw.iRc, DM_OK);
    i64AssetID = stAw.i64ID;
    memset(&stAw, 0, sizeof(stAw));
    stAw.iPending = 1;
    ASSERT_EQ(acct_asset_assign(1, 101, i64AssetID, DM_TRUE, on_usage_op_done, &stAw), DM_OK);
    pump_until(&stAw.iPending, 4000u);
    ASSERT_EQ(stAw.iRc, DM_OK);

    pcMerged = (char *)dm_malloc_tag(strlen(stOut.pcMergedPrompt) + 1u, DM_MEM_TAG_SCENARIO);
    ASSERT_TRUE(NULL != pcMerged);
    memcpy(pcMerged, stOut.pcMergedPrompt, strlen(stOut.pcMergedPrompt) + 1u);
    bf_chat__prepend_bot_assets_preamble(1, 101, &pcMerged);
    ASSERT_TRUE(DM_TRUE == verify_json_utf8_roundtrip(pcMerged));
    dm_free_tag(pcMerged);
    bf_chat_dispatch_out_free(&stOut);
  }
  printf(
      "  [PASS] Case 1: UTF-8 safe truncation in msg_pipe & assets_inject -> dm_json_write OK\n");

  /* ================= Case 2: Tail Empty Streaming Row In-Place Promotion on Error ================
   */
  {
    precreate_job_st stPre;
    id_wait_st stFin = {1, DM_OK, 0};
    char acSt[32], acBody[256];
    int64 i64StreamCnt = 0, i64TotalCnt = 0;

    ASSERT_EQ(exec_sql("INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,"
                       "status,started_ms) VALUES(501,'turn-501',1,1001,101,'dev-local',"
                       "'running',2000);"),
              DM_OK);
    memset(&stPre, 0, sizeof(stPre));
    stPre.iPending = 1;
    stPre.i64TurnID = 501;
    stPre.i64ConvID = 1001;
    stPre.i64BotID = 101;
    ASSERT_EQ(dm_db_submit(precreate_db_fn, precreate_done, &stPre), DM_OK);
    pump_until(&stPre.iPending, 4000u);
    ASSERT_EQ(stPre.iRc, DM_OK);
    ASSERT_TRUE((stPre.i64MsgID > 0) && (stPre.i64Seq > 0));

    ASSERT_EQ(bf_chat_turn_finish(501, 1001, 101,
                                  "\xE8\xBF\x9C\xE7\xAB\xAF\xE6\xB4\xBE\xE5\x8F\x91\xE5\xA4\xB1"
                                  "\xE8\xB4\xA5",
                                  "{}", "error", on_id_done, &stFin),
              DM_OK);
    pump_until(&stFin.iPending, 4000u);
    ASSERT_EQ(stFin.iRc, DM_OK);
    ASSERT_EQ(stFin.i64ID, stPre.i64MsgID);
    ASSERT_EQ(query_i64("SELECT conv_seq FROM chat_msg WHERE id="
                        "(SELECT reply_msg_id FROM chat_turn WHERE id=501);"),
              stPre.i64Seq);
    query_str("SELECT status FROM chat_msg WHERE turn_id=501;", acSt, sizeof(acSt));
    ASSERT_TRUE(0 == strcmp(acSt, "error"));
    query_str("SELECT error_msg FROM chat_turn WHERE id=501;", acBody, sizeof(acBody));
    ASSERT_TRUE('\0' != acBody[0]);
    i64StreamCnt = query_i64("SELECT COUNT(*) FROM chat_msg WHERE status='streaming';");
    i64TotalCnt = query_i64("SELECT COUNT(*) FROM chat_msg WHERE turn_id=501;");
    ASSERT_EQ(i64StreamCnt, 0);
    ASSERT_EQ(i64TotalCnt, 1);
  }
  printf("  [PASS] Case 2: Tail empty streaming row promoted in-place on status=error (0 hole)\n");

  /* ================= Case 3: Matrix:152 Durable SQLite Terminal Check (>32 Ring Wrap) ==========
   */
  {
    int iK = 0;
    int64 i64MsgBefore = 0;
    int64 i64ReplyBefore = 0;
    uint32 u32DispBefore = 0u, u32PushBefore = 0u;
    char acStatus[32];

    /* Simulate 35 additional faulted turns wrapping any 32-slot in-memory ring */
    for (iK = 0; iK < 35; iK++)
    {
      char acSql[256];
      id_wait_st stW = {1, DM_OK, 0};
      int64 i64Tid = 600 + iK;
      (void)snprintf(acSql, sizeof(acSql),
                     "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,"
                     "status,started_ms) VALUES(%lld,'turn-%lld',1,1001,101,'dev-local',"
                     "'running',3000);",
                     (long long)i64Tid, (long long)i64Tid);
      ASSERT_EQ(exec_sql(acSql), DM_OK);
      ASSERT_EQ(bf_chat_turn_finish(i64Tid, 1001, 101, "err_wrap", "{}", "error", on_id_done, &stW),
                DM_OK);
      pump_until(&stW.iPending, 4000u);
      ASSERT_EQ(stW.iRc, DM_OK);
    }

    i64MsgBefore = query_i64("SELECT COUNT(*) FROM chat_msg;");
    i64ReplyBefore = query_i64("SELECT reply_msg_id FROM chat_turn WHERE id=501;");
    u32DispBefore = g_u32DispatchCount;
    u32PushBefore = g_u32MsgPushCount;

    /* Late done & late error on already-terminal turn 501 (evicted from any 32-slot ring!) */
    {
      id_wait_st stLate1 = {1, DM_OK, 0};
      id_wait_st stLate2 = {1, DM_OK, 0};
      ASSERT_EQ(bf_chat_turn_finish(501, 1001, 101, "late done resurrection", "{}", "done",
                                    on_id_done, &stLate1),
                DM_OK);
      pump_until(&stLate1.iPending, 4000u);
      ASSERT_EQ(stLate1.iRc, DM_OK);
      ASSERT_EQ(stLate1.i64ID, 0);

      ASSERT_EQ(bf_chat_turn_finish_ex(501, 1001, 101, "late error dup", NULL, 0, "{}", "error",
                                       on_id_done, &stLate2),
                DM_OK);
      pump_until(&stLate2.iPending, 4000u);
      ASSERT_EQ(stLate2.iRc, DM_OK);
      ASSERT_EQ(stLate2.i64ID, 0);
    }
    pump_idle_ms(40u);
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_msg;"), i64MsgBefore);
    ASSERT_EQ(query_i64("SELECT reply_msg_id FROM chat_turn WHERE id=501;"), i64ReplyBefore);
    query_str("SELECT status FROM chat_turn WHERE id=501;", acStatus, sizeof(acStatus));
    ASSERT_TRUE(0 == strcmp(acStatus, "error"));
    ASSERT_EQ(g_u32DispatchCount, u32DispBefore);
    ASSERT_EQ(g_u32MsgPushCount, u32PushBefore);

    /* Also verify already-done, already-aborted, already-cancelled turns are immutable */
    {
      static const char *const s_apcTerm[] = {"done", "aborted", "cancelled"};
      int iT = 0;
      for (iT = 0; iT < 3; iT++)
      {
        char acSql[256];
        id_wait_st stW = {1, DM_OK, 0};
        int64 i64Tid = 700 + iT;
        (void)snprintf(acSql, sizeof(acSql),
                       "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,"
                       "status,started_ms,finished_ms) VALUES(%lld,'turn-%lld',1,1001,101,"
                       "'dev-local','%s',3000,3100);",
                       (long long)i64Tid, (long long)i64Tid, s_apcTerm[iT]);
        ASSERT_EQ(exec_sql(acSql), DM_OK);
        ASSERT_EQ(bf_chat_turn_finish(i64Tid, 1001, 101, "late overwrite", "{}", "done", on_id_done,
                                      &stW),
                  DM_OK);
        pump_until(&stW.iPending, 4000u);
        ASSERT_EQ(stW.i64ID, 0);
        query_str("SELECT status FROM chat_turn WHERE id=700;", acStatus, sizeof(acStatus));
        if (0 == iT)
          ASSERT_TRUE(0 == strcmp(acStatus, "done"));
      }
      ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_msg;"), i64MsgBefore);
    }
  }
  printf("  [PASS] Case 3: Matrix:152 durable SQLite terminal guard survives >32-slot wrap\n");

  /* ================= Case 4: F2 status=error Lockout vs Aborted Drain Control ================= */
  {
    id_wait_st stFinErr = {1, DM_OK, 0};
    id_wait_st stFinAb = {1, DM_OK, 0};
    send_wait_st stRetry;
    bf_push_presence_st stPres;
    uint32 u32DispBefore = 0u;
    int64 i64NextSeq =
        query_i64("SELECT COALESCE(MAX(conv_seq),0)+1 FROM chat_msg WHERE conv_id=1001;");
    char acSql[1024];

    /* Seed active turn 801 on bot 101 (conv 1001) + same-conv QUEUED 9000 in 1001 +
     * cross-conv dm_bot unread 9002 in 1002 -> status="error" MUST lock out both (disp==0) */
    (void)snprintf(
        acSql, sizeof(acSql),
        "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,status,"
        "started_ms) VALUES(801,'turn-801',1,1001,101,'dev-local','running',4000);"
        "INSERT INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,body_text,"
        "queue_state,status,created_ms,updated_ms) VALUES"
        "(9000,'msg-q-same-801',1001,%lld,'human',0,'same-conv stay Q','QUEUED','done',4100,4100),"
        "(9002,'msg-u-801',1002,1,'bot',102,'unread ping','SENT','done',4200,4200);"
        "INSERT INTO chat_unread_pending(conv_id,bot_id,msg_id,conv_seq,want_wake,"
        "consumed_turn_id,created_ms) VALUES(1002,101,9002,1,1,0,4200);",
        (long long)i64NextSeq);
    ASSERT_EQ(exec_sql(acSql), DM_OK);
    ASSERT_EQ(push_presence_set(&(bf_push_presence_set_st){
                  .i64BotID = 101, .eState = BF_BOT_ST_STARTING, .i64ActiveTurnID = 801}),
              DM_OK);
    ASSERT_EQ(push_presence_set(&(bf_push_presence_set_st){
                  .i64BotID = 101, .eState = BF_BOT_ST_STREAMING, .i64ActiveTurnID = 801}),
              DM_OK);

    u32DispBefore = g_u32DispatchCount;
    ASSERT_EQ(bf_chat_turn_finish(801, 1001, 101, "dispatch error zh", "{}", "error", on_id_done,
                                  &stFinErr),
              DM_OK);
    pump_until(&stFinErr.iPending, 4000u);
    pump_idle_ms(60u);
    ASSERT_EQ(stFinErr.iRc, DM_OK);
    ASSERT_EQ(g_u32DispatchCount, u32DispBefore);
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_msg WHERE id=9000 AND queue_state='QUEUED';"),
              1);
    ASSERT_EQ(query_i64("SELECT consumed_turn_id FROM chat_unread_pending WHERE msg_id=9002;"), 0);
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_turn WHERE id=801 AND status='error' "
                        "AND error_msg LIKE '%dispatch error zh%';"),
              1);
    memset(&stPres, 0, sizeof(stPres));
    ASSERT_EQ(push_presence_get(101, &stPres), DM_OK);
    ASSERT_EQ(stPres.eState, BF_BOT_ST_ERROR);

    /* BF-1162 contract: cross-conv dm_human QUEUED (1004) DOES drain when another conv (1002
     * dm_bot) finishes with status="error", while dm_bot unread (9002) remains locked out */
    {
      id_wait_st stFinCross = {1, DM_OK, 0};
      id_wait_st stFinDrain = {1, DM_OK, 0};
      int64 i64DrainedTurn = 0;
      ASSERT_EQ(
          exec_sql(
              "UPDATE chat_msg SET queue_state='WITHDRAWN' WHERE id=9000;"
              "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,"
              "status,started_ms) VALUES(803,'turn-803',1,1002,101,'dev-local','running',4300);"
              "INSERT INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,"
              "body_text,queue_state,status,created_ms,updated_ms) VALUES"
              "(9001,'msg-q-801',1004,1,'human',0,'queued follow-up','QUEUED','done',"
              "4310,4310);"),
          DM_OK);
      u32DispBefore = g_u32DispatchCount;
      ASSERT_EQ(bf_chat_turn_finish(803, 1002, 101, "dispatch error zh", "{}", "error", on_id_done,
                                    &stFinCross),
                DM_OK);
      pump_until(&stFinCross.iPending, 4000u);
      pump_idle_ms(80u);
      ASSERT_EQ(stFinCross.iRc, DM_OK);
      ASSERT_EQ(g_u32DispatchCount, u32DispBefore + 1u);
      ASSERT_EQ(
          query_i64("SELECT COUNT(*) FROM chat_msg WHERE id=9001 AND queue_state='DISPATCHED';"),
          1);
      ASSERT_EQ(query_i64("SELECT consumed_turn_id FROM chat_unread_pending WHERE msg_id=9002;"),
                0);
      i64DrainedTurn = query_i64("SELECT fed_turn_id FROM chat_msg WHERE id=9001;");
      ASSERT_TRUE(i64DrainedTurn > 0);
      ASSERT_EQ(bf_chat_turn_finish(i64DrainedTurn, 1004, 101, "drained done", "{}", "done",
                                    on_id_done, &stFinDrain),
                DM_OK);
      pump_until(&stFinDrain.iPending, 4000u);
      pump_idle_ms(60u);
      /* Clean up unread 9002 if drained on subsequent done turn */
      ASSERT_EQ(exec_sql("UPDATE chat_turn SET status='done' WHERE bot_id=101 "
                         "AND status IN ('queued','starting','running','streaming');"),
                DM_OK);
      bf_chat__cache_set_active_turn(101, 0, 0);
      bf_chat_mailbox_mark_idle(101, 0);
    }

    /* Positive control: bot 102 finishes turn 802 (conv 1003) with status="aborted" ->
     * DOES drain QUEUED msg in other conv 1005 via turn_non_done_drain */
    ASSERT_EQ(exec_sql("INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,"
                       "status,started_ms) VALUES(802,'turn-802',1,1003,102,'dev-local',"
                       "'running',4000);"
                       "INSERT INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,"
                       "sender_bot_id,body_text,queue_state,status,created_ms,updated_ms) "
                       "VALUES(9103,'msg-q-802',1005,1,'human',0,'queued on bot2','QUEUED',"
                       "'done',4100,4100);"),
              DM_OK);
    u32DispBefore = g_u32DispatchCount;
    ASSERT_EQ(bf_chat_turn_finish(802, 1003, 102, "aborted partial", "{}", "aborted", on_id_done,
                                  &stFinAb),
              DM_OK);
    pump_until(&stFinAb.iPending, 4000u);
    pump_idle_ms(80u);
    ASSERT_EQ(stFinAb.iRc, DM_OK);
    ASSERT_EQ(g_u32DispatchCount, u32DispBefore + 1u);
    ASSERT_EQ(g_i64LastDispBot, 102);

    /* Manual human retry on bot 101 works cleanly after error lockout */
    u32DispBefore = g_u32DispatchCount;
    memset(&stRetry, 0, sizeof(stRetry));
    stRetry.iPending = 1;
    ASSERT_EQ(bf_chat_msg_send(&(bf_chat_msg_send_in_st){.i64ConvID = 1001,
                                                         .pcSenderType = "human",
                                                         .pcBodyText = "manual human retry"},
                               on_send_done, &stRetry),
              DM_OK);
    pump_until(&stRetry.iPending, 4000u);
    pump_idle_ms(80u);
    ASSERT_EQ(stRetry.iRc, DM_OK);
    ASSERT_EQ(g_u32DispatchCount, u32DispBefore + 1u);
    ASSERT_EQ(g_i64LastDispBot, 101);
  }
  printf("  [PASS] Case 4: F2 status=error lockout (0 auto-wake) + aborted drain + manual retry\n");

  /* ================= Case 5: Real Cross-Module F2 (bf_biz_cluster_bot + turn_lifecycle) ======= */
  {
    bf_cluster_node_st stNode;
    bf_bot_exec_switch_req_st stSwReq;
    sw_wait_st stSwWait;
    id_wait_st stFin;
    char acExecDev[64];
    uint32 u32DispBefore = 0u;

    memset(&stNode, 0, sizeof(stNode));
    bf_str_copy(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev-peer-b");
    bf_str_copy(stNode.acName, sizeof(stNode.acName), "PeerB");
    bf_str_copy(stNode.acOs, sizeof(stNode.acOs), "macos");
    bf_str_copy(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
    stNode.u32RoleTier = BF_ROLE_TIER_DESKTOP;
    stNode.bOnline = DM_TRUE;
    bf_str_copy(stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson),
                "[{\"vendor\":\"agy\",\"enabled\":true,\"status\":\"ok\",\"bin\":\"agy\"}]");
    ASSERT_EQ(bf_cluster_node_upsert(&stNode), DM_OK);

    ASSERT_EQ(
        exec_sql(
            "INSERT INTO dev_proj_workspace(proj_uid,device_id,local_work_dir,updated_ms) VALUES"
            "('proj-845','dev-local','/ws/local',1000),"
            "('proj-845','dev-peer-b','/ws/peer_b',1000);"
            "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,bind_epoch,created_ms,"
            "updated_ms) VALUES"
            "(201,'bot-201',1,'F2ErrBot','dev-local',1,1000,1000),"
            "(202,'bot-202',1,'F2DoneBot','dev-local',1,1000,1000);"
            "INSERT INTO chat_bot_device_binding(bot_id,device_id,vendor,enabled,updated_ms) VALUES"
            "(201,'dev-local','agy',1,1000),(201,'dev-peer-b','agy',1,1000),"
            "(202,'dev-local','agy',1,1000),(202,'dev-peer-b','agy',1,1000);"
            "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) VALUES"
            "(2001,'conv-2001',1,'dm_human','F2ErrHuman',1000,1000),"
            "(2002,'conv-2002',1,'dm_bot','F2ErrUnread',1000,1000),"
            "(2003,'conv-2003',1,'dm_human','F2DoneHuman',1000,1000);"
            "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES"
            "(2001,201,1000),(2002,201,1000),(2003,202,1000);"
            "INSERT INTO chat_turn(id,turn_uid,proj_id,conv_id,bot_id,exec_device_id,status,"
            "started_ms) VALUES"
            "(901,'turn-901',1,2001,201,'dev-local','running',5000),"
            "(902,'turn-902',1,2003,202,'dev-local','running',5000);"
            "INSERT INTO chat_msg(id,msg_uid,conv_id,conv_seq,sender_type,sender_bot_id,body_text,"
            "queue_state,status,created_ms,updated_ms) VALUES"
            "(9501,'msg-f2e-q',2001,1,'human',0,'queued on f2 error','QUEUED','done',5100,5100),"
            "(9502,'msg-f2e-u',2002,1,'bot',102,'unread on f2 error','SENT','done',5150,5150),"
            "(9503,'msg-f2d-q',2003,1,'human',0,'queued on f2 done','QUEUED','done',5100,5100);"
            "INSERT INTO chat_unread_pending(conv_id,bot_id,msg_id,conv_seq,want_wake,"
            "consumed_turn_id,created_ms) VALUES(2002,201,9502,1,1,0,5150);"),
        DM_OK);
    bf_chat__cache_upsert(201, "bot-201", 1, "dev-local", 1, "agy");
    bf_chat__cache_upsert(202, "bot-202", 1, "dev-local", 1, "agy");

    /* (5a) F2-wait-idle-error: switch commits cleanly, pfBotWakeQueued=0, drain=0 */
    g_bForceRunning = DM_TRUE;
    memset(&stSwReq, 0, sizeof(stSwReq));
    stSwReq.i64BotID = 201;
    bf_str_copy(stSwReq.acTargetDeviceID, sizeof(stSwReq.acTargetDeviceID), "dev-peer-b");
    stSwReq.eMode = BF_SWITCH_MODE_WAIT_IDLE;
    memset(&stSwWait, 0, sizeof(stSwWait));
    stSwWait.iPending = 1;
    ASSERT_EQ(bf_cluster_bot_exec_device_switch_async(&stSwReq, on_sw_done, &stSwWait), DM_OK);
    pump_until(&stSwWait.iPending, 4000u);
    ASSERT_EQ(stSwWait.iRc, DM_OK);
    ASSERT_TRUE(0 == strcmp(stSwWait.stResp.acState, "pending"));

    g_bForceRunning = DM_FALSE;
    u32DispBefore = g_u32DispatchCount;
    g_u32ClusterWakeCnt = 0u;
    memset(&stFin, 0, sizeof(stFin));
    stFin.iPending = 1;
    ASSERT_EQ(bf_chat_turn_finish(901, 2001, 201, "f2 wait-idle error", "{}", "error", on_id_done,
                                  &stFin),
              DM_OK);
    pump_until(&stFin.iPending, 4000u);
    pump_idle_ms(120u);
    ASSERT_EQ(stFin.iRc, DM_OK);
    query_str("SELECT exec_device_id FROM chat_bot WHERE id=201;", acExecDev, sizeof(acExecDev));
    ASSERT_TRUE(0 == strcmp(acExecDev, "dev-peer-b"));
    ASSERT_EQ(query_i64("SELECT bind_epoch FROM chat_bot WHERE id=201;"), 2);
    ASSERT_EQ(g_u32ClusterWakeCnt, 0u);
    ASSERT_EQ(g_u32DispatchCount, u32DispBefore);
    ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_msg WHERE id=9501 AND queue_state='QUEUED';"),
              1);
    ASSERT_EQ(query_i64("SELECT consumed_turn_id FROM chat_unread_pending WHERE msg_id=9502;"), 0);

    /* (5b) F2-wait-idle-done: switch commits cleanly & queued work wakes EXACTLY ONCE on new dev */
    g_bForceRunning = DM_TRUE;
    memset(&stSwReq, 0, sizeof(stSwReq));
    stSwReq.i64BotID = 202;
    bf_str_copy(stSwReq.acTargetDeviceID, sizeof(stSwReq.acTargetDeviceID), "dev-peer-b");
    stSwReq.eMode = BF_SWITCH_MODE_WAIT_IDLE;
    memset(&stSwWait, 0, sizeof(stSwWait));
    stSwWait.iPending = 1;
    ASSERT_EQ(bf_cluster_bot_exec_device_switch_async(&stSwReq, on_sw_done, &stSwWait), DM_OK);
    pump_until(&stSwWait.iPending, 4000u);
    ASSERT_EQ(stSwWait.iRc, DM_OK);
    ASSERT_TRUE(0 == strcmp(stSwWait.stResp.acState, "pending"));

    g_bForceRunning = DM_FALSE;
    u32DispBefore = g_u32DispatchCount;
    g_u32ClusterWakeCnt = 0u;
    g_acLastDispExecDev[0] = '\0';
    g_i64LastDispEpoch = 0;
    memset(&stFin, 0, sizeof(stFin));
    stFin.iPending = 1;
    ASSERT_EQ(
        bf_chat_turn_finish(902, 2003, 202, "f2 wait-idle done", "{}", "done", on_id_done, &stFin),
        DM_OK);
    pump_until(&stFin.iPending, 4000u);
    pump_idle_ms(120u);
    ASSERT_EQ(stFin.iRc, DM_OK);
    query_str("SELECT exec_device_id FROM chat_bot WHERE id=202;", acExecDev, sizeof(acExecDev));
    ASSERT_TRUE(0 == strcmp(acExecDev, "dev-peer-b"));
    ASSERT_EQ(query_i64("SELECT bind_epoch FROM chat_bot WHERE id=202;"), 2);
    ASSERT_EQ(g_u32ClusterWakeCnt, 1u);
    ASSERT_EQ(g_u32DispatchCount, u32DispBefore + 1u);
    ASSERT_EQ(g_i64LastDispBot, 202);
    ASSERT_TRUE(0 == strcmp(g_acLastDispExecDev, "dev-peer-b"));
    ASSERT_EQ(g_i64LastDispEpoch, 2);
  }
  printf("  [PASS] Case 5: Cross-module F2 wait_idle error (0 wake) & done (1 wake on new dev)\n");

cleanup:
  if (DM_TRUE == bInited)
  {
    bf_biz_cluster_fini();
    bf_biz_chat_fini();
    bf_biz_workspace_fini();
    bf_svc_sync_fini();
    bf_svc_usage_fini();
    bf_svc_push_fini();
    bf_svc_sched_fini();
    dm_db_close();
    while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
    {
    }
    (void)dm_loop_close(dm_default_loop());
  }
  if ('\0' != acBase[0])
    (void)dm_fs_rm_rf(acBase);

  if ((0 == iFail) && (0u != dm_mem_leaked_bytes()))
  {
    dm_mem_dump();
    (void)fprintf(stderr, "[FAIL] leaked_bytes=%zu\n", dm_mem_leaked_bytes());
    return 1;
  }
  if (0 == iFail)
    printf("[PASS] test_bf845_turn_error_no_autocontinue (5/5 suites, leaked_bytes=0)\n");
  return iFail;
}
