/**
 ******************************************************************************
 * @file    bf_svc_gate_vault_card.c
 * @brief   BF-750 运行期交互密码箱授权卡状态机（BF_VAULT_APPROVAL_WAIT_MAX=32
 *          世代号防 UAF 挂起槽、开单前预填防竞态、4610 单赢者 CAS 热唤醒）。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.vault.card"

#include "bf_mem_tags.h"
#include "bf_svc_sec_priv.h"

#include <dm.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

typedef struct bf_vault_wait_slot
{
  bool_t bUsed;
  bool_t bOpening;
  uint64 u64Gen;
  char acTodoID[65];
  int64 i64BotID;
  int64 i64ProjID;
  char acRefID[128];
  char acUsageKind[32];
  char acScopePattern[256];
  char acTargetDevID[64];
  bool_t bPreRequest;
  char acReason[256];
  uint64 u64McpConnID;
  int64 i64ExpireAtMs;
  bf_vault_wait_resume_cb pfResume;
  void *pvUser;
} bf_vault_wait_slot_st;

typedef struct bf_vault_card_mgr
{
  bool_t bLockReady;
  dm_mutex_t stLock;
  uint64 u64NextGen;
  bf_vault_wait_slot_st astSlots[BF_VAULT_APPROVAL_WAIT_MAX];
} bf_vault_card_mgr_st;

static bf_vault_card_mgr_st g_stVaultCardMgr;

void sec__vault_card_init(void)
{
  memset(&g_stVaultCardMgr, 0, sizeof(g_stVaultCardMgr));
  if (DM_OK == dm_mutex_init(&g_stVaultCardMgr.stLock))
    g_stVaultCardMgr.bLockReady = DM_TRUE;
  g_stVaultCardMgr.u64NextGen = 1u;
}

static void vault_card__drain_cancel(dm_in bool_t bCancelTodos, dm_in const char *pcNote)
{
  uint32 u32I = 0u;
  bf_vault_wait_slot_st astPend[BF_VAULT_APPROVAL_WAIT_MAX];
  uint32 u32Cnt = 0u;

  if (DM_FALSE == g_stVaultCardMgr.bLockReady)
    return;
  memset(astPend, 0, sizeof(astPend));
  dm_mutex_lock(&g_stVaultCardMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_APPROVAL_WAIT_MAX; u32I++)
  {
    if (DM_TRUE == g_stVaultCardMgr.astSlots[u32I].bUsed)
    {
      astPend[u32Cnt++] = g_stVaultCardMgr.astSlots[u32I];
      memset(&g_stVaultCardMgr.astSlots[u32I], 0, sizeof(g_stVaultCardMgr.astSlots[u32I]));
      g_stVaultCardMgr.astSlots[u32I].u64Gen = ++g_stVaultCardMgr.u64NextGen;
    }
  }
  dm_mutex_unlock(&g_stVaultCardMgr.stLock);

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((DM_TRUE == bCancelTodos) && ('\0' != astPend[u32I].acTodoID[0]))
      (void)gate_todo_cancel(astPend[u32I].acTodoID, pcNote);
    if (NULL != astPend[u32I].pfResume)
      astPend[u32I].pfResume(DM_CANCELLED, BF_VAULT_DEC_DENY, NULL, astPend[u32I].pvUser);
  }
}

void gate_vault_card_cancel_all(void)
{
  vault_card__drain_cancel(DM_TRUE, "mcp_stopped");
}

void sec__vault_card_fini(void)
{
  if (DM_FALSE == g_stVaultCardMgr.bLockReady)
    return;
  vault_card__drain_cancel(DM_FALSE, NULL);
  dm_mutex_destroy(&g_stVaultCardMgr.stLock);
  memset(&g_stVaultCardMgr, 0, sizeof(g_stVaultCardMgr));
}

static char *vault_card__build_payload_json(dm_in const bf_vault_card_req_st *pstReq,
                                            dm_in const bf_sec_vault_meta_st *pstMeta,
                                            dm_in int64 i64ExpireMs)
{
  bf_jbuf_st stB;
  const char *pcOwner = ((NULL != pstMeta) && ('\0' != pstMeta->acOwnerDeviceID[0]))
                            ? pstMeta->acOwnerDeviceID
                            : sec__local_device_id();
  const char *pcTarget = ((NULL != pstReq->pcTargetDevID) && ('\0' != pstReq->pcTargetDevID[0]))
                             ? pstReq->pcTargetDevID
                             : sec__local_device_id();
  int iRc = DM_OK;

  if (DM_OK != bf_jbuf_init(&stB, 512u, DM_MEM_TAG_SCENARIO))
    return NULL;
  iRc = bf_jbuf_append_s(&stB, "{\"kind\":\"vault_grant_card\",\"proj_id\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_i64(&stB, pstReq->i64ProjID);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(&stB, ",\"bot_id\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_i64(&stB, pstReq->i64BotID);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(&stB, ",\"bot_name\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(&stB, (NULL != pstReq->pcBotName) ? pstReq->pcBotName : "");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(&stB, ",\"ref_id\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(&stB, pstReq->pcRefID);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(&stB, ",\"scope\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(&stB, (NULL != pstMeta) ? pstMeta->acScope : "");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(&stB, ",\"owner_device_id\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(&stB, pcOwner);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(&stB, ",\"target_device_id\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(&stB, pcTarget);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(&stB, ",\"usage_kind\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(&stB, pstReq->pcUsageKind);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(&stB, ",\"target_origin_or_cmd\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(&stB,
                                  (NULL != pstReq->pcScopePattern) ? pstReq->pcScopePattern : "");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(&stB, ",\"pre_request\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(&stB, (DM_TRUE == pstReq->bPreRequest) ? "true" : "false");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_s(&stB, ",\"reason\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_json_str(&stB, (NULL != pstReq->pcReason) ? pstReq->pcReason : "");
  if (DM_OK == iRc)
    iRc =
        bf_jbuf_append_s(&stB, ",\"lease_ttl_sec\":1800,\"actions\":[\"allow_30m\",\"allow_once\","
                               "\"deny\"],\"expires_ms\":");
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_i64(&stB, i64ExpireMs);
  if (DM_OK == iRc)
    iRc = bf_jbuf_append_c(&stB, '}');
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stB);
    return NULL;
  }
  return stB.pcBuf;
}

static void vault_card__rollback_slot(dm_in int32 i32Slot, dm_in uint64 u64Gen)
{
  dm_mutex_lock(&g_stVaultCardMgr.stLock);
  if (g_stVaultCardMgr.astSlots[i32Slot].u64Gen == u64Gen)
  {
    memset(&g_stVaultCardMgr.astSlots[i32Slot], 0, sizeof(g_stVaultCardMgr.astSlots[i32Slot]));
    g_stVaultCardMgr.astSlots[i32Slot].u64Gen = ++g_stVaultCardMgr.u64NextGen;
  }
  dm_mutex_unlock(&g_stVaultCardMgr.stLock);
}

int gate_vault_card_request(dm_in const bf_vault_card_req_st *pstReq,
                            dm_in bf_vault_wait_resume_cb pfResume, dm_io void *pvUser,
                            dm_out char *pcTodoIDOut, dm_in size_t uTodoCap)
{
  bf_sec_vault_meta_st stMeta;
  bf_sec_todo_req_st stTodo;
  char acTodoID[65];
  char acTitle[192];
  char *pcOptJson = NULL;
  const char *pcTargetDev = NULL;
  int64 i64Now = 0;
  int64 i64Expire = 0;
  uint32 u32I = 0u;
  int32 i32Slot = -1;
  uint64 u64Gen = 0u;
  int iRc = DM_OK;

  if (DM_FALSE == g_stVaultCardMgr.bLockReady)
    return DM_LINK_ERR_STATE;
  if ((NULL == pstReq) || (NULL == pstReq->pcRefID) || ('\0' == pstReq->pcRefID[0]) ||
      (NULL == pstReq->pcUsageKind) || ('\0' == pstReq->pcUsageKind[0]) ||
      (pstReq->i64BotID <= 0) || (NULL == pfResume))
    return DM_INVALID;

  i64Now = (pstReq->i64NowMs > 0) ? pstReq->i64NowMs : bf_now_utc_ms();
  i64Expire = i64Now + (int64)BF_VAULT_APPROVAL_TIMEOUT_MS;
  pcTargetDev = ((NULL != pstReq->pcTargetDevID) && ('\0' != pstReq->pcTargetDevID[0]))
                    ? pstReq->pcTargetDevID
                    : sec__local_device_id();

  /* 先完整填充槽位再调用 gate_todo_open，杜绝同步/快路径回包丢失唤醒 */
  dm_mutex_lock(&g_stVaultCardMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_APPROVAL_WAIT_MAX; u32I++)
  {
    if (DM_FALSE == g_stVaultCardMgr.astSlots[u32I].bUsed)
    {
      bf_vault_wait_slot_st *pstS = &g_stVaultCardMgr.astSlots[u32I];
      i32Slot = (int32)u32I;
      u64Gen = ++g_stVaultCardMgr.u64NextGen;
      memset(pstS, 0, sizeof(*pstS));
      pstS->bUsed = DM_TRUE;
      pstS->bOpening = DM_TRUE;
      pstS->u64Gen = u64Gen;
      pstS->i64BotID = pstReq->i64BotID;
      pstS->i64ProjID = pstReq->i64ProjID;
      bf_str_copy(pstS->acRefID, sizeof(pstS->acRefID), pstReq->pcRefID);
      bf_str_copy(pstS->acUsageKind, sizeof(pstS->acUsageKind), pstReq->pcUsageKind);
      bf_str_copy(pstS->acScopePattern, sizeof(pstS->acScopePattern),
                  (NULL != pstReq->pcScopePattern) ? pstReq->pcScopePattern : "");
      bf_str_copy(pstS->acTargetDevID, sizeof(pstS->acTargetDevID), pcTargetDev);
      pstS->bPreRequest = pstReq->bPreRequest;
      bf_str_copy(pstS->acReason, sizeof(pstS->acReason),
                  (NULL != pstReq->pcReason) ? pstReq->pcReason : "");
      pstS->u64McpConnID = pstReq->u64McpConnID;
      pstS->i64ExpireAtMs = i64Expire;
      pstS->pfResume = pfResume;
      pstS->pvUser = pvUser;
      break;
    }
  }
  dm_mutex_unlock(&g_stVaultCardMgr.stLock);
  if (i32Slot < 0)
    return DM_BUSY;

  memset(&stMeta, 0, sizeof(stMeta));
  (void)gate_vault_fetch_meta(pstReq->pcRefID, &stMeta);
  pcOptJson = vault_card__build_payload_json(pstReq, &stMeta, i64Expire);
  if (NULL == pcOptJson)
  {
    vault_card__rollback_slot(i32Slot, u64Gen);
    return DM_ALLOC;
  }

  (void)snprintf(acTitle, sizeof(acTitle), "Vault access (%s): %s", pstReq->pcUsageKind,
                 pstReq->pcRefID);
  memset(&stTodo, 0, sizeof(stTodo));
  acTodoID[0] = '\0';
  stTodo.eKind = BF_SEC_TODO_VAULT_GRANT;
  stTodo.pcKindStr = "vault_grant_card";
  stTodo.i64ProjID = pstReq->i64ProjID;
  stTodo.i64ConvID = pstReq->i64ConvID;
  stTodo.i64BotID = pstReq->i64BotID;
  stTodo.u32ReplyLinkID = BF_SEC_REPLY_LINK_MCP_VAULT_CARD;
  stTodo.pcTitle = acTitle;
  stTodo.pcScopePattern = (NULL != pstReq->pcScopePattern) ? pstReq->pcScopePattern : "";
  stTodo.pcOptionsJson = pcOptJson;
  stTodo.pcOriginDeviceID = pcTargetDev;

  iRc = gate_todo_open(&stTodo, acTodoID, sizeof(acTodoID));
  dm_free_tag(pcOptJson);
  if (DM_OK != iRc)
  {
    vault_card__rollback_slot(i32Slot, u64Gen);
    return iRc;
  }

  dm_mutex_lock(&g_stVaultCardMgr.stLock);
  if (g_stVaultCardMgr.astSlots[i32Slot].u64Gen == u64Gen)
  {
    bf_str_copy(g_stVaultCardMgr.astSlots[i32Slot].acTodoID,
                sizeof(g_stVaultCardMgr.astSlots[i32Slot].acTodoID), acTodoID);
    g_stVaultCardMgr.astSlots[i32Slot].bOpening = DM_FALSE;
  }
  dm_mutex_unlock(&g_stVaultCardMgr.stLock);

  if ((NULL != pcTodoIDOut) && (uTodoCap > 0u))
    bf_str_copy(pcTodoIDOut, uTodoCap, acTodoID);
  return DM_OK;
}

void gate_vault_card_on_answered(dm_in const char *pcTodoID, dm_in const char *pcAction)
{
  uint32 u32I = 0u;
  bf_vault_wait_slot_st stSnap;
  bool_t bFound = DM_FALSE;
  bf_vault_card_decision_et eDec = BF_VAULT_DEC_DENY;
  char acGrantID[65];
  int iResumeRc = DM_PERM;
  const bf_sec_todo_slot_st *pstTodo = NULL;

  if ((DM_FALSE == g_stVaultCardMgr.bLockReady) || (NULL == pcTodoID) || ('\0' == pcTodoID[0]))
    return;
  memset(&stSnap, 0, sizeof(stSnap));
  memset(acGrantID, 0, sizeof(acGrantID));
  pstTodo = sec__todo_find(pcTodoID);

  dm_mutex_lock(&g_stVaultCardMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_APPROVAL_WAIT_MAX; u32I++)
  {
    bf_vault_wait_slot_st *pstS = &g_stVaultCardMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (0 == strcmp(pstS->acTodoID, pcTodoID)))
    {
      stSnap = *pstS;
      memset(pstS, 0, sizeof(*pstS));
      pstS->u64Gen = ++g_stVaultCardMgr.u64NextGen;
      bFound = DM_TRUE;
      break;
    }
  }
  if ((DM_FALSE == bFound) && (NULL != pstTodo))
  {
    for (u32I = 0u; u32I < BF_VAULT_APPROVAL_WAIT_MAX; u32I++)
    {
      bf_vault_wait_slot_st *pstS = &g_stVaultCardMgr.astSlots[u32I];
      if ((DM_TRUE == pstS->bUsed) && (DM_TRUE == pstS->bOpening) && ('\0' == pstS->acTodoID[0]) &&
          (pstS->i64BotID == pstTodo->i64BotID) && (pstS->i64ProjID == pstTodo->i64ProjID))
      {
        stSnap = *pstS;
        memset(pstS, 0, sizeof(*pstS));
        pstS->u64Gen = ++g_stVaultCardMgr.u64NextGen;
        bFound = DM_TRUE;
        break;
      }
    }
  }
  dm_mutex_unlock(&g_stVaultCardMgr.stLock);
  if (DM_FALSE == bFound)
    return;

  if ((NULL != pcAction) && (0 == strcmp(pcAction, "allow_once")))
  {
    if (DM_TRUE == stSnap.bPreRequest)
    {
      bf_sec_vault_grant_req_st stGReq;
      memset(&stGReq, 0, sizeof(stGReq));
      stGReq.pcRefID = stSnap.acRefID;
      stGReq.i64BotID = stSnap.i64BotID;
      stGReq.pcCallerDeviceID = "*";
      stGReq.pcTargetDeviceID = stSnap.acTargetDevID;
      stGReq.pcUsageKind = ('\0' != stSnap.acUsageKind[0]) ? stSnap.acUsageKind : "*";
      stGReq.pcScopePattern = ('\0' != stSnap.acScopePattern[0]) ? stSnap.acScopePattern : "*";
      stGReq.pcMode = "once";
      stGReq.i64ExpiresMs = bf_now_utc_ms() + BF_VAULT_LEASE_TTL_MS;
      iResumeRc = gate_vault_grant_set(&stGReq, acGrantID, sizeof(acGrantID));
      eDec = (DM_OK == iResumeRc) ? BF_VAULT_DEC_ALLOW_ONCE : BF_VAULT_DEC_DENY;
    }
    else
    {
      eDec = BF_VAULT_DEC_ALLOW_ONCE;
      iResumeRc = DM_OK;
    }
  }
  else if ((NULL != pcAction) &&
           ((0 == strcmp(pcAction, "allow_30m")) || (0 == strcmp(pcAction, "approve")) ||
            (0 == strcmp(pcAction, "allow_bot"))))
  {
    bf_sec_vault_grant_req_st stGReq;
    memset(&stGReq, 0, sizeof(stGReq));
    stGReq.pcRefID = stSnap.acRefID;
    stGReq.i64BotID = stSnap.i64BotID;
    stGReq.pcCallerDeviceID = "*";
    stGReq.pcTargetDeviceID = stSnap.acTargetDevID;
    if (DM_TRUE == stSnap.bPreRequest)
    {
      /* D2: 提前申请严格保留请求方声明的 usage_kind 与 scope_pattern（默认仍为 *） */
      stGReq.pcUsageKind = ('\0' != stSnap.acUsageKind[0]) ? stSnap.acUsageKind : "*";
      stGReq.pcScopePattern = ('\0' != stSnap.acScopePattern[0]) ? stSnap.acScopePattern : "*";
    }
    else
    {
      bool_t bKeepOrigin = ((0 == strcmp(stSnap.acUsageKind, "browser_autofill")) &&
                            ('\0' != stSnap.acScopePattern[0]))
                               ? DM_TRUE
                               : DM_FALSE;
      stGReq.pcUsageKind = (DM_TRUE == bKeepOrigin) ? "browser_autofill" : "*";
      stGReq.pcScopePattern = (DM_TRUE == bKeepOrigin) ? stSnap.acScopePattern : "*";
    }
    stGReq.pcMode = "lease";
    stGReq.i64ExpiresMs = bf_now_utc_ms() + BF_VAULT_LEASE_TTL_MS;
    iResumeRc = gate_vault_grant_set(&stGReq, acGrantID, sizeof(acGrantID));
    eDec = (DM_OK == iResumeRc) ? BF_VAULT_DEC_ALLOW_30M : BF_VAULT_DEC_DENY;
  }
  else if ((NULL != pcAction) && (0 == strcmp(pcAction, "expired")))
  {
    iResumeRc = DM_TIMEOUT;
  }
  else if ((NULL != pcAction) && (0 == strcmp(pcAction, "cancel")))
  {
    iResumeRc = DM_CANCELLED;
  }
  if (NULL != stSnap.pfResume)
    stSnap.pfResume(iResumeRc, eDec, ('\0' != acGrantID[0]) ? acGrantID : NULL, stSnap.pvUser);
}

void gate_vault_card_cancel_conn(dm_in uint64 u64McpConnID)
{
  uint32 u32I = 0u;
  bf_vault_wait_slot_st astDrops[BF_VAULT_APPROVAL_WAIT_MAX];
  uint32 u32Cnt = 0u;

  if ((DM_FALSE == g_stVaultCardMgr.bLockReady) || (0u == u64McpConnID))
    return;
  memset(astDrops, 0, sizeof(astDrops));
  dm_mutex_lock(&g_stVaultCardMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_APPROVAL_WAIT_MAX; u32I++)
  {
    bf_vault_wait_slot_st *pstS = &g_stVaultCardMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (pstS->u64McpConnID == u64McpConnID))
    {
      astDrops[u32Cnt++] = *pstS;
      memset(pstS, 0, sizeof(*pstS));
      pstS->u64Gen = ++g_stVaultCardMgr.u64NextGen;
    }
  }
  dm_mutex_unlock(&g_stVaultCardMgr.stLock);

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ('\0' != astDrops[u32I].acTodoID[0])
      (void)gate_todo_cancel(astDrops[u32I].acTodoID, "mcp_disconnected");
    if (NULL != astDrops[u32I].pfResume)
      astDrops[u32I].pfResume(DM_CANCELLED, BF_VAULT_DEC_DENY, NULL, astDrops[u32I].pvUser);
  }
}

uint32 gate_vault_card_sweep_timeouts(dm_in int64 i64NowMs)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;
  int64 i64Now = (i64NowMs > 0) ? i64NowMs : bf_now_utc_ms();
  bf_vault_wait_slot_st astExp[BF_VAULT_APPROVAL_WAIT_MAX];

  if (DM_FALSE == g_stVaultCardMgr.bLockReady)
    return 0u;
  memset(astExp, 0, sizeof(astExp));
  dm_mutex_lock(&g_stVaultCardMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_APPROVAL_WAIT_MAX; u32I++)
  {
    bf_vault_wait_slot_st *pstS = &g_stVaultCardMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (pstS->i64ExpireAtMs > 0) && (i64Now > pstS->i64ExpireAtMs))
    {
      astExp[u32Cnt++] = *pstS;
      memset(pstS, 0, sizeof(*pstS));
      pstS->u64Gen = ++g_stVaultCardMgr.u64NextGen;
    }
  }
  dm_mutex_unlock(&g_stVaultCardMgr.stLock);

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ('\0' != astExp[u32I].acTodoID[0])
      (void)gate_todo_cancel(astExp[u32I].acTodoID, "vault_card_timeout");
    if (NULL != astExp[u32I].pfResume)
      astExp[u32I].pfResume(DM_TIMEOUT, BF_VAULT_DEC_DENY, NULL, astExp[u32I].pvUser);
  }
  return u32Cnt;
}

uint32 gate_vault_card_active_count(void)
{
  uint32 u32I = 0u;
  uint32 u32Cnt = 0u;

  if (DM_FALSE == g_stVaultCardMgr.bLockReady)
    return 0u;
  dm_mutex_lock(&g_stVaultCardMgr.stLock);
  for (u32I = 0u; u32I < BF_VAULT_APPROVAL_WAIT_MAX; u32I++)
  {
    if (DM_TRUE == g_stVaultCardMgr.astSlots[u32I].bUsed)
      u32Cnt++;
  }
  dm_mutex_unlock(&g_stVaultCardMgr.stLock);
  return u32Cnt;
}
