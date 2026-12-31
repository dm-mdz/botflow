/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_cua_action.c
 * @brief   BF-523 L4 桌面远控 tool.cu.action 分发器：
 *          - 迁出自 bf_rpc_dispatch_tool_cluster.c，净减原文件行数至 <= 1435L；
 *          - 支持 norm01 浮点坐标、drag/scroll/rclick/dblclick/key/type/hotkey、
 *            mouse_wheel -> scroll 别名归一与 human_takeover L4 策略硬门控。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.cuaact"

#include "bf_rpc_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/tool/bf_biz_tool.h"

#include <string.h>

typedef struct bf__cua_exec_rpc_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__cua_exec_rpc_ctx_st;

static void bf__rpc_on_cua_exec_done(dm_in int iRc, dm_in int64 i64AuditID, dm_io void *pvUser)
{
  bf__cua_exec_rpc_ctx_st *pstC = (bf__cua_exec_rpc_ctx_st *)pvUser;
  bf_jbuf_st stB;

  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    const char *pcMsg = (BF_TOOL_E_HUMAN_PREEMPTED_EXIT == iRc) ? "HUMAN_PREEMPTED_EXIT" : NULL;
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, pcMsg);
    dm_free_tag(pstC);
    return;
  }
  bf__jbuf_init(&stB, 128u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "audit_id", i64AuditID);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  dm_free_tag(pstC);
}

static bool_t bf__cua_json_has_num(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcPtr)
{
  return (dm_json_double(pstRoot, pcPtr, -1e300) == dm_json_double(pstRoot, pcPtr, 1e300))
             ? DM_TRUE
             : DM_FALSE;
}

static double bf__cua_json_num_any(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcP1,
                                   dm_in const char *pcP2, dm_in const char *pcP3,
                                   dm_in const char *pcP4, dm_in double dDef)
{
  if ((NULL != pcP1) && (DM_TRUE == bf__cua_json_has_num(pstRoot, pcP1)))
  {
    return dm_json_double(pstRoot, pcP1, dDef);
  }
  if ((NULL != pcP2) && (DM_TRUE == bf__cua_json_has_num(pstRoot, pcP2)))
  {
    return dm_json_double(pstRoot, pcP2, dDef);
  }
  if ((NULL != pcP3) && (DM_TRUE == bf__cua_json_has_num(pstRoot, pcP3)))
  {
    return dm_json_double(pstRoot, pcP3, dDef);
  }
  if ((NULL != pcP4) && (DM_TRUE == bf__cua_json_has_num(pstRoot, pcP4)))
  {
    return dm_json_double(pstRoot, pcP4, dDef);
  }
  return dDef;
}

static const char *bf__cua_normalize_action(dm_in const dm_json_val_t *pstRoot,
                                            dm_in const char *pcRaw)
{
  const char *pcBtn = NULL;
  int64 i64Clicks = 0;

  if ((NULL == pcRaw) || ('\0' == pcRaw[0]))
  {
    return "";
  }
  if (0 == strcmp(pcRaw, "mouse_wheel"))
  {
    return "scroll";
  }
  if (0 == strcmp(pcRaw, "click"))
  {
    pcBtn = dm_json_str(pstRoot, "/button", dm_json_str(pstRoot, "/params/button", ""));
    if (0 == strcmp(pcBtn, "right"))
    {
      return "rclick";
    }
    i64Clicks = dm_json_int(pstRoot, "/clicks", dm_json_int(pstRoot, "/params/clicks", 1));
    if (2 == i64Clicks)
    {
      return "dblclick";
    }
  }
  return pcRaw;
}

static uint32 bf__cua_parse_retry_base_sec(dm_in const dm_json_val_t *pstRoot,
                                           dm_out bool_t *pbInvalidOut)
{
  *pbInvalidOut = DM_FALSE;
  if (DM_TRUE == bf__cua_json_has_num(pstRoot, "/retry_base_sec"))
  {
    int64 i64Sec = dm_json_int(pstRoot, "/retry_base_sec", 0);
    if (i64Sec <= 0)
    {
      *pbInvalidOut = DM_TRUE;
      return 0u;
    }
    return (i64Sec > 30) ? 30u : (uint32)i64Sec;
  }
  if (DM_TRUE == bf__cua_json_has_num(pstRoot, "/retry_base_ms"))
  {
    int64 i64Ms = dm_json_int(pstRoot, "/retry_base_ms", 0);
    if (i64Ms <= 0)
    {
      *pbInvalidOut = DM_TRUE;
      return 0u;
    }
    if (i64Ms >= 30000)
    {
      return 30u;
    }
    return (uint32)((i64Ms + 999) / 1000);
  }
  return 0u;
}

static void bf__cua_parse_action_req(dm_in const dm_json_val_t *pstRoot,
                                     dm_out bf_tool_cua_action_req_st *pstReq,
                                     dm_out bool_t *pbRetryInvalidOut)
{
  const char *pcSpace = NULL;
  bool_t bHasNormKey = DM_FALSE;

  memset(pstReq, 0, sizeof(*pstReq));
  pstReq->i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  pstReq->i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  pstReq->i64TurnID = dm_json_int(pstRoot, "/turn_id", 0);
  pstReq->pcAction = bf__cua_normalize_action(pstRoot, dm_json_str(pstRoot, "/action", ""));
  pstReq->pcTargetDesc = dm_json_str(pstRoot, "/target_desc", "");
  pstReq->pcScreenshotPath = dm_json_str(pstRoot, "/screenshot_path", "");
  pstReq->pcRemoteDeviceID =
      dm_json_str(pstRoot, "/remote_device_id", dm_json_str(pstRoot, "/target_device_id", ""));
  pstReq->pcChannelKind = dm_json_str(pstRoot, "/channel_kind", "local");
  pstReq->pcControlMode = dm_json_str(pstRoot, "/control_mode", "foreground");
  pstReq->u32RetryBaseSecOpt = bf__cua_parse_retry_base_sec(pstRoot, pbRetryInvalidOut);
  pstReq->i64HumanIdleMs = dm_json_int(pstRoot, "/human_idle_ms", -1);

  pcSpace = dm_json_str(pstRoot, "/coord_space", dm_json_str(pstRoot, "/params/coord_space", ""));
  bHasNormKey = ((DM_TRUE == bf__cua_json_has_num(pstRoot, "/norm_x")) ||
                 (DM_TRUE == bf__cua_json_has_num(pstRoot, "/params/norm_x")) ||
                 (DM_TRUE == bf__cua_json_has_num(pstRoot, "/params/from/x")) ||
                 (DM_TRUE == bf__cua_json_has_num(pstRoot, "/from/x")))
                    ? DM_TRUE
                    : DM_FALSE;
  pstReq->bNormCoord =
      ((0 == strcmp(pcSpace, "norm01")) || (DM_TRUE == bHasNormKey)) ? DM_TRUE : DM_FALSE;

  if (DM_TRUE == pstReq->bNormCoord)
  {
    pstReq->dNormX = bf__cua_json_num_any(pstRoot, "/norm_x", "/params/norm_x", "/params/from/x",
                                          "/from/x", dm_json_double(pstRoot, "/x", 0.0));
    pstReq->dNormY = bf__cua_json_num_any(pstRoot, "/norm_y", "/params/norm_y", "/params/from/y",
                                          "/from/y", dm_json_double(pstRoot, "/y", 0.0));
    pstReq->dNormToX = bf__cua_json_num_any(pstRoot, "/norm_to_x", "/params/norm_to_x",
                                            "/params/to/x", "/to/x", 0.0);
    pstReq->dNormToY = bf__cua_json_num_any(pstRoot, "/norm_to_y", "/params/norm_to_y",
                                            "/params/to/y", "/to/y", 0.0);
  }
  else
  {
    pstReq->i32X = (int32)dm_json_int(pstRoot, "/x", 0);
    pstReq->i32Y = (int32)dm_json_int(pstRoot, "/y", 0);
    pstReq->i32ToX = (int32)dm_json_int(pstRoot, "/to_x", dm_json_int(pstRoot, "/params/to_x", 0));
    pstReq->i32ToY = (int32)dm_json_int(pstRoot, "/to_y", dm_json_int(pstRoot, "/params/to_y", 0));
  }

  pstReq->i32DeltaX =
      (int32)dm_json_int(pstRoot, "/delta_x", dm_json_int(pstRoot, "/params/delta_x", 0));
  pstReq->i32DeltaY =
      (int32)dm_json_int(pstRoot, "/delta_y", dm_json_int(pstRoot, "/params/delta_y", 0));
  pstReq->u32Modifiers =
      (uint32)dm_json_u64(pstRoot, "/modifiers", dm_json_u64(pstRoot, "/params/modifiers", 0u));
  pstReq->pcKey = dm_json_str(pstRoot, "/key", dm_json_str(pstRoot, "/params/key", ""));
  pstReq->pcText = dm_json_str(pstRoot, "/text", dm_json_str(pstRoot, "/params/text", ""));
}

static int bf__rpc_handle_cua_configure_backoff(dm_in uint32 u32RetryBaseSec,
                                                dm_in bool_t bRetryInvalid,
                                                dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_cua_lease_st stLease;
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if ((DM_TRUE == bRetryInvalid) || (0u == u32RetryBaseSec))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "retry_base_sec or retry_base_ms must be >= 1");
    return DM_INVALID;
  }
  bf_biz_tool_cua_set_retry_base_sec(u32RetryBaseSec);
  memset(&stLease, 0, sizeof(stLease));
  iRc = bf_biz_tool_cua_lease_status(bf_now_utc_ms(), &stLease);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, "cua tool not initialized");
    return iRc;
  }
  bf__jbuf_init(&stB, 160u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "action", "configure_backoff");
  bf__jbuf_kv_u64(&stB, DM_TRUE, "retry_base_sec", (uint64)stLease.u32RetryBaseSec);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "retry_base_ms", (uint64)stLease.u32RetryBaseSec * 1000u);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

int bf__rpc_handle_cua_action(dm_in uint32 u32Role, dm_in const dm_json_val_t *pstRoot,
                              dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iStreamRc = DM_OK;
  bf_tool_cua_action_req_st stCuaReq;
  bf__cua_exec_rpc_ctx_st *pstCuaCtx = NULL;
  dm_db_stats_st stBefore;
  dm_db_stats_st stAfter;
  bool_t bRetryInvalid = DM_FALSE;
  int iExecRc = DM_OK;

  if (0u != (u32Role & DM_ROLE_MOBILE))
  {
    const char *pcAct = (NULL != pstRoot) ? dm_json_str(pstRoot, "/action", "") : "";
    if (0 != strcmp(pcAct, "stream_stop"))
    {
      bf_cluster_status_st stCst;
      bf_cua_lease_st stLease;
      int iStRc = DM_OK;

      memset(&stCst, 0, sizeof(stCst));
      memset(&stLease, 0, sizeof(stLease));
      iStRc = bf_cluster_status_get(&stCst);
      if ((DM_OK != iStRc) || (DM_FALSE == stCst.bAllowDesktopTakeover))
      {
        bf__rpc_sec_deny_log("MOBILE_POLICY_DENY", DM_PERM, "rpc", u32Role, BF_RPC_TOOL_CU_ACTION,
                             DM_CONN_ID_INVALID, "cua_takeover_disabled");
        bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "allow_desktop_takeover policy is disabled");
        return DM_PERM;
      }
      (void)bf_biz_tool_cua_lease_status(bf_now_utc_ms(), &stLease);
      if (DM_TRUE == stLease.bTakeoverPaused)
      {
        bf__rpc_sec_deny_log("MOBILE_POLICY_DENY", DM_PERM, "rpc", u32Role, BF_RPC_TOOL_CU_ACTION,
                             DM_CONN_ID_INVALID, "cua_takeover_paused_aud15");
        bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "desktop takeover is paused by local user");
        return DM_PERM;
      }
    }
  }

  if (DM_TRUE == bf__rpc_handle_cua_stream_action(pstRoot, pfDone, pvUser, &iStreamRc))
  {
    return iStreamRc;
  }

  bf__cua_parse_action_req(pstRoot, &stCuaReq, &bRetryInvalid);

  if ((NULL != stCuaReq.pcAction) && (0 == strcmp(stCuaReq.pcAction, "configure_backoff")))
  {
    return bf__rpc_handle_cua_configure_backoff(stCuaReq.u32RetryBaseSecOpt, bRetryInvalid, pfDone,
                                                pvUser);
  }
  if (DM_TRUE == bRetryInvalid)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid retry_base_sec/retry_base_ms");
    return DM_INVALID;
  }

  /* BF-523 L4 策略门控：human_takeover 必须校验 allow_desktop_takeover == true，不反向侵入 L3 */
  if ((NULL != stCuaReq.pcChannelKind) && (0 == strcmp(stCuaReq.pcChannelKind, "human_takeover")))
  {
    bf_cluster_status_st stCst;
    int iStRc = DM_OK;

    memset(&stCst, 0, sizeof(stCst));
    iStRc = bf_cluster_status_get(&stCst);
    if ((DM_OK != iStRc) || (DM_FALSE == stCst.bAllowDesktopTakeover))
    {
      (void)bf_biz_tool_cua_audit_async(&stCuaReq, "policy_denied");
      bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "allow_desktop_takeover policy is disabled");
      return DM_PERM;
    }
    (void)bf_biz_tool_cua_on_human_input(bf_now_utc_ms(), "human_takeover");
  }
  if (stCuaReq.u32RetryBaseSecOpt > 0u)
  {
    bf_biz_tool_cua_set_retry_base_sec(stCuaReq.u32RetryBaseSecOpt);
  }

  pstCuaCtx = (bf__cua_exec_rpc_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCuaCtx), BF_RPC_MEM_TAG);
  if (NULL == pstCuaCtx)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstCuaCtx->pfDone = pfDone;
  pstCuaCtx->pvUser = pvUser;

  memset(&stBefore, 0, sizeof(stBefore));
  memset(&stAfter, 0, sizeof(stAfter));
  dm_db_stats_get(&stBefore);
  iExecRc = bf_biz_tool_cua_execute(&stCuaReq, bf__rpc_on_cua_exec_done, pstCuaCtx);
  dm_db_stats_get(&stAfter);
  if (stAfter.u64JobsSubmitted > stBefore.u64JobsSubmitted)
  {
    return DM_OK;
  }
  dm_free_tag(pstCuaCtx);
  if (DM_OK != iExecRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iExecRc, NULL);
    return iExecRc;
  }
  bf__rpc_emit_ok(pfDone, pvUser);
  return DM_OK;
}
