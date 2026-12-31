/**
 ******************************************************************************
 * @file    bf_rpc_dispatch_tool_cluster.c
 * @brief   L4 Local RPC 工作区工具（B4）与跨设备集群/切机（B5）分发器。
 *          全部 B4 异步 DB 作业委托 biz/tool 执行，主线程 0 阻塞。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.tc"

#include "bf_rpc_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm/fs_util.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

static int bf__tc_b64_val(dm_in char c)
{
  if ((c >= 'A') && (c <= 'Z'))
    return (int)(c - 'A');
  if ((c >= 'a') && (c <= 'z'))
    return (int)(c - 'a') + 26;
  if ((c >= '0') && (c <= '9'))
    return (int)(c - '0') + 52;
  if ('+' == c)
    return 62;
  if ('/' == c)
    return 63;
  return -1;
}

static int bf__tc_b64_decode(dm_in const char *pcIn, dm_in size_t uInLen, dm_out uint8 **ppu8Out,
                             dm_out size_t *puOutLen)
{
  uint8 *pu8Out = NULL;
  size_t uMax = 0u;
  size_t uOut = 0u;
  uint32 u32Buf = 0u;
  uint32 u32Bits = 0u;
  size_t uI = 0u;

  *ppu8Out = NULL;
  *puOutLen = 0u;
  if ((NULL == pcIn) || (0u == uInLen))
  {
    return DM_INVALID;
  }
  uMax = ((uInLen + 3u) / 4u) * 3u + 1u;
  pu8Out = (uint8 *)dm_malloc_tag(uMax, BF_RPC_MEM_TAG);
  if (NULL == pu8Out)
  {
    return DM_ALLOC;
  }
  for (uI = 0u; uI < uInLen; uI++)
  {
    char c = pcIn[uI];
    int iV = 0;
    if (('=' == c) || ('\r' == c) || ('\n' == c) || (' ' == c) || ('\t' == c))
    {
      if ('=' == c)
      {
        break;
      }
      continue;
    }
    iV = bf__tc_b64_val(c);
    if (iV < 0)
    {
      dm_free_tag(pu8Out);
      return DM_INVALID;
    }
    u32Buf = (u32Buf << 6u) | (uint32)iV;
    u32Bits += 6u;
    if (u32Bits >= 8u)
    {
      u32Bits -= 8u;
      pu8Out[uOut++] = (uint8)((u32Buf >> u32Bits) & 0xFFu);
    }
  }
  *ppu8Out = pu8Out;
  *puOutLen = uOut;
  return DM_OK;
}

/* ========================================================================== */
/* B4 DB 任务统一异步提交包装（委托 biz/tool/bf_biz_tool_file.c 执行，L3 零 DB） */
/* ========================================================================== */

typedef struct bf__tool_db_rpc_ctx
{
  uint32 u32LinkID;
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
  bf_tool_db_job_st stJob;
} bf__tool_db_rpc_ctx_st;

static void bf__tool_db_rpc_ctx_free(dm_io bf__tool_db_rpc_ctx_st *pstC)
{
  if (NULL == pstC)
  {
    return;
  }
  if (NULL != pstC->stJob.pi64Ids)
  {
    dm_free_tag(pstC->stJob.pi64Ids);
    pstC->stJob.pi64Ids = NULL;
  }
  if (NULL != pstC->stJob.pastAudOut)
  {
    dm_free_tag(pstC->stJob.pastAudOut);
    pstC->stJob.pastAudOut = NULL;
  }
  dm_free_tag(pstC);
}

static bf_tool_db_op_et bf__rpc_link_to_tool_db_op(dm_in uint32 u32LinkID)
{
  switch (u32LinkID)
  {
  case BF_RPC_TOOL_BROWSER_ACL_SET:
    return BF_TOOL_DB_OP_BROWSER_ACL_SET;
  case BF_RPC_TOOL_BROWSER_ACL_DELETE:
    return BF_TOOL_DB_OP_BROWSER_ACL_DELETE;
  case BF_RPC_TOOL_BROWSER_ACL_LIST:
    return BF_TOOL_DB_OP_BROWSER_ACL_LIST;
  case BF_RPC_TOOL_CU_ACTION:
    return BF_TOOL_DB_OP_CU_ACTION;
  case BF_RPC_TOOL_CU_AUDIT_LIST:
    return BF_TOOL_DB_OP_CU_AUDIT_LIST;
  case BF_RPC_TOOL_GIT_REVIEW_ADD:
    return BF_TOOL_DB_OP_GIT_REVIEW_ADD;
  case BF_RPC_TOOL_GIT_REVIEW_LIST:
    return BF_TOOL_DB_OP_GIT_REVIEW_LIST;
  case BF_RPC_TOOL_GIT_REVIEW_RESOLVE:
    return BF_TOOL_DB_OP_GIT_REVIEW_RESOLVE;
  case BF_RPC_TOOL_FILE_ATTACH_ADD:
    return BF_TOOL_DB_OP_FILE_ATTACH_ADD;
  case BF_RPC_TOOL_FILE_ATTACH_LIST:
    return BF_TOOL_DB_OP_FILE_ATTACH_LIST;
  case BF_RPC_TOOL_ATTACHMENT_POLICY_SET:
    return BF_TOOL_DB_OP_ATTACH_POLICY_SET;
  case BF_RPC_TOOL_ATTACHMENT_POLICY_GET:
    return BF_TOOL_DB_OP_ATTACH_POLICY_GET;
  case BF_RPC_TOOL_ATTACHMENT_CLEANUP:
    return BF_TOOL_DB_OP_ATTACH_CLEANUP;
  default:
    return (bf_tool_db_op_et)0;
  }
}

static void bf__tool_append_attach_list(dm_io bf_jbuf_st *pstB,
                                        dm_in const bf_tool_attach_item_st *pastAtt,
                                        dm_in uint32 u32Count)
{
  uint32 u32I = 0u;
  int64 i64Now = bf_now_utc_ms();

  bf__jbuf_append(pstB, "{\"items\":[");
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    const char *pcFp = pastAtt[u32I].acFilePath;
    const char *pcSlash = strrchr(pcFp, '/');
    const char *pcSlash2 = strrchr(pcFp, '\\');
    const char *pcName = pcFp;
    bf_tool_preview_token_st stTok;
    bf_tool_media_meta_st stMeta;
    bool_t bLocal = DM_FALSE;

    if ((NULL != pcSlash2) && ((NULL == pcSlash) || (pcSlash2 > pcSlash)))
      pcSlash = pcSlash2;
    if ((NULL != pcSlash) && ('\0' != pcSlash[1]))
      pcName = pcSlash + 1;
    memset(&stTok, 0, sizeof(stTok));
    bLocal =
        (DM_OK == bf_biz_tool_file_preview_token_issue_registered(&pastAtt[u32I], i64Now, &stTok))
            ? DM_TRUE
            : DM_FALSE;
    bf_biz_tool_fill_media_meta(pcFp, pastAtt[u32I].acMimeType,
                                (DM_TRUE == bLocal) ? stTok.acToken : NULL,
                                g_stLocalRpc.acLocalDeviceID, NULL, bLocal, &stMeta);
    if (u32I > 0u)
      bf__jbuf_append_n(pstB, ",", 1u);
    bf__jbuf_append(pstB, "{");
    bf__jbuf_kv_i64(pstB, DM_FALSE, "id", pastAtt[u32I].i64ID);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "proj_id", pastAtt[u32I].i64ProjID);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "bot_id", pastAtt[u32I].i64BotID);
    bf__jbuf_kv_str(pstB, DM_TRUE, "file_path", pcFp);
    bf__jbuf_kv_str(pstB, DM_TRUE, "name", pcName);
    bf__jbuf_kv_str(pstB, DM_TRUE, "mime_type", stMeta.acMimeType);
    bf__jbuf_kv_str(pstB, DM_TRUE, "file_ext", stMeta.acFileExt);
    bf__jbuf_kv_str(pstB, DM_TRUE, "preview_url", stMeta.acPreviewUrl);
    bf__jbuf_kv_str(pstB, DM_TRUE, "thumb_url", stMeta.acThumbUrl);
    bf__jbuf_kv_bool(pstB, DM_TRUE, "is_local", stMeta.bIsLocal);
    bf__jbuf_kv_bool(pstB, DM_TRUE, "can_inline_preview", stMeta.bCanInlinePreview);
    bf__jbuf_kv_str(pstB, DM_TRUE, "source_device_id", stMeta.acSourceDeviceID);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "size_bytes", pastAtt[u32I].i64SizeBytes);
    bf__jbuf_kv_str(pstB, DM_TRUE, "sha256", pastAtt[u32I].acSha256);
    bf__jbuf_kv_i64(pstB, DM_TRUE, "created_ms", pastAtt[u32I].i64CreatedMs);
    bf__jbuf_append(pstB, "}");
  }
  bf__jbuf_append(pstB, "]}");
}

static void bf__tool_db_done(dm_in int iRc, dm_io bf_tool_db_job_st *pstJ, dm_io void *pvUser)
{
  bf__tool_db_rpc_ctx_st *pstC = (bf__tool_db_rpc_ctx_st *)pvUser;
  bf_jbuf_st stB;
  uint32 u32I = 0u;
  int iFinal = DM_OK;

  if ((NULL == pstC) || (NULL == pstJ))
  {
    return;
  }
  iFinal = (DM_OK != iRc) ? iRc : pstJ->iRc;
  if (DM_OK != iFinal)
  {
    bf__rpc_emit_err(pstC->pfDone, pstC->pvUser, iFinal, NULL);
    bf__tool_db_rpc_ctx_free(pstC);
    return;
  }

  bf__jbuf_init(&stB, 512u);
  switch (pstC->u32LinkID)
  {
  case BF_RPC_TOOL_BROWSER_ACL_SET:
  case BF_RPC_TOOL_GIT_REVIEW_ADD:
  case BF_RPC_TOOL_FILE_ATTACH_ADD:
    if (BF_RPC_TOOL_BROWSER_ACL_SET == pstC->u32LinkID)
    {
      bf__rpc_browser_acl_sync_push(pstJ->i64ProjID, pstJ->astAclOut, pstJ->u32CountOut);
    }
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "id", pstJ->i64OutID);
    bf__jbuf_append(&stB, "}");
    break;
  case BF_RPC_TOOL_CU_ACTION:
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "audit_id", pstJ->i64OutID);
    bf__jbuf_append(&stB, "}");
    break;
  case BF_RPC_TOOL_BROWSER_ACL_DELETE:
    bf__rpc_browser_acl_sync_push(pstJ->i64ProjID, pstJ->astAclOut, pstJ->u32CountOut);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "id", pstJ->i64OutID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "deleted_id", pstJ->i64OutID);
    bf__jbuf_append(&stB, "}");
    break;
  case BF_RPC_TOOL_BROWSER_ACL_LIST:
    bf__rpc_browser_acl_sync_push(pstJ->i64ProjID, pstJ->astAclOut, pstJ->u32CountOut);
    bf__jbuf_append(&stB, "{\"rules\":");
    bf__rpc_browser_append_acl_rules(&stB, pstJ->astAclOut, pstJ->u32CountOut);
    bf__jbuf_append(&stB, "}");
    break;
  case BF_RPC_TOOL_CU_AUDIT_LIST:
    bf__jbuf_append(&stB, "{\"items\":[");
    for (u32I = 0u; (u32I < pstJ->u32CountOut) && (NULL != pstJ->pastAudOut); u32I++)
    {
      if (u32I > 0u)
      {
        bf__jbuf_append_n(&stB, ",", 1u);
      }
      bf__jbuf_append(&stB, "{");
      bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pstJ->pastAudOut[u32I].i64ID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "action", pstJ->pastAudOut[u32I].acAction);
      bf__jbuf_kv_str(&stB, DM_TRUE, "status", pstJ->pastAudOut[u32I].acStatus);
      bf__jbuf_append(&stB, "}");
    }
    bf__jbuf_append(&stB, "]}");
    break;
  case BF_RPC_TOOL_GIT_REVIEW_LIST:
    bf__jbuf_append(&stB, "{\"items\":[");
    for (u32I = 0u; u32I < pstJ->u32CountOut; u32I++)
    {
      if (u32I > 0u)
      {
        bf__jbuf_append_n(&stB, ",", 1u);
      }
      bf__jbuf_append(&stB, "{");
      bf__jbuf_kv_i64(&stB, DM_FALSE, "id", pstJ->astRevOut[u32I].i64ID);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "proj_id", pstJ->astRevOut[u32I].i64ProjID);
      bf__jbuf_kv_str(&stB, DM_TRUE, "file_path", pstJ->astRevOut[u32I].acFilePath);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "line_no", (int64)pstJ->astRevOut[u32I].i32LineNo);
      bf__jbuf_kv_str(&stB, DM_TRUE, "body", pstJ->astRevOut[u32I].acBody);
      bf__jbuf_kv_str(&stB, DM_TRUE, "status", pstJ->astRevOut[u32I].acStatus);
      bf__jbuf_kv_str(&stB, DM_TRUE, "reply_note", pstJ->astRevOut[u32I].acReplyNote);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "created_ms", pstJ->astRevOut[u32I].i64CreatedMs);
      bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", pstJ->astRevOut[u32I].i64UpdatedMs);
      bf__jbuf_append(&stB, "}");
    }
    bf__jbuf_append(&stB, "]}");
    break;
  case BF_RPC_TOOL_FILE_ATTACH_LIST:
    bf__tool_append_attach_list(&stB, pstJ->astAttOut, pstJ->u32CountOut);
    break;
  case BF_RPC_TOOL_ATTACHMENT_POLICY_SET:
  case BF_RPC_TOOL_ATTACHMENT_POLICY_GET:
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_i64(&stB, DM_FALSE, "retention_days", (int64)pstJ->stPolOut.i32RetentionDays);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "updated_ms", pstJ->stPolOut.i64UpdatedMs);
    bf__jbuf_append(&stB, "}");
    break;
  case BF_RPC_TOOL_ATTACHMENT_CLEANUP:
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_u64(&stB, DM_FALSE, "removed_count", (uint64)pstJ->stCleanOut.u32RemovedCount);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "freed_bytes", pstJ->stCleanOut.u64FreedBytes);
    bf__jbuf_append(&stB, "}");
    break;
  default:
    bf__jbuf_append(&stB, "{\"ok\":true}");
    break;
  }

  bf__rpc_emit_jbuf(pstC->pfDone, pstC->pvUser, DM_OK, &stB);
  bf__tool_db_rpc_ctx_free(pstC);
}

/* ========================================================================== */
/* B4 Tool 分发                                                               */
/* ========================================================================== */

#define BF_ATTACH_STAGE_MAX 8u
#define BF_ATTACH_STAGE_TTL_MS 60000u
#define BF_ATTACH_STAGE_MAX_RAW (16u * 1024u * 1024u)

typedef struct bf__attach_stage_slot
{
  bool_t bUsed;
  char acUploadID[64];
  uint32 u32ExpectedIdx;
  uint32 u32Total;
  uint8 *pu8Raw;
  size_t uRawLen;
  size_t uRawCap;
  int64 i64LastMonoMs;
} bf__attach_stage_slot_st;

static bf__attach_stage_slot_st g_astAttachStage[BF_ATTACH_STAGE_MAX];

static void bf__attach_stage_clear(dm_io bf__attach_stage_slot_st *pstS)
{
  if (NULL != pstS->pu8Raw)
  {
    dm_free_tag(pstS->pu8Raw);
  }
  memset(pstS, 0, sizeof(*pstS));
}

static void bf__attach_stage_sweep(dm_in int64 i64NowMono)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_ATTACH_STAGE_MAX; u32I++)
  {
    if ((DM_TRUE == g_astAttachStage[u32I].bUsed) &&
        ((i64NowMono - g_astAttachStage[u32I].i64LastMonoMs) > (int64)BF_ATTACH_STAGE_TTL_MS))
    {
      bf__attach_stage_clear(&g_astAttachStage[u32I]);
    }
  }
}

static bf__attach_stage_slot_st *bf__attach_stage_find_or_alloc(dm_in const char *pcUploadID,
                                                                dm_in uint32 u32ChunkIdx,
                                                                dm_in uint32 u32ChunkTotal,
                                                                dm_in int64 i64NowMono)
{
  uint32 u32I = 0u;
  bf__attach_stage_slot_st *pstFree = NULL;

  bf__attach_stage_sweep(i64NowMono);
  for (u32I = 0u; u32I < BF_ATTACH_STAGE_MAX; u32I++)
  {
    if (DM_TRUE == g_astAttachStage[u32I].bUsed)
    {
      if (0 == strcmp(g_astAttachStage[u32I].acUploadID, pcUploadID))
      {
        return &g_astAttachStage[u32I];
      }
    }
    else if (NULL == pstFree)
    {
      pstFree = &g_astAttachStage[u32I];
    }
  }
  if ((0u != u32ChunkIdx) || (NULL == pstFree))
  {
    return NULL;
  }
  memset(pstFree, 0, sizeof(*pstFree));
  pstFree->bUsed = DM_TRUE;
  bf_str_copy(pstFree->acUploadID, sizeof(pstFree->acUploadID), pcUploadID);
  pstFree->u32ExpectedIdx = 0u;
  pstFree->u32Total = u32ChunkTotal;
  pstFree->i64LastMonoMs = i64NowMono;
  return pstFree;
}

static int bf__attach_stage_append(dm_io bf__attach_stage_slot_st *pstS,
                                   dm_in const uint8 *pu8Chunk, dm_in size_t uChunkLen)
{
  if ((pstS->uRawLen + uChunkLen) > BF_ATTACH_STAGE_MAX_RAW)
  {
    return DM_OVERFLOW;
  }
  if ((pstS->uRawLen + uChunkLen) > pstS->uRawCap)
  {
    size_t uNewCap = (0u == pstS->uRawCap) ? (uChunkLen * 2u) : (pstS->uRawCap * 2u);
    uint8 *pu8New = NULL;
    if (uNewCap < (pstS->uRawLen + uChunkLen))
    {
      uNewCap = pstS->uRawLen + uChunkLen;
    }
    if (uNewCap > BF_ATTACH_STAGE_MAX_RAW)
    {
      uNewCap = BF_ATTACH_STAGE_MAX_RAW;
    }
    pu8New = (uint8 *)dm_malloc_tag(uNewCap, BF_RPC_MEM_TAG);
    if (NULL == pu8New)
    {
      return DM_ALLOC;
    }
    if ((NULL != pstS->pu8Raw) && (pstS->uRawLen > 0u))
    {
      memcpy(pu8New, pstS->pu8Raw, pstS->uRawLen);
    }
    if (NULL != pstS->pu8Raw)
    {
      dm_free_tag(pstS->pu8Raw);
    }
    pstS->pu8Raw = pu8New;
    pstS->uRawCap = uNewCap;
  }
  if (uChunkLen > 0u)
  {
    memcpy(pstS->pu8Raw + pstS->uRawLen, pu8Chunk, uChunkLen);
    pstS->uRawLen += uChunkLen;
  }
  return DM_OK;
}

static int bf__rpc_handle_tool_attach_chunk(dm_in const dm_json_val_t *pstRoot,
                                            dm_in const char *pcB64, dm_in size_t uB64Len,
                                            dm_in uint32 u32ChunkIdx, dm_in uint32 u32ChunkTotal,
                                            dm_out uint8 **ppu8RawOut, dm_out size_t *puRawLenOut,
                                            dm_out bool_t *pbFinalOut,
                                            dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcUploadID = dm_json_str(pstRoot, "/upload_id", "");
  int64 i64NowMono = bf_now_mono_ms();
  bf__attach_stage_slot_st *pstS = NULL;
  uint8 *pu8Chunk = NULL;
  size_t uChunkLen = 0u;
  int iRc = DM_OK;

  *ppu8RawOut = NULL;
  *puRawLenOut = 0u;
  *pbFinalOut = DM_FALSE;
  if (('\0' == pcUploadID[0]) || (u32ChunkIdx >= u32ChunkTotal) || (u32ChunkTotal > 64u))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "invalid attachment chunk metadata");
    return DM_INVALID;
  }
  pstS = bf__attach_stage_find_or_alloc(pcUploadID, u32ChunkIdx, u32ChunkTotal, i64NowMono);
  if (NULL == pstS)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_BUSY, "attachment chunk staging unavailable");
    return DM_BUSY;
  }
  if ((pstS->u32ExpectedIdx != u32ChunkIdx) || (pstS->u32Total != u32ChunkTotal))
  {
    bf__attach_stage_clear(pstS);
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "attachment chunk out of order");
    return DM_INVALID;
  }
  iRc = bf__tc_b64_decode(pcB64, uB64Len, &pu8Chunk, &uChunkLen);
  if (DM_OK != iRc)
  {
    bf__attach_stage_clear(pstS);
    bf__rpc_emit_err(pfDone, pvUser, iRc, "invalid content_b64 chunk");
    return iRc;
  }
  iRc = bf__attach_stage_append(pstS, pu8Chunk, uChunkLen);
  dm_free_tag(pu8Chunk);
  if (DM_OK != iRc)
  {
    bf__attach_stage_clear(pstS);
    bf__rpc_emit_err(pfDone, pvUser, iRc, "attachment exceeds 16MiB limit");
    return iRc;
  }
  pstS->u32ExpectedIdx++;
  pstS->i64LastMonoMs = i64NowMono;
  if (pstS->u32ExpectedIdx < pstS->u32Total)
  {
    bf_jbuf_st stAck;
    bf__jbuf_init(&stAck, 64u);
    bf__jbuf_append(&stAck, "{\"ok\":true");
    bf__jbuf_kv_u64(&stAck, DM_TRUE, "chunk_ack", (uint64)u32ChunkIdx);
    bf__jbuf_append(&stAck, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stAck);
    return DM_OK;
  }
  *ppu8RawOut = pstS->pu8Raw;
  *puRawLenOut = pstS->uRawLen;
  *pbFinalOut = DM_TRUE;
  pstS->pu8Raw = NULL;
  bf__attach_stage_clear(pstS);
  return DM_OK;
}

static int bf__rpc_handle_tool_attach_save(dm_in const dm_json_val_t *pstRoot,
                                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  const char *pcB64 = dm_json_str(pstRoot, "/content_b64", NULL);
  size_t uB64Len = 0u;
  uint32 u32ChunkIdx = (uint32)dm_json_u64(pstRoot, "/chunk_idx", 0u);
  uint32 u32ChunkTotal = (uint32)dm_json_u64(pstRoot, "/chunk_total", 1u);
  const char *pcName = NULL;
  const char *pcMime = NULL;
  const char *pcAid = NULL;
  uint8 *pu8Raw = NULL;
  size_t uRawLen = 0u;
  bf_tool_attach_save_req_st stSaveReq;
  bf_tool_attach_save_res_st stSaveRes;
  bool_t bCasDedup = DM_FALSE;
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if (NULL == pcB64)
  {
    bf__rpc_emit_ok(pfDone, pvUser);
    return DM_OK;
  }
  uB64Len = strlen(pcB64);
  pcName = dm_json_str(pstRoot, "/file_name",
                       dm_json_str(pstRoot, "/name", dm_json_str(pstRoot, "/file_path", "")));
  pcMime = dm_json_str(pstRoot, "/mime_type", dm_json_str(pstRoot, "/mime", ""));
  pcAid = dm_json_str(pstRoot, "/attachment_id", dm_json_str(pstRoot, "/attach_id", ""));
  if ((0u == uB64Len) || ('\0' == pcName[0]))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_INVALID, "file_name and non-empty content_b64 required");
    return DM_INVALID;
  }
  if (uB64Len > BF_ATTACH_SAVE_B64_MAX_BYTES)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_OVERFLOW, "content_b64 exceeds 16MiB attachment limit");
    return DM_OVERFLOW;
  }
  if (u32ChunkTotal > 1u)
  {
    bool_t bFinal = DM_FALSE;
    iRc = bf__rpc_handle_tool_attach_chunk(pstRoot, pcB64, uB64Len, u32ChunkIdx, u32ChunkTotal,
                                           &pu8Raw, &uRawLen, &bFinal, pfDone, pvUser);
    if ((DM_OK != iRc) || (DM_FALSE == bFinal))
    {
      return iRc;
    }
  }
  else
  {
    iRc = bf__tc_b64_decode(pcB64, uB64Len, &pu8Raw, &uRawLen);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, "invalid content_b64");
      return iRc;
    }
  }
  memset(&stSaveReq, 0, sizeof(stSaveReq));
  memset(&stSaveRes, 0, sizeof(stSaveRes));
  stSaveReq.pcAttachmentID = pcAid;
  stSaveReq.pcFileName = pcName;
  stSaveReq.pcMimeType = pcMime;
  stSaveReq.pu8Raw = pu8Raw;
  stSaveReq.uRawLen = uRawLen;
  iRc = bf_biz_tool_save_attachment_blob(&stSaveReq, &stSaveRes);
  if (DM_OK == iRc)
  {
    bf__rpc_blob_put_buffer_and_index(pu8Raw, uRawLen, stSaveRes.acMimeType, &bCasDedup);
    bf__rpc_attach_meta_submit(
        dm_json_int(pstRoot, "/proj_id", 0), dm_json_int(pstRoot, "/bot_id", 0),
        dm_json_int(pstRoot, "/conv_id", 0), stSaveRes.acPath, stSaveRes.acSha256,
        stSaveRes.acMimeType, (int64)stSaveRes.u64SizeBytes);
  }
  dm_free_tag(pu8Raw);
  if (DM_OK != iRc)
  {
    const char *pcErrMsg = (BF_TOOL_E_PATH_ESCAPE == iRc)
                               ? "attachment path traversal rejected"
                               : ((DM_OVERFLOW == iRc) ? "attachment exceeds 16MiB limit"
                                                       : "failed to save attachment");
    bf__rpc_emit_err(pfDone, pvUser, iRc, pcErrMsg);
    return iRc;
  }
  bf__jbuf_init(&stB, 384u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "attachment_id", stSaveRes.acAttachmentID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "path", stSaveRes.acPath);
  bf__jbuf_kv_str(&stB, DM_TRUE, "sha256", stSaveRes.acSha256);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "cas_dedup", bCasDedup);
  bf__jbuf_kv_str(&stB, DM_TRUE, "name", stSaveRes.acName);
  bf__jbuf_kv_str(&stB, DM_TRUE, "mime_type", stSaveRes.acMimeType);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "size_bytes", stSaveRes.u64SizeBytes);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  return DM_OK;
}

static int bf__rpc_tool_handle_term(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                    dm_in const dm_json_val_t *pstRoot,
                                    dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if ((0u != (u32Role & DM_ROLE_MOBILE)) && (BF_RPC_TOOL_TERM_CLOSE != u32LinkID))
  {
    bf_cluster_status_st stCst;
    memset(&stCst, 0, sizeof(stCst));
    if ((DM_OK != bf_cluster_status_get(&stCst)) || (DM_FALSE == stCst.bAllowDesktopTakeover))
    {
      bf__rpc_sec_deny_log("MOBILE_POLICY_DENY", DM_PERM, "rpc", u32Role, u32LinkID,
                           DM_CONN_ID_INVALID, "term_takeover_disabled");
      bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "allow_desktop_takeover policy is disabled");
      return DM_PERM;
    }
  }

  if (BF_RPC_TOOL_TERM_OPEN == u32LinkID)
  {
    bf_tool_term_open_req_st stReq;
    bf_tool_term_info_st stOut;
    memset(&stReq, 0, sizeof(stReq));
    memset(&stOut, 0, sizeof(stOut));
    stReq.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
    stReq.pcProgram = dm_json_str(pstRoot, "/program", "@shell");
    stReq.pcCwd = dm_json_str(pstRoot, "/cwd", NULL);
    stReq.u16Cols = (uint16)dm_json_u64(pstRoot, "/cols", 100u);
    stReq.u16Rows = (uint16)dm_json_u64(pstRoot, "/rows", 24u);
    stReq.bPty = dm_json_bool(pstRoot, "/pty", DM_TRUE);
    iRc = bf_biz_tool_term_open(&stReq, &stOut);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_term_open_err(pfDone, pvUser, iRc, stReq.i64ProjID, stReq.pcCwd);
      return iRc;
    }
    bf__jbuf_init(&stB, 128u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_u64(&stB, DM_FALSE, "term_id", (uint64)stOut.u32TermID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "pid", (int64)stOut.iPid);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (BF_RPC_TOOL_TERM_HISTORY == u32LinkID)
  {
    bf_tool_term_history_st stH;
    memset(&stH, 0, sizeof(stH));
    iRc = bf_biz_tool_term_history((uint32)dm_json_u64(pstRoot, "/term_id", 0u),
                                   dm_json_u64(pstRoot, "/since_offset", 0u), &stH);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__jbuf_init(&stB, 512u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "raw_ring", (NULL != stH.pcRawRing) ? stH.pcRawRing : "");
    bf__jbuf_kv_u64(&stB, DM_TRUE, "byte_offset", stH.u64ByteOffset);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "clean_cmd_count", (uint64)stH.u32CleanCmdCount);
    bf__jbuf_append(&stB, "}");
    bf_biz_tool_term_history_free(&stH);
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (BF_RPC_TOOL_TERM_WRITE == u32LinkID)
  {
    const char *pcData = dm_json_str(pstRoot, "/data", "");
    iRc = bf_biz_tool_term_write((uint32)dm_json_u64(pstRoot, "/term_id", 0u), pcData,
                                 (uint32)strlen(pcData));
  }
  else if (BF_RPC_TOOL_TERM_RESIZE == u32LinkID)
  {
    iRc = bf_biz_tool_term_resize((uint32)dm_json_u64(pstRoot, "/term_id", 0u),
                                  (uint16)dm_json_u64(pstRoot, "/cols", 0u),
                                  (uint16)dm_json_u64(pstRoot, "/rows", 0u));
  }
  else
  {
    iRc = bf_biz_tool_term_close((uint32)dm_json_u64(pstRoot, "/term_id", 0u));
  }
  if (DM_OK != iRc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
    return iRc;
  }
  bf__rpc_emit_ok(pfDone, pvUser);
  return DM_OK;
}

static int bf__rpc_tool_handle_browser_cu(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                                          dm_in const dm_json_val_t *pstRoot,
                                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_jbuf_st stB;
  int iRc = DM_OK;

  if (BF_RPC_TOOL_BROWSER_EXTRACT == u32LinkID)
  {
    const char *pcHtml = dm_json_str(pstRoot, "/html", "<html></html>");
    char *pcOut = NULL;
    size_t uOutLen = 0u;
    iRc = bf_biz_tool_browser_extract(dm_json_int(pstRoot, "/proj_id", 0), pcHtml, strlen(pcHtml),
                                      &pcOut, &uOutLen);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__jbuf_init(&stB, uOutLen + 64u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "dom", (NULL != pcOut) ? pcOut : "");
    bf__jbuf_append(&stB, "}");
    bf_biz_tool_free_buf(pcOut);
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (BF_RPC_TOOL_BROWSER_LOCK == u32LinkID)
  {
    const char *pcKind = dm_json_str(pstRoot, "/lock_kind", "takeover");
    bf_tool_lock_kind_et eKind =
        (0 == strcmp(pcKind, "autofill")) ? BF_TOOL_LOCK_AUTOFILL : BF_TOOL_LOCK_TAKEOVER;
    bf_browser_lock_state_st stLock;
    memset(&stLock, 0, sizeof(stLock));
    iRc = bf_biz_tool_browser_lock(dm_json_int(pstRoot, "/proj_id", 0), eKind,
                                   dm_json_bool(pstRoot, "/active", DM_FALSE),
                                   dm_json_str(pstRoot, "/origin", NULL), &stLock);
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__jbuf_init(&stB, 160u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "autofill_locked", stLock.bAutofillLocked);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "takeover_count", (uint64)stLock.u32TakeoverCount);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (BF_RPC_TOOL_TAKEOVER_REQUEST == u32LinkID)
  {
    bf_sec_todo_req_st stReq;
    char acTodoID[65];
    memset(&stReq, 0, sizeof(stReq));
    memset(acTodoID, 0, sizeof(acTodoID));
    stReq.eKind = BF_SEC_TODO_TAKEOVER;
    stReq.i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
    stReq.i64ConvID = dm_json_int(pstRoot, "/conv_id", 0);
    stReq.i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
    stReq.pcTitle = dm_json_str(pstRoot, "/title", "Human takeover requested");
    stReq.pcOriginDeviceID = g_stLocalRpc.acLocalDeviceID;
    iRc = gate_todo_open(&stReq, acTodoID, sizeof(acTodoID));
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    bf__jbuf_init(&stB, 128u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_str(&stB, DM_FALSE, "todo_id", acTodoID);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (BF_RPC_TOOL_CU_LEASE_RELEASE == u32LinkID)
  {
    bool_t bForce = dm_json_bool(pstRoot, "/force", DM_TRUE);
    /* AUD-15 移动端禁调（双重防线：路由层 + B4 内部均校验） */
    iRc = bf_biz_tool_cua_lease_release(u32Role, bForce, dm_json_int(pstRoot, "/bot_id", 0));
    if (DM_OK != iRc)
    {
      bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
      return iRc;
    }
    if (DM_TRUE == bForce)
    {
      bf_biz_tool_cua_set_takeover_paused(DM_TRUE);
    }
    bf__rpc_cua_stream_stop_internal(DM_TRUE);
    bf__rpc_emit_ok(pfDone, pvUser);
    return DM_OK;
  }
  if (BF_RPC_TOOL_CU_LEASE_STATUS == u32LinkID)
  {
    bf_cua_lease_st stL;
    memset(&stL, 0, sizeof(stL));
    (void)bf_biz_tool_cua_lease_status(bf_now_utc_ms(), &stL);
    bf__jbuf_init(&stB, 256u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "held", stL.bHeld);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "bot_id", stL.i64BotID);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "turn_id", stL.i64TurnID);
    bf__jbuf_kv_str(&stB, DM_TRUE, "holder_dev", stL.acHolderDev);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "expire_ms", stL.i64ExpireMs);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "takeover_paused", stL.bTakeoverPaused);
    bf__jbuf_kv_str(&stB, DM_TRUE, "control_mode", stL.acControlMode);
    bf__jbuf_kv_str(&stB, DM_TRUE, "cua_border_state", stL.acBorderState);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "preempt_count", (uint64)stL.u32PreemptCount);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "retry_base_sec", (uint64)stL.u32RetryBaseSec);
    bf__jbuf_kv_i64(&stB, DM_TRUE, "next_retry_at_ms", stL.i64NextRetryAtMs);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "auto_exited", stL.bAutoExited);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  {
    bf_tool_diag_snapshot_st stS;
    memset(&stS, 0, sizeof(stS));
    (void)bf_biz_tool_diag_snapshot(bf_now_utc_ms(), &stS);
    bf__jbuf_init(&stB, 256u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_u64(&stB, DM_FALSE, "terms", (uint64)stS.u32ActiveTerms);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "preview_tokens", (uint64)stS.u32ActivePreviewTokens);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "cua_held", stS.bCuaHeld);
    bf__jbuf_kv_u64(&stB, DM_TRUE, "cua_dropped_frames", bf__rpc_peer_stream_cua_dropped_count());
    bf__jbuf_kv_i64(&stB, DM_TRUE, "retention_days", (int64)stS.i32RetentionDays);
    bf__rpc_append_display_session_json(&stB);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
}

static int bf__rpc_tool_parse_cleanup_ids(dm_in const dm_json_val_t *pstRoot,
                                          dm_io bf__tool_db_rpc_ctx_st *pstC,
                                          dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf_tool_db_job_st *pstJ = &pstC->stJob;
  uint32 u32Idx = 0u;
  char acPtr[32];

  bf_str_copy(pstJ->acStr1, sizeof(pstJ->acStr1), dm_json_str(pstRoot, "/work_dir", ""));
  pstJ->bFlag1 = dm_json_bool(pstRoot, "/clear_all", DM_FALSE);
  pstJ->bFlag2 = dm_json_bool(pstRoot, "/dry_run", DM_FALSE);
  pstJ->i32Int1 = (int32)dm_json_int(pstRoot, "/days", 30);
  if (DM_FALSE == bf__json_has_int(pstRoot, "/ids/0"))
  {
    return DM_OK;
  }
  pstJ->pi64Ids = (int64 *)dm_calloc_tag(BF_ATTACH_CLEANUP_IDS_MAX, sizeof(int64), BF_RPC_MEM_TAG);
  if (NULL == pstJ->pi64Ids)
  {
    bf__tool_db_rpc_ctx_free(pstC);
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  for (u32Idx = 0u; u32Idx < BF_ATTACH_CLEANUP_IDS_MAX; u32Idx++)
  {
    (void)snprintf(acPtr, sizeof(acPtr), "/ids/%u", (unsigned)u32Idx);
    if (DM_FALSE == bf__json_has_int(pstRoot, acPtr))
    {
      break;
    }
    pstJ->pi64Ids[pstJ->u32IdCount++] = dm_json_int(pstRoot, acPtr, 0);
  }
  (void)snprintf(acPtr, sizeof(acPtr), "/ids/%u", (unsigned)BF_ATTACH_CLEANUP_IDS_MAX);
  if (DM_TRUE == bf__json_has_int(pstRoot, acPtr))
  {
    bf__tool_db_rpc_ctx_free(pstC);
    bf__rpc_emit_err(pfDone, pvUser, DM_OVERFLOW, "ids array exceeds 512 limit");
    return DM_OVERFLOW;
  }
  return DM_OK;
}

static int bf__rpc_tool_db_submit(dm_in uint32 u32LinkID, dm_in const dm_json_val_t *pstRoot,
                                  dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  bf__tool_db_rpc_ctx_st *pstC = NULL;
  bf_tool_db_job_st *pstJ = NULL;
  bf_tool_db_op_et eOp = bf__rpc_link_to_tool_db_op(u32LinkID);
  int iRc = DM_OK;

  if (0 == (int)eOp)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_LINK_ERR_NOT_FOUND, NULL);
    return DM_LINK_ERR_NOT_FOUND;
  }
  pstC = (bf__tool_db_rpc_ctx_st *)dm_calloc_tag(1u, sizeof(*pstC), BF_RPC_MEM_TAG);
  if (NULL == pstC)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_ALLOC;
  }
  pstC->u32LinkID = u32LinkID;
  pstC->pfDone = pfDone;
  pstC->pvUser = pvUser;
  pstJ = &pstC->stJob;
  pstJ->eOp = eOp;
  pstJ->i64ID = dm_json_int(pstRoot, "/id", 0);
  pstJ->i64ProjID = dm_json_int(pstRoot, "/proj_id", 0);
  pstJ->i64BotID = dm_json_int(pstRoot, "/bot_id", 0);
  pstJ->i64ConvID = dm_json_int(pstRoot, "/conv_id", 0);
  pstJ->i64TurnID = dm_json_int(pstRoot, "/turn_id", 0);
  pstJ->u32Limit = (uint32)dm_json_u64(pstRoot, "/limit", 100u);

  if (BF_RPC_TOOL_BROWSER_ACL_SET == u32LinkID)
  {
    bf_str_copy(pstJ->acStr1, sizeof(pstJ->acStr1), dm_json_str(pstRoot, "/mode", ""));
    bf_str_copy(pstJ->acStr2, sizeof(pstJ->acStr2), dm_json_str(pstRoot, "/pattern", ""));
    pstJ->bFlag1 = dm_json_bool(pstRoot, "/enabled", DM_TRUE);
  }
  else if (BF_RPC_TOOL_GIT_REVIEW_ADD == u32LinkID)
  {
    bf_str_copy(pstJ->acStr1, sizeof(pstJ->acStr1), dm_json_str(pstRoot, "/file_path", ""));
    bf_str_copy(pstJ->acStr2, sizeof(pstJ->acStr2), dm_json_str(pstRoot, "/body", ""));
    pstJ->i32Int1 = (int32)dm_json_int(pstRoot, "/line_no", 1);
  }
  else if (BF_RPC_TOOL_GIT_REVIEW_LIST == u32LinkID)
  {
    bf_str_copy(pstJ->acStr1, sizeof(pstJ->acStr1), dm_json_str(pstRoot, "/status", ""));
  }
  else if (BF_RPC_TOOL_GIT_REVIEW_RESOLVE == u32LinkID)
  {
    bf_str_copy(pstJ->acStr1, sizeof(pstJ->acStr1), dm_json_str(pstRoot, "/reply_note", ""));
  }
  else if (BF_RPC_TOOL_FILE_ATTACH_ADD == u32LinkID)
  {
    bf_str_copy(pstJ->acStr1, sizeof(pstJ->acStr1), dm_json_str(pstRoot, "/work_dir", ""));
    bf_str_copy(pstJ->acStr2, sizeof(pstJ->acStr2), dm_json_str(pstRoot, "/file_path", ""));
    bf_str_copy(pstJ->acStr3, sizeof(pstJ->acStr3), dm_json_str(pstRoot, "/mime_type", ""));
    bf_str_copy(pstJ->acStr4, sizeof(pstJ->acStr4), dm_json_str(pstRoot, "/storage_mode", "ref"));
  }
  else if (BF_RPC_TOOL_ATTACHMENT_POLICY_SET == u32LinkID)
  {
    pstJ->i32Int1 = (int32)dm_json_int(pstRoot, "/retention_days", -1);
  }
  else if (BF_RPC_TOOL_CU_AUDIT_LIST == u32LinkID)
  {
    pstJ->u32AudCap = BF_CUA_AUDIT_LIMIT_MAX;
    pstJ->pastAudOut = (bf_tool_cu_audit_item_st *)dm_calloc_tag(
        pstJ->u32AudCap, sizeof(*pstJ->pastAudOut), BF_RPC_MEM_TAG);
    if (NULL == pstJ->pastAudOut)
    {
      bf__tool_db_rpc_ctx_free(pstC);
      bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
      return DM_ALLOC;
    }
  }
  else if (BF_RPC_TOOL_ATTACHMENT_CLEANUP == u32LinkID)
  {
    iRc = bf__rpc_tool_parse_cleanup_ids(pstRoot, pstC, pfDone, pvUser);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  iRc = bf_biz_tool_run_db_async(pstJ, bf__tool_db_done, pstC);
  if (DM_OK != iRc)
  {
    bf__tool_db_rpc_ctx_free(pstC);
    bf__rpc_emit_err(pfDone, pvUser, iRc, NULL);
  }
  return iRc;
}

static int bf__rpc_handle_tool(dm_in uint32 u32Role, dm_in uint32 u32LinkID,
                               dm_in const char *pcReqJson, dm_in size_t uReqLen,
                               dm_in const dm_json_val_t *pstRoot, dm_in bf_api_rpc_done_cb pfDone,
                               dm_io void *pvUser)
{
  switch (u32LinkID)
  {
  case BF_RPC_TOOL_TERM_OPEN:
  case BF_RPC_TOOL_TERM_WRITE:
  case BF_RPC_TOOL_TERM_RESIZE:
  case BF_RPC_TOOL_TERM_CLOSE:
  case BF_RPC_TOOL_TERM_HISTORY:
    return bf__rpc_tool_handle_term(u32Role, u32LinkID, pstRoot, pfDone, pvUser);
  case BF_RPC_TOOL_BROWSER_CDP:
    return bf__rpc_handle_tool_browser_cdp(u32Role, pcReqJson, uReqLen, pstRoot, pfDone, pvUser);
  case BF_RPC_TOOL_BROWSER_ACT:
    return bf__rpc_handle_tool_browser_act(u32Role, pcReqJson, uReqLen, pstRoot, pfDone, pvUser);
  case BF_RPC_TOOL_BROWSER_TAKEOVER_RESOLVE:
    return bf__rpc_handle_tool_browser_takeover_resolve(pstRoot, pfDone, pvUser);
  case BF_RPC_TOOL_BROWSER_EXTRACT:
  case BF_RPC_TOOL_BROWSER_LOCK:
  case BF_RPC_TOOL_TAKEOVER_REQUEST:
  case BF_RPC_TOOL_CU_LEASE_RELEASE:
  case BF_RPC_TOOL_CU_LEASE_STATUS:
  case BF_RPC_TOOL_DIAG_SNAPSHOT:
    return bf__rpc_tool_handle_browser_cu(u32Role, u32LinkID, pstRoot, pfDone, pvUser);
  case BF_RPC_TOOL_GIT_STATUS:
  case BF_RPC_TOOL_GIT_DIFF:
  case BF_RPC_TOOL_GIT_LOG:
  case BF_RPC_TOOL_GIT_STAGE_HUNK:
    return bf__rpc_handle_tool_git(u32Role, u32LinkID, pstRoot, pfDone, pvUser);
  case BF_RPC_TOOL_FILE_PREVIEW_TOKEN:
    return bf__rpc_handle_tool_preview_token(u32Role, pstRoot, pfDone, pvUser);
  case BF_RPC_TOOL_ATTACHMENT_SAVE:
    return bf__rpc_handle_tool_attach_save(pstRoot, pfDone, pvUser);
  case BF_RPC_TOOL_DIAG_HARNESS:
    return bf__rpc_handle_tool_diag_harness(u32Role, pstRoot, pfDone, pvUser);
  case BF_RPC_TOOL_CU_ACTION:
    return bf__rpc_handle_cua_action(u32Role, pstRoot, pfDone, pvUser);
  default:
    return bf__rpc_tool_db_submit(u32LinkID, pstRoot, pfDone, pvUser);
  }
}

int bf__rpc_dispatch_tool_cluster(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                                  dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                  dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = bf__rpc_parse_json(pcReqJson, uReqLen, &iErr);
  const dm_json_val_t *pstRoot = NULL;
  int iRc = DM_OK;

  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX, "invalid json");
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  if ((u32LinkID >= BF_RPC_TOOL_TERM_OPEN) && (u32LinkID <= BF_RPC_TOOL_DIAG_SNAPSHOT))
  {
    bool_t bProxied =
        bf__rpc_try_proxy_term(u32LinkID, pcReqJson, uReqLen, pstRoot, pfDone, pvUser, &iRc);
    if ((DM_FALSE == bProxied) && (BF_RPC_TOOL_CU_ACTION == u32LinkID))
    {
      bProxied = bf__rpc_try_proxy_cua_action(pcReqJson, uReqLen, pstRoot, pfDone, pvUser, &iRc);
    }
    if ((DM_FALSE == bProxied) && (BF_RPC_TOOL_CU_LEASE_RELEASE == u32LinkID))
    {
      bProxied = bf__rpc_try_proxy_cua_lease_release(u32Role, pcReqJson, uReqLen, pstRoot, pfDone,
                                                     pvUser, &iRc);
    }
    if ((DM_FALSE == bProxied) && (BF_RPC_TOOL_FILE_PREVIEW_TOKEN == u32LinkID) &&
        (0u == (u32Role & DM_ROLE_PEER)) && (DM_FALSE == bf__rpc_lb_proxy_is_loopback_req(pstRoot)))
    {
      bProxied = bf__rpc_try_proxy_tool_preview_token(u32Role, pcReqJson, uReqLen, pstRoot, pfDone,
                                                      pvUser, &iRc);
    }
    if ((DM_FALSE == bProxied) && (BF_RPC_TOOL_ATTACHMENT_SAVE == u32LinkID) &&
        (0u == (u32Role & DM_ROLE_PEER)))
    {
      bProxied = bf__rpc_try_proxy_tool_attach_save(u32Role, pcReqJson, uReqLen, pstRoot, pfDone,
                                                    pvUser, &iRc);
    }
    if (DM_FALSE == bProxied)
    {
      iRc = bf__rpc_handle_tool(u32Role, u32LinkID, pcReqJson, uReqLen, pstRoot, pfDone, pvUser);
    }
  }
  else
  {
    bool_t bProxied = DM_FALSE;
    if (BF_RPC_DEV_TOOL_EXEC == u32LinkID)
    {
      bProxied = bf__rpc_try_proxy_dev_tool_exec(pcReqJson, uReqLen, pstRoot, pfDone, pvUser, &iRc);
    }
    else if (BF_RPC_DEV_REMOTE_CONTROL_POLICY == u32LinkID)
    {
      if (0u != (u32Role & DM_ROLE_MOBILE))
      {
        const char *pcAct = dm_json_str(pstRoot, "/action", "get");
        if (0 != strcmp(pcAct, "get"))
        {
          bf__rpc_sec_deny_log("MOBILE_POLICY_DENY", DM_PERM, "rpc", u32Role, u32LinkID,
                               DM_CONN_ID_INVALID, "remote_policy_mutate_forbidden");
          bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "mobile role can only query remote policy");
          dm_json_doc_free(pstDoc);
          return DM_PERM;
        }
      }
      bProxied = bf__rpc_try_proxy_remote_policy(pcReqJson, uReqLen, pstRoot, pfDone, pvUser, &iRc);
    }
    if (DM_FALSE == bProxied)
    {
      iRc = bf__rpc_handle_cluster(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen, pstRoot, pfDone,
                                   pvUser);
    }
  }

  dm_json_doc_free(pstDoc);
  return iRc;
}

/* BF-711: 跨设备 5696 预览代理（20s = 8s Stage-1 peer + <=15s M7 waiter） */
#define BF_RPC_PREV_WAIT_MAX 16u
#define BF_RPC_PREV_STAGE_MS 8000u
#define BF_RPC_PREV_M7_MAX_MS 15000u
#define BF_RPC_PREV_TOTAL_MS 20000u

typedef struct bf__rpc_prev_waiter
{
  bool_t bUsed, bStage2;
  uint32 u32Gen, u32MaxUses;
  int64 i64StartMonoMs, i64ProjID, i64TtlMs, i64SizeBytes;
  uint64 u64DeadlineMonoMs;
  char acTargetDev[64], acSha256[65], acMime[96], acName[160];
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__rpc_prev_waiter_st;

typedef struct bf__rpc_prev_stage_cb
{
  uint32 u32Slot, u32Gen;
} bf__rpc_prev_stage_cb_st;

static bf__rpc_prev_waiter_st g_astPrevW[BF_RPC_PREV_WAIT_MAX];
static bf_sched_deadline_st g_stPrevDl;
static uint32 g_u32PrevWGen = 1u;

static void bf__prev_dl_rearm(void)
{
  uint32 u32I = 0u;
  bool_t bHasWork = DM_FALSE;
  uint64 u64MinDl = 0u;
  for (u32I = 0u; u32I < BF_RPC_PREV_WAIT_MAX; u32I++)
  {
    const bf__rpc_prev_waiter_st *pstW = &g_astPrevW[u32I];
    if ((DM_FALSE == pstW->bUsed) || (0u == pstW->u64DeadlineMonoMs))
      continue;
    if ((DM_FALSE == bHasWork) || ((int64)(pstW->u64DeadlineMonoMs - u64MinDl) < 0))
    {
      u64MinDl = pstW->u64DeadlineMonoMs;
      bHasWork = DM_TRUE;
    }
  }
  bf_sched_deadline_rearm(&g_stPrevDl, bHasWork, u64MinDl);
}

static void bf__prev_w_clear(dm_io bf__rpc_prev_waiter_st *pstW)
{
  uint32 u32NextGen = ++g_u32PrevWGen;
  memset(pstW, 0, sizeof(*pstW));
  pstW->u32Gen = u32NextGen;
  bf__prev_dl_rearm();
}

static void bf__prev_w_fail(dm_io bf__rpc_prev_waiter_st *pstW, dm_in int iRc,
                            dm_in const char *pcMsg)
{
  bf_api_rpc_done_cb pfDone = pstW->pfDone;
  void *pvUser = pstW->pvUser;
  bf__prev_w_clear(pstW);
  if (NULL != pfDone)
    bf__rpc_emit_err(pfDone, pvUser, iRc, pcMsg);
}

static void bf__prev_w_complete(dm_io bf__rpc_prev_waiter_st *pstW, dm_in const char *pcLocalPath)
{
  bf__rpc_prev_waiter_st stSnap = *pstW;
  bf__prev_w_clear(pstW);
  bf__prev_mint_local_and_emit(stSnap.i64ProjID, pcLocalPath, stSnap.acSha256, stSnap.acMime,
                               stSnap.acName, stSnap.i64SizeBytes, stSnap.i64TtlMs,
                               stSnap.u32MaxUses, stSnap.pfDone, stSnap.pvUser);
}

static void bf__prev_on_dl_due(dm_io void *pvUser)
{
  uint32 u32I = 0u;
  uint64 u64Now = (uint64)bf_now_mono_ms();
  (void)pvUser;
  for (u32I = 0u; u32I < BF_RPC_PREV_WAIT_MAX; u32I++)
  {
    bf__rpc_prev_waiter_st *pstW = &g_astPrevW[u32I];
    if ((DM_FALSE == pstW->bUsed) || (0u == pstW->u64DeadlineMonoMs))
      continue;
    if ((int64)(u64Now - pstW->u64DeadlineMonoMs) >= 0)
      bf__prev_w_fail(pstW, DM_TIMEOUT, "remote preview blob transfer timed out");
  }
  bf__prev_dl_rearm();
}

static void bf__prev_sanitize_detail(dm_in const char *pcIn, dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uI = 0u, uO = 0u;
  if ((NULL == pcOut) || (0u == uCap))
    return;
  for (uI = 0u; (NULL != pcIn) && ('\0' != pcIn[uI]) && ((uO + 1u) < uCap); uI++)
    pcOut[uO++] =
        (((unsigned char)pcIn[uI] < 0x20u) || (0x7Fu == (unsigned char)pcIn[uI])) ? ' ' : pcIn[uI];
  while ((uO > 0u) && (' ' == pcOut[uO - 1u]))
    uO--;
  pcOut[uO] = '\0';
}

static int bf__prev_extract_peer_err(dm_in int iRc, dm_in const dm_json_val_t *pstR,
                                     dm_out char *pcMsgOut, dm_in size_t uMsgCap)
{
  int iErrRc = (DM_OK != iRc) ? iRc : DM_FAILD;
  char acName[64] = {0}, acDetail[161] = {0};
  if (NULL != pstR)
  {
    int64 i64Code = dm_json_int(pstR, "/error/code", 0);
    const char *pcMsg = dm_json_str(pstR, "/error/message", "");
    if ('\0' == pcMsg[0])
      pcMsg = dm_json_str(pstR, "/message", "");
    if ((0 != i64Code) && (i64Code >= -2147483647LL) && (i64Code <= 2147483647LL))
      iErrRc = (int)i64Code;
    bf__prev_sanitize_detail(dm_json_str(pstR, "/error/name", ""), acName, sizeof(acName));
    bf__prev_sanitize_detail(pcMsg, acDetail, sizeof(acDetail));
  }
  if (('\0' != acName[0]) && ('\0' != acDetail[0]) && (0 != strcmp(acName, acDetail)))
    (void)snprintf(pcMsgOut, uMsgCap, "remote peer preview stage failed (%s: %s)", acName,
                   acDetail);
  else
    (void)snprintf(pcMsgOut, uMsgCap, "remote peer preview stage failed (%s)",
                   ('\0' != acDetail[0]) ? acDetail
                   : ('\0' != acName[0]) ? acName
                                         : bf_errno_name(iErrRc));
  return iErrRc;
}

static void bf__prev_w_on_stage_resp(dm_in int iRc, dm_in const char *pcRespJson,
                                     dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf__rpc_prev_stage_cb_st *pstCb = (bf__rpc_prev_stage_cb_st *)pvUser;
  bf__rpc_prev_waiter_st *pstW = NULL;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcSha = NULL;
  char acCasPath[1024], acPull[192], acErrMsg[256];
  dm_fs_st stFs;
  int64 i64Elapsed = 0;
  uint32 u32RemMs = 0u, u32I = 0u;
  bool_t bPulling = DM_FALSE, bCasHit = DM_FALSE;

  if (NULL == pstCb)
    return;
  if (pstCb->u32Slot < BF_RPC_PREV_WAIT_MAX)
    pstW = &g_astPrevW[pstCb->u32Slot];
  if ((NULL == pstW) || (DM_FALSE == pstW->bUsed) || (pstW->u32Gen != pstCb->u32Gen))
  {
    dm_free_tag(pstCb);
    return;
  }
  dm_free_tag(pstCb);
  if ((NULL != pcRespJson) && (uRespLen > 0u))
  {
    pstDoc = dm_json_read(pcRespJson, uRespLen, 16384u, NULL);
    pstR = (NULL != pstDoc) ? dm_json_doc_root(pstDoc) : NULL;
  }
  if ((DM_OK != iRc) || (NULL == pcRespJson) || (0u == uRespLen))
  {
    int iErrRc = bf__prev_extract_peer_err(iRc, pstR, acErrMsg, sizeof(acErrMsg));
    dm_json_doc_free(pstDoc);
    bf__prev_w_fail(pstW, iErrRc, acErrMsg);
    return;
  }
  pcSha = (NULL != pstR) ? dm_json_str(pstR, "/sha256", "") : "";
  if ((NULL == pstDoc) || (64u != strlen(pcSha)))
  {
    bool_t bHasErr = ((NULL != pstR) && ((0 != dm_json_int(pstR, "/error/code", 0)) ||
                                         ('\0' != dm_json_str(pstR, "/error/message", "")[0]) ||
                                         ('\0' != dm_json_str(pstR, "/error/name", "")[0]) ||
                                         ('\0' != dm_json_str(pstR, "/message", "")[0])))
                         ? DM_TRUE
                         : DM_FALSE;
    int iErrRc = (DM_TRUE == bHasErr)
                     ? bf__prev_extract_peer_err(DM_FAILD, pstR, acErrMsg, sizeof(acErrMsg))
                     : ((NULL == pstDoc) ? DM_JSON_SYNTAX : DM_NOT_FOUND);
    dm_json_doc_free(pstDoc);
    bf__prev_w_fail(pstW, iErrRc,
                    (DM_TRUE == bHasErr) ? acErrMsg : "peer preview stage missing sha256");
    return;
  }
  bf_str_copy(pstW->acSha256, sizeof(pstW->acSha256), pcSha);
  bf_str_copy(pstW->acMime, sizeof(pstW->acMime), dm_json_str(pstR, "/mime_type", ""));
  bf_str_copy(pstW->acName, sizeof(pstW->acName), dm_json_str(pstR, "/file_name", ""));
  pstW->i64SizeBytes = dm_json_int(pstR, "/size_bytes", 0);
  dm_json_doc_free(pstDoc);
  if (('\0' != g_stLocalRpc.acDataDir[0]) &&
      (snprintf(acCasPath, sizeof(acCasPath), "%s/files/blobs/sha256/%.2s/%.2s/%s",
                g_stLocalRpc.acDataDir, pstW->acSha256, pstW->acSha256 + 2u, pstW->acSha256) > 0))
  {
    memset(&stFs, 0, sizeof(stFs));
    if ((0 == dm_fs_stat(NULL, &stFs, acCasPath, NULL)) &&
        (0100000u == ((uint64)dm_fs_get_statbuf(&stFs)->st_mode & 0170000u)))
      bCasHit = DM_TRUE;
    dm_fs_req_cleanup(&stFs);
  }
  if (DM_TRUE == bCasHit)
  {
    bf__prev_w_complete(pstW, acCasPath);
    return;
  }
  i64Elapsed = (int64)bf_now_mono_ms() - pstW->i64StartMonoMs;
  if (i64Elapsed >= (int64)BF_RPC_PREV_TOTAL_MS)
  {
    bf__prev_w_fail(pstW, DM_TIMEOUT, "preview proxy total deadline exceeded");
    return;
  }
  u32RemMs = (uint32)((int64)BF_RPC_PREV_TOTAL_MS - ((i64Elapsed > 0) ? i64Elapsed : 0));
  if (u32RemMs > BF_RPC_PREV_M7_MAX_MS)
    u32RemMs = BF_RPC_PREV_M7_MAX_MS;
  for (u32I = 0u; u32I < BF_RPC_PREV_WAIT_MAX; u32I++)
    if ((&g_astPrevW[u32I] != pstW) && (DM_TRUE == g_astPrevW[u32I].bUsed) &&
        (DM_TRUE == g_astPrevW[u32I].bStage2) &&
        (0 == strcmp(g_astPrevW[u32I].acSha256, pstW->acSha256)) &&
        (0 == strcmp(g_astPrevW[u32I].acTargetDev, pstW->acTargetDev)))
      bPulling = DM_TRUE;
  pstW->bStage2 = DM_TRUE;
  if ((NULL == g_stPrevDl.pfOnDue) || (DM_TRUE == g_stPrevDl.bStopping))
    bf_sched_deadline_init(&g_stPrevDl, bf__prev_on_dl_due, NULL);
  pstW->u64DeadlineMonoMs = (uint64)bf_now_mono_ms() + (uint64)u32RemMs;
  bf__prev_dl_rearm();
  if (DM_FALSE == bPulling)
  {
    int iN = snprintf(acPull, sizeof(acPull), "{\"sha256\":\"%s\",\"req_id\":\"prev_%.12s\"}",
                      pstW->acSha256, pstW->acSha256);
    if ((iN <= 0) || ((size_t)iN >= sizeof(acPull)) ||
        (DM_OK !=
         bf_svc_sync_send_blob(pstW->acTargetDev, BF_BLOB_FRAME_ATTACH_REQ, acPull, (uint32)iN)))
      bf__prev_w_fail(pstW, DM_IO, "failed to request remote blob frame");
  }
}

bool_t bf__rpc_proxy_tool_preview_fallback(dm_in const char *pcTargetDevOpt,
                                           dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                           dm_in int64 i64ProjID, dm_in int64 i64TtlMsOpt,
                                           dm_in uint32 u32MaxUsesOpt,
                                           dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser,
                                           dm_out int *piRcOut)
{
  const char *pcPeer = NULL;
  bf_cluster_status_st stSt;
  bf__rpc_prev_stage_cb_st *pstCb = NULL;
  uint32 u32Slot = BF_RPC_PREV_WAIT_MAX, u32I = 0u;
  int iRc = DM_OK;

  *piRcOut = DM_OK;
  if ((NULL != pcTargetDevOpt) && ('\0' != pcTargetDevOpt[0]) &&
      (0 != strcmp(pcTargetDevOpt, "local")) &&
      (0 != strcmp(pcTargetDevOpt, g_stLocalRpc.acLocalDeviceID)))
    pcPeer = pcTargetDevOpt;
  else if ((DM_OK == bf_cluster_status_get(&stSt)) && (BF_CROLE_PRIMARY != stSt.eRole) &&
           ('\0' != stSt.acPrimaryDeviceID[0]) &&
           (0 != strcmp(stSt.acPrimaryDeviceID, g_stLocalRpc.acLocalDeviceID)))
    pcPeer = stSt.acPrimaryDeviceID;
  if ((NULL == pcPeer) || (DM_FALSE == bf_svc_sync_has_authed_peer(pcPeer)))
    return DM_FALSE;
  for (u32I = 0u; (u32I < BF_RPC_PREV_WAIT_MAX) && (u32Slot >= BF_RPC_PREV_WAIT_MAX); u32I++)
    if (DM_FALSE == g_astPrevW[u32I].bUsed)
      u32Slot = u32I;
  if (u32Slot >= BF_RPC_PREV_WAIT_MAX)
  {
    *piRcOut = DM_BUSY;
    bf__rpc_emit_err(pfDone, pvUser, DM_BUSY, "too many concurrent remote preview requests");
    return DM_TRUE;
  }
  pstCb = (bf__rpc_prev_stage_cb_st *)dm_calloc_tag(1u, sizeof(*pstCb), BF_RPC_MEM_TAG);
  if (NULL == pstCb)
  {
    *piRcOut = DM_ALLOC;
    bf__rpc_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
    return DM_TRUE;
  }
  memset(&g_astPrevW[u32Slot], 0, sizeof(g_astPrevW[u32Slot]));
  g_astPrevW[u32Slot].bUsed = DM_TRUE;
  g_astPrevW[u32Slot].u32Gen = ++g_u32PrevWGen;
  g_astPrevW[u32Slot].i64StartMonoMs = (int64)bf_now_mono_ms();
  g_astPrevW[u32Slot].i64ProjID = i64ProjID;
  g_astPrevW[u32Slot].i64TtlMs = i64TtlMsOpt;
  g_astPrevW[u32Slot].u32MaxUses = u32MaxUsesOpt;
  bf_str_copy(g_astPrevW[u32Slot].acTargetDev, sizeof(g_astPrevW[u32Slot].acTargetDev), pcPeer);
  g_astPrevW[u32Slot].pfDone = pfDone;
  g_astPrevW[u32Slot].pvUser = pvUser;
  pstCb->u32Slot = u32Slot;
  pstCb->u32Gen = g_astPrevW[u32Slot].u32Gen;
  iRc = bf_svc_sync_rpc_call_peer_checked(
      pcPeer, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, 0u, (NULL != pcReqJson) ? pcReqJson : "{}",
      (NULL != pcReqJson) ? uReqLen : 2u, BF_RPC_PREV_STAGE_MS, bf__prev_w_on_stage_resp, pstCb);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstCb);
    bf__prev_w_fail(&g_astPrevW[u32Slot], iRc, "remote peer preview rpc dispatch failed");
    *piRcOut = iRc;
  }
  return DM_TRUE;
}

void bf__rpc_on_blob_committed(dm_in const char *pcSha256Hex, dm_in const char *pcLocalPath,
                               dm_io void *pvUser)
{
  uint32 u32I = 0u;
  (void)pvUser;
  if ((NULL == pcSha256Hex) || (64u != strlen(pcSha256Hex)) || (NULL == pcLocalPath) ||
      ('\0' == pcLocalPath[0]))
    return;
  for (u32I = 0u; u32I < BF_RPC_PREV_WAIT_MAX; u32I++)
    if ((DM_TRUE == g_astPrevW[u32I].bUsed) && (DM_TRUE == g_astPrevW[u32I].bStage2) &&
        (0 == strcmp(g_astPrevW[u32I].acSha256, pcSha256Hex)))
      bf__prev_w_complete(&g_astPrevW[u32I], pcLocalPath);
}

void bf__rpc_preview_proxy_on_peer_lost(dm_in const char *pcPeerID)
{
  uint32 u32I = 0u;
  if ((NULL == pcPeerID) || ('\0' == pcPeerID[0]))
    return;
  bf__rpc_lb_proxy_on_peer_lost(pcPeerID);
  for (u32I = 0u; u32I < BF_RPC_PREV_WAIT_MAX; u32I++)
    if ((DM_TRUE == g_astPrevW[u32I].bUsed) &&
        (0 == strcmp(g_astPrevW[u32I].acTargetDev, pcPeerID)))
      bf__prev_w_fail(&g_astPrevW[u32I], BF_CLUSTER_E_DEVICE_OFFLINE,
                      "remote preview peer disconnected");
}

static void bf__prev_abort_all(dm_in const char *pcReason)
{
  for (uint32 u32I = 0u; u32I < BF_RPC_PREV_WAIT_MAX; u32I++)
    if (DM_TRUE == g_astPrevW[u32I].bUsed)
      bf__prev_w_fail(&g_astPrevW[u32I], DM_CANCELLED, pcReason);
}
void bf__rpc_preview_proxy_reset_all(void)
{
  bf__rpc_lb_proxy_reset_all();
  bf__prev_abort_all("account session reset");
}
void bf__rpc_preview_proxy_fini(void)
{
  bf__rpc_lb_proxy_fini();
  bf__prev_abort_all("local rpc shutdown");
  bf_sched_deadline_fini(&g_stPrevDl);
}
