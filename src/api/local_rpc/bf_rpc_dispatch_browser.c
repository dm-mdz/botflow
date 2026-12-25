/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_browser.c
 * @brief   内置浏览器 CDP / Autofill 双向桥接实现：
 *          - tool.browser.cdp / tool.browser.autofill 经 BF_TOPIC_TOOL_STATE
 *            广播桥接请求、挂起 5000ms 超时并支持 bridge_reply 双向完成；
 *          - autofill 密文发出后立即 dm_crypto_zero 擦零。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.browser"

#include "bf_rpc_priv.h"
#include "biz/tool/bf_biz_tool.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm/crypto.h>
#include <dm/log.h>

#include <stdio.h>
#include <string.h>

#define BF_BR_PENDING_MAX 64u
#define BF_BR_DEFAULT_TIMEOUT_MS 5000u

static bf_dfx_rl_bucket_st g_stCdpTmoRlBkt;
static bf_dfx_rl_bucket_st g_stCdpDenyRlBkt;
static bf_dfx_rl_bucket_st g_stCdpBusyRlBkt;
static bf_dfx_rl_bucket_st g_stCdpOfflineRlBkt;

/* ========================================================================== */
/* 2. 内置浏览器 CDP / Autofill 双向桥接（BF_TOPIC_TOOL_STATE + bridge_reply） */
/* ========================================================================== */

typedef struct bf__browser_pending
{
  bool_t bUsed;
  bool_t bIsAutofill;
  char acReqID[48];
  int64 i64ProjID;
  char acOrigin[256];
  uint64 u64DeadlineMonoMs;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__browser_pending_st;

static bf__browser_pending_st g_astBrPending[BF_BR_PENDING_MAX];
static bf_sched_deadline_st g_stBrDl;

static void bf__br_dl_rearm(void)
{
  uint32 u32I = 0u;
  bool_t bHasWork = DM_FALSE;
  uint64 u64MinDl = 0u;

  for (u32I = 0u; u32I < BF_BR_PENDING_MAX; u32I++)
  {
    const bf__browser_pending_st *pstS = &g_astBrPending[u32I];
    if ((DM_FALSE == pstS->bUsed) || (0u == pstS->u64DeadlineMonoMs))
    {
      continue;
    }
    if ((DM_FALSE == bHasWork) || ((int64)(pstS->u64DeadlineMonoMs - u64MinDl) < 0))
    {
      u64MinDl = pstS->u64DeadlineMonoMs;
      bHasWork = DM_TRUE;
    }
  }
  bf_sched_deadline_rearm(&g_stBrDl, bHasWork, u64MinDl);
}

static void bf__br_slot_clear(dm_io bf__browser_pending_st *pstS)
{
  if (NULL == pstS)
    return;
  memset(pstS, 0, sizeof(*pstS));
  bf__br_dl_rearm();
}

static void bf__br_on_dl_due(dm_io void *pvUser)
{
  bf__browser_pending_st astDue[BF_BR_PENDING_MAX];
  uint32 u32Due = 0u;
  uint32 u32I = 0u;
  uint64 u64Now = (uint64)bf_now_mono_ms();

  (void)pvUser;
  for (u32I = 0u; u32I < BF_BR_PENDING_MAX; u32I++)
  {
    bf__browser_pending_st *pstS = &g_astBrPending[u32I];
    if ((DM_FALSE == pstS->bUsed) || (0u == pstS->u64DeadlineMonoMs))
    {
      continue;
    }
    if ((int64)(u64Now - pstS->u64DeadlineMonoMs) < 0)
    {
      continue;
    }
    astDue[u32Due++] = *pstS;
    memset(pstS, 0, sizeof(*pstS));
  }
  for (u32I = 0u; u32I < u32Due; u32I++)
  {
    bf__browser_pending_st *pstD = &astDue[u32I];
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp =
        (DM_TRUE == pstD->bIsAutofill) ? "RPC_BROWSER_AUTOFILL_TMO" : "RPC_BROWSER_CDP_TMO";
    stDfx.i32Rc = DM_TIMEOUT;
    BF_DFX_WARN_RL(&g_stCdpTmoRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx, "proj=%lld req_id=%s",
                   (long long)pstD->i64ProjID, pstD->acReqID);
    if (DM_TRUE == pstD->bIsAutofill)
    {
      bf_browser_lock_state_st stLock;
      memset(&stLock, 0, sizeof(stLock));
      (void)bf_biz_tool_browser_lock(pstD->i64ProjID, BF_TOOL_LOCK_AUTOFILL, DM_FALSE,
                                     pstD->acOrigin, &stLock);
    }
    bf__rpc_emit_err(pstD->pfDone, pstD->pvUser, DM_TIMEOUT,
                     (DM_TRUE == pstD->bIsAutofill) ? "desktop browser autofill timeout"
                                                    : "desktop browser CDP timeout");
  }
  bf__br_dl_rearm();
}

static void bf__br_gen_req_id(dm_in const char *pcPrefix, dm_out char *pcOut, dm_in size_t uCap)
{
  static const char s_acHex[17] = "0123456789abcdef";
  uint8 au8Rand[16];
  char acHex[33];
  uint32 u32I = 0u;

  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  for (u32I = 0u; u32I < sizeof(au8Rand); u32I++)
  {
    acHex[u32I * 2u] = s_acHex[(au8Rand[u32I] >> 4u) & 0x0Fu];
    acHex[u32I * 2u + 1u] = s_acHex[au8Rand[u32I] & 0x0Fu];
  }
  acHex[32] = '\0';
  dm_crypto_zero(au8Rand, sizeof(au8Rand));
  (void)snprintf(pcOut, uCap, "%s_%s", (NULL != pcPrefix) ? pcPrefix : "br", acHex);
}

static bf__browser_pending_st *
bf__br_alloc_slot(dm_in bool_t bIsAutofill, dm_in int64 i64ProjID, dm_in const char *pcOriginOpt,
                  dm_in uint32 u32TimeoutMs, dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  uint32 u32I = 0u;
  bf__browser_pending_st *pstS = NULL;
  uint32 u32Tmo = (0u != u32TimeoutMs) ? u32TimeoutMs : BF_BR_DEFAULT_TIMEOUT_MS;

  if (u32Tmo < 20u)
    u32Tmo = 20u;
  if (u32Tmo > 30000u)
    u32Tmo = 30000u;

  for (u32I = 0u; u32I < BF_BR_PENDING_MAX; u32I++)
  {
    if (DM_FALSE == g_astBrPending[u32I].bUsed)
    {
      pstS = &g_astBrPending[u32I];
      break;
    }
  }
  if (NULL == pstS)
    return NULL;

  pstS->bUsed = DM_TRUE;
  pstS->bIsAutofill = bIsAutofill;
  pstS->i64ProjID = i64ProjID;
  bf_str_copy(pstS->acOrigin, sizeof(pstS->acOrigin), (NULL != pcOriginOpt) ? pcOriginOpt : "");
  bf__br_gen_req_id((DM_TRUE == bIsAutofill) ? "af" : "cdp", pstS->acReqID, sizeof(pstS->acReqID));
  pstS->pfDone = pfDone;
  pstS->pvUser = pvUser;
  if ((NULL == g_stBrDl.pfOnDue) || (DM_TRUE == g_stBrDl.bStopping))
  {
    bf_sched_deadline_init(&g_stBrDl, bf__br_on_dl_due, NULL);
  }
  pstS->u64DeadlineMonoMs = (uint64)bf_now_mono_ms() + (uint64)u32Tmo;
  bf__br_dl_rearm();
  return pstS;
}

bool_t bf__rpc_has_ws_bridge(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_RPC_WS_CONN_CAP; u32I++)
  {
    if ((DM_TRUE == g_stLocalRpc.astWsConns[u32I].bUsed) &&
        (DM_TRUE == g_stLocalRpc.astWsConns[u32I].bAuthed) &&
        (DM_ROLE_SHELL == g_stLocalRpc.astWsConns[u32I].u32Role))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int bf__rpc_handle_browser_bridge_reply(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                               dm_in size_t uReqLen,
                                               dm_in const dm_json_val_t *pstRoot,
                                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcReqID = dm_json_str(pstRoot, "/req_id", "");
  bool_t bOk = dm_json_bool(pstRoot, "/ok", DM_TRUE);
  const char *pcErr = dm_json_str(pstRoot, "/error", "browser bridge error");
  const char *pcResRaw = "{}";
  size_t uResLen = 2u;
  bool_t bFoundRes = DM_FALSE;
  uint32 u32I = 0u;

  if (DM_ROLE_SHELL != u32Role)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "bridge_reply requires DM_ROLE_SHELL");
    return DM_PERM;
  }

  (void)bf__json_extract_top_obj_key(pcReqJson, uReqLen, "result", &pcResRaw, &uResLen, &bFoundRes);
  if (DM_FALSE == bFoundRes)
  {
    pcResRaw = "{}";
    uResLen = 2u;
  }

  for (u32I = 0u; u32I < BF_BR_PENDING_MAX; u32I++)
  {
    bf__browser_pending_st *pstS = &g_astBrPending[u32I];
    bf_api_rpc_done_cb pfWaitDone = NULL;
    void *pvWaitUser = NULL;
    bool_t bIsAf = DM_FALSE;
    int64 i64Pid = 0;
    char acOrig[256];

    if ((DM_TRUE != pstS->bUsed) || ('\0' == pcReqID[0]) || (0 != strcmp(pstS->acReqID, pcReqID)))
    {
      continue;
    }
    pfWaitDone = pstS->pfDone;
    pvWaitUser = pstS->pvUser;
    bIsAf = pstS->bIsAutofill;
    i64Pid = pstS->i64ProjID;
    bf_str_copy(acOrig, sizeof(acOrig), pstS->acOrigin);
    bf__br_slot_clear(pstS);

    if (DM_TRUE == bIsAf)
    {
      bf_browser_lock_state_st stLock;
      memset(&stLock, 0, sizeof(stLock));
      (void)bf_biz_tool_browser_lock(i64Pid, BF_TOOL_LOCK_AUTOFILL, DM_FALSE, acOrig, &stLock);
    }
    if (DM_TRUE == bOk)
    {
      bf_jbuf_st stOut;
      bf__jbuf_init(&stOut, uResLen + 96u);
      if (DM_TRUE == bIsAf)
      {
        int64 i64Filled =
            dm_json_int(pstRoot, "/result/filled", dm_json_int(pstRoot, "/filled", 1));
        bf__jbuf_append(&stOut, "{");
        bf__jbuf_kv_bool(&stOut, DM_FALSE, "ok", DM_TRUE);
        bf__jbuf_kv_i64(&stOut, DM_TRUE, "filled", i64Filled);
        bf__jbuf_append(&stOut, "}");
      }
      else
      {
        bf__jbuf_append(&stOut, "{\"ok\":true,\"result\":");
        bf__jbuf_append_n(&stOut, pcResRaw, uResLen);
        bf__jbuf_append(&stOut, "}");
      }
      bf__rpc_emit_jbuf(pfWaitDone, pvWaitUser, DM_OK, &stOut);
    }
    else
    {
      bf__rpc_emit_err(pfWaitDone, pvWaitUser, DM_FAILD, pcErr);
    }
    break;
  }
  bf__rpc_emit_ok(pfDone, pvUser);
  return DM_OK;
}

int bf__rpc_handle_tool_browser_cdp(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                    dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int64 i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  const char *pcMethod = dm_json_str(pstRoot, "/method", "");
  const char *pcUrl = dm_json_str(pstRoot, "/url", NULL);
  uint32 u32TimeoutMs = (uint32)dm_json_u64(pstRoot, "/timeout_ms", BF_BR_DEFAULT_TIMEOUT_MS);
  int iRc = DM_OK;

  /* 1. Shell 侧回传 bridge_reply：强制校验调用方必须为 DM_ROLE_SHELL（P2-2） */
  if (DM_TRUE == dm_json_bool(pstRoot, "/bridge_reply", DM_FALSE))
  {
    return bf__rpc_handle_browser_bridge_reply(u32Role, pcReqJson, uReqLen, pstRoot, pfDone,
                                               pvUser);
  }

  /* 2. 普通 CDP 请求：先执行安全 ACL/双锁/白名单核验（Page.navigate 自动提取 params.url 防绕过） */
  if (((NULL == pcUrl) || ('\0' == pcUrl[0])) && (0 == strcmp(pcMethod, "Page.navigate")))
  {
    pcUrl = dm_json_str(pstRoot, "/params/url", NULL);
  }
  iRc = bf_biz_tool_browser_cdp_check(i64ProjID, pcMethod, pcUrl, 0u, 15000u);
  if (DM_OK != iRc)
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "RPC_BROWSER_CDP_DENY", .i32Rc = iRc};
    BF_DFX_WARN_RL(&g_stCdpDenyRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "proj=%lld method=%s",
                   (long long)i64ProjID, pcMethod);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }

  /* 3. 分配 req_id、广播 browser_cdp_req 并挂起等待 Shell 回传 bridge_reply */
  {
    bf__browser_pending_st *pstS =
        bf__br_alloc_slot(DM_FALSE, i64ProjID, NULL, u32TimeoutMs, pfDone, pvUser);
    const char *pcParamsRaw = "{}";
    size_t uParamsLen = 2u;
    bool_t bHasParams = DM_FALSE;
    bf_jbuf_st stPush;

    if (NULL == pstS)
    {
      bf_dfx_ctx_st stDfx = {.pcOp = "RPC_BROWSER_CDP_BUSY", .i32Rc = DM_BUSY};
      BF_DFX_WARN_RL(&g_stCdpBusyRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx, "proj=%lld method=%s",
                     (long long)i64ProjID, pcMethod);
      bf__rpc_emit_err(pfDone, pvUser, DM_BUSY, "too many pending browser CDP requests");
      return DM_BUSY;
    }
    (void)bf__json_extract_top_obj_key(pcReqJson, uReqLen, "params", &pcParamsRaw, &uParamsLen,
                                       &bHasParams);
    if (DM_FALSE == bHasParams)
    {
      pcParamsRaw = "{}";
      uParamsLen = 2u;
    }
    bf__jbuf_init(&stPush, uParamsLen + 256u);
    bf__jbuf_append(&stPush, "{\"kind\":\"browser_cdp_req\"");
    bf__jbuf_kv_str(&stPush, DM_TRUE, "req_id", pstS->acReqID);
    bf__jbuf_kv_i64(&stPush, DM_TRUE, "proj_id", i64ProjID);
    bf__jbuf_kv_str(&stPush, DM_TRUE, "method", pcMethod);
    bf__jbuf_append(&stPush, ",\"params\":");
    bf__jbuf_append_n(&stPush, pcParamsRaw, uParamsLen);
    bf__jbuf_append(&stPush, "}");
    {
      int iSent = 0;
      if (NULL != stPush.pcBuf)
      {
        iSent = bf__rpc_ws_send_to_role(DM_ROLE_SHELL, BF_TOPIC_TOOL_STATE, stPush.pcBuf,
                                        (uint32)stPush.uLen, DM_FALSE);
        if ((iSent > 0) && (0 == strcmp(pcMethod, "Page.navigate")))
        {
          (void)bf__rpc_ws_send_to_role(DM_ROLE_UI, BF_TOPIC_TOOL_STATE, stPush.pcBuf,
                                        (uint32)stPush.uLen, DM_FALSE);
        }
      }
      bf__jbuf_fini(&stPush);
      if (iSent <= 0)
      {
        bf_dfx_ctx_st stDfx = {.pcOp = "RPC_BROWSER_CDP_OFFLINE", .i32Rc = DM_LINK_ERR_STATE};
        BF_DFX_WARN_RL(&g_stCdpOfflineRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                       "proj=%lld method=%s", (long long)i64ProjID, pcMethod);
        bf__br_slot_clear(pstS);
        bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_STATE,
                         "desktop browser host not connected (shell offline)");
        return DM_LINK_ERR_STATE;
      }
    }
    return DM_OK;
  }
}

int bf_api_local_rpc_browser_cdp(dm_in int64 i64ProjID, dm_in const char *pcMethod,
                                 dm_in const char *pcUrlOpt, dm_in const char *pcParamsJsonOpt,
                                 dm_in uint32 u32TimeoutMs, dm_in bf_api_rpc_done_cb pfDone,
                                 dm_io void *pvDoneUser, dm_io void *pvUser)
{
  bf_jbuf_st stReq;
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;
  int iRc = DM_OK;
  const char *pcParams =
      ((NULL != pcParamsJsonOpt) && ('\0' != pcParamsJsonOpt[0])) ? pcParamsJsonOpt : "{}";

  (void)pvUser;
  if ((i64ProjID <= 0) || (NULL == pcMethod) || ('\0' == pcMethod[0]))
  {
    bf__rpc_emit_err(pfDone, pvDoneUser, DM_INVALID, "missing proj_id or method");
    return DM_INVALID;
  }
  bf__jbuf_init(&stReq, strlen(pcParams) + 256u);
  bf__jbuf_append(&stReq, "{");
  bf__jbuf_kv_i64(&stReq, DM_FALSE, "proj_id", i64ProjID);
  bf__jbuf_kv_str(&stReq, DM_TRUE, "method", (NULL != pcMethod) ? pcMethod : "");
  if ((NULL != pcUrlOpt) && ('\0' != pcUrlOpt[0]))
  {
    bf__jbuf_kv_str(&stReq, DM_TRUE, "url", pcUrlOpt);
  }
  bf__jbuf_kv_raw(&stReq, DM_TRUE, "params", pcParams);
  bf__jbuf_kv_u64(&stReq, DM_TRUE, "timeout_ms",
                  (u32TimeoutMs > 0u) ? (uint64)u32TimeoutMs : (uint64)BF_BR_DEFAULT_TIMEOUT_MS);
  bf__jbuf_append(&stReq, "}");
  if ((DM_TRUE == stReq.bOom) || (NULL == stReq.pcBuf))
  {
    bf__jbuf_fini(&stReq);
    bf__rpc_emit_err(pfDone, pvDoneUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstDoc = bf__rpc_parse_json(stReq.pcBuf, stReq.uLen, &iErr);
  if (NULL == pstDoc)
  {
    bf__jbuf_fini(&stReq);
    bf__rpc_emit_err(pfDone, pvDoneUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid params");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  iRc = bf__rpc_handle_tool_browser_cdp(DM_ROLE_UI, stReq.pcBuf, stReq.uLen,
                                        dm_json_doc_root(pstDoc), pfDone, pvDoneUser);
  dm_json_doc_free(pstDoc);
  bf__jbuf_fini(&stReq);
  return iRc;
}

int bf__rpc_browser_autofill_bridge_emit(dm_in int64 i64ProjID, dm_in const char *pcExpOrigin,
                                         dm_in const char *pcSelectorOpt,
                                         dm_in const char *pcSecret, dm_in bool_t bAwaitBridge,
                                         dm_in uint32 u32TimeoutMs, dm_in bf_api_rpc_done_cb pfDone,
                                         dm_io void *pvUser)
{
  const char *pcSel = ((NULL != pcSelectorOpt) && ('\0' != pcSelectorOpt[0]))
                          ? pcSelectorOpt
                          : "input[type=\"password\"]";
  bf__browser_pending_st *pstS = NULL;
  bf_jbuf_st stPush;
  int iSent = 0;

  (void)bAwaitBridge;
  pstS = bf__br_alloc_slot(DM_TRUE, i64ProjID, pcExpOrigin, u32TimeoutMs, pfDone, pvUser);
  if (NULL == pstS)
  {
    bf_browser_lock_state_st stLock;
    memset(&stLock, 0, sizeof(stLock));
    (void)bf_biz_tool_browser_lock(i64ProjID, BF_TOOL_LOCK_AUTOFILL, DM_FALSE, pcExpOrigin,
                                   &stLock);
    bf__rpc_emit_err(pfDone, pvUser, DM_BUSY, "too many pending browser bridge requests");
    return DM_BUSY;
  }

  bf__jbuf_init(&stPush, 512u);
  bf__jbuf_append(&stPush, "{\"kind\":\"browser_autofill_req\"");
  bf__jbuf_kv_str(&stPush, DM_TRUE, "req_id", pstS->acReqID);
  bf__jbuf_kv_i64(&stPush, DM_TRUE, "proj_id", i64ProjID);
  bf__jbuf_kv_str(&stPush, DM_TRUE, "expected_origin", pcExpOrigin);
  bf__jbuf_append(&stPush, ",\"fields\":[{");
  bf__jbuf_kv_str(&stPush, DM_FALSE, "selector", pcSel);
  bf__jbuf_kv_str(&stPush, DM_TRUE, "value", (NULL != pcSecret) ? pcSecret : "");
  bf__jbuf_append(&stPush, "}]}");

  if (NULL != stPush.pcBuf)
  {
    /* P0-1：仅定向发给已认证本机 DM_ROLE_SHELL WS 连接，完全绕过 push_emit 重放环，发完立刻擦零 */
    iSent = bf__rpc_ws_send_to_role(DM_ROLE_SHELL, BF_TOPIC_TOOL_STATE, stPush.pcBuf,
                                    (uint32)stPush.uLen, DM_TRUE);
    dm_crypto_zero(stPush.pcBuf, stPush.uCap);
  }
  bf__jbuf_fini(&stPush);

  if (iSent <= 0)
  {
    bf_browser_lock_state_st stLock;
    bf__br_slot_clear(pstS);
    memset(&stLock, 0, sizeof(stLock));
    (void)bf_biz_tool_browser_lock(i64ProjID, BF_TOOL_LOCK_AUTOFILL, DM_FALSE, pcExpOrigin,
                                   &stLock);
    bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_STATE, "shell browser bridge not connected");
    return DM_LINK_ERR_STATE;
  }
  return DM_OK;
}

void bf__rpc_browser_append_acl_rules(dm_io bf_jbuf_st *pstB, dm_in const void *pvRules,
                                      dm_in uint32 u32Count)
{
  const bf_tool_acl_rule_st *pastRules = (const bf_tool_acl_rule_st *)pvRules;
  uint32 u32I = 0u;

  bf__jbuf_append(pstB, "[");
  for (u32I = 0u; (u32I < u32Count) && (NULL != pastRules); u32I++)
  {
    if (u32I > 0u)
    {
      bf__jbuf_append_n(pstB, ",", 1u);
    }
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_i64(pstB, DM_FALSE, "id", pastRules[u32I].i64ID);
    bf__jbuf_kv_str(pstB, DM_TRUE, "mode", pastRules[u32I].acMode);
    bf__jbuf_kv_str(pstB, DM_TRUE, "pattern", pastRules[u32I].acPattern);
    bf__jbuf_kv_bool(pstB, DM_TRUE, "enabled", pastRules[u32I].bEnabled);
    bf__jbuf_append(pstB, "}");
  }
  bf__jbuf_append(pstB, "]");
}

void bf__rpc_browser_acl_sync_push(dm_in int64 i64ProjID, dm_in const void *pvRules,
                                   dm_in uint32 u32Count)
{
  bf_jbuf_st stPush;

  if (i64ProjID <= 0)
  {
    return;
  }
  bf__jbuf_init(&stPush, 256u);
  bf__jbuf_append(&stPush, "{\"kind\":\"browser_acl_sync\"");
  bf__jbuf_kv_i64(&stPush, DM_TRUE, "proj_id", i64ProjID);
  bf__jbuf_append(&stPush, ",\"rules\":");
  bf__rpc_browser_append_acl_rules(&stPush, pvRules, u32Count);
  bf__jbuf_append(&stPush, "}");
  if ((DM_FALSE == stPush.bOom) && (NULL != stPush.pcBuf))
  {
    (void)bf__rpc_ws_send_to_role(DM_ROLE_SHELL, BF_TOPIC_TOOL_STATE, stPush.pcBuf,
                                  (uint32)stPush.uLen, DM_FALSE);
  }
  bf__jbuf_fini(&stPush);
}

void bf__rpc_cua_browser_fini(void)
{
  uint32 u32I = 0u;
  bf_sched_deadline_fini(&g_stBrDl);
  bf__rpc_cua_stream_stop_internal(DM_FALSE);
  for (u32I = 0u; u32I < BF_BR_PENDING_MAX; u32I++)
  {
    if (DM_TRUE == g_astBrPending[u32I].bUsed)
    {
      bf__br_slot_clear(&g_astBrPending[u32I]);
    }
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}
