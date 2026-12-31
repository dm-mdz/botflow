/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_cua_mgr.c
 * @brief   BF-761 L4 Local RPC 5714 (tool.cua.status) 与 5715 (tool.cua.upgrade)
 *          分发器：支持 target_device_id 跨节点代理、非阻塞工作线程探测与原子升级。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.cuamgr"

#include "bf_rpc_priv.h"
#include "svc/cua/bf_svc_cua_mgr.h"

#include <string.h>

typedef struct bf__cua_mgr_rpc_ctx
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__cua_mgr_rpc_ctx_st;

static void bf__rpc_on_cua_status_done(dm_in int iRc, dm_in const bf_cua_status_res_st *pstRes,
                                       dm_io void *pvUser)
{
  bf__cua_mgr_rpc_ctx_st *pstC = (bf__cua_mgr_rpc_ctx_st *)pvUser;
  bf_jbuf_st stB;

  if (NULL == pstC)
  {
    return;
  }
  if ((DM_OK != iRc) || (NULL == pstRes))
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD,
                     "cua status probe failed");
    dm_free_tag(pstC);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "installed", pstRes->bInstalled);
  bf__jbuf_kv_str(&stB, DM_TRUE, "source", pstRes->acSource);
  bf__jbuf_kv_str(&stB, DM_TRUE, "path", pstRes->acPath);
  bf__jbuf_kv_str(&stB, DM_TRUE, "version", pstRes->acVersion);
  bf__jbuf_kv_str(&stB, DM_TRUE, "bundled_version", pstRes->acBundledVersion);
  bf__jbuf_kv_str(&stB, DM_TRUE, "latest_version", pstRes->acLatestVersion);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "update_available", pstRes->bUpdateAvailable);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "compat_ok", pstRes->bCompatOk);
  bf__jbuf_kv_str(&stB, DM_TRUE, "tcc_accessibility", pstRes->acTccAccessibility);
  bf__jbuf_kv_str(&stB, DM_TRUE, "tcc_screen_recording", pstRes->acTccScreenRecording);
  bf__jbuf_kv_str(&stB, DM_TRUE, "display_backend", pstRes->acDisplayBackend);
  bf__jbuf_kv_str(&stB, DM_TRUE, "upgrade_mode", pstRes->acUpgradeMode);
  bf__jbuf_kv_str(&stB, DM_TRUE, "release_notes_url", pstRes->acReleaseNotesUrl);
  bf__jbuf_kv_str(&stB, DM_TRUE, "sha256", pstRes->acSha256);
  bf__jbuf_kv_str(&stB, DM_TRUE, "team_id", pstRes->acTeamID);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "probed_at_ms", pstRes->i64ProbedAtMs);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  dm_free_tag(pstC);
}

static void bf__rpc_on_cua_upgrade_done(dm_in int iRc, dm_in const bf_cua_upgrade_res_st *pstRes,
                                        dm_io void *pvUser)
{
  bf__cua_mgr_rpc_ctx_st *pstC = (bf__cua_mgr_rpc_ctx_st *)pvUser;
  bf_jbuf_st stB;

  if (NULL == pstC)
  {
    return;
  }
  if (NULL == pstRes)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, (DM_OK != iRc) ? iRc : DM_FAILD,
                     "cua upgrade failed");
    dm_free_tag(pstC);
    return;
  }
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", (DM_OK == iRc) ? DM_TRUE : DM_FALSE);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "rollback_ok", pstRes->bRollbackOk);
  bf__jbuf_kv_str(&stB, DM_TRUE, "action", pstRes->acAction);
  bf__jbuf_kv_str(&stB, DM_TRUE, "upgrade_mode", pstRes->acUpgradeMode);
  bf__jbuf_kv_str(&stB, DM_TRUE, "prev_version", pstRes->acPrevVersion);
  bf__jbuf_kv_str(&stB, DM_TRUE, "new_version", pstRes->acNewVersion);
  bf__jbuf_kv_str(&stB, DM_TRUE, "active_path", pstRes->acActivePath);
  bf__jbuf_kv_str(&stB, DM_TRUE, "sha256", pstRes->acSha256);
  bf__jbuf_kv_str(&stB, DM_TRUE, "error", pstRes->acError);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, iRc, &stB);
  dm_free_tag(pstC);
}

int bf__rpc_dispatch_cua_mgr(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                             dm_in const char *pcReqJson, dm_in size_t uReqLen,
                             dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = bf__rpc_parse_json(pcReqJson, uReqLen, &iErr);
  const dm_json_val_t *pstRoot = NULL;
  bf__cua_mgr_rpc_ctx_st *pstC = NULL;
  int iRc = DM_OK;

  (void)u8Flags;
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  if ((BF_RPC_TOOL_CUA_UPGRADE == u32LinkID) && (0u != (u32Role & DM_ROLE_MOBILE)))
  {
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "tool.cua.upgrade forbidden for mobile role");
    return DM_PERM;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  if (DM_TRUE ==
      bf__rpc_try_proxy_cua_mgr(u32LinkID, pcReqJson, uReqLen, pstRoot, pfDone, pvUser, &iRc))
  {
    dm_json_doc_free(pstDoc);
    return iRc;
  }

  pstC = (bf__cua_mgr_rpc_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;

  if (BF_RPC_TOOL_CUA_STATUS == u32LinkID)
  {
    bool_t bForce = dm_json_bool(pstRoot, "/force_refresh", DM_FALSE);
    iRc = bf_svc_cua_status_async(bForce, bf__rpc_on_cua_status_done, pstC);
  }
  else
  {
    bf_cua_upgrade_req_st stReq;
    const char *pcRawTargetVer = dm_json_str(pstRoot, "/target_version", NULL);
    const char *pcRawVerAlias = dm_json_str(pstRoot, "/version", NULL);
    const char *pcChosenVer = (NULL != pcRawTargetVer) ? pcRawTargetVer : pcRawVerAlias;

    if ((NULL != pcChosenVer) && (DM_FALSE == bf_svc_cua_target_version_valid(pcChosenVer)))
    {
      dm_json_doc_free(pstDoc);
      dm_free_tag(pstC);
      bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid target_version");
      return DM_INVALID;
    }
    memset(&stReq, 0, sizeof(stReq));
    bf_str_copy(stReq.acAction, sizeof(stReq.acAction), dm_json_str(pstRoot, "/action", "upgrade"));
    bf_str_copy(stReq.acSourcePath, sizeof(stReq.acSourcePath),
                dm_json_str(pstRoot, "/source_path", ""));
    if ((NULL != strstr(stReq.acSourcePath, "..")) && ('\0' != stReq.acSourcePath[0]))
    {
      dm_json_doc_free(pstDoc);
      dm_free_tag(pstC);
      bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "source_path traversal rejected");
      return DM_INVALID;
    }
    bf_str_copy(stReq.acExpectedSha256, sizeof(stReq.acExpectedSha256),
                dm_json_str(pstRoot, "/expected_sha256", dm_json_str(pstRoot, "/sha256", "")));
    if (NULL != pcChosenVer)
    {
      bf_str_copy(stReq.acTargetVersion, sizeof(stReq.acTargetVersion), pcChosenVer);
    }
    stReq.bAllowMacSignedFeed = dm_json_bool(pstRoot, "/allow_mac_signed_feed", DM_FALSE);
    iRc = bf_svc_cua_upgrade_async(&stReq, bf__rpc_on_cua_upgrade_done, pstC);
  }
  dm_json_doc_free(pstDoc);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstC);
    bf__rpc_emit_err(pfDone, pvUser, iRc, "failed to dispatch cua mgr job");
  }
  return iRc;
}
