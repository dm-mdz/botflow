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
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <dm/crypto.h>
#include <dm/log.h>

#include <ctype.h>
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
  bool_t bIsAct;
  bool_t bIsMobile;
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
    bool_t bIsMob = DM_FALSE;
    int64 i64Pid = 0;
    char acOrig[256];

    if ((DM_TRUE != pstS->bUsed) || ('\0' == pcReqID[0]) || (0 != strcmp(pstS->acReqID, pcReqID)))
    {
      continue;
    }
    pfWaitDone = pstS->pfDone;
    pvWaitUser = pstS->pvUser;
    bIsAf = pstS->bIsAutofill;
    bIsMob = pstS->bIsMobile;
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
      if ((DM_FALSE == bIsAf) &&
          (DM_OK != bf__rpc_browser_mobile_reply_guard(bIsMob, pstRoot, pcResRaw, uResLen)))
      {
        bf__rpc_emit_err(pfWaitDone, pvWaitUser, DM_OVERFLOW,
                         "mobile screencast frame exceeds 64KB cap");
        break;
      }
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
  const char *pcTabID = dm_json_str(pstRoot, "/tab_id", NULL);
  uint32 u32TimeoutMs = (uint32)dm_json_u64(pstRoot, "/timeout_ms", BF_BR_DEFAULT_TIMEOUT_MS);
  int iRc = DM_OK;

  /* 1. Shell 侧回传 bridge_reply：强制校验调用方必须为 DM_ROLE_SHELL（P2-2） */
  if (DM_TRUE == dm_json_bool(pstRoot, "/bridge_reply", DM_FALSE))
  {
    return bf__rpc_handle_browser_bridge_reply(u32Role, pcReqJson, uReqLen, pstRoot, pfDone,
                                               pvUser);
  }

  /* 2. BF-756 跨机 peer_id 代理（含代理前 ACL/双锁/反环路/纳管授权核验） */
  if (DM_TRUE == bf__rpc_try_proxy_browser(u32Role, BF_RPC_TOOL_BROWSER_CDP, pcReqJson, uReqLen,
                                           pstRoot, pfDone, pvUser, &iRc))
  {
    return iRc;
  }

  /* 3. 本机 CDP 安全核验：Page.navigate 自动提取 params.url 防绕过；移动端受限接管期直连 */
  if (((NULL == pcUrl) || ('\0' == pcUrl[0])) && (0 == strcmp(pcMethod, "Page.navigate")))
  {
    pcUrl = dm_json_str(pstRoot, "/params/url", NULL);
  }
  if (0u != (u32Role & DM_ROLE_MOBILE))
  {
    if (DM_FALSE == bf__rpc_browser_cdp_method_allowed(pcMethod))
    {
      iRc = DM_PERM;
    }
    else
    {
      iRc = bf__rpc_browser_mobile_guard(i64ProjID, pcMethod, pcUrl, pstRoot, uReqLen);
    }
  }
  else if ((0u != (u32Role & DM_ROLE_PEER)) &&
           (DM_TRUE == dm_json_bool(pstRoot, "/mobile_takeover", DM_FALSE)))
  {
    if (DM_FALSE == bf__rpc_browser_cdp_method_allowed(pcMethod))
    {
      iRc = DM_PERM;
    }
    else
    {
      iRc = bf__rpc_browser_mobile_guard(i64ProjID, pcMethod, pcUrl, pstRoot, uReqLen);
    }
  }
  else
  {
    iRc = bf_biz_tool_browser_cdp_check(i64ProjID, pcMethod, pcUrl, 0u, 15000u);
  }
  if (DM_OK != iRc)
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "RPC_BROWSER_CDP_DENY", .i32Rc = iRc};
    BF_DFX_WARN_RL(&g_stCdpDenyRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx, "proj=%lld method=%s",
                   (long long)i64ProjID, pcMethod);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }

  /* 4. 分配 req_id、广播 browser_cdp_req 并挂起等待 Shell 回传 bridge_reply */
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
    pstS->bIsMobile = ((0u != (u32Role & DM_ROLE_MOBILE)) ||
                       ((0u != (u32Role & DM_ROLE_PEER)) &&
                        (DM_TRUE == dm_json_bool(pstRoot, "/mobile_takeover", DM_FALSE))))
                          ? DM_TRUE
                          : DM_FALSE;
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
    if ((NULL != pcTabID) && ('\0' != pcTabID[0]))
    {
      bf__jbuf_kv_str(&stPush, DM_TRUE, "tab_id", pcTabID);
    }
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

bool_t bf__rpc_browser_cdp_method_allowed(dm_in const char *pcMethod)
{
  static const char *const s_apcAllowed[] = {
      "Page.navigate",           "Page.reload",          "Page.captureScreenshot",
      "Page.getLayoutMetrics",   "Page.startScreencast", "Page.stopScreencast",
      "Page.screencastFrameAck", "DOM.getDocument",      "DOM.querySelector",
      "DOM.getOuterHTML",        "Runtime.evaluate",     "Input.dispatchMouseEvent",
      "Input.dispatchKeyEvent",  "Input.insertText",     "Emulation.setDeviceMetricsOverride"};
  uint32 u32I = 0u;

  if ((NULL == pcMethod) || ('\0' == pcMethod[0]))
    return DM_FALSE;
  for (u32I = 0u; u32I < ARRAY_SIZE(s_apcAllowed); u32I++)
    if (0 == strcmp(pcMethod, s_apcAllowed[u32I]))
      return DM_TRUE;
  return DM_FALSE;
}

int bf__rpc_browser_act_validate(dm_in const char *pcAction, dm_in const char *pcUrlOpt,
                                 dm_in const dm_json_val_t *pstRoot)
{
  static const char *const s_apcVerbs[] = {"navigate", "snapshot",   "click", "fill",   "select",
                                           "wait",     "screenshot", "tabs",  "eval_ro"};
  static const char *const s_apcPwdHints[] = {"password", "passwd", "pwd", "secret", "passcode"};
  uint32 u32I = 0u;
  bool_t bOk = DM_FALSE;

  if ((NULL == pcAction) || ('\0' == pcAction[0]))
    return DM_INVALID;
  for (u32I = 0u; u32I < ARRAY_SIZE(s_apcVerbs); u32I++)
  {
    if (0 == strcmp(pcAction, s_apcVerbs[u32I]))
    {
      bOk = DM_TRUE;
      break;
    }
  }
  if (DM_FALSE == bOk)
    return DM_INVALID;
  if ((0 == strcmp(pcAction, "navigate")) && ((NULL == pcUrlOpt) || ('\0' == pcUrlOpt[0])))
    return DM_INVALID;
  if ((0 == strcmp(pcAction, "fill")) && (NULL != pstRoot))
  {
    const char *apcFields[5];
    if ((DM_TRUE == dm_json_bool(pstRoot, "/is_password", DM_FALSE)) ||
        (DM_TRUE == dm_json_bool(pstRoot, "/params/is_password", DM_FALSE)))
      return DM_PERM;
    apcFields[0] = dm_json_str(pstRoot, "/selector", NULL);
    apcFields[1] = dm_json_str(pstRoot, "/params/selector", NULL);
    apcFields[2] = dm_json_str(pstRoot, "/ref", NULL);
    apcFields[3] = dm_json_str(pstRoot, "/params/ref", NULL);
    apcFields[4] = dm_json_str(pstRoot, "/field", dm_json_str(pstRoot, "/params/field", NULL));
    for (u32I = 0u; u32I < ARRAY_SIZE(apcFields); u32I++)
    {
      uint32 u32J = 0u;
      for (u32J = 0u; u32J < ARRAY_SIZE(s_apcPwdHints); u32J++)
        if (DM_TRUE == bf_contains_ci(apcFields[u32I], s_apcPwdHints[u32J]))
          return DM_PERM;
    }
  }
  return DM_OK;
}

int bf__rpc_handle_tool_browser_act(dm_in uint32 u32Role, dm_in const char *pcReqJson,
                                    dm_in size_t uReqLen, dm_in const dm_json_val_t *pstRoot,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int64 i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  const char *pcAction = dm_json_str(pstRoot, "/action", "");
  const char *pcUrl = dm_json_str(pstRoot, "/url", dm_json_str(pstRoot, "/params/url", NULL));
  const char *pcTabID = dm_json_str(pstRoot, "/tab_id", NULL);
  uint32 u32TimeoutMs = (uint32)dm_json_u64(pstRoot, "/timeout_ms", BF_BR_DEFAULT_TIMEOUT_MS);
  int iRc = DM_OK;

  if (DM_TRUE == dm_json_bool(pstRoot, "/bridge_reply", DM_FALSE))
  {
    return bf__rpc_handle_browser_bridge_reply(u32Role, pcReqJson, uReqLen, pstRoot, pfDone,
                                               pvUser);
  }
  if (DM_TRUE == bf__rpc_try_proxy_browser(u32Role, BF_RPC_TOOL_BROWSER_ACT, pcReqJson, uReqLen,
                                           pstRoot, pfDone, pvUser, &iRc))
  {
    return iRc;
  }
  if (i64ProjID <= 0)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "proj_id required");
    return DM_INVALID;
  }
  iRc = bf__rpc_browser_act_validate(pcAction, pcUrl, pstRoot);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc,
                     (DM_PERM == iRc)
                         ? "plaintext password fill blocked; use botflow_browser_autofill"
                         : "invalid browser.act action or parameters");
    return iRc;
  }
  if ((0u != (u32Role & DM_ROLE_MOBILE)) ||
      ((0u != (u32Role & DM_ROLE_PEER)) &&
       (DM_TRUE == dm_json_bool(pstRoot, "/mobile_takeover", DM_FALSE))))
  {
    iRc = bf__rpc_browser_mobile_guard(i64ProjID, pcAction, pcUrl, pstRoot, uReqLen);
  }
  else
  {
    iRc = bf_biz_tool_browser_check_ai_access(i64ProjID, BF_TOOL_BOP_CDP);
    if ((DM_OK == iRc) && (NULL != pcUrl) && ('\0' != pcUrl[0]))
    {
      iRc = bf_biz_tool_browser_acl_check(i64ProjID, pcUrl);
    }
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  {
    bf__browser_pending_st *pstS =
        bf__br_alloc_slot(DM_FALSE, i64ProjID, NULL, u32TimeoutMs, pfDone, pvUser);
    const char *pcParamsRaw = "{}";
    size_t uParamsLen = 2u;
    bool_t bHasParams = DM_FALSE;
    bf_jbuf_st stPush;
    int iSent = 0;

    if (NULL == pstS)
    {
      bf__rpc_emit_err(pfDone, pvUser, DM_BUSY, "too many pending browser act requests");
      return DM_BUSY;
    }
    pstS->bIsAct = DM_TRUE;
    pstS->bIsMobile = ((0u != (u32Role & DM_ROLE_MOBILE)) ||
                       ((0u != (u32Role & DM_ROLE_PEER)) &&
                        (DM_TRUE == dm_json_bool(pstRoot, "/mobile_takeover", DM_FALSE))))
                          ? DM_TRUE
                          : DM_FALSE;
    (void)bf__json_extract_top_obj_key(pcReqJson, uReqLen, "params", &pcParamsRaw, &uParamsLen,
                                       &bHasParams);
    bf__jbuf_init(&stPush, uReqLen + 256u);
    bf__jbuf_append(&stPush, "{\"kind\":\"browser_act_req\"");
    bf__jbuf_kv_str(&stPush, DM_TRUE, "req_id", pstS->acReqID);
    bf__jbuf_kv_i64(&stPush, DM_TRUE, "proj_id", i64ProjID);
    if ((NULL != pcTabID) && ('\0' != pcTabID[0]))
    {
      bf__jbuf_kv_str(&stPush, DM_TRUE, "tab_id", pcTabID);
    }
    bf__jbuf_kv_str(&stPush, DM_TRUE, "action", pcAction);
    if ((NULL != pcUrl) && ('\0' != pcUrl[0]))
    {
      bf__jbuf_kv_str(&stPush, DM_TRUE, "url", pcUrl);
    }
    bf__jbuf_append(&stPush, ",\"params\":");
    bf__jbuf_append_n(&stPush, (DM_TRUE == bHasParams) ? pcParamsRaw : pcReqJson,
                      (DM_TRUE == bHasParams) ? uParamsLen : uReqLen);
    bf__jbuf_append(&stPush, "}");
    if (NULL != stPush.pcBuf)
    {
      iSent = bf__rpc_ws_send_to_role(DM_ROLE_SHELL, BF_TOPIC_TOOL_STATE, stPush.pcBuf,
                                      (uint32)stPush.uLen, DM_FALSE);
      if ((iSent > 0) && ((0 == strcmp(pcAction, "navigate")) || (0 == strcmp(pcAction, "tabs"))))
      {
        (void)bf__rpc_ws_send_to_role(DM_ROLE_UI, BF_TOPIC_TOOL_STATE, stPush.pcBuf,
                                      (uint32)stPush.uLen, DM_FALSE);
      }
    }
    bf__jbuf_fini(&stPush);
    if (iSent <= 0)
    {
      bf__br_slot_clear(pstS);
      bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_STATE,
                       "desktop browser host not connected (shell offline)");
      return DM_LINK_ERR_STATE;
    }
    return DM_OK;
  }
}

typedef struct bf__br_takeover_resolve_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ActorBotID;
  bool_t bIsHuman;
  char acTodoID[65];
  char acOrigin[256];
  char acOriginDev[64];
  char acNote[256];
} bf__br_takeover_resolve_ctx_st;

static void bf__br_on_takeover_resolve_done(dm_in int iRc, dm_in const char *pcTodoID,
                                            dm_io void *pvUser)
{
  bf__br_takeover_resolve_ctx_st *pstC = (bf__br_takeover_resolve_ctx_st *)pvUser;
  bf_browser_lock_state_st stLock;
  bf_jbuf_st stOut;
  char acPush[256];
  int iPushLen = 0;

  if (NULL == pstC)
  {
    return;
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    dm_free_tag(pstC);
    return;
  }
  if ((NULL != pcTodoID) && ('\0' != pcTodoID[0]))
  {
    bf_str_copy(pstC->acTodoID, sizeof(pstC->acTodoID), pcTodoID);
  }
  memset(&stLock, 0, sizeof(stLock));
  (void)bf_biz_tool_browser_lock(pstC->i64ProjID, BF_TOOL_LOCK_TAKEOVER, DM_FALSE, pstC->acOrigin,
                                 &stLock);
  iPushLen = snprintf(acPush, sizeof(acPush),
                      "{\"kind\":\"browser_takeover_state\",\"proj_id\":%lld,\"active\":%s,"
                      "\"todo_id\":\"%s\",\"takeover_count\":%u}",
                      (long long)pstC->i64ProjID, (stLock.u32TakeoverCount > 0u) ? "true" : "false",
                      pstC->acTodoID, (unsigned)stLock.u32TakeoverCount);
  if ((iPushLen > 0) && ((size_t)iPushLen < sizeof(acPush)))
  {
    (void)push_emit((uint16)BF_TOPIC_TOOL_STATE, "browser_takeover_state", acPush,
                    (uint32)iPushLen);
  }
  bf__rpc_presence_leave_wait(pstC->i64BotID, pstC->acTodoID, "");
  bf__rpc_wake_todo_origin(pstC->acOriginDev, pstC->acTodoID, "hand_back",
                           "{\"action\":\"hand_back\"}", "", pstC->acNote, pstC->bIsHuman,
                           pstC->i64ActorBotID);
  bf__jbuf_init(&stOut, 256u);
  bf__jbuf_append(&stOut, "{");
  bf__jbuf_kv_bool(&stOut, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stOut, DM_TRUE, "todo_id", pstC->acTodoID);
  bf__jbuf_kv_i64(&stOut, DM_TRUE, "proj_id", pstC->i64ProjID);
  bf__jbuf_kv_str(&stOut, DM_TRUE, "action", "hand_back");
  bf__jbuf_kv_bool(&stOut, DM_TRUE, "takeover_active",
                   (stLock.u32TakeoverCount > 0u) ? DM_TRUE : DM_FALSE);
  bf__jbuf_kv_u64(&stOut, DM_TRUE, "takeover_count", (uint64)stLock.u32TakeoverCount);
  bf__jbuf_kv_i64(&stOut, DM_TRUE, "woke_bot_id", pstC->i64BotID);
  bf__jbuf_append(&stOut, "}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stOut);
  dm_free_tag(pstC);
}

int bf__rpc_handle_tool_browser_takeover_resolve(dm_in const dm_json_val_t *pstRoot,
                                                 dm_in bf_api_rpc_done_cb pfDone,
                                                 dm_io void *pvUser)
{
  enum
  {
    BF_BR_TODO_LOOKUP_CAP = 256u
  };
  int64 i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  const char *pcTodoID = dm_json_str(pstRoot, "/todo_id", "");
  bf__br_takeover_resolve_ctx_st *pstC = NULL;
  bf_sec_todo_cas_ans_st stAns;
  bf_sec_todo_item_st *pastTodos = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  bool_t bFound = DM_FALSE;
  int64 i64TodoBotID = 0;
  int iRc = DM_OK;

  if ((i64ProjID <= 0) || ('\0' == pcTodoID[0]))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "proj_id and todo_id required");
    return DM_INVALID;
  }
  pastTodos = (bf_sec_todo_item_st *)dm_calloc_tag(BF_BR_TODO_LOOKUP_CAP, sizeof(*pastTodos),
                                                   BF_RPC_MEM_TAG);
  if (NULL == pastTodos)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  iRc = gate_todo_list(0, "pending", pastTodos, BF_BR_TODO_LOOKUP_CAP, &u32Cnt);
  if (DM_OK != iRc)
  {
    dm_free_tag(pastTodos);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 != strcmp(pastTodos[u32I].acTodoID, pcTodoID))
      continue;
    if (pastTodos[u32I].i64ProjID != i64ProjID)
    {
      dm_free_tag(pastTodos);
      bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "takeover todo project mismatch");
      return DM_PERM;
    }
    if ((0 != strcmp(pastTodos[u32I].acKind, "browser_takeover")) &&
        (0 != strcmp(pastTodos[u32I].acKind, "takeover")))
    {
      dm_free_tag(pastTodos);
      bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "todo kind is not browser_takeover");
      return DM_PERM;
    }
    bFound = DM_TRUE;
    i64TodoBotID = pastTodos[u32I].i64BotID;
    break;
  }
  dm_free_tag(pastTodos);
  if (DM_FALSE == bFound)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_NOT_FOUND, "takeover todo not found or not pending");
    return DM_NOT_FOUND;
  }
  pstC = (bf__br_takeover_resolve_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  pstC->i64ProjID = i64ProjID;
  pstC->i64BotID = i64TodoBotID;
  pstC->bIsHuman = dm_json_bool(pstRoot, "/is_human", DM_TRUE);
  pstC->i64ActorBotID = dm_json_int(pstRoot, "/actor_bot_id", 0);
  bf_str_copy(pstC->acTodoID, sizeof(pstC->acTodoID), pcTodoID);
  bf_str_copy(pstC->acOrigin, sizeof(pstC->acOrigin), dm_json_str(pstRoot, "/origin", ""));
  bf_str_copy(pstC->acNote, sizeof(pstC->acNote),
              dm_json_str(pstRoot, "/note", dm_json_str(pstRoot, "/reason", "")));
  (void)gate_todo_origin_get(pcTodoID, pstC->acOriginDev, sizeof(pstC->acOriginDev));
  memset(&stAns, 0, sizeof(stAns));
  stAns.pcTodoID = pstC->acTodoID;
  stAns.pcAction = "hand_back";
  stAns.pcAnswerJson = "{\"action\":\"hand_back\"}";
  stAns.pcNote = pstC->acNote;
  stAns.bIsHuman = pstC->bIsHuman;
  stAns.i64ActorBotID = pstC->i64ActorBotID;
  iRc = gate_todo_answer_cas_async(&stAns, bf__br_on_takeover_resolve_done, pstC);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  return DM_OK;
}

int bf_api_local_rpc_browser_cdp_ex(dm_in int64 i64ProjID, dm_in int64 i64BotIdOpt,
                                    dm_in const char *pcMethod, dm_in const char *pcUrlOpt,
                                    dm_in const char *pcPeerIdOpt, dm_in const char *pcTabIdOpt,
                                    dm_in const char *pcParamsJsonOpt, dm_in uint32 u32TimeoutMs,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                                    dm_io void *pvUser)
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
  bf__jbuf_init(&stReq, strlen(pcParams) + 320u);
  bf__jbuf_append(&stReq, "{");
  bf__jbuf_kv_i64(&stReq, DM_FALSE, "proj_id", i64ProjID);
  if (i64BotIdOpt > 0)
  {
    bf__jbuf_kv_i64(&stReq, DM_TRUE, "bot_id", i64BotIdOpt);
  }
  bf__jbuf_kv_str(&stReq, DM_TRUE, "method", pcMethod);
  if ((NULL != pcUrlOpt) && ('\0' != pcUrlOpt[0]))
  {
    bf__jbuf_kv_str(&stReq, DM_TRUE, "url", pcUrlOpt);
  }
  if ((NULL != pcPeerIdOpt) && ('\0' != pcPeerIdOpt[0]))
  {
    bf__jbuf_kv_str(&stReq, DM_TRUE, "peer_id", pcPeerIdOpt);
  }
  if ((NULL != pcTabIdOpt) && ('\0' != pcTabIdOpt[0]))
  {
    bf__jbuf_kv_str(&stReq, DM_TRUE, "tab_id", pcTabIdOpt);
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

int bf_api_local_rpc_browser_cdp(dm_in int64 i64ProjID, dm_in const char *pcMethod,
                                 dm_in const char *pcUrlOpt, dm_in const char *pcParamsJsonOpt,
                                 dm_in uint32 u32TimeoutMs, dm_in bf_api_rpc_done_cb pfDone,
                                 dm_io void *pvDoneUser, dm_io void *pvUser)
{
  return bf_api_local_rpc_browser_cdp_ex(i64ProjID, 0, pcMethod, pcUrlOpt, NULL, NULL,
                                         pcParamsJsonOpt, u32TimeoutMs, pfDone, pvDoneUser, pvUser);
}

int bf_api_local_rpc_browser_act(dm_in int64 i64ProjID, dm_in int64 i64BotIdOpt,
                                 dm_in const char *pcAction, dm_in const char *pcUrlOpt,
                                 dm_in const char *pcPeerIdOpt, dm_in const char *pcTabIdOpt,
                                 dm_in const char *pcParamsJsonOpt, dm_in uint32 u32TimeoutMs,
                                 dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                                 dm_io void *pvUser)
{
  bf_jbuf_st stReq;
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;
  int iRc = DM_OK;
  const char *pcParams =
      ((NULL != pcParamsJsonOpt) && ('\0' != pcParamsJsonOpt[0])) ? pcParamsJsonOpt : "{}";

  (void)pvUser;
  if ((i64ProjID <= 0) || (NULL == pcAction) || ('\0' == pcAction[0]))
  {
    bf__rpc_emit_err(pfDone, pvDoneUser, DM_INVALID, "missing proj_id or action");
    return DM_INVALID;
  }
  bf__jbuf_init(&stReq, strlen(pcParams) + 320u);
  bf__jbuf_append(&stReq, "{");
  bf__jbuf_kv_i64(&stReq, DM_FALSE, "proj_id", i64ProjID);
  if (i64BotIdOpt > 0)
  {
    bf__jbuf_kv_i64(&stReq, DM_TRUE, "bot_id", i64BotIdOpt);
  }
  bf__jbuf_kv_str(&stReq, DM_TRUE, "action", pcAction);
  if ((NULL != pcUrlOpt) && ('\0' != pcUrlOpt[0]))
  {
    bf__jbuf_kv_str(&stReq, DM_TRUE, "url", pcUrlOpt);
  }
  if ((NULL != pcPeerIdOpt) && ('\0' != pcPeerIdOpt[0]))
  {
    bf__jbuf_kv_str(&stReq, DM_TRUE, "peer_id", pcPeerIdOpt);
  }
  if ((NULL != pcTabIdOpt) && ('\0' != pcTabIdOpt[0]))
  {
    bf__jbuf_kv_str(&stReq, DM_TRUE, "tab_id", pcTabIdOpt);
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
  iRc = bf__rpc_handle_tool_browser_act(DM_ROLE_UI, stReq.pcBuf, stReq.uLen,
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

uint32 bf__rpc_browser_abort_all_pending(void)
{
  bf__browser_pending_st astAborted[BF_BR_PENDING_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_BR_PENDING_MAX; u32I++)
  {
    if (DM_TRUE == g_astBrPending[u32I].bUsed)
    {
      astAborted[u32Cnt++] = g_astBrPending[u32I];
      memset(&g_astBrPending[u32I], 0, sizeof(g_astBrPending[u32I]));
    }
  }
  bf__br_dl_rearm();
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (DM_TRUE == astAborted[u32I].bIsAutofill)
    {
      bf_browser_lock_state_st stLock;
      memset(&stLock, 0, sizeof(stLock));
      (void)bf_biz_tool_browser_lock(astAborted[u32I].i64ProjID, BF_TOOL_LOCK_AUTOFILL, DM_FALSE,
                                     astAborted[u32I].acOrigin, &stLock);
    }
    bf__rpc_emit_err(astAborted[u32I].pfDone, astAborted[u32I].pvUser, DM_CANCELLED,
                     "account_switch");
  }
  return u32Cnt;
}

void bf__rpc_cua_browser_fini(void)
{
  uint32 u32I = 0u;
  bf_sched_deadline_fini(&g_stBrDl);
  bf__rpc_browser_mobile_reset();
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
