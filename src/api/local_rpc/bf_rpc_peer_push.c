/**
 ******************************************************************************
 * @file    bf_rpc_peer_push.c
 * @brief   BF-617 L4 跨设备实时状态同步桥接（复用 M2 bf_svc_push + M3 bf_svc_sync_stream）：
 *          - 发送侧：以 bLocalOnly 虚拟订阅接入 M2，拦截本机 TOPIC_BOT（在席）、
 *            TOPIC_TURN_STREAM、TOPIC_TURN_METRIC、TOPIC_TASK（瞬态决策/暂停）与
 *            TOPIC_TODO，无损附加 O(1) 缓存的 bot_uid/conv_uid/proj_uid 后经 M3
 *            Channel 2 (0x3022u) 广播至全部在线已认证节点（含星型中继）；
 *          - 接收侧：按 UID 映射回本机 ID，写回 M2 权威在席表（push_presence_set_remote）
 *            或注入远端推送（push_emit_remote），天然防二次广播环路；
 *          - 去重与清理：rturn 发起端双向去重避免双份 delta；远端流持续续租 60s；
 *            对端认证上线主动补发本机活跃在席，对端断线立刻清零远端假忙碌。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.ppush"

#include "bf_rpc_priv.h"
#include "bf_rpc_proxy_voice.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_wire_gen.h"

_Static_assert((uint32)BF_BOT_ST_IDLE == (uint32)BF_WIRE_PRES_IDLE, "presence IDLE");
_Static_assert((uint32)BF_BOT_ST_QUEUED == (uint32)BF_WIRE_PRES_QUEUED, "presence QUEUED");
_Static_assert((uint32)BF_BOT_ST_STARTING == (uint32)BF_WIRE_PRES_STARTING, "presence STARTING");
_Static_assert((uint32)BF_BOT_ST_STREAMING == (uint32)BF_WIRE_PRES_STREAMING, "presence STREAMING");
_Static_assert((uint32)BF_BOT_ST_CANCELLING == (uint32)BF_WIRE_PRES_CANCELLING,
               "presence CANCELLING");
_Static_assert((uint32)BF_BOT_ST_THINKING == (uint32)BF_WIRE_PRES_THINKING, "presence THINKING");
_Static_assert((uint32)BF_BOT_ST_TOOL_CALLING == (uint32)BF_WIRE_PRES_TOOL_CALLING,
               "presence TOOL_CALLING");
_Static_assert((uint32)BF_BOT_ST_WAITING_USER == (uint32)BF_WIRE_PRES_WAITING_USER,
               "presence WAITING_USER");
_Static_assert((uint32)BF_BOT_ST_PAUSED == (uint32)BF_WIRE_PRES_PAUSED, "presence PAUSED");
_Static_assert((uint32)BF_BOT_ST_ERROR == (uint32)BF_WIRE_PRES_ERROR, "presence ERROR");
_Static_assert((uint32)BF_BOT_ST_OFFLINE == (uint32)BF_WIRE_PRES_OFFLINE, "presence OFFLINE");

#include <dm/json.h>
#include "common/bf_dfx_log.h"
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void bf_svc_push_sub_remove(dm_in dm_conn_id_t u64ConnID);

#define BF_PP_TOPIC_MASK                                                                           \
  ((1u << BF_TOPIC_BOT) | (1u << BF_TOPIC_TURN_STREAM) | (1u << BF_TOPIC_TURN_METRIC) |            \
   (1u << BF_TOPIC_TASK) | (1u << BF_TOPIC_TODO) | (1u << BF_TOPIC_ACCT))
#define BF_PP_MAX_WIRE_BYTES (240u * 1024u)
#define BF_PP_PEER_CAP 32u
#define BF_PP_UID_CAP 64u

typedef struct bf__pp_rewrite_spec
{
  bool_t bSetBotID;
  int64 i64BotID;
  bool_t bSetConvID;
  int64 i64ConvID;
  bool_t bSetProjID;
  int64 i64ProjID;
  bool_t bSetScopeID;
  char acScopeID[64];
  bool_t bSetDeviceID;
  char acDeviceID[BF_PP_UID_CAP];
  bool_t bZeroMsgID;
} bf__pp_rewrite_spec_st;

static bool_t g_bPeerPushSubActive = DM_FALSE;

/* ======================== 本地设备与可达对端枚举 ======================== */

static bool_t bf__pp_is_remote_dev(dm_in const char *pcDev, dm_in const char *pcLocalDev)
{
  if ((NULL == pcDev) || ('\0' == pcDev[0]) || (0 == strcmp(pcDev, "local")) ||
      (0 == strcmp(pcDev, pcLocalDev)))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf__pp_peer_list_contains(dm_in char aacList[][64], dm_in uint32 u32Cnt,
                                        dm_in const char *pcPeer)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(aacList[u32I], pcPeer))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static uint32 bf__pp_collect_targets(dm_in const char *pcExcludePeerOpt,
                                     dm_out char aacTargets[][64], dm_in uint32 u32Cap)
{
  char aacDirect[BF_PP_PEER_CAP][64];
  bf_bot_managed_dev_view_st astNodes[BF_PP_PEER_CAP];
  char acLocalDev[64];
  uint32 u32Direct = 0u;
  uint32 u32NodeCnt = 0u;
  uint32 u32Out = 0u;
  uint32 u32I = 0u;

  bf__rpc_local_dev_copy(acLocalDev, sizeof(acLocalDev));
  u32Direct = bf_svc_sync_list_authed_peers(aacDirect, BF_PP_PEER_CAP);
  for (u32I = 0u; (u32I < u32Direct) && (u32Out < u32Cap); u32I++)
  {
    if ((NULL != pcExcludePeerOpt) && ('\0' != pcExcludePeerOpt[0]) &&
        (0 == strcmp(aacDirect[u32I], pcExcludePeerOpt)))
    {
      continue;
    }
    if ((0 == strcmp(aacDirect[u32I], acLocalDev)) ||
        (DM_TRUE == bf__pp_peer_list_contains(aacTargets, u32Out, aacDirect[u32I])))
    {
      continue;
    }
    bf_str_copy(aacTargets[u32Out], sizeof(aacTargets[u32Out]), aacDirect[u32I]);
    u32Out++;
  }

  memset(astNodes, 0, sizeof(astNodes));
  if (DM_OK == bf_cluster_node_list(0, astNodes, BF_PP_PEER_CAP, &u32NodeCnt))
  {
    for (u32I = 0u; (u32I < u32NodeCnt) && (u32Out < u32Cap); u32I++)
    {
      const char *pcDev = astNodes[u32I].acDeviceID;
      if ((DM_FALSE == astNodes[u32I].bOnline) || ('\0' == pcDev[0]) ||
          (0 == strcmp(pcDev, acLocalDev)))
      {
        continue;
      }
      if ((NULL != pcExcludePeerOpt) && ('\0' != pcExcludePeerOpt[0]) &&
          (0 == strcmp(pcDev, pcExcludePeerOpt)))
      {
        continue;
      }
      if (DM_TRUE == bf__pp_peer_list_contains(aacTargets, u32Out, pcDev))
      {
        continue;
      }
      bf_str_copy(aacTargets[u32Out], sizeof(aacTargets[u32Out]), pcDev);
      u32Out++;
    }
  }
  return u32Out;
}

/* ======================== RFC 8259 顶层无损 JSON 改写 ======================== */

static bool_t bf__pp_scan_val(dm_in const char *pcS, dm_in size_t uLen, dm_in size_t uStart,
                              dm_out size_t *puEnd)
{
  size_t uValStart = bf_json_scan_skip_ws(pcS, uLen, uStart);
  size_t uP = uValStart;
  uint32 u32Depth = 0u;

  if (uP >= uLen)
  {
    return DM_FALSE;
  }
  if ('"' == pcS[uP])
  {
    return bf_json_scan_str(pcS, uLen, uP, puEnd);
  }
  if (('{' == pcS[uP]) || ('[' == pcS[uP]))
  {
    while (uP < uLen)
    {
      char c = pcS[uP];
      if ('"' == c)
      {
        if (DM_FALSE == bf_json_scan_str(pcS, uLen, uP, &uP))
        {
          return DM_FALSE;
        }
        continue;
      }
      if (('{' == c) || ('[' == c))
      {
        u32Depth++;
      }
      else if (('}' == c) || (']' == c))
      {
        if (0u == u32Depth)
        {
          return DM_FALSE;
        }
        u32Depth--;
        if (0u == u32Depth)
        {
          *puEnd = uP + 1u;
          return DM_TRUE;
        }
      }
      uP++;
    }
    return DM_FALSE;
  }
  while ((uP < uLen) && (',' != pcS[uP]) && ('}' != pcS[uP]) && (']' != pcS[uP]) &&
         (' ' != pcS[uP]) && ('\t' != pcS[uP]) && ('\r' != pcS[uP]) && ('\n' != pcS[uP]))
  {
    uP++;
  }
  if (uP == uValStart)
  {
    return DM_FALSE;
  }
  *puEnd = uP;
  return DM_TRUE;
}

static bool_t bf__pp_key_eq(dm_in const char *pcKey, dm_in size_t uKeyLen, dm_in const char *pcLit)
{
  size_t uLitLen = strlen(pcLit);
  return ((uKeyLen == uLitLen) && (0 == memcmp(pcKey, pcLit, uLitLen))) ? DM_TRUE : DM_FALSE;
}

static bool_t bf__pp_rewrite_top_json(dm_in const char *pcJson, dm_in size_t uLen,
                                      dm_in const bf__pp_rewrite_spec_st *pstSpec,
                                      dm_io bf_jbuf_st *pstOut)
{
  size_t uP = bf_json_scan_skip_ws(pcJson, uLen, 0u);
  bool_t bNeedComma = DM_FALSE;
  bool_t bSawDeviceID = DM_FALSE;

  if ((uP >= uLen) || ('{' != pcJson[uP]))
  {
    return DM_FALSE;
  }
  uP = bf_json_scan_skip_ws(pcJson, uLen, uP + 1u);
  bf__jbuf_init(pstOut, uLen + 64u);
  bf__jbuf_append(pstOut, "{");

  while ((uP < uLen) && ('}' != pcJson[uP]))
  {
    size_t uKeyEnd = 0u;
    size_t uValStart = 0u;
    size_t uValEnd = 0u;
    const char *pcKey = NULL;
    size_t uKeyLen = 0u;

    if (DM_FALSE == bf_json_scan_str(pcJson, uLen, uP, &uKeyEnd))
    {
      bf__jbuf_fini(pstOut);
      return DM_FALSE;
    }
    pcKey = pcJson + uP + 1u;
    uKeyLen = (uKeyEnd - uP) - 2u;
    uP = bf_json_scan_skip_ws(pcJson, uLen, uKeyEnd);
    if ((uP >= uLen) || (':' != pcJson[uP]))
    {
      bf__jbuf_fini(pstOut);
      return DM_FALSE;
    }
    uValStart = bf_json_scan_skip_ws(pcJson, uLen, uP + 1u);
    if (DM_FALSE == bf__pp_scan_val(pcJson, uLen, uValStart, &uValEnd))
    {
      bf__jbuf_fini(pstOut);
      return DM_FALSE;
    }

    if ((uKeyLen >= 4u) && (0 == memcmp(pcKey, "_bf_", 4u)))
    {
      /* 剥离跨机元数据字段，绝不透传给本地 UI */
    }
    else if ((DM_TRUE == pstSpec->bSetBotID) && bf__pp_key_eq(pcKey, uKeyLen, "bot_id"))
    {
      bf__jbuf_kv_i64(pstOut, bNeedComma, "bot_id", pstSpec->i64BotID);
      bNeedComma = DM_TRUE;
    }
    else if ((DM_TRUE == pstSpec->bSetConvID) && bf__pp_key_eq(pcKey, uKeyLen, "conv_id"))
    {
      bf__jbuf_kv_i64(pstOut, bNeedComma, "conv_id", pstSpec->i64ConvID);
      bNeedComma = DM_TRUE;
    }
    else if ((DM_TRUE == pstSpec->bSetProjID) && bf__pp_key_eq(pcKey, uKeyLen, "proj_id"))
    {
      bf__jbuf_kv_i64(pstOut, bNeedComma, "proj_id", pstSpec->i64ProjID);
      bNeedComma = DM_TRUE;
    }
    else if ((DM_TRUE == pstSpec->bSetScopeID) && bf__pp_key_eq(pcKey, uKeyLen, "scope_id"))
    {
      bf__jbuf_kv_str(pstOut, bNeedComma, "scope_id", pstSpec->acScopeID);
      bNeedComma = DM_TRUE;
    }
    else if ((DM_TRUE == pstSpec->bSetDeviceID) && bf__pp_key_eq(pcKey, uKeyLen, "device_id"))
    {
      bf__jbuf_kv_str(pstOut, bNeedComma, "device_id", pstSpec->acDeviceID);
      bNeedComma = DM_TRUE;
      bSawDeviceID = DM_TRUE;
    }
    else if ((DM_TRUE == pstSpec->bZeroMsgID) && bf__pp_key_eq(pcKey, uKeyLen, "msg_id"))
    {
      bf__jbuf_kv_i64(pstOut, bNeedComma, "msg_id", 0);
      bNeedComma = DM_TRUE;
    }
    else
    {
      if (DM_TRUE == bNeedComma)
      {
        bf__jbuf_append(pstOut, ",");
      }
      bf__jbuf_append_n(pstOut, pcJson + (uKeyEnd - uKeyLen - 2u), uKeyLen + 2u);
      bf__jbuf_append(pstOut, ":");
      bf__jbuf_append_n(pstOut, pcJson + uValStart, uValEnd - uValStart);
      bNeedComma = DM_TRUE;
    }

    uP = bf_json_scan_skip_ws(pcJson, uLen, uValEnd);
    if ((uP < uLen) && (',' == pcJson[uP]))
    {
      uP = bf_json_scan_skip_ws(pcJson, uLen, uP + 1u);
    }
  }

  if ((DM_TRUE == pstSpec->bSetDeviceID) && (DM_FALSE == bSawDeviceID))
  {
    bf__jbuf_kv_str(pstOut, bNeedComma, "device_id", pstSpec->acDeviceID);
  }
  bf__jbuf_append(pstOut, "}");
  if ((DM_TRUE == pstOut->bOom) || (NULL == pstOut->pcBuf) || (0u == pstOut->uLen))
  {
    bf__jbuf_fini(pstOut);
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf__pp_append_meta_json(dm_in const char *pcJson, dm_in size_t uLen,
                                      dm_in const char *pcBotUid, dm_in const char *pcConvUid,
                                      dm_in const char *pcProjUid, dm_in const char *pcScopeBotUid,
                                      dm_in const char *pcScopeProjUid, dm_in const char *pcExecDev,
                                      dm_io bf_jbuf_st *pstOut)
{
  size_t uStart = bf_json_scan_skip_ws(pcJson, uLen, 0u);
  size_t uEnd = uLen;
  bool_t bComma = DM_TRUE;
  size_t uInner = 0u;

  while ((uEnd > uStart) && ((' ' == pcJson[uEnd - 1u]) || ('\t' == pcJson[uEnd - 1u]) ||
                             ('\r' == pcJson[uEnd - 1u]) || ('\n' == pcJson[uEnd - 1u])))
  {
    uEnd--;
  }
  if (((uEnd - uStart) < 2u) || ('{' != pcJson[uStart]) || ('}' != pcJson[uEnd - 1u]))
  {
    return DM_FALSE;
  }
  uInner = bf_json_scan_skip_ws(pcJson, uEnd - 1u, uStart + 1u);
  if (uInner >= (uEnd - 1u))
  {
    bComma = DM_FALSE;
  }
  bf__jbuf_init(pstOut, (uEnd - uStart) + 256u);
  bf__jbuf_append_n(pstOut, pcJson + uStart, (uEnd - uStart) - 1u);
  if ((NULL != pcBotUid) && ('\0' != pcBotUid[0]))
  {
    bf__jbuf_kv_str(pstOut, bComma, "_bf_bot_uid", pcBotUid);
    bComma = DM_TRUE;
  }
  if ((NULL != pcConvUid) && ('\0' != pcConvUid[0]))
  {
    bf__jbuf_kv_str(pstOut, bComma, "_bf_conv_uid", pcConvUid);
    bComma = DM_TRUE;
  }
  if ((NULL != pcProjUid) && ('\0' != pcProjUid[0]))
  {
    bf__jbuf_kv_str(pstOut, bComma, "_bf_proj_uid", pcProjUid);
    bComma = DM_TRUE;
  }
  if ((NULL != pcScopeBotUid) && ('\0' != pcScopeBotUid[0]))
  {
    bf__jbuf_kv_str(pstOut, bComma, "_bf_scope_bot_uid", pcScopeBotUid);
    bComma = DM_TRUE;
  }
  if ((NULL != pcScopeProjUid) && ('\0' != pcScopeProjUid[0]))
  {
    bf__jbuf_kv_str(pstOut, bComma, "_bf_scope_proj_uid", pcScopeProjUid);
    bComma = DM_TRUE;
  }
  if ((NULL != pcExecDev) && ('\0' != pcExecDev[0]))
  {
    bf__jbuf_kv_str(pstOut, bComma, "_bf_exec_dev", pcExecDev);
  }
  bf__jbuf_append(pstOut, "}");
  if ((DM_TRUE == pstOut->bOom) || (NULL == pstOut->pcBuf) || (pstOut->uLen > BF_PP_MAX_WIRE_BYTES))
  {
    bf__jbuf_fini(pstOut);
    return DM_FALSE;
  }
  return DM_TRUE;
}

/* ======================== 发送侧：M2 本机变更 -> M3 广播 ======================== */

static bool_t bf__pp_task_event_is_transient(dm_in const char *pcEv)
{
  if ((NULL == pcEv) || ('\0' == pcEv[0]))
  {
    return DM_FALSE;
  }
  if ((0 == strcmp(pcEv, "decision_created")) || (0 == strcmp(pcEv, "decision_answered")) ||
      (0 == strcmp(pcEv, "decision_expired")) || (0 == strcmp(pcEv, "pause_changed")))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static int64 bf__pp_parse_pos_i64(dm_in const char *pcStr)
{
  int64 i64Val = 0;
  size_t uI = 0u;

  if ((NULL == pcStr) || ('\0' == pcStr[0]))
  {
    return 0;
  }
  for (uI = 0u; '\0' != pcStr[uI]; uI++)
  {
    if ((pcStr[uI] < '0') || (pcStr[uI] > '9'))
    {
      return 0;
    }
    i64Val = (i64Val * 10) + (int64)(pcStr[uI] - '0');
  }
  return i64Val;
}

static bool_t bf__pp_prepare_pause_scope(dm_in const dm_json_val_t *pstR,
                                         dm_out char *pcScopeBotUid, dm_out char *pcScopeProjUid)
{
  const char *pcScopeType = dm_json_str(pstR, "/scope_type", "");
  const char *pcScopeUid = dm_json_str(pstR, "/scope_uid", "");
  const char *pcScopeId = dm_json_str(pstR, "/scope_id", "");

  if (0 == strcmp(pcScopeType, "bot"))
  {
    if ('\0' != pcScopeUid[0])
    {
      bf_str_copy(pcScopeBotUid, BF_PP_UID_CAP, pcScopeUid);
      return DM_TRUE;
    }
    {
      int64 i64ScopeNum = bf__pp_parse_pos_i64(pcScopeId);
      if ((i64ScopeNum <= 0) ||
          (DM_OK != bf_chat_bot_get_uid_cached(i64ScopeNum, pcScopeBotUid, BF_PP_UID_CAP)))
      {
        return DM_FALSE;
      }
    }
  }
  else if (0 == strcmp(pcScopeType, "project"))
  {
    if ('\0' != pcScopeUid[0])
    {
      bf_str_copy(pcScopeProjUid, BF_PP_UID_CAP, pcScopeUid);
      return DM_TRUE;
    }
    {
      int64 i64ScopeNum = bf__pp_parse_pos_i64(pcScopeId);
      if ((i64ScopeNum <= 0) ||
          (DM_FALSE == bf_ws_proj_get_uid_cached(i64ScopeNum, pcScopeProjUid, BF_PP_UID_CAP)))
      {
        return DM_FALSE;
      }
    }
  }
  return DM_TRUE;
}

static bool_t bf__pp_prepare_tx_meta(dm_in uint16 u16TopicID, dm_in const dm_json_val_t *pstR,
                                     dm_out char *pcBotUid, dm_out char *pcConvUid,
                                     dm_out char *pcProjUid, dm_out char *pcScopeBotUid,
                                     dm_out char *pcScopeProjUid, dm_out char *pcExecDev,
                                     dm_out char *pcExcludeDev)
{
  int64 i64BotID = dm_json_int(pstR, "/bot_id", 0);
  int64 i64ConvID = dm_json_int(pstR, "/conv_id", 0);
  int64 i64ProjID = dm_json_int(pstR, "/proj_id", 0);
  int64 i64TurnID = dm_json_int(pstR, "/turn_id", 0);
  char acLocalDev[64];

  bf__rpc_local_dev_copy(acLocalDev, sizeof(acLocalDev));
  if (BF_TOPIC_BOT == u16TopicID)
  {
    const char *pcStateName = dm_json_str(pstR, "/state_name", NULL);
    const char *pcExec = dm_json_str(pstR, "/exec_device_id", "");
    if ((NULL == pcStateName) || (i64BotID <= 0) ||
        (DM_TRUE == bf__pp_is_remote_dev(pcExec, acLocalDev)))
    {
      return DM_FALSE;
    }
    if (DM_OK != bf_chat_bot_get_uid_cached(i64BotID, pcBotUid, BF_PP_UID_CAP))
    {
      return DM_FALSE;
    }
    if ((i64ConvID > 0) &&
        (DM_OK != bf_chat_conv_get_uid_cached(i64ConvID, pcConvUid, BF_PP_UID_CAP)))
    {
      return DM_FALSE;
    }
    bf_str_copy(pcExecDev, BF_PP_UID_CAP, acLocalDev);
    return DM_TRUE;
  }

  if ((BF_TOPIC_TURN_STREAM == u16TopicID) || (BF_TOPIC_TURN_METRIC == u16TopicID))
  {
    if (i64BotID > 0)
    {
      if (DM_OK != bf_chat_bot_get_uid_cached(i64BotID, pcBotUid, BF_PP_UID_CAP))
      {
        return DM_FALSE;
      }
      if (DM_FALSE ==
          bf_cluster_rturn_in_origin_for_bot(i64BotID, i64TurnID, pcExcludeDev, BF_PP_UID_CAP))
      {
        (void)bf_cluster_rturn_out_target_for_turn(i64TurnID, pcExcludeDev, BF_PP_UID_CAP);
      }
    }
    else if (i64TurnID > 0)
    {
      (void)bf_cluster_rturn_out_target_for_turn(i64TurnID, pcExcludeDev, BF_PP_UID_CAP);
    }
    if ((i64ConvID > 0) &&
        (DM_OK != bf_chat_conv_get_uid_cached(i64ConvID, pcConvUid, BF_PP_UID_CAP)))
    {
      return DM_FALSE;
    }
    if ((i64ProjID > 0) &&
        (DM_FALSE == bf_ws_proj_get_uid_cached(i64ProjID, pcProjUid, BF_PP_UID_CAP)))
    {
      return DM_FALSE;
    }
    if (('\0' == pcConvUid[0]) && ('\0' == pcBotUid[0]))
    {
      return DM_FALSE;
    }
    return DM_TRUE;
  }

  if (BF_TOPIC_ACCT == u16TopicID)
  {
    const char *pcEv = dm_json_str(pstR, "/event", "");
    const char *pcDev = dm_json_str(pstR, "/device_id", "");
    bool_t bAllowed =
        ((0 == strcmp(pcEv, "catalog_models_updated")) || (0 == strcmp(pcEv, "acct.quota.updated")))
            ? DM_TRUE
            : DM_FALSE;
    if ((DM_FALSE == bAllowed) || (DM_TRUE == bf__pp_is_remote_dev(pcDev, acLocalDev)))
    {
      return DM_FALSE;
    }
    bf_str_copy(pcExecDev, BF_PP_UID_CAP, acLocalDev);
    return DM_TRUE;
  }

  if (BF_TOPIC_TASK == u16TopicID)
  {
    const char *pcEv = dm_json_str(pstR, "/event", "");
    if (DM_FALSE == bf__pp_task_event_is_transient(pcEv))
    {
      return DM_FALSE;
    }
    if ((0 == strcmp(pcEv, "pause_changed")) &&
        (DM_FALSE == bf__pp_prepare_pause_scope(pstR, pcScopeBotUid, pcScopeProjUid)))
    {
      return DM_FALSE;
    }
  }
  else if (BF_TOPIC_TODO != u16TopicID)
  {
    return DM_FALSE;
  }

  if ((i64ProjID > 0) &&
      (DM_FALSE == bf_ws_proj_get_uid_cached(i64ProjID, pcProjUid, BF_PP_UID_CAP)))
  {
    return DM_FALSE;
  }
  if ((i64BotID > 0) && (DM_OK != bf_chat_bot_get_uid_cached(i64BotID, pcBotUid, BF_PP_UID_CAP)))
  {
    return DM_FALSE;
  }
  if ((i64ConvID > 0) &&
      (DM_OK != bf_chat_conv_get_uid_cached(i64ConvID, pcConvUid, BF_PP_UID_CAP)))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

int bf__rpc_peer_push_on_local_emit(dm_in uint16 u16TopicID, dm_in const char *pcJson,
                                    dm_in uint32 u32Len)
{
  char aacTargets[BF_PP_PEER_CAP][64];
  char acBotUid[BF_PP_UID_CAP] = "";
  char acConvUid[BF_PP_UID_CAP] = "";
  char acProjUid[BF_PP_UID_CAP] = "";
  char acScopeBotUid[BF_PP_UID_CAP] = "";
  char acScopeProjUid[BF_PP_UID_CAP] = "";
  char acExecDev[BF_PP_UID_CAP] = "";
  char acExcludeDev[BF_PP_UID_CAP] = "";
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  bf_jbuf_st stWire;
  uint32 u32TargetCnt = 0u;
  uint32 u32I = 0u;
  int iErr = DM_OK;

  if ((NULL == pcJson) || (0u == u32Len) || (u32Len > BF_PP_MAX_WIRE_BYTES))
  {
    return DM_OK;
  }
  if (0u == bf_svc_sync_list_authed_peers(aacTargets, 1u))
  {
    return DM_OK;
  }

  pstDoc = dm_json_read(pcJson, (size_t)u32Len, 524288u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_OK;
  }
  pstR = dm_json_doc_root(pstDoc);
  if (DM_FALSE == bf__pp_prepare_tx_meta(u16TopicID, pstR, acBotUid, acConvUid, acProjUid,
                                         acScopeBotUid, acScopeProjUid, acExecDev, acExcludeDev))
  {
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  dm_json_doc_free(pstDoc);

  u32TargetCnt = bf__pp_collect_targets(acExcludeDev, aacTargets, BF_PP_PEER_CAP);
  if (0u == u32TargetCnt)
  {
    return DM_OK;
  }
  if (DM_FALSE == bf__pp_append_meta_json(pcJson, (size_t)u32Len, acBotUid, acConvUid, acProjUid,
                                          acScopeBotUid, acScopeProjUid, acExecDev, &stWire))
  {
    return DM_OK;
  }
  for (u32I = 0u; u32I < u32TargetCnt; u32I++)
  {
    (void)bf_svc_sync_stream_push_pty(aacTargets[u32I], u16TopicID, stWire.pcBuf,
                                      (uint32)stWire.uLen);
  }
  bf__jbuf_fini(&stWire);
  return DM_OK;
}

/* ======================== 接收侧：M3 远端帧 -> 映射注入 M2 ======================== */

static void bf__pp_rx_presence(dm_in const char *pcSrcPeerID, dm_in const dm_json_val_t *pstR)
{
  const char *pcBotUid = dm_json_str(pstR, "/bot_uid", "");
  const char *pcConvUid = dm_json_str(pstR, "/conv_uid", "");
  const char *pcTurnUid = dm_json_str(pstR, "/turn_uid", "");
  const char *pcStateName = dm_json_str(pstR, "/state_name", NULL);
  const char *pcExec = dm_json_str(pstR, "/exec_device_id", "");
  const char *pcMetaExec = dm_json_str(pstR, "/_bf_exec_dev", "");
  int64 i64State = dm_json_int(pstR, "/state", -1);
  int64 i64LocalBotID = 0;
  int64 i64LocalConvID = 0;
  uint64 u64RemoteBootEpoch = dm_json_u64(pstR, "/boot_epoch", 0u);
  uint64 u64RemoteSeq = dm_json_u64(pstR, "/presence_seq", 0u);
  bf_push_presence_set_st stSet;

  if ('\0' == pcBotUid[0])
  {
    pcBotUid = dm_json_str(pstR, "/_bf_bot_uid", "");
  }
  if ('\0' == pcConvUid[0])
  {
    pcConvUid = dm_json_str(pstR, "/_bf_conv_uid", "");
  }
  if ((NULL == pcStateName) || ('\0' == pcBotUid[0]) || (i64State < (int64)BF_BOT_ST_IDLE) ||
      (i64State > (int64)BF_BOT_ST_OFFLINE))
  {
    return;
  }
  i64LocalBotID = bf_chat_bot_find_id_by_uid_cached(pcBotUid);
  if (i64LocalBotID <= 0)
  {
    return;
  }
  if ('\0' != pcConvUid[0])
  {
    i64LocalConvID = bf_chat_conv_find_id_by_uid_cached(pcConvUid);
  }

  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = i64LocalBotID;
  stSet.eState = (bf_bot_presence_state_et)i64State;
  stSet.i64ActiveTurnID = bf_cluster_rturn_out_turn_for_bot(i64LocalBotID, pcSrcPeerID);
  stSet.i64ActiveConvID = i64LocalConvID;
  stSet.pcBotUID = pcBotUid;
  stSet.pcActiveTurnUID = pcTurnUid;
  stSet.pcActiveConvUID = pcConvUid;
  if (('\0' != pcExec[0]) && (0 != strcmp(pcExec, "local")))
  {
    stSet.pcExecDeviceID = pcExec;
  }
  else if (('\0' != pcMetaExec[0]) && (0 != strcmp(pcMetaExec, "local")))
  {
    stSet.pcExecDeviceID = pcMetaExec;
  }
  else
  {
    stSet.pcExecDeviceID = pcSrcPeerID;
  }
  stSet.pcWaitKind = dm_json_str(pstR, "/wait_kind", "");
  stSet.pcWaitRefID = dm_json_str(pstR, "/wait_ref_id", "");
  stSet.pcErrorSummary = dm_json_str(pstR, "/error_summary", "");
  stSet.i64LastCompletedAtMs = dm_json_int(pstR, "/last_completed_at_ms", 0);
  {
    int64 i64RemoteStart = dm_json_int(pstR, "/turn_started_ms", 0);
    int64 i64RemoteNow = dm_json_int(pstR, "/server_now_ms", 0);
    if ((i64RemoteStart > 0) && (i64RemoteNow > 0))
    {
      int64 i64Elapsed = (i64RemoteNow > i64RemoteStart) ? (i64RemoteNow - i64RemoteStart) : 0;
      int64 i64LocalNow = bf_now_utc_ms();
      stSet.i64TurnStartedMs = (i64LocalNow > i64Elapsed) ? (i64LocalNow - i64Elapsed) : 0;
    }
  }
  (void)push_presence_set_remote(pcSrcPeerID, u64RemoteBootEpoch, u64RemoteSeq, &stSet);
}

static void bf__pp_rx_turn_stream(dm_in const char *pcSrcPeerID, dm_in uint16 u16TopicID,
                                  dm_in const dm_json_val_t *pstR, dm_in const char *pcJson,
                                  dm_in uint32 u32Len)
{
  const char *pcBotUid = dm_json_str(pstR, "/_bf_bot_uid", "");
  const char *pcConvUid = dm_json_str(pstR, "/_bf_conv_uid", "");
  const char *pcProjUid = dm_json_str(pstR, "/_bf_proj_uid", "");
  int64 i64RawBotID = dm_json_int(pstR, "/bot_id", 0);
  int64 i64RawConvID = dm_json_int(pstR, "/conv_id", 0);
  int64 i64RawProjID = dm_json_int(pstR, "/proj_id", 0);
  int64 i64LocalBotID = ('\0' != pcBotUid[0]) ? bf_chat_bot_find_id_by_uid_cached(pcBotUid) : 0;
  int64 i64LocalConvID = ('\0' != pcConvUid[0]) ? bf_chat_conv_find_id_by_uid_cached(pcConvUid) : 0;
  int64 i64LocalProjID = ('\0' != pcProjUid[0]) ? bf_ws_proj_find_id_by_uid_cached(pcProjUid) : 0;
  bf__pp_rewrite_spec_st stSpec;
  bf_jbuf_st stOut;

  /* 严禁透传未映射到本机 UID 的外机自增 ID */
  if (((i64RawConvID > 0) || ('\0' != pcConvUid[0])) && (i64LocalConvID <= 0))
  {
    return;
  }
  if (((i64RawBotID > 0) || ('\0' != pcBotUid[0])) && (i64LocalBotID <= 0))
  {
    return;
  }
  if (((i64RawProjID > 0) || ('\0' != pcProjUid[0])) && (i64LocalProjID <= 0))
  {
    return;
  }
  if ((i64LocalConvID <= 0) && (i64LocalBotID <= 0))
  {
    return;
  }
  /* rturn 发起端已通过 dev.turn.reconcile 接收精确回传，直接去重避免双份 delta */
  if ((i64LocalBotID > 0) && (bf_cluster_rturn_out_turn_for_bot(i64LocalBotID, pcSrcPeerID) > 0))
  {
    return;
  }
  if (i64LocalBotID > 0)
  {
    (void)push_presence_heartbeat_remote(pcSrcPeerID, i64LocalBotID);
  }

  memset(&stSpec, 0, sizeof(stSpec));
  stSpec.bSetBotID = (i64LocalBotID > 0) ? DM_TRUE : DM_FALSE;
  stSpec.i64BotID = i64LocalBotID;
  stSpec.bSetConvID = (i64LocalConvID > 0) ? DM_TRUE : DM_FALSE;
  stSpec.i64ConvID = i64LocalConvID;
  stSpec.bSetProjID = (i64LocalProjID > 0) ? DM_TRUE : DM_FALSE;
  stSpec.i64ProjID = i64LocalProjID;
  stSpec.bZeroMsgID = DM_TRUE;
  if (DM_TRUE == bf__pp_rewrite_top_json(pcJson, (size_t)u32Len, &stSpec, &stOut))
  {
    (void)push_emit_remote(u16TopicID,
                           (BF_TOPIC_TURN_METRIC == u16TopicID) ? "peer.metric" : "peer.stream",
                           stOut.pcBuf, (uint32)stOut.uLen);
    bf__jbuf_fini(&stOut);
  }
}

static void bf__pp_rx_task_or_todo(dm_in uint16 u16TopicID, dm_in const dm_json_val_t *pstR,
                                   dm_in const char *pcJson, dm_in uint32 u32Len)
{
  const char *pcBotUid = dm_json_str(pstR, "/_bf_bot_uid", "");
  const char *pcConvUid = dm_json_str(pstR, "/_bf_conv_uid", "");
  const char *pcProjUid = dm_json_str(pstR, "/_bf_proj_uid", "");
  const char *pcScopeBotUid = dm_json_str(pstR, "/_bf_scope_bot_uid", "");
  const char *pcScopeProjUid = dm_json_str(pstR, "/_bf_scope_proj_uid", "");
  int64 i64RawBotID = dm_json_int(pstR, "/bot_id", 0);
  int64 i64RawConvID = dm_json_int(pstR, "/conv_id", 0);
  int64 i64RawProjID = dm_json_int(pstR, "/proj_id", 0);
  int64 i64LocalBotID = ('\0' != pcBotUid[0]) ? bf_chat_bot_find_id_by_uid_cached(pcBotUid) : 0;
  int64 i64LocalConvID = ('\0' != pcConvUid[0]) ? bf_chat_conv_find_id_by_uid_cached(pcConvUid) : 0;
  int64 i64LocalProjID = ('\0' != pcProjUid[0]) ? bf_ws_proj_find_id_by_uid_cached(pcProjUid) : 0;
  bf__pp_rewrite_spec_st stSpec;
  bf_jbuf_st stOut;

  if (BF_TOPIC_TODO == u16TopicID)
  {
    const char *pcTodoID = dm_json_str(pstR, "/todo_id", "");
    if ('\0' == pcTodoID[0])
    {
      return;
    }
  }
  else if ((((i64RawProjID > 0) || ('\0' != pcProjUid[0])) && (i64LocalProjID <= 0)) ||
           (((i64RawBotID > 0) || ('\0' != pcBotUid[0])) && (i64LocalBotID <= 0)) ||
           (((i64RawConvID > 0) || ('\0' != pcConvUid[0])) && (i64LocalConvID <= 0)))
  {
    return;
  }

  memset(&stSpec, 0, sizeof(stSpec));
  if (BF_TOPIC_TODO == u16TopicID)
  {
    if ((i64RawBotID > 0) || ('\0' != pcBotUid[0]))
    {
      stSpec.bSetBotID = DM_TRUE;
      stSpec.i64BotID = (i64LocalBotID > 0) ? i64LocalBotID : 0;
    }
    if ((i64RawConvID > 0) || ('\0' != pcConvUid[0]))
    {
      stSpec.bSetConvID = DM_TRUE;
      stSpec.i64ConvID = (i64LocalConvID > 0) ? i64LocalConvID : 0;
    }
    if ((i64RawProjID > 0) || ('\0' != pcProjUid[0]))
    {
      stSpec.bSetProjID = DM_TRUE;
      stSpec.i64ProjID = (i64LocalProjID > 0) ? i64LocalProjID : 0;
    }
  }
  else
  {
    stSpec.bSetBotID = (i64LocalBotID > 0) ? DM_TRUE : DM_FALSE;
    stSpec.i64BotID = i64LocalBotID;
    stSpec.bSetConvID = (i64LocalConvID > 0) ? DM_TRUE : DM_FALSE;
    stSpec.i64ConvID = i64LocalConvID;
    stSpec.bSetProjID = (i64LocalProjID > 0) ? DM_TRUE : DM_FALSE;
    stSpec.i64ProjID = i64LocalProjID;
  }
  if (BF_TOPIC_TASK == u16TopicID)
  {
    const char *pcEv = dm_json_str(pstR, "/event", "");
    const char *pcScopeType = dm_json_str(pstR, "/scope_type", "");
    const char *pcScopeUid = dm_json_str(pstR, "/scope_uid", "");
    if ((0 == strcmp(pcEv, "pause_changed")) && (0 == strcmp(pcScopeType, "bot")))
    {
      const char *pcLookup = ('\0' != pcScopeBotUid[0]) ? pcScopeBotUid : pcScopeUid;
      int64 i64SB = ('\0' != pcLookup[0]) ? bf_chat_bot_find_id_by_uid_cached(pcLookup) : 0;
      if (i64SB <= 0)
      {
        return;
      }
      stSpec.bSetScopeID = DM_TRUE;
      (void)snprintf(stSpec.acScopeID, sizeof(stSpec.acScopeID), "%lld", (long long)i64SB);
    }
    else if ((0 == strcmp(pcEv, "pause_changed")) && (0 == strcmp(pcScopeType, "project")))
    {
      const char *pcLookup = ('\0' != pcScopeProjUid[0]) ? pcScopeProjUid : pcScopeUid;
      int64 i64SP = ('\0' != pcLookup[0]) ? bf_ws_proj_find_id_by_uid_cached(pcLookup) : 0;
      if (i64SP <= 0)
      {
        return;
      }
      stSpec.bSetScopeID = DM_TRUE;
      (void)snprintf(stSpec.acScopeID, sizeof(stSpec.acScopeID), "%lld", (long long)i64SP);
    }
  }

  if (DM_TRUE == bf__pp_rewrite_top_json(pcJson, (size_t)u32Len, &stSpec, &stOut))
  {
    (void)push_emit_remote(u16TopicID, (BF_TOPIC_TASK == u16TopicID) ? "peer.task" : "peer.todo",
                           stOut.pcBuf, (uint32)stOut.uLen);
    bf__jbuf_fini(&stOut);
  }
}

static void bf__pp_rx_acct(dm_in const char *pcSrcPeerID, dm_in const dm_json_val_t *pstR,
                           dm_in const char *pcJson, dm_in uint32 u32Len)
{
  const char *pcEv = dm_json_str(pstR, "/event", "");
  const char *pcVendor = dm_json_str(pstR, "/vendor", "");
  const char *pcDev = dm_json_str(pstR, "/device_id", "");
  uint64 u64Cnt = dm_json_u64(pstR, "/model_count", 0u);
  bf_jbuf_st stOut;

  if ('\0' == pcVendor[0])
  {
    return;
  }
  if ('\0' == pcDev[0])
  {
    pcDev = pcSrcPeerID;
  }
  if (0 == strcmp(pcEv, "catalog_models_updated"))
  {
    bf__jbuf_init(&stOut, 256u);
    bf__jbuf_append(&stOut, "{");
    bf__jbuf_kv_str(&stOut, DM_FALSE, "event", "catalog_models_updated");
    bf__jbuf_kv_str(&stOut, DM_TRUE, "vendor", pcVendor);
    bf__jbuf_kv_str(&stOut, DM_TRUE, "device_id", pcDev);
    bf__jbuf_kv_u64(&stOut, DM_TRUE, "model_count", u64Cnt);
    bf__jbuf_append(&stOut, "}");
    if ((DM_FALSE == stOut.bOom) && (NULL != stOut.pcBuf) && (stOut.uLen > 0u))
    {
      (void)push_emit_remote(BF_TOPIC_ACCT, "peer.catalog.models_updated", stOut.pcBuf,
                             (uint32)stOut.uLen);
    }
    bf__jbuf_fini(&stOut);
    return;
  }
  if (0 == strcmp(pcEv, "acct.quota.updated"))
  {
    bf__pp_rewrite_spec_st stSpec;
    memset(&stSpec, 0, sizeof(stSpec));
    if (0 == strcmp(dm_json_str(pstR, "/device_id", ""), ""))
    {
      stSpec.bSetDeviceID = DM_TRUE;
      bf_str_copy(stSpec.acDeviceID, sizeof(stSpec.acDeviceID), pcDev);
    }
    if (DM_TRUE == bf__pp_rewrite_top_json(pcJson, (size_t)u32Len, &stSpec, &stOut))
    {
      if ((DM_FALSE == stOut.bOom) && (NULL != stOut.pcBuf) && (stOut.uLen > 0u))
      {
        (void)push_emit_remote(BF_TOPIC_ACCT, "peer.acct.quota.updated", stOut.pcBuf,
                               (uint32)stOut.uLen);
      }
      bf__jbuf_fini(&stOut);
    }
  }
}

void bf__rpc_peer_push_on_remote_rx(dm_in const char *pcSrcPeerID, dm_in uint16 u16TopicID,
                                    dm_in const char *pcJson, dm_in uint32 u32Len)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  int iErr = DM_OK;

  if ((NULL == pcSrcPeerID) || ('\0' == pcSrcPeerID[0]) || (NULL == pcJson) || (0u == u32Len))
  {
    return;
  }
  pstDoc = dm_json_read(pcJson, (size_t)u32Len, 524288u, &iErr);
  if (NULL == pstDoc)
  {
    return;
  }
  pstR = dm_json_doc_root(pstDoc);

  if (BF_TOPIC_BOT == u16TopicID)
  {
    bf__pp_rx_presence(pcSrcPeerID, pstR);
  }
  else if ((BF_TOPIC_TURN_STREAM == u16TopicID) || (BF_TOPIC_TURN_METRIC == u16TopicID))
  {
    bf__pp_rx_turn_stream(pcSrcPeerID, u16TopicID, pstR, pcJson, u32Len);
  }
  else if ((BF_TOPIC_TASK == u16TopicID) || (BF_TOPIC_TODO == u16TopicID))
  {
    bf__pp_rx_task_or_todo(u16TopicID, pstR, pcJson, u32Len);
  }
  else if (BF_TOPIC_ACCT == u16TopicID)
  {
    bf__pp_rx_acct(pcSrcPeerID, pstR, pcJson, u32Len);
  }
  dm_json_doc_free(pstDoc);
}

/* ======================== 上线补发活跃在席与断线清零 ======================== */

void bf__rpc_peer_push_on_peer_authed(dm_in const char *pcPeerID, dm_io void *pvUser)
{
  bf_push_presence_st astActive[64];
  char acLocalDev[64];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  (void)pvUser;
  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return;
  }
  /* Wave-3B P2-1: 对端认证上线立即失效本机语音代理缓存，确保就近选主及时感知新上线节点 */
  bf__rpc_proxy_voice_invalidate_cache();
  bf__rpc_local_dev_copy(acLocalDev, sizeof(acLocalDev));
  u32Cnt = push_presence_list_local_active(astActive, (uint32)ARRAY_SIZE(astActive));
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    const bf_push_presence_st *pstP = &astActive[u32I];
    char acBotUid[BF_PP_UID_CAP] = "";
    char acConvUid[BF_PP_UID_CAP] = "";
    dm_json_mut_doc_t *pstDoc = NULL;
    dm_json_mut_val_t *pstRoot = NULL;
    char *pcRaw = NULL;
    size_t uRawLen = 0u;

    if (DM_TRUE == bf__pp_is_remote_dev(pstP->acExecDeviceID, acLocalDev))
    {
      continue;
    }
    if (DM_OK != bf_chat_bot_get_uid_cached(pstP->i64BotID, acBotUid, sizeof(acBotUid)))
    {
      continue;
    }
    if (pstP->i64ActiveConvID > 0)
    {
      (void)bf_chat_conv_get_uid_cached(pstP->i64ActiveConvID, acConvUid, sizeof(acConvUid));
    }
    pstDoc = dm_json_mut_new(DM_FALSE);
    if (NULL == pstDoc)
    {
      continue;
    }
    pstRoot = dm_json_mut_obj(pstDoc);
    if (NULL != pstRoot)
    {
      dm_json_mut_set_root(pstDoc, pstRoot);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "bot_id", pstP->i64BotID);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "bot_uid", acBotUid);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "state", (int64)pstP->eState);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "state_name",
                                    push_presence_state_name(pstP->eState));
      (void)dm_json_mut_obj_add_u64(pstDoc, pstRoot, "boot_epoch",
                                    (0u != pstP->u64BootEpoch) ? pstP->u64BootEpoch
                                                               : push_get_boot_epoch());
      (void)dm_json_mut_obj_add_u64(pstDoc, pstRoot, "presence_seq", pstP->u64PresenceSeq);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "turn_id", pstP->i64ActiveTurnID);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "turn_uid", pstP->acActiveTurnUID);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "conv_id",
                                    ('\0' != acConvUid[0]) ? pstP->i64ActiveConvID : 0);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "conv_uid", acConvUid);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "exec_device_id", acLocalDev);
      (void)dm_json_mut_obj_add_bool(pstDoc, pstRoot, "can_stop", pstP->bCanStop);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "wait_kind", pstP->acWaitKind);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "wait_ref_id", pstP->acWaitRefID);
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "error_summary", pstP->acErrorSummary);
      (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "server_now_ms", bf_now_utc_ms());
      if (pstP->i64TurnStartedMs > 0)
      {
        (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "turn_started_ms", pstP->i64TurnStartedMs);
      }
      if (pstP->i64LastCompletedAtMs > 0)
      {
        (void)dm_json_mut_obj_add_int(pstDoc, pstRoot, "last_completed_at_ms",
                                      pstP->i64LastCompletedAtMs);
      }
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "_bf_bot_uid", acBotUid);
      if ('\0' != acConvUid[0])
      {
        (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "_bf_conv_uid", acConvUid);
      }
      (void)dm_json_mut_obj_add_str(pstDoc, pstRoot, "_bf_exec_dev", acLocalDev);
      pcRaw = dm_json_write(pstDoc, &uRawLen);
      if ((NULL != pcRaw) && (uRawLen > 0u) && (uRawLen <= BF_PP_MAX_WIRE_BYTES))
      {
        (void)bf_svc_sync_stream_push_pty(pcPeerID, BF_TOPIC_BOT, pcRaw, (uint32)uRawLen);
      }
      if (NULL != pcRaw)
      {
        dm_json_free(pcRaw);
      }
    }
    dm_json_mut_free(pstDoc);
  }
}

void bf__rpc_peer_push_on_peer_lost(dm_in const char *pcPeerID)
{
  uint32 u32Cleared = 0u;

  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
  {
    return;
  }
  u32Cleared = push_presence_clear_peer(pcPeerID);
  if (u32Cleared > 0u)
  {
    BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "PEER_LOST_CLEAR_PRES"}), "peer=%s cleared=%u", pcPeerID,
                (unsigned)u32Cleared);
  }
}

void bf__rpc_peer_push_init(void)
{
  if (DM_OK == bf_svc_push_sub_add_local_only(BF_RPC_PEER_PUSH_SUB_CONN_ID, BF_PP_TOPIC_MASK))
  {
    g_bPeerPushSubActive = DM_TRUE;
  }
}

void bf__rpc_peer_push_fini(void)
{
  if (DM_TRUE == g_bPeerPushSubActive)
  {
    bf_svc_push_sub_remove(BF_RPC_PEER_PUSH_SUB_CONN_ID);
    g_bPeerPushSubActive = DM_FALSE;
  }
}
