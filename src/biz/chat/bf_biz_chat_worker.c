/**
 ******************************************************************************
 * @file    bf_biz_chat_worker.c
 * @brief   BF-613 动态扩缩容临时分身（Elastic Worker）B2 核心业务实现：
 *          spawn / precheck_retire / host_stop / retire / wake / list_retired
 *          及 BF-610 导库两遍母岗 UID 重映射助手。
 *          严守 BF-ARCH-01（L3 零 #include api/）与 BF-ARCH-02（仅写 biz/chat 独占表）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.worker"

#include "bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/catalog/bf_catalog_gen.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <dm.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/screen.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_WORKER_DEV_SNAP_MAX 64u
#define BF_WORKER_ACTIVE_SNAP_MAX 64u
#define BF_WORKER_AUTONUM_MAX 512u
#define BF_WORKER_REMAP_MAX 1024u

/* ======================== 通用辅助（权限等级 / 快照 / 名称解析） ======================== */

static int bf_worker__perm_rank(dm_in const char *pcMode)
{
  static const struct
  {
    const char *pcMode;
    int iRank;
  } s_astRanks[] = {
      {"plan", 0}, {"default", 1}, {"acceptEdits", 2},       {"autoEdit", 2}, {"build", 2},
      {"auto", 3}, {"turbo", 4},   {"bypassPermissions", 4}, {"fullAuto", 4}, {"yolo", 4},
  };
  uint32 u32I = 0u;

  if ((NULL == pcMode) || ('\0' == pcMode[0]))
    return -1;
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_astRanks); u32I++)
  {
    if (0 == strcmp(pcMode, s_astRanks[u32I].pcMode))
      return s_astRanks[u32I].iRank;
  }
  return -1;
}

static bool_t bf_worker__perm_within_ceiling(dm_in const char *pcParentVendor,
                                             dm_in const char *pcParentPerm,
                                             dm_in const char *pcTargetVendor,
                                             dm_in const char *pcTargetPerm)
{
  const bf_cat_perm_mode_st *pstParentPm = bf_cat_perm_mode_find(pcParentVendor, pcParentPerm);
  const bf_cat_perm_mode_st *pstReqPm = bf_cat_perm_mode_find(pcTargetVendor, pcTargetPerm);
  int iParentRank = bf_worker__perm_rank(pcParentPerm);
  int iReqRank = bf_worker__perm_rank(pcTargetPerm);
  bool_t bParentSkip = (NULL != pstParentPm) ? pstParentPm->bSkipPerms : DM_FALSE;

  if ((NULL == pstReqPm) || (iParentRank < 0) || (iReqRank < 0) || (iReqRank > iParentRank))
    return DM_FALSE;
  return ((DM_TRUE == pstReqPm->bSkipPerms) && (DM_FALSE == bParentSkip)) ? DM_FALSE : DM_TRUE;
}

static void bf_worker__trim_str(dm_in const char *pcSrc, dm_out char *pcDst, dm_in size_t uCap)
{
  size_t uLen = 0u;
  const char *pcStart = pcSrc;

  if ((NULL == pcDst) || (0u == uCap))
    return;
  pcDst[0] = '\0';
  if (NULL == pcSrc)
    return;
  while (('\0' != *pcStart) && isspace((unsigned char)*pcStart))
    pcStart++;
  uLen = strlen(pcStart);
  while ((uLen > 0u) && isspace((unsigned char)pcStart[uLen - 1u]))
    uLen--;
  if (uLen >= uCap)
    uLen = bf_chat__utf8_safe_len(pcStart, uLen, uCap - 1u);
  if (uLen > 0u)
    memcpy(pcDst, pcStart, uLen);
  pcDst[uLen] = '\0';
}

typedef struct bf_worker_dev_allow_snap
{
  bool_t bHasHook;
  uint32 u32Count;
  char aacDevs[BF_WORKER_DEV_SNAP_MAX][BF_CHAT_DEV_CAP];
  bool_t abAllowed[BF_WORKER_DEV_SNAP_MAX];
} bf_worker_dev_allow_snap_st;

static void bf_worker__snap_add_dev(dm_io bf_worker_dev_allow_snap_st *pstSnap,
                                    dm_in const char *pcDevID)
{
  uint32 u32I = 0u;
  if ((NULL == pcDevID) || ('\0' == pcDevID[0]) || (pstSnap->u32Count >= BF_WORKER_DEV_SNAP_MAX))
    return;
  for (u32I = 0u; u32I < pstSnap->u32Count; u32I++)
  {
    if (0 == strcmp(pstSnap->aacDevs[u32I], pcDevID))
      return;
  }
  bf_chat__copy_str(pstSnap->aacDevs[pstSnap->u32Count], sizeof(pstSnap->aacDevs[0]), pcDevID);
  pstSnap->abAllowed[pstSnap->u32Count] =
      (NULL != g_stBfChatMgr.stHooks.pfIsExecDeviceAllowed)
          ? g_stBfChatMgr.stHooks.pfIsExecDeviceAllowed(pcDevID, g_stBfChatMgr.stHooks.pvUser)
          : DM_TRUE;
  pstSnap->u32Count++;
}

static void bf_worker__snap_capture_devs(dm_out bf_worker_dev_allow_snap_st *pstSnap,
                                         dm_in const char *pcExtraDevOpt)
{
  uint32 u32I = 0u;
  memset(pstSnap, 0, sizeof(*pstSnap));
  pstSnap->bHasHook = (NULL != g_stBfChatMgr.stHooks.pfIsExecDeviceAllowed) ? DM_TRUE : DM_FALSE;
  if (DM_FALSE == pstSnap->bHasHook)
    return;
  bf_worker__snap_add_dev(pstSnap, g_stBfChatMgr.acLocalDeviceID);
  bf_worker__snap_add_dev(pstSnap, pcExtraDevOpt);
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    if (DM_TRUE == g_stBfChatMgr.astExecCache[u32I].bUsed)
      bf_worker__snap_add_dev(pstSnap, g_stBfChatMgr.astExecCache[u32I].acExecDeviceID);
  }
}

static bool_t bf_worker__snap_is_dev_allowed(dm_in const bf_worker_dev_allow_snap_st *pstSnap,
                                             dm_in const char *pcDevID)
{
  uint32 u32I = 0u;
  if ((DM_FALSE == pstSnap->bHasHook) || (NULL == pcDevID) || ('\0' == pcDevID[0]))
    return DM_TRUE;
  for (u32I = 0u; u32I < pstSnap->u32Count; u32I++)
  {
    if (0 == strcmp(pstSnap->aacDevs[u32I], pcDevID))
      return pstSnap->abAllowed[u32I];
  }
  return DM_TRUE;
}

typedef struct bf_worker_active_snap
{
  uint32 u32Count;
  int64 ai64BotIDs[BF_WORKER_ACTIVE_SNAP_MAX];
} bf_worker_active_snap_st;

static void bf_worker__snap_capture_active(dm_out bf_worker_active_snap_st *pstSnap)
{
  uint32 u32I = 0u;
  memset(pstSnap, 0, sizeof(*pstSnap));
  for (u32I = 0u; u32I < BF_CHAT_BOT_CACHE_MAX; u32I++)
  {
    const bf_chat_bot_exec_cache_st *pstE = &g_stBfChatMgr.astExecCache[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ActiveTurnID > 0) &&
        (pstSnap->u32Count < BF_WORKER_ACTIVE_SNAP_MAX))
      pstSnap->ai64BotIDs[pstSnap->u32Count++] = pstE->i64BotID;
  }
}

static bool_t bf_worker__snap_has_active(dm_in const bf_worker_active_snap_st *pstSnap,
                                         dm_in int64 i64BotID)
{
  uint32 u32I = 0u;
  for (u32I = 0u; (i64BotID > 0) && (u32I < pstSnap->u32Count); u32I++)
  {
    if (pstSnap->ai64BotIDs[u32I] == i64BotID)
      return DM_TRUE;
  }
  return DM_FALSE;
}

/* ======================== DB 线程共用校验与主线程停机助手 ======================== */

static int bf_worker__db_load_target(dm_in dm_db_st *pstDb, dm_in int64 i64CallerBotID,
                                     dm_in int64 i64CallerProjID, dm_in int64 i64BotID,
                                     dm_in const char *pcBotUID, dm_in bool_t bRequireEphemeral,
                                     dm_out bf_chat_bot_st *pstOut)
{
  dm_stmt_st *pstS = NULL;
  int64 i64Resolved = i64BotID;
  int iRc = DM_OK;

  if (i64CallerBotID > 0)
  {
    int64 i64Proj = 0;
    int iEph = 0;
    int64 i64Ret = 0;
    iRc = dm_db_prep(pstDb, "SELECT proj_id, ephemeral, retired_ms FROM chat_bot WHERE id=?1;",
                     &pstS);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_int64(pstS, 1, i64CallerBotID);
    if (DM_DB_ROW != dm_db_step(pstS))
    {
      dm_db_finalize(pstS);
      return BF_MCP_E_FORBIDDEN;
    }
    i64Proj = dm_db_col_int64(pstS, 0);
    iEph = dm_db_col_int(pstS, 1);
    i64Ret = dm_db_col_int64(pstS, 2);
    dm_db_finalize(pstS);
    pstS = NULL;
    if (((i64CallerProjID > 0) && (i64Proj != i64CallerProjID)) || (0 != iEph) || (i64Ret > 0))
      return BF_MCP_E_FORBIDDEN;
  }
  if (i64Resolved <= 0)
  {
    if ((NULL == pcBotUID) || ('\0' == pcBotUID[0]))
      return DM_INVALID;
    iRc = dm_db_prep(pstDb, "SELECT id FROM chat_bot WHERE bot_uid=?1;", &pstS);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_text(pstS, 1, pcBotUID, -1);
    iRc = dm_db_step(pstS);
    i64Resolved = (DM_DB_ROW == iRc) ? dm_db_col_int64(pstS, 0) : 0;
    dm_db_finalize(pstS);
    if (DM_DB_ROW != iRc)
      return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }
  iRc = bf_chat__db_load_bot(pstDb, i64Resolved, pstOut);
  if (DM_OK != iRc)
    return iRc;
  if ((i64CallerProjID > 0) && (pstOut->i64ProjID != i64CallerProjID))
    return BF_MCP_E_FORBIDDEN;
  if ((DM_TRUE == bRequireEphemeral) && (DM_TRUE != pstOut->bEphemeral))
    return BF_CHAT_E_WORKER_NOT_EPHEMERAL;
  return DM_OK;
}

static int bf_worker__db_count_active(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                      dm_out uint32 *pu32CntOut)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb,
                       "SELECT COUNT(*) FROM chat_bot "
                       "WHERE proj_id=?1 AND ephemeral=1 AND retired_ms=0;",
                       &pstS);
  *pu32CntOut = 0u;
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, i64ProjID);
  if (DM_DB_ROW == dm_db_step(pstS))
    *pu32CntOut = (uint32)dm_db_col_int64(pstS, 0);
  dm_db_finalize(pstS);
  return DM_OK;
}

static int bf_worker__db_is_busy(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                 dm_in const bf_worker_active_snap_st *pstActiveSnap,
                                 dm_out bool_t *pbBusyOut)
{
  static const char *const s_apcSqls[] = {
      "SELECT 1 FROM chat_turn WHERE bot_id=?1 "
      "AND status IN ('queued','starting','streaming') LIMIT 1;",
      "SELECT 1 FROM chat_msg m JOIN chat_conv_member cm ON cm.conv_id = m.conv_id "
      "WHERE cm.bot_id = ?1 AND m.queue_state = 'QUEUED' LIMIT 1;",
      "SELECT 1 FROM chat_unread_pending "
      "WHERE bot_id=?1 AND consumed_turn_id=0 AND want_wake=1 LIMIT 1;",
  };
  uint32 u32I = 0u;

  *pbBusyOut = DM_FALSE;
  if (DM_TRUE == bf_worker__snap_has_active(pstActiveSnap, i64BotID))
  {
    *pbBusyOut = DM_TRUE;
    return DM_OK;
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcSqls); u32I++)
  {
    dm_stmt_st *pstS = NULL;
    int iRc = dm_db_prep(pstDb, s_apcSqls[u32I], &pstS);
    if (DM_OK != iRc)
      return iRc;
    (void)dm_db_bind_int64(pstS, 1, i64BotID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      *pbBusyOut = DM_TRUE;
      dm_db_finalize(pstS);
      return DM_OK;
    }
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

static uint32 bf_worker__parse_suffix_num(dm_in const char *pcName, dm_in const char *pcBase,
                                          dm_in size_t uBaseLen)
{
  const char *pcP = NULL;
  unsigned long ulVal = 0u;
  char *pcEnd = NULL;

  if ((NULL == pcName) || (0 != strncmp(pcName, pcBase, uBaseLen)) || ('-' != pcName[uBaseLen]))
    return 0u;
  pcP = pcName + uBaseLen + 1u;
  if (('\0' == *pcP) || (!isdigit((unsigned char)*pcP)))
    return 0u;
  ulVal = strtoul(pcP, &pcEnd, 10);
  if ((NULL == pcEnd) || ('\0' != *pcEnd) || (ulVal < 2u) || (ulVal > BF_WORKER_AUTONUM_MAX))
    return 0u;
  return (uint32)ulVal;
}

static int bf_worker__resolve_name_db(dm_in dm_db_st *pstDb, dm_in const bf_chat_bot_st *pstParent,
                                      dm_in const char *pcLabelRaw, dm_out char *pcNameOut,
                                      dm_in size_t uCap)
{
  char acTrim[BF_CHAT_NAME_CAP];
  bool_t abUsed[BF_WORKER_AUTONUM_MAX + 1u];
  bool_t bExactHit = DM_FALSE;
  const char *pcBase = NULL;
  size_t uBaseLen = 0u;
  const char *pcSql = NULL;
  dm_stmt_st *pstS = NULL;
  uint32 u32K = 2u;
  int iRc = DM_OK;

  bf_worker__trim_str(pcLabelRaw, acTrim, sizeof(acTrim));
  memset(abUsed, 0, sizeof(abUsed));
  pcBase = ('\0' != acTrim[0]) ? acTrim : pstParent->acName;
  uBaseLen = strlen(pcBase);
  pcSql = ('\0' != acTrim[0]) ? "SELECT name FROM chat_bot WHERE proj_id=?1 "
                                "AND NOT (ephemeral=1 AND retired_ms>0);"
                              : "SELECT name FROM chat_bot WHERE proj_id=?1 "
                                "AND (NOT (ephemeral=1 AND retired_ms>0) OR parent_bot_uid=?2);";
  iRc = dm_db_prep(pstDb, pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, pstParent->i64ProjID);
  if ('\0' == acTrim[0])
    (void)dm_db_bind_text(pstS, 2, pstParent->acBotUID, -1);
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcRowName = dm_db_col_text(pstS, 0);
    uint32 u32Num = bf_worker__parse_suffix_num(pcRowName, pcBase, uBaseLen);
    if (('\0' != acTrim[0]) && (0 == strcmp(pcRowName, acTrim)))
      bExactHit = DM_TRUE;
    if ((u32Num >= 2u) && (u32Num <= BF_WORKER_AUTONUM_MAX))
      abUsed[u32Num] = DM_TRUE;
  }
  dm_db_finalize(pstS);
  if (('\0' != acTrim[0]) && (DM_FALSE == bExactHit))
  {
    bf_chat__copy_str(pcNameOut, uCap, acTrim);
    return DM_OK;
  }
  for (u32K = 2u; (u32K <= BF_WORKER_AUTONUM_MAX) && (DM_TRUE == abUsed[u32K]); u32K++)
  {
  }
  (void)snprintf(pcNameOut, uCap, "%s-%u", pcBase, (unsigned)u32K);
  return DM_OK;
}

static void bf_worker__exec_local_stop(dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                       dm_in const char *pcDevFilterOpt,
                                       dm_in const char *pcReasonOpt, dm_out uint32 *pu32SlotsOut,
                                       dm_out uint32 *pu32TokensOut, dm_out uint32 *pu32TodosOut)
{
  bf_push_presence_set_st stIdle;
  const char *pcReason =
      ((NULL != pcReasonOpt) && ('\0' != pcReasonOpt[0])) ? pcReasonOpt : "worker_retired";

  *pu32SlotsOut =
      (NULL != g_stBfChatMgr.stHooks.pfOnWorkerRetireStop)
          ? g_stBfChatMgr.stHooks.pfOnWorkerRetireStop(i64BotID, g_stBfChatMgr.stHooks.pvUser)
          : 0u;
  *pu32TokensOut = gate_token_revoke_by_bot(i64BotID);
  *pu32TodosOut = gate_todo_cancel_by_turn(0, i64BotID, pcReason);
  bf_ws_bot_work_dir_evict_cache(pcBotUID, pcDevFilterOpt);
  bf_chat__cache_remove(i64BotID);
  memset(&stIdle, 0, sizeof(stIdle));
  stIdle.i64BotID = i64BotID;
  stIdle.eState = BF_BOT_ST_IDLE;
  (void)push_presence_set(&stIdle);
}

/* ======================== M2 推送构造 ======================== */

static void bf_worker__emit_bot_event_push(dm_in const char *pcEvent, dm_in const char *pcKey,
                                           dm_in const bf_chat_bot_st *pstBot)
{
  bf_chat_strbuf_st stSb;
  char acNum[256];

  bf_chat__sb_init(&stSb);
  (void)snprintf(acNum, sizeof(acNum),
                 "{\"event\":\"%s\",\"kind\":\"%s\",\"bot_id\":%lld,\"bot_uid\":\"", pcEvent,
                 pcEvent, (long long)pstBot->i64ID);
  if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acNum)) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acBotUID)))
  {
    (void)snprintf(acNum, sizeof(acNum),
                   "\",\"proj_id\":%lld,\"group_id\":%lld,\"role_id\":%lld,"
                   "\"parent_bot_id\":%lld,\"parent_bot_uid\":\"",
                   (long long)pstBot->i64ProjID, (long long)pstBot->i64GroupID,
                   (long long)pstBot->i64RoleID, (long long)pstBot->i64ParentBotID);
    if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acNum)) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acParentBotUID)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"name\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acName)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"role\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acRole)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"vendor\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acVendor)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"model\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acModel)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"effort\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acEffort)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"perm_mode\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acPermMode)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"service_tier\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acServiceTier)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"avatar_json\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acAvatarJson)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"exec_device_id\":\"")) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acExecDeviceID)) &&
        (DM_OK == bf_chat__sb_append_cstr(&stSb, "\",\"org_role\":\"")) &&
        (DM_OK ==
         bf_chat__sb_append_json_escaped(&stSb, bf_chat__normalize_org_role(pstBot->acOrgRole))))
    {
      (void)snprintf(acNum, sizeof(acNum),
                     "\",\"dm_conv_id\":%lld,\"pinned\":%s,\"hidden\":%s,\"sort_order\":%d,"
                     "\"bind_epoch\":%lld,\"handoff_summary\":%s,\"ephemeral\":%s,"
                     "\"retired_ms\":%lld}",
                     (long long)pstBot->i64DmConvID, pstBot->bPinned ? "true" : "false",
                     pstBot->bHidden ? "true" : "false", (int)pstBot->i32SortOrder,
                     (long long)pstBot->i64BindEpoch, pstBot->bHandoffSummary ? "true" : "false",
                     pstBot->bEphemeral ? "true" : "false", (long long)pstBot->i64RetiredMs);
      if (DM_OK == bf_chat__sb_append_cstr(&stSb, acNum))
        bf_chat__emit_push(BF_CHAT_TOPIC_BOT, pcKey, stSb.pcBuf);
    }
  }
  bf_chat__sb_free(&stSb);
}

static void bf_worker__emit_conv_created_push(dm_in const bf_chat_bot_st *pstBot)
{
  bf_chat_strbuf_st stSb;
  char acNum[192];

  if (pstBot->i64DmConvID <= 0)
    return;
  bf_chat__sb_init(&stSb);
  (void)snprintf(acNum, sizeof(acNum),
                 "{\"event\":\"conv_created\",\"conv_id\":%lld,\"proj_id\":%lld,"
                 "\"kind\":\"dm_human\",\"title\":\"",
                 (long long)pstBot->i64DmConvID, (long long)pstBot->i64ProjID);
  if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acNum)) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstBot->acName)))
  {
    (void)snprintf(acNum, sizeof(acNum), "\",\"member_bot_ids\":[%lld]}", (long long)pstBot->i64ID);
    if (DM_OK == bf_chat__sb_append_cstr(&stSb, acNum))
      bf_chat__emit_push(BF_CHAT_TOPIC_CONV, "conv.create", stSb.pcBuf);
  }
  bf_chat__sb_free(&stSb);
}

static void bf_worker__emit_retired_push(dm_in int64 i64ProjID, dm_in int64 i64ParentBotID,
                                         dm_in const bf_chat_worker_retire_out_st *pstOut)
{
  bf_chat_strbuf_st stSb;
  char acNum[224];

  bf_chat__sb_init(&stSb);
  (void)snprintf(acNum, sizeof(acNum),
                 "{\"event\":\"bot_retired\",\"kind\":\"bot_retired\",\"bot_id\":%lld,"
                 "\"bot_uid\":\"",
                 (long long)pstOut->i64BotID);
  if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acNum)) &&
      (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstOut->acBotUID)))
  {
    (void)snprintf(acNum, sizeof(acNum),
                   "\",\"proj_id\":%lld,\"parent_bot_id\":%lld,\"parent_bot_uid\":\"",
                   (long long)i64ProjID, (long long)i64ParentBotID);
    if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acNum)) &&
        (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstOut->acParentBotUID)))
    {
      (void)snprintf(acNum, sizeof(acNum),
                     "\",\"ephemeral\":true,\"hidden\":true,\"retired_ms\":%lld}",
                     (long long)pstOut->i64RetiredMs);
      if (DM_OK == bf_chat__sb_append_cstr(&stSb, acNum))
        bf_chat__emit_push(BF_CHAT_TOPIC_BOT, "bot.retire", stSb.pcBuf);
    }
  }
  bf_chat__sb_free(&stSb);
}

/* ======================== 1. bf_chat_worker_spawn ======================== */

typedef struct worker_spawn_job
{
  int64 i64CallerBotID;
  int64 i64CallerProjID;
  int64 i64ParentBotID;
  char acParentBotUID[BF_CHAT_UID_CAP];
  char acLabel[BF_CHAT_NAME_CAP];
  char acWorkDir[BF_CHAT_PATH_CAP];
  char acExecDeviceID[BF_CHAT_DEV_CAP];
  char acLocalDeviceID[BF_CHAT_DEV_CAP];
  char acVendor[BF_CHAT_SHORT_CAP];
  char acModel[BF_CHAT_MODEL_CAP];
  char acEffort[BF_CHAT_SHORT_CAP];
  char acPermMode[BF_CHAT_SHORT_CAP];
  bool_t bAllowCooledDown;
  char acDmConvUid[BF_CHAT_UID_CAP];
  uint32 u32ReqVaultFillMask;
  bf_worker_dev_allow_snap_st stDevSnap;
  bf_worker_cd_snap_st stCdSnap;
  bf_chat_worker_spawn_out_st stOut;
  bf_chat_worker_spawn_cb pfDone;
  void *pvUser;
} worker_spawn_job_st;

static int bf_worker__spawn_write_rows_db(dm_in dm_db_st *pstDb, dm_in const bf_chat_bot_st *pstP,
                                          dm_in const char *pcUid, dm_in const char *pcName,
                                          dm_in const char *pcExecDev, dm_in uint32 u32ChildVault,
                                          dm_io bf_bot_bind_patch_st *pstExecPatch,
                                          dm_in int64 i64Now, dm_out int64 *pi64NewID,
                                          dm_out char *pcConvUidOut, dm_in size_t uConvUidCap)
{
  dm_stmt_st *pstS = NULL;
  char acConvUid[BF_CHAT_UID_CAP];
  int64 i64ConvID = 0;
  int iRc = dm_db_prep(pstDb,
                       "INSERT INTO chat_bot "
                       "(bot_uid, proj_id, role_id, group_id, name, role_name, avatar_json, "
                       " pinned, hidden, sort_order, handoff_summary, exec_device_id, bind_epoch, "
                       " created_ms, updated_ms, parent_bot_uid, ephemeral, retired_ms, org_role, "
                       " vault_fill_mask) "
                       "VALUES (?1,?2,?3,?4,?5,?6,?7,0,0,0,?8,?9,1,?10,?10,?11,1,0,'worker',?12);",
                       &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  (void)dm_db_bind_int64(pstS, 2, pstP->i64ProjID);
  (void)dm_db_bind_int64(pstS, 3, pstP->i64RoleID);
  (void)dm_db_bind_int64(pstS, 4, pstP->i64GroupID);
  (void)dm_db_bind_text(pstS, 5, pcName, -1);
  (void)dm_db_bind_text(pstS, 6, pstP->acRole, -1);
  (void)dm_db_bind_text(pstS, 7, bf_chat__normalize_avatar_json(pstP->acAvatarJson), -1);
  (void)dm_db_bind_int(pstS, 8, pstP->bHandoffSummary ? 1 : 0);
  (void)dm_db_bind_text(pstS, 9, pcExecDev, -1);
  (void)dm_db_bind_int64(pstS, 10, i64Now);
  (void)dm_db_bind_text(pstS, 11, pstP->acBotUID, -1);
  (void)dm_db_bind_int(pstS, 12, (int)(u32ChildVault & BF_VAULT_FILL_ALL));
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  if (DM_OK != iRc)
    return iRc;
  *pi64NewID = dm_db_last_rowid(pstDb);
  pstExecPatch->i64BotID = *pi64NewID;

  iRc = dm_db_prep(pstDb,
                   "INSERT OR IGNORE INTO chat_bot_device_binding "
                   "(bot_id, device_id, vendor, model, effort, perm_mode, service_tier, "
                   " enabled, extra_json, updated_ms) "
                   "SELECT ?1, device_id, vendor, model, effort, perm_mode, service_tier, "
                   "       enabled, extra_json, ?2 "
                   "FROM chat_bot_device_binding WHERE bot_id=?3 AND enabled=1;",
                   &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, *pi64NewID);
  (void)dm_db_bind_int64(pstS, 2, i64Now);
  (void)dm_db_bind_int64(pstS, 3, pstP->i64ID);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  if (DM_OK == iRc)
    iRc = bf_chat__db_upsert_bind_masked(pstDb, pstExecPatch, i64Now);
  if (DM_OK != iRc)
    return iRc;

  bf_chat__gen_uuid(acConvUid, sizeof(acConvUid));
  iRc = dm_db_prep(pstDb,
                   "INSERT INTO chat_conv (conv_uid, proj_id, kind, title, group_id, pinned, "
                   "dissolved, last_seq, last_read_seq, last_msg_ms, created_ms, updated_ms) "
                   "VALUES (?1, ?2, 'dm_human', ?3, ?4, 0, 0, 0, 0, 0, ?5, ?5);",
                   &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_text(pstS, 1, acConvUid, -1);
  (void)dm_db_bind_int64(pstS, 2, pstP->i64ProjID);
  (void)dm_db_bind_text(pstS, 3, pcName, -1);
  (void)dm_db_bind_int64(pstS, 4, pstP->i64GroupID);
  (void)dm_db_bind_int64(pstS, 5, i64Now);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  if (DM_OK != iRc)
    return iRc;
  i64ConvID = dm_db_last_rowid(pstDb);
  bf_chat__conv_cache_upsert(i64ConvID, acConvUid);
  if ((NULL != pcConvUidOut) && (uConvUidCap > 0u))
    bf_chat__copy_str(pcConvUidOut, uConvUidCap, acConvUid);
  iRc = dm_db_prep(
      pstDb, "INSERT INTO chat_conv_member (conv_id, bot_id, joined_ms) VALUES (?1,?2,?3);", &pstS);
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, i64ConvID);
  (void)dm_db_bind_int64(pstS, 2, *pi64NewID);
  (void)dm_db_bind_int64(pstS, 3, i64Now);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  return iRc;
}

static int bf_worker__spawn_resolve_bind(dm_in const worker_spawn_job_st *pstJ,
                                         dm_in const bf_chat_bot_st *pstParent,
                                         dm_in const char *pcExecDev,
                                         dm_out bf_bot_bind_patch_st *pstPatch)
{
  const bf_cat_vendor_st *pstVen = NULL;
  const char *pcParentVen = ('\0' != pstParent->acVendor[0]) ? pstParent->acVendor : "agy";
  const char *pcParentPerm = ('\0' != pstParent->acPermMode[0]) ? pstParent->acPermMode : "default";
  const char *pcVendor = ('\0' != pstJ->acVendor[0]) ? pstJ->acVendor : pcParentVen;
  const char *pcEffort = ('\0' != pstJ->acEffort[0]) ? pstJ->acEffort : pstParent->acEffort;
  const char *pcModel = ('\0' != pstJ->acModel[0]) ? pstJ->acModel : pstParent->acModel;
  const char *pcPerm = ('\0' != pstJ->acPermMode[0]) ? pstJ->acPermMode : pcParentPerm;
  const char *pcTier = (0 == strcmp(pcVendor, "codex")) ? pstParent->acServiceTier : "";
  int iRc = DM_OK;

  pstVen = bf_cat_vendor_by_id(pcVendor);
  if (NULL == pstVen)
    return DM_INVALID;
  if ('\0' == pcEffort[0])
    pcEffort = pstVen->pcDefaultTier;
  if (('\0' == pstJ->acPermMode[0]) && (NULL == bf_cat_perm_mode_find(pcVendor, pcPerm)))
    pcPerm = pstVen->pcDefaultPermMode;
  if (DM_FALSE == bf_worker__perm_within_ceiling(pcParentVen, pcParentPerm, pcVendor, pcPerm))
    return BF_MCP_E_FORBIDDEN;
  iRc = bf_chat__validate_vendor_cfg(pcVendor, pcEffort, pcPerm, pcTier, NULL);
  if (DM_OK != iRc)
    return iRc;
  memset(pstPatch, 0, sizeof(*pstPatch));
  pstPatch->u32Mask = BF_BIND_MASK_VENDOR | BF_BIND_MASK_MODEL | BF_BIND_MASK_EFFORT |
                      BF_BIND_MASK_PERM_MODE | BF_BIND_MASK_SERVICE_TIER | BF_BIND_MASK_ENABLED;
  bf_chat__copy_str(pstPatch->acDeviceID, sizeof(pstPatch->acDeviceID), pcExecDev);
  bf_chat__copy_str(pstPatch->acVendor, sizeof(pstPatch->acVendor), pcVendor);
  bf_chat__copy_str(pstPatch->acModel, sizeof(pstPatch->acModel), pcModel);
  bf_chat__copy_str(pstPatch->acEffort, sizeof(pstPatch->acEffort), pcEffort);
  bf_chat__copy_str(pstPatch->acPermMode, sizeof(pstPatch->acPermMode), pcPerm);
  bf_chat__copy_str(pstPatch->acServiceTier, sizeof(pstPatch->acServiceTier), pcTier);
  pstPatch->bEnabled = DM_TRUE;
  return DM_OK;
}

static int bf_worker__db_check_foreman_spawn_guard(dm_in dm_db_st *pstDb,
                                                   dm_in const worker_spawn_job_st *pstJ,
                                                   dm_in const bf_chat_bot_st *pstParent)
{
  dm_stmt_st *pstS = NULL;
  int64 i64MgrID = 0;
  bool_t bCallerForeman = DM_FALSE;

  if (pstJ->i64CallerBotID <= 0)
  {
    return DM_OK;
  }
  if (DM_OK == dm_db_prep(pstDb, "SELECT manager_bot_id FROM chat_proj WHERE id=?1;", &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstParent->i64ProjID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      i64MgrID = dm_db_col_int64(pstS, 0);
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if ((i64MgrID > 0) && (pstJ->i64CallerBotID == i64MgrID))
  {
    return DM_OK;
  }
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT COALESCE(org_role, 'worker') FROM chat_bot WHERE id=?1;", &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstJ->i64CallerBotID);
    if ((DM_DB_ROW == dm_db_step(pstS)) &&
        (0 == strcmp(dm_db_col_text(pstS, 0), BF_CHAT_ORG_ROLE_FOREMAN)))
    {
      bCallerForeman = DM_TRUE;
    }
    dm_db_finalize(pstS);
  }
  if (DM_FALSE == bCallerForeman)
  {
    return DM_OK;
  }
  if ((i64MgrID > 0) && (pstParent->i64ID == i64MgrID))
  {
    return BF_MCP_E_FORBIDDEN;
  }
  if (('\0' != pstJ->acVendor[0]) || ('\0' != pstJ->acModel[0]) || ('\0' != pstJ->acEffort[0]) ||
      (DM_TRUE == pstJ->bAllowCooledDown))
  {
    return BF_MCP_E_FORBIDDEN;
  }
  return DM_OK;
}

static bool_t bf_worker__is_local_dev(dm_in const char *pcDev, dm_in const char *pcLocalDev)
{
  if ((NULL == pcDev) || ('\0' == pcDev[0]) || (0 == strcmp(pcDev, "local")))
    return DM_TRUE;
  if ((NULL != pcLocalDev) && ('\0' != pcLocalDev[0]) && (0 == strcmp(pcDev, pcLocalDev)))
    return DM_TRUE;
  return DM_FALSE;
}

static int bf_worker__spawn_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  worker_spawn_job_st *pstJ = (worker_spawn_job_st *)pvUser;
  bf_chat_bot_st stParent;
  bf_bot_bind_patch_st stBindPatch;
  char acExecDev[BF_CHAT_DEV_CAP];
  char acName[BF_CHAT_NAME_CAP];
  char acUid[BF_CHAT_UID_CAP];
  int64 i64NewBotID = 0;
  uint32 u32Active = 0u;
  int64 i64Now = bf_now_utc_ms();
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
    return iRc;
  iRc = bf_worker__db_load_target(pstDb, pstJ->i64CallerBotID, pstJ->i64CallerProjID,
                                  pstJ->i64ParentBotID, pstJ->acParentBotUID, DM_FALSE, &stParent);
  /* BF-613 depth=1 strictly guards ephemeral clones; permanent Tier-2 workers
   * carrying org-hierarchy parent_bot_uid (Foreman) are valid clone anchors. */
  if ((DM_OK == iRc) && (DM_TRUE == stParent.bEphemeral))
    iRc = BF_CHAT_E_WORKER_DEPTH;
  if ((DM_OK == iRc) && (DM_TRUE == stParent.bHidden))
    iRc = DM_INVALID;
  if (DM_OK == iRc)
    iRc = bf_worker__db_check_foreman_spawn_guard(pstDb, pstJ, &stParent);
  if (DM_OK == iRc)
  {
    iRc = bf_worker__db_count_active(pstDb, stParent.i64ProjID, &u32Active);
    if ((DM_OK == iRc) && (u32Active >= BF_CHAT_WORKER_MAX_ACTIVE_PER_PROJ))
      iRc = BF_CHAT_E_WORKER_QUOTA;
  }
  if (DM_OK == iRc)
  {
    const char *pcDev = ('\0' != pstJ->acExecDeviceID[0])
                            ? pstJ->acExecDeviceID
                            : (('\0' != stParent.acExecDeviceID[0]) ? stParent.acExecDeviceID
                                                                    : pstJ->acLocalDeviceID);
    bf_chat__copy_str(acExecDev, sizeof(acExecDev), pcDev);
    if ((DM_FALSE == bf_worker__snap_is_dev_allowed(&pstJ->stDevSnap, acExecDev)) ||
        (DM_FALSE == bf_ws_is_proj_exec_dev_allowed_db(pstDb, stParent.i64ProjID, acExecDev)))
      iRc = BF_MCP_E_FORBIDDEN;
  }
  if (DM_OK == iRc)
    iRc = bf_worker__spawn_resolve_bind(pstJ, &stParent, acExecDev, &stBindPatch);
  if (DM_OK == iRc)
  {
    bf_worker_cd_ent_st stCd;
    if (DM_TRUE == bf_worker__cd_snap_find(&pstJ->stCdSnap, acExecDev, stBindPatch.acVendor, &stCd))
    {
      pstJ->stOut.u32CooldownRemainingSec = stCd.u32RemainingSec;
      pstJ->stOut.i64CooldownResetAtMs = stCd.i64ResetAtUtcMs;
      (void)snprintf(pstJ->stOut.acCooldownReason, sizeof(pstJ->stOut.acCooldownReason),
                     "%s on %s/%s (remaining=%us, reset_at_ms=%lld)", stCd.acErrCode,
                     stCd.acDeviceID, stCd.acVendor, stCd.u32RemainingSec,
                     (long long)stCd.i64ResetAtUtcMs);
      if (DM_FALSE == pstJ->bAllowCooledDown)
        iRc = BF_CLUSTER_E_VENDOR_COOLDOWN;
      else
        pstJ->stOut.bCooldownWarning = DM_TRUE;
    }
  }
  if (DM_OK == iRc)
    iRc = bf_worker__resolve_name_db(pstDb, &stParent, pstJ->acLabel, acName, sizeof(acName));
  if (DM_OK == iRc)
  {
    uint32 u32ChildVault =
        (pstJ->u32ReqVaultFillMask & stParent.u32VaultFillMask) & BF_VAULT_FILL_ALL;
    bf_chat__gen_uuid(acUid, sizeof(acUid));
    iRc = bf_worker__spawn_write_rows_db(pstDb, &stParent, acUid, acName, acExecDev, u32ChildVault,
                                         &stBindPatch, i64Now, &i64NewBotID, pstJ->acDmConvUid,
                                         sizeof(pstJ->acDmConvUid));
  }
  if (DM_OK == iRc)
    iRc = bf_chat__db_load_bot(pstDb, i64NewBotID, &pstJ->stOut.stBot);
  if ((DM_OK == iRc) && ('\0' == pstJ->acWorkDir[0]) &&
      (DM_TRUE == bf_worker__is_local_dev(acExecDev, pstJ->acLocalDeviceID)) &&
      (DM_OK == bf_ws_bot_work_dir_get_db(pstDb, stParent.acBotUID, acExecDev, pstJ->acWorkDir,
                                          sizeof(pstJ->acWorkDir))) &&
      ('\0' != pstJ->acWorkDir[0]))
    pstJ->stOut.bWorkDirInherited = DM_TRUE;
  if (DM_OK == iRc)
  {
    pstJ->stOut.u32ActiveWorkerCount = u32Active + 1u;
    pstJ->stOut.u32QuotaMax = BF_CHAT_WORKER_MAX_ACTIVE_PER_PROJ;
    return dm_db_commit(pstDb);
  }
  dm_db_rollback(pstDb);
  return iRc;
}

static void bf_worker__spawn_workdir_done(dm_in int iRc, dm_in const bf_ws_bot_dir_st *pstData,
                                          dm_io void *pvUser)
{
  worker_spawn_job_st *pstJ = (worker_spawn_job_st *)pvUser;
  if ((DM_OK == iRc) && (NULL != pstData) && ('\0' != pstData->acLocalWorkDir[0]))
    bf_chat__copy_str(pstJ->stOut.acWorkDir, sizeof(pstJ->stOut.acWorkDir),
                      pstData->acLocalWorkDir);
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(DM_OK, &pstJ->stOut, pstJ->pvUser);
  dm_free_tag(pstJ);
}

static void bf_worker__spawn_done(dm_in int iRc, dm_io void *pvUser)
{
  worker_spawn_job_st *pstJ = (worker_spawn_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    const bf_chat_bot_st *pstBot = &pstJ->stOut.stBot;
    bool_t bLocalExec =
        bf_worker__is_local_dev(pstBot->acExecDeviceID, g_stBfChatMgr.acLocalDeviceID);
    bf_dfx_ctx_st stDfx;
    pstJ->stOut.bRemoteExec = (DM_TRUE == bLocalExec) ? DM_FALSE : DM_TRUE;
    bf_chat__cache_upsert(pstBot->i64ID, pstBot->acBotUID, pstBot->i64ProjID,
                          pstBot->acExecDeviceID, pstBot->i64BindEpoch, pstBot->acVendor);
    bf_chat__cache_set_org_role(pstBot->i64ID, pstBot->acOrgRole);
    bf_chat__cache_set_vault_fill_mask(pstBot->i64ID, pstBot->u32VaultFillMask);
    bf_chat__notify_sync_change("bot", pstBot->acBotUID, NULL);
    if ('\0' != pstJ->acDmConvUid[0])
      bf_chat__notify_sync_change("conv", pstJ->acDmConvUid, NULL);
    bf_worker__emit_conv_created_push(pstBot);
    bf_worker__emit_bot_event_push("bot_created", "bot.create", pstBot);
    bf_chat__copy_str(pstJ->stOut.acWorkDir, sizeof(pstJ->stOut.acWorkDir), pstJ->acWorkDir);
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "WORKER_SPAWN";
    stDfx.i64BotID = pstBot->i64ID;
    stDfx.i64ConvID = pstBot->i64DmConvID;
    BF_DFX_INFO(&stDfx, "parent=%s dev=%s workdir_inh=%u perm=%s", pstBot->acParentBotUID,
                pstBot->acExecDeviceID, (unsigned)pstJ->stOut.bWorkDirInherited,
                pstBot->acPermMode);
    if ('\0' != pstJ->acWorkDir[0])
    {
      if (DM_TRUE == bLocalExec)
      {
        pstJ->stOut.bNeedRemoteWorkDir = DM_FALSE;
        if (DM_OK == bf_ws_bot_work_dir_set(pstBot->acBotUID, g_stBfChatMgr.acLocalDeviceID,
                                            dm_os_platform_tag(), pstJ->acWorkDir,
                                            bf_worker__spawn_workdir_done, pstJ))
          return;
        BF_DFX_WARN(
            (&(bf_dfx_ctx_st){.pcOp = "WORKER_WORKDIR_SET_FAIL", .i64BotID = pstBot->i64ID}), NULL);
      }
      else
      {
        pstJ->stOut.bNeedRemoteWorkDir = DM_TRUE;
      }
    }
  }
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  dm_free_tag(pstJ);
}

int bf_chat_worker_spawn(dm_in const bf_chat_worker_spawn_in_st *pstIn,
                         dm_in bf_chat_worker_spawn_cb pfDone, dm_io void *pvUser)
{
  worker_spawn_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstIn) ||
      ((pstIn->i64ParentBotID <= 0) && bf_chat__str_blank(pstIn->pcParentBotUID)) ||
      (pstIn->u32VaultFillMask > BF_VAULT_FILL_ALL))
    return DM_INVALID;
  if ((NULL != pstIn->pcExecDeviceID) && ('\0' != pstIn->pcExecDeviceID[0]) &&
      (NULL != g_stBfChatMgr.stHooks.pfIsExecDeviceAllowed) &&
      (DM_FALSE == g_stBfChatMgr.stHooks.pfIsExecDeviceAllowed(pstIn->pcExecDeviceID,
                                                               g_stBfChatMgr.stHooks.pvUser)))
    return BF_MCP_E_FORBIDDEN;
  pstJ = (worker_spawn_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->i64CallerBotID = pstIn->i64CallerBotID;
  pstJ->i64CallerProjID = pstIn->i64CallerProjID;
  pstJ->i64ParentBotID = pstIn->i64ParentBotID;
  bf_chat__copy_str(pstJ->acParentBotUID, sizeof(pstJ->acParentBotUID), pstIn->pcParentBotUID);
  bf_chat__copy_str(pstJ->acLabel, sizeof(pstJ->acLabel), pstIn->pcLabel);
  bf_chat__copy_str(pstJ->acWorkDir, sizeof(pstJ->acWorkDir), pstIn->pcWorkDir);
  bf_chat__copy_str(pstJ->acExecDeviceID, sizeof(pstJ->acExecDeviceID), pstIn->pcExecDeviceID);
  bf_chat__copy_str(pstJ->acLocalDeviceID, sizeof(pstJ->acLocalDeviceID),
                    g_stBfChatMgr.acLocalDeviceID);
  bf_chat__copy_str(pstJ->acVendor, sizeof(pstJ->acVendor), pstIn->pcVendor);
  bf_chat__copy_str(pstJ->acModel, sizeof(pstJ->acModel), pstIn->pcModel);
  bf_chat__copy_str(pstJ->acEffort, sizeof(pstJ->acEffort), pstIn->pcEffort);
  bf_chat__copy_str(pstJ->acPermMode, sizeof(pstJ->acPermMode), pstIn->pcPermMode);
  pstJ->bAllowCooledDown = pstIn->bAllowCooledDown;
  pstJ->u32ReqVaultFillMask = pstIn->u32VaultFillMask & BF_VAULT_FILL_ALL;
  bf_worker__snap_capture_devs(&pstJ->stDevSnap, pstIn->pcExecDeviceID);
  bf_worker__cd_snap_capture(&pstJ->stCdSnap);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_worker__spawn_db_job, bf_worker__spawn_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}

/* ======================== 2. precheck_retire & host_stop ======================== */

typedef struct worker_precheck_job
{
  int64 i64CallerBotID;
  int64 i64CallerProjID;
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  char acLocalDeviceID[BF_CHAT_DEV_CAP];
  bool_t bForceStopBusy;
  bf_worker_active_snap_st stActiveSnap;
  bf_chat_worker_retire_precheck_out_st stOut;
  bf_chat_worker_precheck_cb pfDone;
  void *pvUser;
} worker_precheck_job_st;

static int bf_worker__precheck_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  worker_precheck_job_st *pstJ = (worker_precheck_job_st *)pvUser;
  bf_chat_bot_st stBot;
  bool_t bBusy = DM_FALSE;
  int iRc = bf_worker__db_load_target(pstDb, pstJ->i64CallerBotID, pstJ->i64CallerProjID,
                                      pstJ->i64BotID, pstJ->acBotUID, DM_TRUE, &stBot);
  if (DM_OK != iRc)
    return iRc;
  pstJ->stOut.i64BotID = stBot.i64ID;
  pstJ->stOut.i64ProjID = stBot.i64ProjID;
  bf_chat__copy_str(pstJ->stOut.acBotUID, sizeof(pstJ->stOut.acBotUID), stBot.acBotUID);
  bf_chat__copy_str(pstJ->stOut.acParentBotUID, sizeof(pstJ->stOut.acParentBotUID),
                    stBot.acParentBotUID);
  bf_chat__copy_str(pstJ->stOut.acExecDeviceID, sizeof(pstJ->stOut.acExecDeviceID),
                    stBot.acExecDeviceID);
  pstJ->stOut.bIsLocalExec = (('\0' == stBot.acExecDeviceID[0]) ||
                              (0 == strcmp(stBot.acExecDeviceID, pstJ->acLocalDeviceID)))
                                 ? DM_TRUE
                                 : DM_FALSE;
  pstJ->stOut.bAlreadyRetired = (stBot.i64RetiredMs > 0) ? DM_TRUE : DM_FALSE;
  pstJ->stOut.i64RetiredMs = stBot.i64RetiredMs;
  if (DM_TRUE == pstJ->stOut.bAlreadyRetired)
    return DM_OK;
  if (DM_TRUE == pstJ->bForceStopBusy)
    return DM_OK;
  iRc = bf_worker__db_is_busy(pstDb, stBot.i64ID, &pstJ->stActiveSnap, &bBusy);
  return ((DM_OK == iRc) && (DM_TRUE == bBusy)) ? BF_CHAT_E_WORKER_BUSY : iRc;
}

static void bf_worker__precheck_done(dm_in int iRc, dm_io void *pvUser)
{
  worker_precheck_job_st *pstJ = (worker_precheck_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  dm_free_tag(pstJ);
}

int bf_chat_worker_precheck_retire(dm_in const bf_chat_worker_retire_precheck_in_st *pstIn,
                                   dm_in bf_chat_worker_precheck_cb pfDone, dm_io void *pvUser)
{
  worker_precheck_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstIn) || ((pstIn->i64BotID <= 0) && bf_chat__str_blank(pstIn->pcBotUID)))
    return DM_INVALID;
  pstJ = (worker_precheck_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->i64CallerBotID = pstIn->i64CallerBotID;
  pstJ->i64CallerProjID = pstIn->i64CallerProjID;
  pstJ->i64BotID = pstIn->i64BotID;
  bf_chat__copy_str(pstJ->acBotUID, sizeof(pstJ->acBotUID), pstIn->pcBotUID);
  bf_chat__copy_str(pstJ->acLocalDeviceID, sizeof(pstJ->acLocalDeviceID),
                    g_stBfChatMgr.acLocalDeviceID);
  pstJ->bForceStopBusy = pstIn->bForceStopBusy;
  bf_worker__snap_capture_active(&pstJ->stActiveSnap);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_worker__precheck_db_job, bf_worker__precheck_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}

typedef struct worker_host_stop_job
{
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  char acReason[64];
  bool_t bForceStopBusy;
  bf_worker_active_snap_st stActiveSnap;
  bf_chat_worker_host_stop_out_st stOut;
  bf_chat_worker_host_stop_cb pfDone;
  void *pvUser;
} worker_host_stop_job_st;

static int bf_worker__host_stop_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  worker_host_stop_job_st *pstJ = (worker_host_stop_job_st *)pvUser;
  bf_chat_bot_st stBot;
  bool_t bBusy = DM_FALSE;
  int iRc =
      bf_worker__db_load_target(pstDb, 0, 0, pstJ->i64BotID, pstJ->acBotUID, DM_FALSE, &stBot);
  if (DM_OK != iRc)
    return iRc;
  pstJ->stOut.i64BotID = stBot.i64ID;
  bf_chat__copy_str(pstJ->stOut.acBotUID, sizeof(pstJ->stOut.acBotUID), stBot.acBotUID);
  if (DM_TRUE == pstJ->bForceStopBusy)
    return DM_OK;
  iRc = bf_worker__db_is_busy(pstDb, stBot.i64ID, &pstJ->stActiveSnap, &bBusy);
  return ((DM_OK == iRc) && (DM_TRUE == bBusy)) ? BF_CHAT_E_WORKER_BUSY : iRc;
}

static void bf_worker__host_stop_done(dm_in int iRc, dm_io void *pvUser)
{
  worker_host_stop_job_st *pstJ = (worker_host_stop_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    if (DM_TRUE == pstJ->bForceStopBusy)
    {
      if (NULL != g_stBfChatMgr.stHooks.pfOnWorkerForceCancelTurn)
        (void)g_stBfChatMgr.stHooks.pfOnWorkerForceCancelTurn(pstJ->stOut.i64BotID,
                                                              g_stBfChatMgr.stHooks.pvUser);
      bf_worker__exec_local_stop(pstJ->stOut.i64BotID, pstJ->stOut.acBotUID,
                                 g_stBfChatMgr.acLocalDeviceID, pstJ->acReason,
                                 &pstJ->stOut.u32StoppedSlots, &pstJ->stOut.u32RevokedTokens,
                                 &pstJ->stOut.u32CancelledTodos);
    }
    else if (DM_TRUE == bf_chat__cache_bot_has_active_turn(pstJ->stOut.i64BotID, NULL))
      iRc = BF_CHAT_E_WORKER_BUSY;
    else
      bf_worker__exec_local_stop(pstJ->stOut.i64BotID, pstJ->stOut.acBotUID,
                                 g_stBfChatMgr.acLocalDeviceID, pstJ->acReason,
                                 &pstJ->stOut.u32StoppedSlots, &pstJ->stOut.u32RevokedTokens,
                                 &pstJ->stOut.u32CancelledTodos);
  }
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  dm_free_tag(pstJ);
}

int bf_chat_worker_host_stop_ex(dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                dm_in const char *pcReasonOpt, dm_in bool_t bForceStopBusy,
                                dm_in bf_chat_worker_host_stop_cb pfDone, dm_io void *pvUser)
{
  worker_host_stop_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64BotID <= 0) && bf_chat__str_blank(pcBotUID))
    return DM_INVALID;
  pstJ = (worker_host_stop_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->i64BotID = i64BotID;
  bf_chat__copy_str(pstJ->acBotUID, sizeof(pstJ->acBotUID), pcBotUID);
  bf_chat__copy_str(pstJ->acReason, sizeof(pstJ->acReason), pcReasonOpt);
  pstJ->bForceStopBusy = bForceStopBusy;
  bf_worker__snap_capture_active(&pstJ->stActiveSnap);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_worker__host_stop_db_job, bf_worker__host_stop_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}

int bf_chat_worker_host_stop(dm_in int64 i64BotID, dm_in const char *pcBotUID,
                             dm_in const char *pcReasonOpt,
                             dm_in bf_chat_worker_host_stop_cb pfDone, dm_io void *pvUser)
{
  return bf_chat_worker_host_stop_ex(i64BotID, pcBotUID, pcReasonOpt, DM_FALSE, pfDone, pvUser);
}

/* ======================== 3. bf_chat_worker_retire ======================== */

typedef struct worker_retire_job
{
  int64 i64CallerBotID;
  int64 i64CallerProjID;
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  char acReason[64];
  bool_t bRemoteHostStopped;
  bool_t bForceStopBusy;
  uint32 u32RemoteStoppedSlots;
  uint32 u32RemoteRevokedTokens;
  uint32 u32RemoteCancelledTodos;
  int64 i64ProjID;
  int64 i64ParentBotID;
  uint32 u32AbortedMsgCnt;
  char aacAbortedMsgUids[BF_WORKER_FORCE_SYNC_MSG_MAX][BF_CHAT_UID_CAP];
  bf_worker_active_snap_st stActiveSnap;
  bf_chat_worker_retire_out_st stOut;
  bf_chat_worker_retire_cb pfDone;
  void *pvUser;
} worker_retire_job_st;

static int bf_worker__db_archive_retired_dm_bot(dm_in dm_db_st *pstDb, dm_in int64 i64BotID,
                                                dm_in int64 i64NowMs)
{
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (i64BotID <= 0))
  {
    return DM_OK;
  }
  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_conv SET dissolved=1, updated_ms=?1 "
                   "WHERE kind='dm_bot' AND dissolved=0 "
                   "  AND id IN (SELECT conv_id FROM chat_conv_member WHERE bot_id=?2);",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, i64NowMs);
    (void)dm_db_bind_int64(pstS, 2, i64BotID);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  return iRc;
}

static int bf_worker__retire_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  worker_retire_job_st *pstJ = (worker_retire_job_st *)pvUser;
  bf_chat_bot_st stBot;
  dm_stmt_st *pstS = NULL;
  bool_t bBusy = DM_FALSE;
  int64 i64Now = bf_now_utc_ms();
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
    return iRc;
  iRc = bf_worker__db_load_target(pstDb, pstJ->i64CallerBotID, pstJ->i64CallerProjID,
                                  pstJ->i64BotID, pstJ->acBotUID, DM_TRUE, &stBot);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  pstJ->i64ProjID = stBot.i64ProjID;
  pstJ->i64ParentBotID = stBot.i64ParentBotID;
  pstJ->stOut.i64BotID = stBot.i64ID;
  bf_chat__copy_str(pstJ->stOut.acBotUID, sizeof(pstJ->stOut.acBotUID), stBot.acBotUID);
  bf_chat__copy_str(pstJ->stOut.acParentBotUID, sizeof(pstJ->stOut.acParentBotUID),
                    stBot.acParentBotUID);
  if (stBot.i64RetiredMs > 0)
  {
    pstJ->stOut.i64RetiredMs = stBot.i64RetiredMs;
    pstJ->stOut.bAlreadyRetired = DM_TRUE;
    return dm_db_commit(pstDb);
  }
  if (DM_TRUE == pstJ->bForceStopBusy)
  {
    iRc = bf_worker__force_clear_busy_db(pstDb, stBot.i64ID, i64Now, pstJ->acReason,
                                         &pstJ->stOut.u32AbortedTurns, pstJ->aacAbortedMsgUids,
                                         BF_WORKER_FORCE_SYNC_MSG_MAX, &pstJ->u32AbortedMsgCnt);
    if (DM_OK == iRc)
      pstJ->stOut.bForceStoppedBusy = DM_TRUE;
  }
  else
  {
    iRc = bf_worker__db_is_busy(pstDb, stBot.i64ID, &pstJ->stActiveSnap, &bBusy);
    if ((DM_OK == iRc) && (DM_TRUE == bBusy))
      iRc = BF_CHAT_E_WORKER_BUSY;
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_bot SET hidden = 1, retired_ms = ?1, updated_ms = ?1 "
                     "WHERE id = ?2 AND ephemeral = 1 AND retired_ms = 0;",
                     &pstS);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_int64(pstS, 1, i64Now);
      (void)dm_db_bind_int64(pstS, 2, stBot.i64ID);
      iRc = dm_db_step(pstS);
      dm_db_finalize(pstS);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = bf_worker__db_archive_retired_dm_bot(pstDb, stBot.i64ID, i64Now);
  }
  if (DM_OK == iRc)
  {
    pstJ->stOut.i64RetiredMs = i64Now;
    pstJ->stOut.bAlreadyRetired = DM_FALSE;
    return dm_db_commit(pstDb);
  }
  dm_db_rollback(pstDb);
  return iRc;
}

static void bf_worker__retire_done(dm_in int iRc, dm_io void *pvUser)
{
  worker_retire_job_st *pstJ = (worker_retire_job_st *)pvUser;

  if ((DM_OK == iRc) && (DM_FALSE == pstJ->stOut.bAlreadyRetired))
  {
    uint32 u32LocalSlots = 0u;
    uint32 u32LocalTokens = 0u;
    uint32 u32LocalTodos = 0u;
    if ((DM_TRUE == pstJ->bForceStopBusy) && (pstJ->i64BotID <= 0) &&
        (NULL != g_stBfChatMgr.stHooks.pfOnWorkerForceCancelTurn))
      (void)g_stBfChatMgr.stHooks.pfOnWorkerForceCancelTurn(pstJ->stOut.i64BotID,
                                                            g_stBfChatMgr.stHooks.pvUser);
    bf_worker__exec_local_stop(pstJ->stOut.i64BotID, pstJ->stOut.acBotUID, NULL, pstJ->acReason,
                               &u32LocalSlots, &u32LocalTokens, &u32LocalTodos);
    pstJ->stOut.u32StoppedSlots = pstJ->u32RemoteStoppedSlots + u32LocalSlots;
    pstJ->stOut.u32RevokedTokens = pstJ->u32RemoteRevokedTokens + u32LocalTokens;
    pstJ->stOut.u32CancelledTodos = pstJ->u32RemoteCancelledTodos + u32LocalTodos;
    pstJ->stOut.bRemoteHostStopped = pstJ->bRemoteHostStopped;
    if (DM_TRUE == pstJ->bForceStopBusy)
      bf_worker__force_post_commit(pstJ->i64ProjID, pstJ->stOut.i64BotID, pstJ->acReason,
                                   pstJ->aacAbortedMsgUids, pstJ->u32AbortedMsgCnt);
    bf_chat__notify_sync_change("bot", pstJ->stOut.acBotUID, NULL);
    bf_worker__emit_retired_push(pstJ->i64ProjID, pstJ->i64ParentBotID, &pstJ->stOut);
  }
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  dm_free_tag(pstJ);
}

int bf_chat_worker_retire(dm_in const bf_chat_worker_retire_in_st *pstIn,
                          dm_in bf_chat_worker_retire_cb pfDone, dm_io void *pvUser)
{
  worker_retire_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstIn) || ((pstIn->i64BotID <= 0) && bf_chat__str_blank(pstIn->pcBotUID)))
    return DM_INVALID;
  pstJ = (worker_retire_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->i64CallerBotID = pstIn->i64CallerBotID;
  pstJ->i64CallerProjID = pstIn->i64CallerProjID;
  pstJ->i64BotID = pstIn->i64BotID;
  bf_chat__copy_str(pstJ->acBotUID, sizeof(pstJ->acBotUID), pstIn->pcBotUID);
  bf_chat__copy_str(pstJ->acReason, sizeof(pstJ->acReason), pstIn->pcReason);
  pstJ->bRemoteHostStopped = pstIn->bRemoteHostStopped;
  pstJ->bForceStopBusy = pstIn->bForceStopBusy;
  pstJ->u32RemoteStoppedSlots = pstIn->u32RemoteStoppedSlots;
  pstJ->u32RemoteRevokedTokens = pstIn->u32RemoteRevokedTokens;
  pstJ->u32RemoteCancelledTodos = pstIn->u32RemoteCancelledTodos;
  if ((DM_TRUE == pstIn->bForceStopBusy) && (pstIn->i64BotID > 0) &&
      (NULL != g_stBfChatMgr.stHooks.pfOnWorkerForceCancelTurn))
    (void)g_stBfChatMgr.stHooks.pfOnWorkerForceCancelTurn(pstIn->i64BotID,
                                                          g_stBfChatMgr.stHooks.pvUser);
  bf_worker__snap_capture_active(&pstJ->stActiveSnap);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_worker__retire_db_job, bf_worker__retire_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}

/* ======================== 4. bf_chat_worker_wake ======================== */

typedef struct worker_wake_job
{
  int64 i64BotID;
  char acBotUID[BF_CHAT_UID_CAP];
  bool_t bWasRetired;
  bf_chat_worker_wake_out_st stOut;
  bf_chat_worker_wake_cb pfDone;
  void *pvUser;
} worker_wake_job_st;

static int bf_worker__wake_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  worker_wake_job_st *pstJ = (worker_wake_job_st *)pvUser;
  bf_chat_bot_st stBot;
  dm_stmt_st *pstS = NULL;
  uint32 u32Active = 0u;
  int64 i64Now = bf_now_utc_ms();
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
    return iRc;
  iRc = bf_worker__db_load_target(pstDb, 0, 0, pstJ->i64BotID, pstJ->acBotUID, DM_TRUE, &stBot);
  if (DM_OK == iRc)
    iRc = bf_worker__db_count_active(pstDb, stBot.i64ProjID, &u32Active);
  if (DM_OK != iRc)
  {
    dm_db_rollback(pstDb);
    return iRc;
  }
  if (0 == stBot.i64RetiredMs)
  {
    pstJ->stOut.stBot = stBot;
    pstJ->stOut.u32ActiveWorkerCount = u32Active;
    pstJ->stOut.u32QuotaMax = BF_CHAT_WORKER_MAX_ACTIVE_PER_PROJ;
    return dm_db_commit(pstDb);
  }
  if (u32Active >= BF_CHAT_WORKER_MAX_ACTIVE_PER_PROJ)
  {
    dm_db_rollback(pstDb);
    return BF_CHAT_E_WORKER_QUOTA;
  }
  iRc = dm_db_prep(pstDb,
                   "UPDATE chat_bot SET hidden = 0, retired_ms = 0, updated_ms = ?1 "
                   "WHERE id = ?2 AND ephemeral = 1 AND retired_ms > 0;",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_int64(pstS, 1, i64Now);
    (void)dm_db_bind_int64(pstS, 2, stBot.i64ID);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if (DM_OK == iRc)
    iRc = bf_chat__db_load_bot(pstDb, stBot.i64ID, &pstJ->stOut.stBot);
  if (DM_OK == iRc)
  {
    pstJ->bWasRetired = DM_TRUE;
    pstJ->stOut.u32ActiveWorkerCount = u32Active + 1u;
    pstJ->stOut.u32QuotaMax = BF_CHAT_WORKER_MAX_ACTIVE_PER_PROJ;
    return dm_db_commit(pstDb);
  }
  dm_db_rollback(pstDb);
  return iRc;
}

static void bf_worker__wake_dir_refill_done(dm_in int iRc, dm_in const bf_ws_bot_dir_st *pstData,
                                            dm_io void *pvUser)
{
  worker_wake_job_st *pstJ = (worker_wake_job_st *)pvUser;
  (void)iRc;
  (void)pstData;
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(DM_OK, &pstJ->stOut, pstJ->pvUser);
  dm_free_tag(pstJ);
}

static void bf_worker__wake_done(dm_in int iRc, dm_io void *pvUser)
{
  worker_wake_job_st *pstJ = (worker_wake_job_st *)pvUser;

  if (DM_OK == iRc)
  {
    pstJ->stOut.stBot.bPaused = bf_chat__is_bot_paused(pstJ->stOut.stBot.i64ID);
    if (DM_TRUE == pstJ->bWasRetired)
    {
      const bf_chat_bot_st *pstB = &pstJ->stOut.stBot;
      bf_chat__cache_upsert(pstB->i64ID, pstB->acBotUID, pstB->i64ProjID, pstB->acExecDeviceID,
                            pstB->i64BindEpoch, pstB->acVendor);
      bf_chat__cache_set_org_role(pstB->i64ID, pstB->acOrgRole);
      bf_chat__cache_set_vault_fill_mask(pstB->i64ID, pstB->u32VaultFillMask);
      bf_chat__notify_sync_change("bot", pstB->acBotUID, NULL);
      bf_worker__emit_bot_event_push("bot_woken", "bot.wake", pstB);
      if (DM_OK == bf_ws_bot_work_dir_get(pstB->acBotUID, g_stBfChatMgr.acLocalDeviceID,
                                          bf_worker__wake_dir_refill_done, pstJ))
        return;
    }
  }
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  dm_free_tag(pstJ);
}

int bf_chat_worker_wake(dm_in int64 i64BotID, dm_in const char *pcBotUID,
                        dm_in bf_chat_worker_wake_cb pfDone, dm_io void *pvUser)
{
  worker_wake_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64BotID <= 0) && bf_chat__str_blank(pcBotUID))
    return DM_INVALID;
  pstJ = (worker_wake_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
    return DM_ALLOC;
  pstJ->i64BotID = i64BotID;
  bf_chat__copy_str(pstJ->acBotUID, sizeof(pstJ->acBotUID), pcBotUID);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_worker__wake_db_job, bf_worker__wake_done, pstJ);
  if (DM_OK != iRc)
    dm_free_tag(pstJ);
  return iRc;
}

/* ======================== 5. bf_chat_worker_list_retired ======================== */

typedef struct worker_list_retired_job
{
  int64 i64ProjID;
  int64 i64ParentBotID;
  char acParentBotUID[BF_CHAT_UID_CAP];
  uint32 u32Limit;
  uint32 u32Offset;
  bf_chat_bot_st *pastBots;
  uint32 u32Count;
  uint32 u32Total;
  bool_t bHasMore;
  bf_chat_worker_list_retired_cb pfDone;
  void *pvUser;
} worker_list_retired_job_st;

static int bf_worker__list_retired_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  worker_list_retired_job_st *pstJ = (worker_list_retired_job_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if (('\0' == pstJ->acParentBotUID[0]) && (pstJ->i64ParentBotID > 0))
  {
    iRc = dm_db_prep(pstDb, "SELECT bot_uid, proj_id FROM chat_bot WHERE id=?1;", &pstS);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_int64(pstS, 1, pstJ->i64ParentBotID);
    if (DM_DB_ROW != dm_db_step(pstS))
    {
      dm_db_finalize(pstS);
      return DM_OK;
    }
    bf_chat__copy_str(pstJ->acParentBotUID, sizeof(pstJ->acParentBotUID), dm_db_col_text(pstS, 0));
    if (pstJ->i64ProjID <= 0)
    {
      pstJ->i64ProjID = dm_db_col_int64(pstS, 1);
    }
    dm_db_finalize(pstS);
    pstS = NULL;
  }

  iRc = dm_db_prep(pstDb,
                   "SELECT COUNT(*) FROM chat_bot WHERE ephemeral = 1 AND retired_ms > 0 "
                   "AND (?1 <= 0 OR proj_id = ?1) AND (?2 = '' OR parent_bot_uid = ?2);",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, pstJ->i64ProjID);
  (void)dm_db_bind_text(pstS, 2, pstJ->acParentBotUID, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    pstJ->u32Total = (uint32)dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  pstS = NULL;

  if ((0u == pstJ->u32Total) || (pstJ->u32Offset >= pstJ->u32Total))
  {
    return DM_OK;
  }
  pstJ->pastBots =
      (bf_chat_bot_st *)dm_calloc_tag(pstJ->u32Limit, sizeof(bf_chat_bot_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->pastBots)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT id FROM chat_bot WHERE ephemeral = 1 AND retired_ms > 0 "
                   "AND (?1 <= 0 OR proj_id = ?1) AND (?2 = '' OR parent_bot_uid = ?2) "
                   "ORDER BY retired_ms DESC, id DESC LIMIT ?3 OFFSET ?4;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, pstJ->i64ProjID);
  (void)dm_db_bind_text(pstS, 2, pstJ->acParentBotUID, -1);
  (void)dm_db_bind_int(pstS, 3, (int)pstJ->u32Limit);
  (void)dm_db_bind_int(pstS, 4, (int)pstJ->u32Offset);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstS))) && (pstJ->u32Count < pstJ->u32Limit))
  {
    if (DM_OK ==
        bf_chat__db_load_bot(pstDb, dm_db_col_int64(pstS, 0), &pstJ->pastBots[pstJ->u32Count]))
    {
      pstJ->u32Count++;
    }
  }
  dm_db_finalize(pstS);
  if ((uint64)pstJ->u32Offset + (uint64)pstJ->u32Count < (uint64)pstJ->u32Total)
  {
    pstJ->bHasMore = DM_TRUE;
  }
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

static void bf_worker__list_retired_done(dm_in int iRc, dm_io void *pvUser)
{
  worker_list_retired_job_st *pstJ = (worker_list_retired_job_st *)pvUser;
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pastBots, pstJ->u32Count, pstJ->u32Total, pstJ->bHasMore, pstJ->pvUser);
  }
  if (NULL != pstJ->pastBots)
  {
    dm_free_tag(pstJ->pastBots);
  }
  dm_free_tag(pstJ);
}

int bf_chat_worker_list_retired(dm_in const bf_chat_worker_list_retired_in_st *pstIn,
                                dm_in bf_chat_worker_list_retired_cb pfDone, dm_io void *pvUser)
{
  worker_list_retired_job_st *pstJ = NULL;
  uint32 u32Limit = BF_CHAT_WORKER_RETIRED_LIST_DEFAULT;
  int iRc = DM_OK;

  if (NULL == pstIn)
  {
    return DM_INVALID;
  }
  if (pstIn->u32Limit > 0u)
  {
    u32Limit = (pstIn->u32Limit > BF_CHAT_WORKER_RETIRED_LIST_MAX) ? BF_CHAT_WORKER_RETIRED_LIST_MAX
                                                                   : pstIn->u32Limit;
  }
  pstJ = (worker_list_retired_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = pstIn->i64ProjID;
  pstJ->i64ParentBotID = pstIn->i64ParentBotID;
  bf_chat__copy_str(pstJ->acParentBotUID, sizeof(pstJ->acParentBotUID), pstIn->pcParentBotUID);
  pstJ->u32Limit = u32Limit;
  pstJ->u32Offset = pstIn->u32Offset;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_worker__list_retired_db_job, bf_worker__list_retired_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== 6. BF-610 导库两遍母岗 UID 重映射 ======================== */

typedef struct worker_remap_ent
{
  int64 i64BotID;
  char acOldParentUid[BF_CHAT_UID_CAP];
} worker_remap_ent_st;

int bf_chat__worker_import_remap_parents_db(dm_in dm_db_st *pstDb, dm_in const char *pcTag)
{
  worker_remap_ent_st *pastEnts = NULL;
  dm_stmt_st *pstS = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pcTag) || ('\0' == pcTag[0]))
  {
    return DM_OK;
  }
  pastEnts = (worker_remap_ent_st *)dm_calloc_tag(BF_WORKER_REMAP_MAX, sizeof(*pastEnts),
                                                  DM_MEM_TAG_SCENARIO);
  if (NULL == pastEnts)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT DISTINCT b.id, b.parent_bot_uid FROM chat_bot b "
                   "JOIN chat_legacy_map m ON m.new_id = b.id "
                   "WHERE m.source_tag = ?1 AND m.entity_type = 'bot' "
                   "  AND b.ephemeral = 1 AND b.parent_bot_uid != '';",
                   &pstS);
  if (DM_OK != iRc)
  {
    dm_free_tag(pastEnts);
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcTag, -1);
  while ((DM_DB_ROW == (iRc = dm_db_step(pstS))) && (u32Cnt < BF_WORKER_REMAP_MAX))
  {
    pastEnts[u32Cnt].i64BotID = dm_db_col_int64(pstS, 0);
    bf_chat__copy_str(pastEnts[u32Cnt].acOldParentUid, sizeof(pastEnts[u32Cnt].acOldParentUid),
                      dm_db_col_text(pstS, 1));
    u32Cnt++;
  }
  dm_db_finalize(pstS);
  pstS = NULL;
  if (DM_DB_ROW == iRc)
  {
    iRc = DM_OK;
  }
  for (u32I = 0u; (DM_OK == iRc) && (u32I < u32Cnt); u32I++)
  {
    char acMappedUid[BF_CHAT_UID_CAP];
    acMappedUid[0] = '\0';
    iRc = dm_db_prep(pstDb,
                     "SELECT b2.bot_uid FROM chat_legacy_map m2 "
                     "JOIN chat_bot b2 ON b2.id = m2.new_id "
                     "WHERE m2.source_tag = ?1 AND m2.entity_type = 'bot' "
                     "  AND m2.legacy_key = ?2 LIMIT 1;",
                     &pstS);
    if (DM_OK != iRc)
    {
      break;
    }
    (void)dm_db_bind_text(pstS, 1, pcTag, -1);
    (void)dm_db_bind_text(pstS, 2, pastEnts[u32I].acOldParentUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bf_chat__copy_str(acMappedUid, sizeof(acMappedUid), dm_db_col_text(pstS, 0));
    }
    dm_db_finalize(pstS);
    pstS = NULL;
    if (('\0' != acMappedUid[0]) && (0 != strcmp(acMappedUid, pastEnts[u32I].acOldParentUid)))
    {
      iRc = dm_db_prep(pstDb, "UPDATE chat_bot SET parent_bot_uid = ?1 WHERE id = ?2;", &pstS);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_text(pstS, 1, acMappedUid, -1);
        (void)dm_db_bind_int64(pstS, 2, pastEnts[u32I].i64BotID);
        iRc = dm_db_step(pstS);
        dm_db_finalize(pstS);
        pstS = NULL;
      }
    }
  }
  dm_free_tag(pastEnts);
  return iRc;
}
