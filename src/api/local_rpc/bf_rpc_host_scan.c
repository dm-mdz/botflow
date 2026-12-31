/**
 ******************************************************************************
 * @file    bf_rpc_host_scan.c
 * @brief   BF-693 主设备 MCP/Skill 扫描薄 RPC 适配层（业务逻辑下沉至 biz/tool）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.host_scan"

#include "bf_rpc_priv.h"
#include "biz/tool/bf_biz_tool_host_scan.h"

#include <string.h>

typedef struct bf__rpc_hscan_cb
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__rpc_hscan_cb_st;

int bf__rpc_host_scan_build_json(dm_in const char *pcHome, dm_in const char *pcKind,
                                 dm_io bf_jbuf_st *pstOut)
{
  return bf_biz_tool_host_scan_build_json(pcHome, pcKind, pstOut);
}

static void bf__rpc_hs_done(dm_in int iRc, dm_io bf_jbuf_st *pstOut, dm_io void *pvUser)
{
  bf__rpc_hscan_cb_st *pstCb = (bf__rpc_hscan_cb_st *)pvUser;
  if (NULL == pstCb)
  {
    bf_jbuf_fini(pstOut);
    return;
  }
  if (DM_OK == iRc)
    bf__rpc_emit_jbuf(pstCb->pfDone, pstCb->pvUser, DM_OK, pstOut);
  else
  {
    bf_jbuf_fini(pstOut);
    bf__rpc_emit_err(pstCb->pfDone, pstCb->pvUser, iRc, "host asset scan failed");
  }
  dm_free_tag(pstCb);
}

int bf__rpc_dispatch_host_scan(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                               dm_in const char *pcReqJson, dm_in size_t uReqLen,
                               dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  dm_json_doc_t *pstDoc = NULL;
  bf__rpc_hscan_cb_st *pstCb = NULL;
  char acKind[16];
  int iErr = DM_OK, iRc = DM_OK;
  (void)u32Role;
  (void)u8Flags;
  (void)u32LinkID;
  if (NULL == (pstDoc = bf__rpc_parse_json(pcReqJson, uReqLen, &iErr)))
  {
    bf__rpc_emit_err(pfDone, pvUser, iErr, "invalid json");
    return iErr;
  }
  bf_str_copy(acKind, sizeof(acKind), dm_json_str(dm_json_doc_root(pstDoc), "/kind", "all"));
  dm_json_doc_free(pstDoc);
  pstCb = (bf__rpc_hscan_cb_st *)dm_calloc_tag(1u, sizeof(*pstCb), BF_RPC_MEM_TAG);
  if (NULL == pstCb)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstCb->pfDone = pfDone;
  pstCb->pvUser = pvUser;
  iRc = bf_biz_tool_host_scan_async(acKind, bf__rpc_host_scan_build_json, bf__rpc_hs_done, pstCb);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstCb);
    bf__rpc_emit_err(pfDone, pvUser, iRc, "host asset scan dispatch failed");
  }
  return iRc;
}
