/**
 * @file bf_biz_chat_resume.c
 * @brief BF-570 重启后 30 分钟内意外中断本地对话自动错峰续跑与单次防环熔断。
 */
#define DM_LOG_MOD "biz.chat.resume"

#include "bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BR_WIN_MS 1800000LL
#define BR_INIT_MS 2000u
#define BR_CLUSTER_INIT_MS 5000u
#define BR_STEP_MS 1000u
#define BR_ORPHAN_DELAY_MS 5000u
#define BR_MAX_CONCUR 12u
#define BR_STEP_BATCH 4u
#define BR_MAX_CANDS 128u

typedef struct bf_chat_resume_cand
{
  int64 i64ConvID, i64BotID;
  char acOrigTurnUID[128], acBotUID[BF_CHAT_UID_CAP], acConvUID[BF_CHAT_UID_CAP];
  char acOrigTrigger[32], acFedIdsJson[256];
} bf_chat_resume_cand_st;

typedef struct bf_chat_resume_job
{
  bf_chat_resume_cand_st stCand;
  bf_chat_rt_snap_st stSnap;
  bf_chat_dispatch_out_st stDisp;
  bool_t bSkipped, bCircuitTripped;
  int64 i64ProjID;
  int64 i64SysMsgID, i64SysSeq, i64SysMs;
  char acSysMsgUID[BF_CHAT_UID_CAP];
  bool_t bSysDedupHit;
  const char *pcSysBody, *pcSysCard;
} bf_chat_resume_job_st;
static struct
{
  bool_t bShuttingDown;
  uint32 u32SchedJobID, u32OrphanJobID, u32Count, u32Cursor, u32InFlight;
  bf_chat_resume_cand_st astCands[BR_MAX_CANDS];
  bool_t abCircuitTripped[BR_MAX_CANDS];
} g_stRM;
static void bf_chat__resume_timer_cb(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser);
static void bf_chat__orphan_timer_cb(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser);

static bool_t bf_chat__resume_is_follower(void)
{
  bf_cluster_status_st stCl;
  memset(&stCl, 0, sizeof(stCl));
  if (DM_OK != bf_cluster_status_get(&stCl))
  {
    return DM_FALSE;
  }
  if ((BF_CROLE_PRIMARY != stCl.eRole) && (BF_CROLE_STANDALONE != stCl.eRole))
  {
    return DM_TRUE;
  }
  if (('\0' != stCl.acPrimaryDeviceID[0]) && ('\0' != stCl.acLocalDeviceID[0]) &&
      (0 != strcmp(stCl.acPrimaryDeviceID, stCl.acLocalDeviceID)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static uint32 bf_chat__resume_init_delay_ms(void)
{
  bf_cluster_status_st stCl;
  memset(&stCl, 0, sizeof(stCl));
  if ((DM_OK == bf_cluster_status_get(&stCl)) && (BF_CROLE_PRIMARY == stCl.eRole))
  {
    return BR_CLUSTER_INIT_MS;
  }
  return BR_INIT_MS;
}

static void bf_chat__resume_arm(dm_in uint32 u32DelayMs)
{
  bf_sched_job_req_st stReq = {.pcKey = "chat.boot_resume",
                               .eScope = BF_SCHED_SCOPE_LOCAL_ONLY,
                               .u32DelayMs = u32DelayMs,
                               .pfCb = bf_chat__resume_timer_cb};
  if (g_stRM.bShuttingDown || (!g_stBfChatMgr.bInited) || (g_stRM.u32Cursor >= g_stRM.u32Count) ||
      (DM_TRUE == bf_chat__resume_is_follower()))
    return;
  if (0u != g_stRM.u32SchedJobID)
    (void)sched_cancel(g_stRM.u32SchedJobID);
  g_stRM.u32SchedJobID = 0u;
  (void)sched_schedule(&stReq, &g_stRM.u32SchedJobID);
}
void bf_chat__resume_collect_candidates_db(dm_in dm_db_st *pstDb, dm_in const char *pcLocalDeviceID,
                                           dm_in int64 i64NowMs)
{
  static const char *const kSql =
      "SELECT t.conv_id,t.bot_id,COALESCE(t.trigger_by,''),COALESCE(t.fed_msg_ids_json,'[]'),"
      "COALESCE(t.turn_uid,''),COALESCE(b.bot_uid,''),COALESCE(c.conv_uid,'') "
      "FROM chat_turn t JOIN chat_conv c ON c.id=t.conv_id "
      "LEFT JOIN chat_bot b ON b.id=t.bot_id "
      "WHERE t.id IN ("
      " SELECT MAX(t2.id) FROM chat_turn t2"
      " WHERE (t2.exec_device_id=?1 OR t2.exec_device_id='' OR t2.exec_device_id='local')"
      " AND t2.bot_id>0 GROUP BY t2.bot_id)"
      " AND c.dissolved=0 AND t.started_ms>0 AND t.started_ms>=?2"
      " AND (t.status IN ('queued','starting','running','streaming')"
      "  OR (t.status='interrupted' AND t.error_msg='core shutdown before turn finished'))"
      " ORDER BY t.started_ms ASC,t.id ASC LIMIT 128;";
  dm_stmt_st *pstS = NULL;
  const char *pcDev =
      ((NULL != pcLocalDeviceID) && ('\0' != pcLocalDeviceID[0])) ? pcLocalDeviceID : "local";
  memset(&g_stRM, 0, sizeof(g_stRM));
  if ((NULL == pstDb) || (DM_OK != dm_db_prep(pstDb, kSql, &pstS)))
    return;
  (void)dm_db_bind_text(pstS, 1, pcDev, -1);
  (void)dm_db_bind_int64(pstS, 2, i64NowMs - BR_WIN_MS);
  while ((DM_DB_ROW == dm_db_step(pstS)) && (g_stRM.u32Count < BR_MAX_CANDS))
  {
    bf_chat_resume_cand_st *pstC = &g_stRM.astCands[g_stRM.u32Count++];
    pstC->i64ConvID = dm_db_col_int64(pstS, 0);
    pstC->i64BotID = dm_db_col_int64(pstS, 1);
    bf_chat__copy_str(pstC->acOrigTrigger, sizeof(pstC->acOrigTrigger), dm_db_col_text(pstS, 2));
    bf_chat__copy_str(pstC->acFedIdsJson, sizeof(pstC->acFedIdsJson), dm_db_col_text(pstS, 3));
    bf_chat__copy_str(pstC->acOrigTurnUID, sizeof(pstC->acOrigTurnUID), dm_db_col_text(pstS, 4));
    bf_chat__copy_str(pstC->acBotUID, sizeof(pstC->acBotUID), dm_db_col_text(pstS, 5));
    bf_chat__copy_str(pstC->acConvUID, sizeof(pstC->acConvUID), dm_db_col_text(pstS, 6));
  }
  dm_db_finalize(pstS);
}
static int bf_chat__resume_db_build_disp(dm_in dm_db_st *pstDb, dm_io bf_chat_resume_job_st *pstJ,
                                         dm_in const bf_chat_bot_st *pstBot)
{
  static const char *const kSql =
      "SELECT body_text FROM chat_msg WHERE conv_id=?1 AND queue_state!='WITHDRAWN' "
      "AND (id=?2 OR (sender_type IN ('human','system') AND card_json NOT LIKE '%boot_resume%')) "
      "ORDER BY (CASE WHEN id=?2 THEN 0 ELSE 1 END),conv_seq DESC LIMIT 1;";
  const bf_chat_resume_cand_st *pstC = &pstJ->stCand;
  dm_stmt_st *pstS = NULL;
  int64 i64Mid = ('[' == pstC->acFedIdsJson[0]) ? strtoll(pstC->acFedIdsJson + 1, NULL, 10) : 0;
  char acOrig[768] = "", *pcBuf = NULL;
  if (DM_OK == dm_db_prep(pstDb, kSql, &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstC->i64ConvID);
    (void)dm_db_bind_int64(pstS, 2, i64Mid);
    if (DM_DB_ROW == dm_db_step(pstS))
      bf_chat__utf8_prefix(dm_db_col_text(pstS, 0), 220u, acOrig, sizeof(acOrig));
    dm_db_finalize(pstS);
  }
  if (NULL == (pcBuf = (char *)dm_malloc_tag(1024u, DM_MEM_TAG_SCENARIO)))
    return DM_ALLOC;
  (void)snprintf(pcBuf, 1024u,
                 "[系统自动续跑] 上次执行因程序重启意外中断。请先核查已落盘文件与工作状态，"
                 "避免重复产生副作用，从断点继续完成以下原请求：\n%s",
                 ('\0' != acOrig[0]) ? acOrig : "继续上次未完成任务");
  pstJ->stDisp.i64ConvID = pstC->i64ConvID;
  pstJ->stDisp.i64BotID = pstC->i64BotID;
  bf_chat__copy_str(pstJ->stDisp.acBotUID, sizeof(pstJ->stDisp.acBotUID),
                    ('\0' != pstBot->acBotUID[0]) ? pstBot->acBotUID : pstC->acBotUID);
  bf_chat__copy_str(pstJ->stDisp.acConvUID, sizeof(pstJ->stDisp.acConvUID), pstC->acConvUID);
  pstJ->stDisp.i64BindEpoch = pstBot->i64BindEpoch;
  pstJ->stDisp.pcMergedPrompt = pcBuf;
  pstJ->stDisp.pcFedMsgIdsJson = bf_chat__strdup(pstC->acFedIdsJson);
  pstJ->stDisp.pcDedupAttachJson = bf_chat__strdup("[]");
  bf_chat__copy_str(pstJ->stDisp.acExecDeviceID, sizeof(pstJ->stDisp.acExecDeviceID),
                    pstBot->acExecDeviceID);
  return DM_OK;
}

static int bf_chat__boot_resume_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  static const char *const kBrk = "SELECT 1 FROM chat_turn WHERE conv_id=?1 AND bot_id=?2 "
                                  "AND trigger_by='boot_resume' AND started_ms>=?3 LIMIT 1;";
  static const char *const kIns =
      "INSERT INTO chat_turn (turn_uid,proj_id,conv_id,bot_id,exec_device_id,bind_epoch,"
      "trigger_by,chain_depth,chain_count,fed_msg_ids_json,status,started_ms) "
      "VALUES (?1,?2,?3,?4,?5,?6,'boot_resume',0,0,?7,'starting',?8);";
  bf_chat_resume_job_st *pstJ = (bf_chat_resume_job_st *)pvUser;
  const bf_chat_resume_cand_st *pstC = &pstJ->stCand;
  dm_stmt_st *pstS = NULL;
  bf_chat_bot_st stBot = {0};
  bf_chat_mb_admit_out_st stAdmit = {0};
  bool_t bDis = DM_FALSE,
         bHit = (0 == strcmp(pstC->acOrigTrigger, "boot_resume")) ? DM_TRUE : DM_FALSE;
  int64 i64Pid = 0, i64Now = bf_now_utc_ms();
  char acKind[BF_CHAT_SHORT_CAP] = "", acRand[BF_CHAT_UID_CAP];
  int iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
    return iRc;
  (void)bf_chat_mailbox_admit_db(pstDb, &pstJ->stSnap, pstC->i64BotID, pstC->i64ConvID,
                                 BF_MB_INTENT_BOOT_RESUME, pstC->acOrigTurnUID, i64Now, &stAdmit);
  if ((DM_OK != bf_chat__db_is_conv_dissolved(pstDb, pstC->i64ConvID, &bDis, &i64Pid, acKind,
                                              sizeof(acKind))) ||
      bDis || (DM_OK != bf_chat__db_load_bot(pstDb, pstC->i64BotID, &stBot)) ||
      bf_chat__snap_bot_paused(&pstJ->stSnap, pstC->i64BotID) ||
      (!bf_chat__snap_dev_online(&pstJ->stSnap, stBot.acExecDeviceID)) ||
      (BF_MB_ACT_LAUNCH != stAdmit.eAction))
  {
    pstJ->bSkipped = DM_TRUE;
    return dm_db_commit(pstDb);
  }
  pstJ->i64ProjID = i64Pid;
  pstJ->i64SysMs = i64Now;
  if ((!bHit) && ('\0' != pstC->acOrigTurnUID[0]) &&
      (DM_OK == dm_db_prep(pstDb,
                           "SELECT 1 FROM chat_msg WHERE conv_id=?1 AND sender_type='system' "
                           "AND card_json LIKE ?2 LIMIT 1;",
                           &pstS)))
  {
    char acPat[192];
    (void)snprintf(acPat, sizeof(acPat), "%%\"orig_turn_uid\":\"%s\"%%", pstC->acOrigTurnUID);
    (void)dm_db_bind_int64(pstS, 1, pstC->i64ConvID);
    (void)dm_db_bind_text(pstS, 2, acPat, -1);
    bHit = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if ((!bHit) && (DM_OK == dm_db_prep(pstDb, kBrk, &pstS)))
  {
    (void)dm_db_bind_int64(pstS, 1, pstC->i64ConvID);
    (void)dm_db_bind_int64(pstS, 2, pstC->i64BotID);
    (void)dm_db_bind_int64(pstS, 3, i64Now - BR_WIN_MS);
    bHit = (DM_DB_ROW == dm_db_step(pstS)) ? DM_TRUE : DM_FALSE;
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (bHit)
  {
    char acClientID[192];
    bf_chat_sys_msg_in_st stSysIn;
    bf_chat_sys_msg_out_st stSysOut;
    pstJ->bCircuitTripped = DM_TRUE;
    pstJ->pcSysBody = "上次自动续跑仍被中断，为防死循环已暂停自动恢复，请核查后点击继续";
    pstJ->pcSysCard = "{\"reason\":\"boot_resume_breaker\"}";
    if ('\0' != pstC->acOrigTurnUID[0])
      (void)snprintf(acClientID, sizeof(acClientID), "breaker:%lld:%s", (long long)pstC->i64ConvID,
                     pstC->acOrigTurnUID);
    else
      (void)snprintf(acClientID, sizeof(acClientID), "breaker:%lld:%lld",
                     (long long)pstC->i64ConvID, (long long)pstC->i64BotID);
    memset(&stSysIn, 0, sizeof(stSysIn));
    stSysIn.i64ConvID = pstC->i64ConvID;
    stSysIn.pcClientMsgID = acClientID;
    stSysIn.pcMsgKind = "system";
    stSysIn.pcBodyText = pstJ->pcSysBody;
    stSysIn.pcCardJson = pstJ->pcSysCard;
    stSysIn.pcOriginDeviceID = pstJ->stSnap.acLocalDeviceID;
    stSysIn.i64NowMs = i64Now;
    iRc = bf_chat__db_insert_system_msg_ex(pstDb, &stSysIn, &stSysOut);
    if (DM_OK == iRc)
    {
      pstJ->i64SysMsgID = stSysOut.i64MsgID;
      pstJ->i64SysSeq = stSysOut.i64ConvSeq;
      bf_chat__copy_str(pstJ->acSysMsgUID, sizeof(pstJ->acSysMsgUID), stSysOut.acMsgUID);
      pstJ->bSysDedupHit = stSysOut.bDedupHit;
    }
    return (DM_OK == iRc) ? dm_db_commit(pstDb) : (dm_db_rollback(pstDb), iRc);
  }
  bf_chat__gen_uuid(acRand, sizeof(acRand));
  (void)snprintf(pstJ->stDisp.acTurnUID, sizeof(pstJ->stDisp.acTurnUID), "%.47s:%lld:%lld:%.36s",
                 stBot.acExecDeviceID, (long long)i64Pid, (long long)pstC->i64ConvID, acRand);
  if (DM_OK == (iRc = dm_db_prep(pstDb, kIns, &pstS)))
  {
    (void)dm_db_bind_text(pstS, 1, pstJ->stDisp.acTurnUID, -1);
    (void)dm_db_bind_int64(pstS, 2, i64Pid);
    (void)dm_db_bind_int64(pstS, 3, pstC->i64ConvID);
    (void)dm_db_bind_int64(pstS, 4, pstC->i64BotID);
    (void)dm_db_bind_text(pstS, 5, stBot.acExecDeviceID, -1);
    (void)dm_db_bind_int64(pstS, 6, stBot.i64BindEpoch);
    (void)dm_db_bind_text(pstS, 7, ('\0' != pstC->acFedIdsJson[0]) ? pstC->acFedIdsJson : "[]", -1);
    (void)dm_db_bind_int64(pstS, 8, i64Now);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
    if (DM_OK == iRc)
      pstJ->stDisp.i64TurnID = dm_db_last_rowid(pstDb);
  }
  if (DM_OK == iRc)
    iRc = bf_chat__resume_db_build_disp(pstDb, pstJ, &stBot);
  if (DM_OK == iRc)
  {
    char acResumeCard[256];
    char acClientID[192];
    bf_chat_sys_msg_in_st stSysIn;
    bf_chat_sys_msg_out_st stSysOut;
    pstJ->pcSysBody = "已自动接续重启前中断的任务";
    if ('\0' != pstC->acOrigTurnUID[0])
    {
      (void)snprintf(acResumeCard, sizeof(acResumeCard),
                     "{\"reason\":\"boot_resume\",\"orig_turn_uid\":\"%s\"}", pstC->acOrigTurnUID);
      (void)snprintf(acClientID, sizeof(acClientID), "resume:%lld:%s", (long long)pstC->i64ConvID,
                     pstC->acOrigTurnUID);
    }
    else
    {
      bf_chat__copy_str(acResumeCard, sizeof(acResumeCard), "{\"reason\":\"boot_resume\"}");
      (void)snprintf(acClientID, sizeof(acClientID), "resume:%lld:%lld", (long long)pstC->i64ConvID,
                     (long long)pstC->i64BotID);
    }
    pstJ->pcSysCard = "{\"reason\":\"boot_resume\"}";
    memset(&stSysIn, 0, sizeof(stSysIn));
    stSysIn.i64ConvID = pstC->i64ConvID;
    stSysIn.pcClientMsgID = acClientID;
    stSysIn.pcMsgKind = "system";
    stSysIn.pcBodyText = pstJ->pcSysBody;
    stSysIn.pcCardJson = acResumeCard;
    stSysIn.pcOriginDeviceID = pstJ->stSnap.acLocalDeviceID;
    stSysIn.i64NowMs = i64Now;
    iRc = bf_chat__db_insert_system_msg_ex(pstDb, &stSysIn, &stSysOut);
    if (DM_OK == iRc)
    {
      pstJ->i64SysMsgID = stSysOut.i64MsgID;
      pstJ->i64SysSeq = stSysOut.i64ConvSeq;
      bf_chat__copy_str(pstJ->acSysMsgUID, sizeof(pstJ->acSysMsgUID), stSysOut.acMsgUID);
      pstJ->bSysDedupHit = stSysOut.bDedupHit;
    }
  }
  return (DM_OK == iRc) ? dm_db_commit(pstDb) : (dm_db_rollback(pstDb), iRc);
}
static void bf_chat__boot_resume_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_chat_resume_job_st *pstJ = (bf_chat_resume_job_st *)pvUser;
  uint32 u32I = 0u;
  if (g_stRM.u32InFlight > 0u)
    g_stRM.u32InFlight--;
  if ((!g_stRM.bShuttingDown) && g_stBfChatMgr.bInited && (DM_OK == iRc))
  {
    if ((pstJ->i64SysMsgID > 0) && (DM_FALSE == pstJ->bSysDedupHit))
    {
      bf_chat_msg_send_out_st stM = {.i64MsgID = pstJ->i64SysMsgID,
                                     .i64ConvSeq = pstJ->i64SysSeq,
                                     .eQueueState = BF_QSTATE_SENT};
      bf_chat__copy_str(stM.acMsgUID, sizeof(stM.acMsgUID), pstJ->acSysMsgUID);
      bf_chat__emit_msg_created_push(&stM, pstJ->stCand.i64ConvID, 0, pstJ->i64SysMs, "system", "",
                                     pstJ->pcSysBody, "[]", pstJ->pcSysCard);
      if ('\0' != pstJ->acSysMsgUID[0])
      {
        bf_chat__notify_sync_change("msg", pstJ->acSysMsgUID, NULL);
      }
    }
    if (DM_TRUE == pstJ->bCircuitTripped)
    {
      for (u32I = 0u; u32I < g_stRM.u32Count; u32I++)
      {
        if (g_stRM.astCands[u32I].i64BotID == pstJ->stCand.i64BotID)
          g_stRM.abCircuitTripped[u32I] = DM_TRUE;
      }
      (void)bf_task_on_bot_turn_failed(
          pstJ->i64ProjID, pstJ->stCand.i64BotID, 0, "BOOT_RESUME_BREAKER",
          "boot auto-resume circuit breaker tripped after repeated core restart");
    }
    else if ((!pstJ->bSkipped) && (pstJ->stDisp.i64TurnID > 0))
    {
      bf_chat__clear_bot_task_submitted(pstJ->stDisp.i64BotID);
      bf_chat__clear_bot_conv_sent(pstJ->stDisp.i64BotID);
      bf_chat__cache_set_active_turn(pstJ->stDisp.i64BotID, pstJ->stDisp.i64TurnID,
                                     pstJ->stDisp.i64ConvID);
      bf_chat_mailbox_mark_active(pstJ->stDisp.i64BotID, pstJ->stDisp.acBotUID,
                                  pstJ->stDisp.i64TurnID, pstJ->stDisp.acTurnUID,
                                  pstJ->stDisp.i64ConvID, pstJ->stDisp.acExecDeviceID);
      if (NULL != g_stBfChatMgr.stHooks.pfOnDispatch)
        g_stBfChatMgr.stHooks.pfOnDispatch(&pstJ->stDisp, g_stBfChatMgr.stHooks.pvUser);
    }
  }
  bf_chat_dispatch_out_free(&pstJ->stDisp);
  dm_free_tag(pstJ);
}
static void bf_chat__orphan_timer_cb(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  int64 ai64Resumed[BR_MAX_CANDS];
  uint32 u32Cnt = 0u, u32I = 0u;
  (void)pstCtx;
  (void)pvUser;
  g_stRM.u32OrphanJobID = 0u;
  if (g_stRM.bShuttingDown || (!g_stBfChatMgr.bInited) ||
      (DM_TRUE == bf_chat__resume_is_follower()))
    return;
  for (u32I = 0u; u32I < g_stRM.u32Count; u32I++)
  {
    if ((DM_FALSE == g_stRM.abCircuitTripped[u32I]) && (g_stRM.astCands[u32I].i64BotID > 0))
      ai64Resumed[u32Cnt++] = g_stRM.astCands[u32I].i64BotID;
  }
  (void)bf_task_recover_boot_orphans((u32Cnt > 0u) ? ai64Resumed : NULL, u32Cnt);
}
static void bf_chat__resume_timer_cb(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  uint32 u32I = 0u, u32Act = g_stRM.u32InFlight, u32Launched = 0u;
  (void)pstCtx;
  (void)pvUser;
  g_stRM.u32SchedJobID = 0u;
  if (g_stRM.bShuttingDown || (!g_stBfChatMgr.bInited) ||
      (DM_TRUE == bf_chat__resume_is_follower()))
    return;
  for (u32I = 0u; u32I < g_stRM.u32Cursor; u32I++)
    u32Act += bf_chat__cache_bot_has_active_turn(g_stRM.astCands[u32I].i64BotID, NULL) ? 1u : 0u;
  if (u32Act >= BR_MAX_CONCUR)
  {
    bf_chat__resume_arm(BR_STEP_MS);
    return;
  }
  while ((g_stRM.u32Cursor < g_stRM.u32Count) && (u32Act < BR_MAX_CONCUR) &&
         (u32Launched < BR_STEP_BATCH))
  {
    bf_chat_resume_cand_st stC = g_stRM.astCands[g_stRM.u32Cursor++];
    bf_chat_resume_job_st *pstJ = NULL;
    if (bf_chat__is_bot_paused(stC.i64BotID) ||
        (DM_TRUE == bf_chat_mailbox_is_bot_busy(stC.i64BotID, NULL, NULL)))
      continue;
    pstJ = (bf_chat_resume_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
    if (NULL == pstJ)
      break;
    pstJ->stCand = stC;
    bf_chat__snap_capture(&pstJ->stSnap, stC.i64BotID);
    g_stRM.u32InFlight++;
    if (DM_OK != dm_db_submit(bf_chat__boot_resume_db_job, bf_chat__boot_resume_done, pstJ))
    {
      g_stRM.u32InFlight--;
      dm_free_tag(pstJ);
      break;
    }
    u32Act++;
    u32Launched++;
  }
  if (g_stRM.u32Cursor < g_stRM.u32Count)
    bf_chat__resume_arm(BR_STEP_MS);
}
void bf_chat_boot_resume_schedule(void)
{
  bf_sched_job_req_st stOrphanReq = {.pcKey = "chat.boot_orphan_tasks",
                                     .eScope = BF_SCHED_SCOPE_LOCAL_ONLY,
                                     .u32DelayMs = BR_ORPHAN_DELAY_MS,
                                     .pfCb = bf_chat__orphan_timer_cb};
  if (DM_TRUE == bf_chat__resume_is_follower())
    return;
  bf_chat__resume_arm(bf_chat__resume_init_delay_ms());
  if ((!g_stRM.bShuttingDown) && g_stBfChatMgr.bInited)
  {
    if (0u != g_stRM.u32OrphanJobID)
      (void)sched_cancel(g_stRM.u32OrphanJobID);
    g_stRM.u32OrphanJobID = 0u;
    (void)sched_schedule(&stOrphanReq, &g_stRM.u32OrphanJobID);
  }
}
void bf_chat_boot_resume_cancel(void)
{
  g_stRM.bShuttingDown = DM_TRUE;
  if (0u != g_stRM.u32SchedJobID)
    (void)sched_cancel(g_stRM.u32SchedJobID);
  if (0u != g_stRM.u32OrphanJobID)
    (void)sched_cancel(g_stRM.u32OrphanJobID);
  g_stRM.u32SchedJobID = g_stRM.u32OrphanJobID = g_stRM.u32Count = g_stRM.u32Cursor = 0u;
  (void)sched_cancel_key("chat.boot_resume");
  (void)sched_cancel_key("chat.boot_orphan_tasks");
}
