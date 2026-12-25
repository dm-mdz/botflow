/**
 ******************************************************************************
 * @file    bf_api_mcp_sse_wait.c
 * @brief   ANOM-2: MCP 长审批按需 15s SSE 保活引擎（0 空载定时器 / 0% 空载 CPU）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.sse_wait"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "svc/sched/bf_svc_sched.h"

#include <string.h>

#define BF_MCP_SSE_WAIT_MAX 128u
#define BF_MCP_SSE_KEEPALIVE_MS 15000u

typedef struct bf_mcp_sse_wait_slot
{
  bool_t bUsed;
  dm_conn_id_t u64ConnID;
} bf_mcp_sse_wait_slot_st;

static bf_mcp_sse_wait_slot_st g_astSseWaits[BF_MCP_SSE_WAIT_MAX];
static uint32 g_u32SseWaitCount = 0u;
static uint32 g_u32SseKeepaliveMs = BF_MCP_SSE_KEEPALIVE_MS;
static bool_t g_bSseWaitArmed = DM_FALSE;
static bool_t g_bSseSchedHeld = DM_FALSE;

static void bf_mcp__sse_wait_stop_timer(void)
{
  if (DM_TRUE == g_bSseWaitArmed)
  {
    g_bSseWaitArmed = DM_FALSE;
    (void)sched_cancel_key("mcp.sse.keepalive");
  }
  if (DM_TRUE == g_bSseSchedHeld)
  {
    g_bSseSchedHeld = DM_FALSE;
    bf_svc_sched_release_local();
  }
  return;
}

static void bf_mcp__sse_wait_on_timer(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  uint32 u32I = 0u;

  (void)pstCtx;
  (void)pvUser;
  for (u32I = 0u; u32I < BF_MCP_SSE_WAIT_MAX; u32I++)
  {
    int iRc = DM_OK;
    if (DM_TRUE != g_astSseWaits[u32I].bUsed)
    {
      continue;
    }
    iRc = dm_http_sse_comment(g_astSseWaits[u32I].u64ConnID, "keepalive");
    if (DM_LINK_ERR_STATE == iRc)
    {
      g_astSseWaits[u32I].bUsed = DM_FALSE;
      g_astSseWaits[u32I].u64ConnID = DM_CONN_ID_INVALID;
      if (g_u32SseWaitCount > 0u)
      {
        g_u32SseWaitCount--;
      }
    }
  }
  if (0u == g_u32SseWaitCount)
  {
    bf_mcp__sse_wait_stop_timer();
  }
  return;
}

static void bf_mcp__sse_wait_ensure_timer(void)
{
  uint32 u32Ms = (g_u32SseKeepaliveMs > 0u) ? g_u32SseKeepaliveMs : BF_MCP_SSE_KEEPALIVE_MS;

  if (0u == g_u32SseWaitCount)
  {
    bf_mcp__sse_wait_stop_timer();
    return;
  }
  if (DM_FALSE == g_bSseSchedHeld)
  {
    if (DM_OK != bf_svc_sched_ensure_local())
    {
      return;
    }
    g_bSseSchedHeld = DM_TRUE;
  }
  if (DM_FALSE == g_bSseWaitArmed)
  {
    bf_sched_job_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.pcKey = "mcp.sse.keepalive";
    stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
    stReq.u32DelayMs = u32Ms;
    stReq.u32RepeatMs = u32Ms;
    stReq.pfCb = bf_mcp__sse_wait_on_timer;
    if (DM_OK == sched_schedule(&stReq, NULL))
    {
      g_bSseWaitArmed = DM_TRUE;
    }
  }
  return;
}

void bf_mcp__sse_wait_set_keepalive_ms(dm_in uint32 u32Ms)
{
  g_u32SseKeepaliveMs = (u32Ms > 0u) ? u32Ms : BF_MCP_SSE_KEEPALIVE_MS;
  if ((DM_TRUE == g_bSseWaitArmed) && (g_u32SseWaitCount > 0u))
  {
    bf_sched_job_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.pcKey = "mcp.sse.keepalive";
    stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
    stReq.u32DelayMs = g_u32SseKeepaliveMs;
    stReq.u32RepeatMs = g_u32SseKeepaliveMs;
    stReq.pfCb = bf_mcp__sse_wait_on_timer;
    (void)sched_schedule(&stReq, NULL);
  }
  return;
}

bool_t bf_mcp__sse_wait_timer_armed(void)
{
  return g_bSseWaitArmed;
}

uint32 bf_mcp__sse_wait_active_count(void)
{
  return g_u32SseWaitCount;
}

bool_t bf_mcp__sse_wait_upgrade(dm_in dm_conn_id_t u64ConnID, dm_in bool_t bAcceptSse)
{
  uint32 u32I = 0u;
  uint32 u32Free = BF_MCP_SSE_WAIT_MAX;

  if ((DM_TRUE != bAcceptSse) || (DM_CONN_ID_INVALID == u64ConnID))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_MCP_SSE_WAIT_MAX; u32I++)
  {
    if (DM_TRUE == g_astSseWaits[u32I].bUsed)
    {
      if (g_astSseWaits[u32I].u64ConnID == u64ConnID)
      {
        return DM_TRUE;
      }
    }
    else if (BF_MCP_SSE_WAIT_MAX == u32Free)
    {
      u32Free = u32I;
    }
  }
  if (BF_MCP_SSE_WAIT_MAX == u32Free)
  {
    return DM_FALSE;
  }
  if (DM_OK != dm_http_sse_begin(u64ConnID))
  {
    return DM_FALSE;
  }
  (void)dm_http_sse_comment(u64ConnID, "approval_pending");
  g_astSseWaits[u32Free].bUsed = DM_TRUE;
  g_astSseWaits[u32Free].u64ConnID = u64ConnID;
  g_u32SseWaitCount++;
  bf_mcp__sse_wait_ensure_timer();
  return DM_TRUE;
}

bool_t bf_mcp__sse_wait_try_finish(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcJsonRpc)
{
  uint32 u32I = 0u;

  if (DM_CONN_ID_INVALID == u64ConnID)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_MCP_SSE_WAIT_MAX; u32I++)
  {
    if ((DM_TRUE == g_astSseWaits[u32I].bUsed) && (g_astSseWaits[u32I].u64ConnID == u64ConnID))
    {
      g_astSseWaits[u32I].bUsed = DM_FALSE;
      g_astSseWaits[u32I].u64ConnID = DM_CONN_ID_INVALID;
      if (g_u32SseWaitCount > 0u)
      {
        g_u32SseWaitCount--;
      }
      if (0u == g_u32SseWaitCount)
      {
        bf_mcp__sse_wait_stop_timer();
      }
      (void)dm_http_sse_end(u64ConnID, "message", (NULL != pcJsonRpc) ? pcJsonRpc : "{}");
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

void bf_mcp__sse_wait_drop_conn(dm_in dm_conn_id_t u64ConnID)
{
  uint32 u32I = 0u;

  if (DM_CONN_ID_INVALID == u64ConnID)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_MCP_SSE_WAIT_MAX; u32I++)
  {
    if ((DM_TRUE == g_astSseWaits[u32I].bUsed) && (g_astSseWaits[u32I].u64ConnID == u64ConnID))
    {
      g_astSseWaits[u32I].bUsed = DM_FALSE;
      g_astSseWaits[u32I].u64ConnID = DM_CONN_ID_INVALID;
      if (g_u32SseWaitCount > 0u)
      {
        g_u32SseWaitCount--;
      }
      break;
    }
  }
  if (0u == g_u32SseWaitCount)
  {
    bf_mcp__sse_wait_stop_timer();
  }
  return;
}

void bf_mcp__sse_wait_cleanup_all(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_MCP_SSE_WAIT_MAX; u32I++)
  {
    if (DM_TRUE == g_astSseWaits[u32I].bUsed)
    {
      if (DM_CONN_ID_INVALID != g_astSseWaits[u32I].u64ConnID)
      {
        (void)dm_link_close(g_astSseWaits[u32I].u64ConnID);
      }
      g_astSseWaits[u32I].bUsed = DM_FALSE;
      g_astSseWaits[u32I].u64ConnID = DM_CONN_ID_INVALID;
    }
  }
  g_u32SseWaitCount = 0u;
  bf_mcp__sse_wait_stop_timer();
  return;
}
