/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_task_fwd.c
 * @brief   P2-W2-2: Follower -> Primary task RPC forwarders (6147 task.submit
 *          & extracted 6158 task.schedule.delete via bf_svc_sync_rpc_call_primary).
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.task.fwd"

#include "bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/sync/bf_svc_sync.h"

#include <string.h>

#define BF_RPC_TASK_FWD_TMO_MS 12000u

typedef struct bf__task_submit_fwd_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  int64 i64TaskID;
  char acTaskUID[BF_TASK_UID_CAP];
  char acProjUID[BF_TASK_UID_CAP];
  char *pcNote;
  char *pcMetrics;
  char *pcBlind;
} bf__task_submit_fwd_ctx_st;

static void bf__task_sfwd_free(dm_io bf__task_submit_fwd_ctx_st *pstF)
{
  if (NULL == pstF)
    return;
  if (NULL != pstF->pcNote)
    dm_free_tag(pstF->pcNote);
  if (NULL != pstF->pcMetrics)
    dm_free_tag(pstF->pcMetrics);
  if (NULL != pstF->pcBlind)
    dm_free_tag(pstF->pcBlind);
  dm_free_tag(pstF);
}

static void bf__task_sfwd_on_resp(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen,
                                  dm_io void *pvUser)
{
  bf__task_submit_fwd_ctx_st *pstF = (bf__task_submit_fwd_ctx_st *)pvUser;
  if (NULL == pstF)
    return;
  if ((DM_OK == iRc) && (NULL != pcResp) && (uLen > 0u))
    bf__rpc_emit_done(pstF->pfDone, pstF->pvUser, DM_OK, pcResp, uLen);
  else if (DM_OK == iRc)
    bf__rpc_emit_ok(pstF->pfDone, pstF->pvUser);
  else
    bf__rpc_emit_err(pstF->pfDone, pstF->pvUser, iRc, NULL);
  bf__task_sfwd_free(pstF);
}

static void bf__task_sfwd_send(dm_io bf__task_submit_fwd_ctx_st *pstF)
{
  bf_jbuf_st stB;
  bool_t bComma = DM_FALSE;
  int iRc = DM_OK;

  bf__jbuf_init(&stB, 384u);
  bf__jbuf_append(&stB, "{");
  if (pstF->i64TaskID > 0)
  {
    bf__jbuf_kv_i64(&stB, bComma, "task_id", pstF->i64TaskID);
    bComma = DM_TRUE;
  }
  if ('\0' != pstF->acTaskUID[0])
  {
    bf__jbuf_kv_str(&stB, bComma, "task_uid", pstF->acTaskUID);
    bComma = DM_TRUE;
  }
  if ('\0' != pstF->acProjUID[0])
  {
    bf__jbuf_kv_str(&stB, bComma, "proj_uid", pstF->acProjUID);
    bComma = DM_TRUE;
  }
  if (NULL != pstF->pcNote)
  {
    bf__jbuf_kv_str(&stB, bComma, "note", pstF->pcNote);
    bComma = DM_TRUE;
  }
  if (NULL != pstF->pcMetrics)
  {
    bf__jbuf_append(&stB, bComma ? ",\"raw_metrics\":" : "\"raw_metrics\":");
    bf__jbuf_append(&stB, pstF->pcMetrics);
    bComma = DM_TRUE;
  }
  if (NULL != pstF->pcBlind)
  {
    bf__jbuf_append(&stB, bComma ? ",\"blindspots\":" : "\"blindspots\":");
    bf__jbuf_append(&stB, pstF->pcBlind);
  }
  bf__jbuf_append(&stB, "}");
  if ((DM_TRUE == stB.bOom) || (NULL == stB.pcBuf))
  {
    bf__jbuf_fini(&stB);
    bf__rpc_emit_err(pstF->pfDone, pstF->pvUser, DM_ALLOC, "oom");
    bf__task_sfwd_free(pstF);
    return;
  }
  iRc = bf_svc_sync_rpc_call_primary(BF_RPC_TASK_SUBMIT, 0u, stB.pcBuf, stB.uLen,
                                     BF_RPC_TASK_FWD_TMO_MS, bf__task_sfwd_on_resp, pstF);
  bf__jbuf_fini(&stB);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstF->pfDone, pstF->pvUser, iRc, NULL);
    bf__task_sfwd_free(pstF);
  }
}

static void bf__task_sfwd_on_uid(dm_in int iRc, dm_in const char *pcTU, dm_in const char *pcPU,
                                 dm_io void *pvUser)
{
  bf__task_submit_fwd_ctx_st *pstF = (bf__task_submit_fwd_ctx_st *)pvUser;
  if (NULL == pstF)
    return;
  if (DM_OK == iRc)
  {
    if (('\0' == pstF->acTaskUID[0]) && (NULL != pcTU) && ('\0' != pcTU[0]))
      bf_str_copy(pstF->acTaskUID, sizeof(pstF->acTaskUID), pcTU);
    if (('\0' == pstF->acProjUID[0]) && (NULL != pcPU) && ('\0' != pcPU[0]))
      bf_str_copy(pstF->acProjUID, sizeof(pstF->acProjUID), pcPU);
  }
  bf__task_sfwd_send(pstF);
}

int bf__task_submit_try_fwd_primary(dm_in const bf_task_ref_st *pstRef, dm_in const char *pcNote,
                                    dm_in const char *pcMetrics, dm_in const char *pcBlind,
                                    dm_io bf__rpc_async_wrap_st *pstW, dm_out bool_t *pbHandledOut)
{
  bf_cluster_status_st stCl;
  char acPrimaryDev[BF_CLUSTER_DEV_ID_CAP];
  bf__task_submit_fwd_ctx_st *pstF = NULL;

  *pbHandledOut = DM_FALSE;
  memset(&stCl, 0, sizeof(stCl));
  if ((DM_OK != bf_cluster_status_get(&stCl)) || (BF_CROLE_STANDALONE == stCl.eRole) ||
      (BF_CROLE_PRIMARY == stCl.eRole))
    return DM_OK;
  *pbHandledOut = DM_TRUE;
  if ((DM_FALSE == bf_svc_sync_rpc_resolve_primary(acPrimaryDev, sizeof(acPrimaryDev))) ||
      (DM_FALSE == bf_svc_sync_has_authed_peer(acPrimaryDev)))
    return BF_CLUSTER_E_DEVICE_OFFLINE;
  pstF = (bf__task_submit_fwd_ctx_st *)dm_calloc_tag(1u, sizeof(*pstF), BF_RPC_MEM_TAG);
  if (NULL == pstF)
    return DM_ALLOC;
  pstF->pfDone = pstW->pfDone;
  pstF->pvUser = pstW->pvUser;
  pstF->i64TaskID = pstRef->i64TaskID;
  if ((NULL != pstRef->pcTaskUID) && ('\0' != pstRef->pcTaskUID[0]))
    bf_str_copy(pstF->acTaskUID, sizeof(pstF->acTaskUID), pstRef->pcTaskUID);
  if ((NULL != pstRef->pcProjUIDOpt) && ('\0' != pstRef->pcProjUIDOpt[0]))
    bf_str_copy(pstF->acProjUID, sizeof(pstF->acProjUID), pstRef->pcProjUIDOpt);
  if (NULL != pcNote)
  {
    size_t uN = strlen(pcNote);
    pstF->pcNote = (char *)dm_malloc_tag(uN + 1u, BF_RPC_MEM_TAG);
    if (NULL == pstF->pcNote)
    {
      bf__task_sfwd_free(pstF);
      return DM_ALLOC;
    }
    memcpy(pstF->pcNote, pcNote, uN + 1u);
  }
  if (NULL != pcMetrics)
  {
    size_t uM = strlen(pcMetrics);
    pstF->pcMetrics = (char *)dm_malloc_tag(uM + 1u, BF_RPC_MEM_TAG);
    if (NULL == pstF->pcMetrics)
    {
      bf__task_sfwd_free(pstF);
      return DM_ALLOC;
    }
    memcpy(pstF->pcMetrics, pcMetrics, uM + 1u);
  }
  if (NULL != pcBlind)
  {
    size_t uB = strlen(pcBlind);
    pstF->pcBlind = (char *)dm_malloc_tag(uB + 1u, BF_RPC_MEM_TAG);
    if (NULL == pstF->pcBlind)
    {
      bf__task_sfwd_free(pstF);
      return DM_ALLOC;
    }
    memcpy(pstF->pcBlind, pcBlind, uB + 1u);
  }
  dm_free_tag(pstW);
  if (('\0' == pstF->acTaskUID[0]) && (pstF->i64TaskID > 0))
  {
    if (DM_OK != bf_task_lookup_uid_async(pstF->i64TaskID, 0, bf__task_sfwd_on_uid, pstF))
      bf__task_sfwd_send(pstF);
    return DM_OK;
  }
  bf__task_sfwd_send(pstF);
  return DM_OK;
}

typedef struct bf__task_sdel_fwd_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  int64 i64ReqID;
  int64 i64LocalID;
  int64 i64ProjID;
  char acSchedUID[BF_TASK_UID_CAP];
  char acProjUID[BF_TASK_UID_CAP];
} bf__task_sdel_fwd_ctx_st;

static void bf__sdel_emit_rc(dm_in int iRc, dm_io void *pvUser, dm_in bool_t bOkOnNotFound)
{
  bf__task_sdel_fwd_ctx_st *pstF = (bf__task_sdel_fwd_ctx_st *)pvUser;
  if (NULL == pstF)
    return;
  if ((DM_OK == iRc) || ((DM_TRUE == bOkOnNotFound) && (BF_TASK_E_NOT_FOUND == iRc)))
    bf__rpc_emit_ok(pstF->pfDone, pstF->pvUser);
  else
    bf__rpc_emit_err(pstF->pfDone, pstF->pvUser, iRc, NULL);
  dm_free_tag(pstF);
}

static void bf__sdel_on_local(dm_in int iRc, dm_io void *pvU)
{
  bf__sdel_emit_rc(iRc, pvU, DM_TRUE);
}

static void bf__sdel_on_fb(dm_in int iRc, dm_io void *pvU)
{
  bf__sdel_emit_rc(iRc, pvU, DM_FALSE);
}

static void bf__sdel_fallback_local(dm_io bf__task_sdel_fwd_ctx_st *pstF)
{
  int64 i64ID = (pstF->i64LocalID > 0) ? pstF->i64LocalID : pstF->i64ReqID;
  int iRc = bf_task_schedule_delete_ex(
      i64ID, ('\0' != pstF->acSchedUID[0]) ? pstF->acSchedUID : NULL, pstF->i64ProjID,
      ('\0' != pstF->acProjUID[0]) ? pstF->acProjUID : NULL, bf__sdel_on_fb, pstF);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstF->pfDone, pstF->pvUser, iRc, NULL);
    dm_free_tag(pstF);
  }
}

static void bf__sdel_on_resp(dm_in int iRc, dm_in const char *pcR, dm_in size_t uL, dm_io void *pvU)
{
  bf__task_sdel_fwd_ctx_st *pstF = (bf__task_sdel_fwd_ctx_st *)pvU;
  (void)pcR;
  (void)uL;
  if (NULL == pstF)
    return;
  if (DM_OK == iRc)
  {
    const char *pcU = ('\0' != pstF->acSchedUID[0]) ? pstF->acSchedUID : NULL;
    if (((pstF->i64LocalID > 0) || (NULL != pcU)) &&
        (DM_OK ==
         bf_task_schedule_delete_ex(pstF->i64LocalID, pcU, 0, NULL, bf__sdel_on_local, pstF)))
      return;
    bf__rpc_emit_ok(pstF->pfDone, pstF->pvUser);
    dm_free_tag(pstF);
    return;
  }
  if ((DM_TIMEOUT == iRc) || (BF_CLUSTER_E_DEVICE_OFFLINE == iRc))
  {
    bf__sdel_fallback_local(pstF);
    return;
  }
  bf__rpc_emit_err(pstF->pfDone, pstF->pvUser, iRc, NULL);
  dm_free_tag(pstF);
}

static void bf__sdel_on_lookup(dm_in int iRc, dm_in int64 i64FID, dm_in const char *pcFUID,
                               dm_in int64 i64FPID, dm_in const char *pcFPUID, dm_io void *pvU)
{
  bf__task_sdel_fwd_ctx_st *pstF = (bf__task_sdel_fwd_ctx_st *)pvU;
  bf_jbuf_st stB;
  bool_t bComma = DM_FALSE;
  int iSendRc = DM_OK;
  (void)i64FPID;
  if (NULL == pstF)
    return;
  if (DM_OK == iRc)
    pstF->i64LocalID = i64FID;
  if (('\0' == pstF->acSchedUID[0]) && (NULL != pcFUID) && ('\0' != pcFUID[0]))
    bf_str_copy(pstF->acSchedUID, sizeof(pstF->acSchedUID), pcFUID);
  if (('\0' == pstF->acProjUID[0]) && (NULL != pcFPUID) && ('\0' != pcFPUID[0]))
    bf_str_copy(pstF->acProjUID, sizeof(pstF->acProjUID), pcFPUID);
  bf__jbuf_init(&stB, 192u);
  bf__jbuf_append(&stB, "{");
  if ('\0' != pstF->acSchedUID[0])
    bf__jbuf_kv_str(&stB, bComma, "sched_uid", pstF->acSchedUID);
  else
    bf__jbuf_kv_i64(&stB, bComma, "id", pstF->i64ReqID);
  bComma = DM_TRUE;
  if ('\0' != pstF->acProjUID[0])
    bf__jbuf_kv_str(&stB, bComma, "proj_uid", pstF->acProjUID);
  bf__jbuf_append(&stB, "}");
  if ((DM_TRUE == stB.bOom) || (NULL == stB.pcBuf))
  {
    bf__jbuf_fini(&stB);
    bf__rpc_emit_err(pstF->pfDone, pstF->pvUser, DM_ALLOC, "oom");
    dm_free_tag(pstF);
    return;
  }
  iSendRc = bf_svc_sync_rpc_call_primary(BF_RPC_TASK_SCHEDULE_DELETE, 0u, stB.pcBuf, stB.uLen,
                                         BF_RPC_TASK_FWD_TMO_MS, bf__sdel_on_resp, pstF);
  bf__jbuf_fini(&stB);
  if (DM_OK != iSendRc)
    bf__sdel_fallback_local(pstF);
}

int bf__task_handle_sched_delete_fwd(dm_in const dm_json_val_t *pstRoot,
                                     dm_io bf__rpc_async_wrap_st *pstW,
                                     dm_in bf_task_op_cb pfLocalRc)
{
  int64 i64ID = dm_json_int(pstRoot, "/id", dm_json_int(pstRoot, "/schedule_id", 0));
  const char *pcUID = dm_json_str(pstRoot, "/sched_uid", NULL);
  int64 i64PID = dm_json_int(pstRoot, "/proj_id", 0);
  const char *pcPUID = dm_json_str(pstRoot, "/proj_uid", NULL);
  bool_t bHasUID = ((NULL != pcUID) && ('\0' != pcUID[0])) ? DM_TRUE : DM_FALSE;
  char acPrimaryDev[BF_CLUSTER_DEV_ID_CAP];

  if ((i64ID <= 0) && (DM_FALSE == bHasUID))
    return DM_INVALID;
  if ((DM_TRUE == bf_svc_sync_rpc_resolve_primary(acPrimaryDev, sizeof(acPrimaryDev))) &&
      (DM_TRUE == bf_svc_sync_has_authed_peer(acPrimaryDev)))
  {
    bf__task_sdel_fwd_ctx_st *pstF =
        (bf__task_sdel_fwd_ctx_st *)dm_calloc_tag(1u, sizeof(*pstF), BF_RPC_MEM_TAG);
    int iRc = DM_OK;
    if (NULL == pstF)
      return DM_ALLOC;
    pstF->pfDone = pstW->pfDone;
    pstF->pvUser = pstW->pvUser;
    pstF->i64ReqID = i64ID;
    pstF->i64ProjID = i64PID;
    if (DM_TRUE == bHasUID)
      bf_str_copy(pstF->acSchedUID, sizeof(pstF->acSchedUID), pcUID);
    if ((NULL != pcPUID) && ('\0' != pcPUID[0]))
      bf_str_copy(pstF->acProjUID, sizeof(pstF->acProjUID), pcPUID);
    dm_free_tag(pstW);
    iRc = bf_task_sched_lookup_uid_async(i64ID, (DM_TRUE == bHasUID) ? pcUID : NULL, i64PID,
                                         bf__sdel_on_lookup, pstF);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pstF->pfDone, pstF->pvUser, iRc, NULL);
      dm_free_tag(pstF);
    }
    return DM_OK;
  }
  return bf_task_schedule_delete_ex(i64ID, (DM_TRUE == bHasUID) ? pcUID : NULL, i64PID, pcPUID,
                                    pfLocalRc, pstW);
}

/* ======================== T4-ISS-06 / BF-1111: 6160 task.utilization.whitelist.set =============
 */

typedef struct bf__task_util_wl_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  int64 i64ProjID;
  int64 i64ExpectedUpd;
  char acProjUID[BF_WS_UID_CAP];
  bf_ws_util_whitelist_st stWl;
  char *pcRawResp;
  size_t uRawRespLen;
} bf__task_util_wl_ctx_st;

static void bf__task_util_wl_ctx_free(dm_io bf__task_util_wl_ctx_st *pstC)
{
  if (NULL == pstC)
    return;
  if (NULL != pstC->pcRawResp)
    dm_free_tag(pstC->pcRawResp);
  dm_free_tag(pstC);
}

static bool_t bf__task_util_wl_rewrite_resp(dm_in const char *pcRaw, dm_in size_t uRawLen,
                                            dm_in int64 i64LocalProjID,
                                            dm_in const bf_ws_util_whitelist_st *pstLocalWl,
                                            dm_out char **ppcOut, dm_out size_t *puOutLen)
{
  dm_json_doc_t *pstDoc = NULL;
  dm_json_mut_doc_t *pstMut = NULL;
  dm_json_mut_val_t *pstRoot = NULL;
  const dm_json_val_t *pstOrigRoot = NULL;
  const dm_json_val_t *pstOrigUtil = NULL;
  dm_json_mut_val_t *pstNewUtil = NULL;
  dm_json_mut_val_t *pstNewIds = NULL;
  dm_json_obj_iter_st stIt;
  const char *pcKey = NULL;
  size_t uKeyLen = 0u;
  const dm_json_val_t *pstVal = NULL;
  uint32 u32I = 0u;

  *ppcOut = NULL;
  *puOutLen = 0u;
  pstDoc = dm_json_read(pcRaw, uRawLen, 65536u, NULL);
  if (NULL == pstDoc)
    return DM_FALSE;
  pstOrigRoot = dm_json_doc_root(pstDoc);
  pstMut = dm_json_mut_new(DM_FALSE);
  if ((NULL == pstOrigRoot) || (DM_JSON_OBJ != dm_json_val_type(pstOrigRoot)) || (NULL == pstMut))
  {
    dm_json_mut_free(pstMut);
    dm_json_doc_free(pstDoc);
    return DM_FALSE;
  }
  pstRoot = dm_json_mut_copy(pstMut, pstOrigRoot);
  if (NULL == pstRoot)
  {
    dm_json_mut_free(pstMut);
    dm_json_doc_free(pstDoc);
    return DM_FALSE;
  }
  dm_json_mut_set_root(pstMut, pstRoot);
  (void)dm_json_mut_obj_put(pstMut, pstRoot, "proj_id", dm_json_mut_int(pstMut, i64LocalProjID));
  if ('\0' != pstLocalWl->acProjUID[0])
  {
    (void)dm_json_mut_obj_put(
        pstMut, pstRoot, "proj_uid",
        dm_json_mut_strn(pstMut, pstLocalWl->acProjUID, strlen(pstLocalWl->acProjUID)));
  }
  pstOrigUtil = dm_json_obj_get(pstOrigRoot, "utilization");
  if ((NULL != pstOrigUtil) && (DM_JSON_OBJ == dm_json_val_type(pstOrigUtil)))
  {
    pstNewUtil = dm_json_mut_obj(pstMut);
    pstNewIds = dm_json_mut_arr(pstMut);
    if ((NULL != pstNewUtil) && (NULL != pstNewIds))
    {
      for (u32I = 0u; u32I < pstLocalWl->u32ExcludedBotCount; u32I++)
        (void)dm_json_mut_arr_add(pstNewIds,
                                  dm_json_mut_int(pstMut, pstLocalWl->ai64ExcludedBotIDs[u32I]));
      dm_json_obj_iter_init(pstOrigUtil, &stIt);
      while (DM_TRUE == dm_json_obj_iter_next(&stIt, &pcKey, &uKeyLen, &pstVal))
      {
        char acK[64];
        if ((NULL == pcKey) || (uKeyLen >= sizeof(acK)))
          continue;
        memcpy(acK, pcKey, uKeyLen);
        acK[uKeyLen] = '\0';
        if (0 == strcmp(acK, "excluded_bot_ids"))
          (void)dm_json_mut_obj_put(pstMut, pstNewUtil, acK, pstNewIds);
        else
          (void)dm_json_mut_obj_put(pstMut, pstNewUtil, acK, dm_json_mut_copy(pstMut, pstVal));
      }
      (void)dm_json_mut_obj_put(pstMut, pstRoot, "utilization", pstNewUtil);
    }
  }
  *ppcOut = dm_json_write(pstMut, puOutLen);
  dm_json_mut_free(pstMut);
  dm_json_doc_free(pstDoc);
  return (NULL != *ppcOut) ? DM_TRUE : DM_FALSE;
}

static void bf__task_util_wl_on_fwd_remap(dm_in int iRc, dm_in int64 i64LocalProjID,
                                          dm_in const bf_ws_util_whitelist_st *pstLocalWl,
                                          dm_io void *pvUser)
{
  bf__task_util_wl_ctx_st *pstC = (bf__task_util_wl_ctx_st *)pvUser;
  char *pcRewritten = NULL;
  size_t uRewrittenLen = 0u;

  if (NULL == pstC)
    return;
  if ((DM_OK == iRc) && (NULL != pstLocalWl) && (NULL != pstC->pcRawResp) &&
      (DM_TRUE == bf__task_util_wl_rewrite_resp(pstC->pcRawResp, pstC->uRawRespLen, i64LocalProjID,
                                                pstLocalWl, &pcRewritten, &uRewrittenLen)))
  {
    bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, DM_OK, pcRewritten, uRewrittenLen);
    dm_json_free(pcRewritten);
  }
  else if (NULL != pstC->pcRawResp)
  {
    bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, DM_OK, pstC->pcRawResp, pstC->uRawRespLen);
  }
  else
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
  }
  bf__task_util_wl_ctx_free(pstC);
}

static void bf__task_util_wl_on_fwd_resp(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen,
                                         dm_io void *pvUser)
{
  bf__task_util_wl_ctx_st *pstC = (bf__task_util_wl_ctx_st *)pvUser;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const dm_json_val_t *pstUids = NULL;
  const char *pcRespProjUid = NULL;
  bf_ws_util_whitelist_st stUids;
  size_t uI = 0u;

  if (NULL == pstC)
    return;
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    bf__task_util_wl_ctx_free(pstC);
    return;
  }
  if ((NULL == pcResp) || (0u == uLen))
  {
    bf__rpc_emit_ok(pstC->pfDone, pstC->pvUser);
    bf__task_util_wl_ctx_free(pstC);
    return;
  }
  pstDoc = dm_json_read(pcResp, uLen, 65536u, NULL);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, DM_OK, pcResp, uLen);
    bf__task_util_wl_ctx_free(pstC);
    return;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  memset(&stUids, 0, sizeof(stUids));
  stUids.bHasExcludedBotUIDs = DM_TRUE;
  pcRespProjUid = dm_json_str(pstRoot, "/proj_uid", pstC->acProjUID);
  pstUids = dm_json_obj_get(pstRoot, "excluded_bot_uids");
  if ((NULL != pstUids) && (DM_JSON_ARR == dm_json_val_type(pstUids)))
  {
    size_t uCnt = dm_json_arr_size(pstUids);
    for (uI = 0u; (uI < uCnt) && (stUids.u32ExcludedBotUIDCount < BF_WS_UTIL_EXCL_BOTS_MAX); uI++)
    {
      const dm_json_val_t *pstIt = dm_json_arr_get(pstUids, uI);
      const char *pcS = (NULL != pstIt) ? dm_json_val_str(pstIt, NULL) : NULL;
      if ((NULL != pcS) && ('\0' != pcS[0]))
        bf_str_copy(stUids.aacExcludedBotUIDs[stUids.u32ExcludedBotUIDCount++], BF_WS_UID_CAP, pcS);
    }
  }
  pstC->pcRawResp = (char *)dm_malloc_tag(uLen + 1u, BF_RPC_MEM_TAG);
  if (NULL != pstC->pcRawResp)
  {
    memcpy(pstC->pcRawResp, pcResp, uLen);
    pstC->pcRawResp[uLen] = '\0';
    pstC->uRawRespLen = uLen;
  }
  {
    char acProjUidCopy[BF_WS_UID_CAP];
    bf_str_copy(acProjUidCopy, sizeof(acProjUidCopy),
                ((NULL != pcRespProjUid) && ('\0' != pcRespProjUid[0])) ? pcRespProjUid
                                                                        : pstC->acProjUID);
    dm_json_doc_free(pstDoc);
    if ((NULL == pstC->pcRawResp) ||
        (DM_OK != bf_ws_util_whitelist_remap_uids_async(pstC->i64ProjID, acProjUidCopy, &stUids,
                                                        bf__task_util_wl_on_fwd_remap, pstC)))
    {
      bf__rpc_emit_done(pstC->pfDone, pstC->pvUser, DM_OK, pcResp, uLen);
      bf__task_util_wl_ctx_free(pstC);
    }
  }
}

static void bf__task_util_wl_on_util(dm_in int iRc, dm_in const char *pcUtilJson, dm_in size_t uLen,
                                     dm_io void *pvUser)
{
  bf__task_util_wl_ctx_st *pstC = (bf__task_util_wl_ctx_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32I = 0u;

  if (NULL == pstC)
    return;
  if ((DM_OK != iRc) || (NULL == pcUtilJson) || (0u == uLen))
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    bf__task_util_wl_ctx_free(pstC);
    return;
  }
  bf__jbuf_init(&stB, uLen + 256u);
  bf__jbuf_append(&stB, "{\"ok\":true,\"proj_id\":");
  (void)bf_jbuf_append_i64(&stB, pstC->i64ProjID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "proj_uid", pstC->acProjUID);
  bf__jbuf_append(&stB, ",\"excluded_bot_uids\":[");
  for (u32I = 0u; u32I < pstC->stWl.u32ExcludedBotUIDCount; u32I++)
  {
    if (u32I > 0u)
      bf__jbuf_append(&stB, ",");
    (void)bf_jbuf_append_json_str(&stB, pstC->stWl.aacExcludedBotUIDs[u32I]);
  }
  bf__jbuf_append(&stB, "],\"utilization\":");
  bf__jbuf_append(&stB, pcUtilJson);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  bf__task_util_wl_ctx_free(pstC);
}

static void bf__task_util_wl_on_set(dm_in int iRc, dm_in int64 i64ProjID,
                                    dm_in const bf_ws_util_whitelist_st *pstWl, dm_io void *pvUser)
{
  bf__task_util_wl_ctx_st *pstC = (bf__task_util_wl_ctx_st *)pvUser;
  if (NULL == pstC)
    return;
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    bf__task_util_wl_ctx_free(pstC);
    return;
  }
  pstC->i64ProjID = i64ProjID;
  if (NULL != pstWl)
  {
    pstC->stWl = *pstWl;
    bf_str_copy(pstC->acProjUID, sizeof(pstC->acProjUID), pstWl->acProjUID);
  }
  iRc = bf_chat_proj_utilization_emit_async(i64ProjID, DM_TRUE, bf__task_util_wl_on_util, pstC);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    bf__task_util_wl_ctx_free(pstC);
  }
}

static int bf__task_util_wl_parse(dm_in const dm_json_val_t *pstRoot,
                                  dm_out bf_ws_util_whitelist_st *pstOut)
{
  const dm_json_val_t *pstRoles = dm_json_obj_get(pstRoot, "excluded_roles");
  const dm_json_val_t *pstBots = dm_json_obj_get(pstRoot, "excluded_bot_ids");
  const dm_json_val_t *pstBotUids = dm_json_obj_get(pstRoot, "excluded_bot_uids");
  size_t uI = 0u;

  memset(pstOut, 0, sizeof(*pstOut));
  if (NULL != pstRoles)
  {
    size_t uCnt = 0u;
    if (DM_JSON_ARR != dm_json_val_type(pstRoles))
      return DM_INVALID;
    uCnt = dm_json_arr_size(pstRoles);
    if (uCnt > BF_WS_UTIL_EXCL_ROLES_MAX)
      return DM_INVALID;
    for (uI = 0u; uI < uCnt; uI++)
    {
      const dm_json_val_t *pstIt = dm_json_arr_get(pstRoles, uI);
      size_t uLen = 0u;
      const char *pcS = (NULL != pstIt) ? dm_json_val_str(pstIt, &uLen) : NULL;
      if ((NULL == pcS) || (uLen >= BF_WS_UTIL_EXCL_ROLE_CAP))
        return DM_INVALID;
      bf_str_copy(pstOut->aacExcludedRoles[pstOut->u32ExcludedRoleCount++],
                  BF_WS_UTIL_EXCL_ROLE_CAP, pcS);
    }
  }
  if (NULL != pstBots)
  {
    size_t uCnt = 0u;
    if (DM_JSON_ARR != dm_json_val_type(pstBots))
      return DM_INVALID;
    uCnt = dm_json_arr_size(pstBots);
    if (uCnt > BF_WS_UTIL_EXCL_BOTS_MAX)
      return DM_INVALID;
    for (uI = 0u; uI < uCnt; uI++)
    {
      const dm_json_val_t *pstIt = dm_json_arr_get(pstBots, uI);
      int64 i64Bid = 0;
      if ((NULL == pstIt) || (DM_TRUE != dm_json_val_int(pstIt, &i64Bid)) || (i64Bid <= 0))
        return DM_INVALID;
      pstOut->ai64ExcludedBotIDs[pstOut->u32ExcludedBotCount++] = i64Bid;
    }
  }
  if (NULL != pstBotUids)
  {
    size_t uCnt = 0u;
    if (DM_JSON_ARR != dm_json_val_type(pstBotUids))
      return DM_INVALID;
    uCnt = dm_json_arr_size(pstBotUids);
    if (uCnt > BF_WS_UTIL_EXCL_BOTS_MAX)
      return DM_INVALID;
    pstOut->bHasExcludedBotUIDs = DM_TRUE;
    for (uI = 0u; uI < uCnt; uI++)
    {
      const dm_json_val_t *pstIt = dm_json_arr_get(pstBotUids, uI);
      size_t uLen = 0u;
      const char *pcS = (NULL != pstIt) ? dm_json_val_str(pstIt, &uLen) : NULL;
      if ((NULL == pcS) || (0u == uLen) || (uLen >= BF_WS_UID_CAP))
        return DM_INVALID;
      bf_str_copy(pstOut->aacExcludedBotUIDs[pstOut->u32ExcludedBotUIDCount++], BF_WS_UID_CAP, pcS);
    }
  }
  return DM_OK;
}

static void bf__task_util_wl_on_fwd_resolve(dm_in int iRc, dm_in int64 i64LocalProjID,
                                            dm_in const bf_ws_util_whitelist_st *pstResolved,
                                            dm_io void *pvUser)
{
  bf__task_util_wl_ctx_st *pstC = (bf__task_util_wl_ctx_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32I = 0u;

  if (NULL == pstC)
    return;
  if ((DM_OK != iRc) || (NULL == pstResolved) || ('\0' == pstResolved->acProjUID[0]))
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, (DM_OK != iRc) ? iRc : DM_NOT_FOUND, NULL);
    bf__task_util_wl_ctx_free(pstC);
    return;
  }
  pstC->i64ProjID = i64LocalProjID;
  bf_str_copy(pstC->acProjUID, sizeof(pstC->acProjUID), pstResolved->acProjUID);
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{\"proj_uid\":");
  (void)bf_jbuf_append_json_str(&stB, pstResolved->acProjUID);
  bf__jbuf_append(&stB, ",\"excluded_roles\":[");
  for (u32I = 0u; u32I < pstResolved->u32ExcludedRoleCount; u32I++)
  {
    if (u32I > 0u)
      bf__jbuf_append(&stB, ",");
    (void)bf_jbuf_append_json_str(&stB, pstResolved->aacExcludedRoles[u32I]);
  }
  bf__jbuf_append(&stB, "],\"excluded_bot_uids\":[");
  for (u32I = 0u; u32I < pstResolved->u32ExcludedBotUIDCount; u32I++)
  {
    if (u32I > 0u)
      bf__jbuf_append(&stB, ",");
    (void)bf_jbuf_append_json_str(&stB, pstResolved->aacExcludedBotUIDs[u32I]);
  }
  bf__jbuf_append(&stB, "],\"expected_updated_at_ms\":");
  (void)bf_jbuf_append_i64(&stB, pstC->i64ExpectedUpd);
  bf__jbuf_append(&stB, "}");
  if ((DM_TRUE == stB.bOom) || (NULL == stB.pcBuf))
  {
    bf__jbuf_fini(&stB);
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, DM_ALLOC, NULL);
    bf__task_util_wl_ctx_free(pstC);
    return;
  }
  iRc = bf_svc_sync_rpc_call_primary(BF_RPC_TASK_UTILIZATION_WHITELIST_SET, 0u, stB.pcBuf, stB.uLen,
                                     BF_RPC_TASK_FWD_TMO_MS, bf__task_util_wl_on_fwd_resp, pstC);
  bf__jbuf_fini(&stB);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    bf__task_util_wl_ctx_free(pstC);
  }
}

static int bf__task_util_wl_fwd_primary(dm_in int64 i64ProjID, dm_in const char *pcProjUIDOpt,
                                        dm_in const bf_ws_util_whitelist_st *pstWl,
                                        dm_in int64 i64ExpectedUpd,
                                        dm_io bf__rpc_async_wrap_st *pstW)
{
  char acPrimaryDev[BF_CLUSTER_DEV_ID_CAP];
  bf__task_util_wl_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  if ((DM_FALSE == bf_svc_sync_rpc_resolve_primary(acPrimaryDev, sizeof(acPrimaryDev))) ||
      (DM_FALSE == bf_svc_sync_has_authed_peer(acPrimaryDev)))
    return BF_CLUSTER_E_DEVICE_OFFLINE;
  pstC = (bf__task_util_wl_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
    return DM_ALLOC;
  pstC->pfDone = pstW->pfDone;
  pstC->pvUser = pstW->pvUser;
  pstC->i64ProjID = i64ProjID;
  pstC->i64ExpectedUpd = i64ExpectedUpd;
  if ((NULL != pcProjUIDOpt) && ('\0' != pcProjUIDOpt[0]))
    bf_str_copy(pstC->acProjUID, sizeof(pstC->acProjUID), pcProjUIDOpt);
  dm_free_tag(pstW);
  iRc = bf_ws_util_whitelist_resolve_to_uids_async(i64ProjID, pcProjUIDOpt, pstWl,
                                                   bf__task_util_wl_on_fwd_resolve, pstC);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    bf__task_util_wl_ctx_free(pstC);
  }
  return DM_OK;
}

int bf__rpc_dispatch_task_util_wl_set(dm_in const dm_json_val_t *pstRoot,
                                      dm_io bf__rpc_async_wrap_st *pstW)
{
  int64 i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  const char *pcProjUID = dm_json_str(pstRoot, "/proj_uid", "");
  int64 i64ExpectedUpd = dm_json_int(pstRoot, "/expected_updated_at_ms", 0);
  bf_ws_util_whitelist_st stWl;
  bf_cluster_status_st stCl;
  bf__task_util_wl_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  if (((i64ProjID <= 0) && ('\0' == pcProjUID[0])) || (i64ExpectedUpd < 0))
    return DM_INVALID;
  iRc = bf__task_util_wl_parse(pstRoot, &stWl);
  if (DM_OK != iRc)
    return iRc;

  memset(&stCl, 0, sizeof(stCl));
  if ((DM_OK == bf_cluster_status_get(&stCl)) && (BF_CROLE_STANDALONE != stCl.eRole) &&
      (BF_CROLE_PRIMARY != stCl.eRole))
  {
    return bf__task_util_wl_fwd_primary(i64ProjID, pcProjUID, &stWl, i64ExpectedUpd, pstW);
  }

  pstC = (bf__task_util_wl_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
    return DM_ALLOC;
  pstC->pfDone = pstW->pfDone;
  pstC->pvUser = pstW->pvUser;
  pstC->i64ProjID = i64ProjID;
  if ('\0' != pcProjUID[0])
    bf_str_copy(pstC->acProjUID, sizeof(pstC->acProjUID), pcProjUID);
  dm_free_tag(pstW);
  iRc = bf_ws_util_whitelist_set_ex(i64ProjID, pcProjUID, &stWl, i64ExpectedUpd,
                                    bf__task_util_wl_on_set, pstC);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iRc, NULL);
    bf__task_util_wl_ctx_free(pstC);
  }
  return DM_OK;
}

/* ======================== T4-ISS-09: 6161 task.cancel ======================== */

typedef struct bf__task_cancel_fwd_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  int64 i64TaskID;
  int64 i64ProjID;
  char acTaskUID[BF_TASK_UID_CAP];
  char acProjUID[BF_TASK_UID_CAP];
  char acReason[BF_TASK_PAUSE_REASON_MAX + 1u];
} bf__task_cancel_fwd_ctx_st;

static void bf__task_on_cancel_local(dm_in int iRc, dm_in const bf_task_cancel_res_st *pstRes,
                                     dm_io void *pvUser)
{
  bf__rpc_async_wrap_st *pstW = (bf__rpc_async_wrap_st *)pvUser;
  bf_jbuf_st stB;
  if (NULL == pstW)
    return;
  if ((DM_OK != iRc) || (NULL == pstRes))
  {
    bf__rpc_emit_err(pstW->pfDone, pstW->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD, NULL);
    dm_free_tag(pstW);
    return;
  }
  bf__jbuf_init(&stB, 192u);
  bf__jbuf_append(&stB, "{\"ok\":true,\"id\":");
  (void)bf_jbuf_append_i64(&stB, pstRes->i64ID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "task_uid", pstRes->acTaskUID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "status", "CANCELLED");
  bf__jbuf_append(&stB, ",\"batch_done\":");
  bf__jbuf_append(&stB, (DM_TRUE == pstRes->bBatchDone) ? "true" : "false");
  bf__jbuf_append(&stB, ",\"already_cancelled\":");
  bf__jbuf_append(&stB, (DM_TRUE == pstRes->bAlreadyCancelled) ? "true" : "false");
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstW->pfDone, pstW->pvUser, DM_OK, &stB);
  dm_free_tag(pstW);
}

static void bf__task_cancel_on_fwd_resp(dm_in int iRc, dm_in const char *pcResp, dm_in size_t uLen,
                                        dm_io void *pvUser)
{
  bf__task_cancel_fwd_ctx_st *pstF = (bf__task_cancel_fwd_ctx_st *)pvUser;
  if (NULL == pstF)
    return;
  if ((DM_OK == iRc) && (NULL != pcResp) && (uLen > 0u))
    bf__rpc_emit_done(pstF->pfDone, pstF->pvUser, DM_OK, pcResp, uLen);
  else if (DM_OK == iRc)
    bf__rpc_emit_ok(pstF->pfDone, pstF->pvUser);
  else
    bf__rpc_emit_err(pstF->pfDone, pstF->pvUser, iRc, NULL);
  dm_free_tag(pstF);
}

static void bf__task_cancel_send_fwd(dm_io bf__task_cancel_fwd_ctx_st *pstF)
{
  bf_jbuf_st stB;
  bool_t bComma = DM_FALSE;
  int iRc = DM_OK;
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{");
  if ('\0' != pstF->acTaskUID[0])
    bf__jbuf_kv_str(&stB, bComma, "task_uid", pstF->acTaskUID);
  else
    bf__jbuf_kv_i64(&stB, bComma, "id", pstF->i64TaskID);
  bComma = DM_TRUE;
  if ('\0' != pstF->acProjUID[0])
    bf__jbuf_kv_str(&stB, bComma, "proj_uid", pstF->acProjUID);
  bf__jbuf_kv_str(&stB, bComma, "reason", pstF->acReason);
  bf__jbuf_append(&stB, "}");
  if ((DM_TRUE == stB.bOom) || (NULL == stB.pcBuf))
  {
    bf__jbuf_fini(&stB);
    bf__rpc_emit_err(pstF->pfDone, pstF->pvUser, DM_ALLOC, "oom");
    dm_free_tag(pstF);
    return;
  }
  iRc = bf_svc_sync_rpc_call_primary(BF_RPC_TASK_CANCEL, 0u, stB.pcBuf, stB.uLen,
                                     BF_RPC_TASK_FWD_TMO_MS, bf__task_cancel_on_fwd_resp, pstF);
  bf__jbuf_fini(&stB);
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pstF->pfDone, pstF->pvUser, iRc, NULL);
    dm_free_tag(pstF);
  }
}

static void bf__task_cancel_on_uid(dm_in int iRc, dm_in const char *pcTUID,
                                   dm_in const char *pcPUID, dm_io void *pvUser)
{
  bf__task_cancel_fwd_ctx_st *pstF = (bf__task_cancel_fwd_ctx_st *)pvUser;
  if (NULL == pstF)
    return;
  if ((DM_OK == iRc) && ('\0' == pstF->acTaskUID[0]) && (NULL != pcTUID) && ('\0' != pcTUID[0]))
    bf_str_copy(pstF->acTaskUID, sizeof(pstF->acTaskUID), pcTUID);
  if ((DM_OK == iRc) && ('\0' == pstF->acProjUID[0]) && (NULL != pcPUID) && ('\0' != pcPUID[0]))
    bf_str_copy(pstF->acProjUID, sizeof(pstF->acProjUID), pcPUID);
  bf__task_cancel_send_fwd(pstF);
}

int bf__rpc_dispatch_task_cancel(dm_in const dm_json_val_t *pstRoot,
                                 dm_io bf__rpc_async_wrap_st *pstW)
{
  int64 i64ID = dm_json_int(pstRoot, "/id", dm_json_int(pstRoot, "/task_id", 0));
  const char *pcUID = dm_json_str(pstRoot, "/task_uid", NULL);
  int64 i64PID = dm_json_int(pstRoot, "/proj_id", 0);
  const char *pcPUID = dm_json_str(pstRoot, "/proj_uid", NULL);
  const char *pcReason = dm_json_str(pstRoot, "/reason", NULL);
  bool_t bHasUID = ((NULL != pcUID) && ('\0' != pcUID[0])) ? DM_TRUE : DM_FALSE;
  bf_cluster_status_st stCl;
  char acPrimaryDev[BF_CLUSTER_DEV_ID_CAP];
  size_t uRLen = 0u;

  if (((i64ID <= 0) && (DM_FALSE == bHasUID)) || (NULL == pcReason))
    return DM_INVALID;
  uRLen = strlen(pcReason);
  if ((0u == uRLen) || (uRLen > BF_TASK_PAUSE_REASON_MAX))
    return (uRLen > BF_TASK_PAUSE_REASON_MAX) ? DM_OVERFLOW : DM_INVALID;

  memset(&stCl, 0, sizeof(stCl));
  if ((DM_OK == bf_cluster_status_get(&stCl)) && (BF_CROLE_STANDALONE != stCl.eRole) &&
      (BF_CROLE_PRIMARY != stCl.eRole))
  {
    bf__task_cancel_fwd_ctx_st *pstF = NULL;
    if ((DM_FALSE == bf_svc_sync_rpc_resolve_primary(acPrimaryDev, sizeof(acPrimaryDev))) ||
        (DM_FALSE == bf_svc_sync_has_authed_peer(acPrimaryDev)))
      return BF_CLUSTER_E_DEVICE_OFFLINE;
    pstF = (bf__task_cancel_fwd_ctx_st *)dm_calloc_tag(1u, sizeof(*pstF), BF_RPC_MEM_TAG);
    if (NULL == pstF)
      return DM_ALLOC;
    pstF->pfDone = pstW->pfDone;
    pstF->pvUser = pstW->pvUser;
    pstF->i64TaskID = i64ID;
    pstF->i64ProjID = i64PID;
    if (DM_TRUE == bHasUID)
      bf_str_copy(pstF->acTaskUID, sizeof(pstF->acTaskUID), pcUID);
    if ((NULL != pcPUID) && ('\0' != pcPUID[0]))
      bf_str_copy(pstF->acProjUID, sizeof(pstF->acProjUID), pcPUID);
    bf_str_copy(pstF->acReason, sizeof(pstF->acReason), pcReason);
    dm_free_tag(pstW);
    if ((DM_FALSE == bHasUID) || ((i64PID > 0) && ('\0' == pstF->acProjUID[0])))
    {
      if (DM_OK == bf_task_lookup_uid_async((DM_TRUE == bHasUID) ? 0 : i64ID, i64PID,
                                            bf__task_cancel_on_uid, pstF))
        return DM_OK;
    }
    bf__task_cancel_send_fwd(pstF);
    return DM_OK;
  }

  {
    bf_task_ref_st stRef = {i64ID, (DM_TRUE == bHasUID) ? pcUID : NULL, pcPUID, i64PID};
    return bf_task_cancel_ex(&stRef, pcReason, bf__task_on_cancel_local, pstW);
  }
}
