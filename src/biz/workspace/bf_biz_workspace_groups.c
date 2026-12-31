/**
 ******************************************************************************
 * @file    bf_biz_workspace_groups.c
 * @brief   BF-1147 跨设备项目分组同步文档（ws_proj_group_doc 原子落库、边界归一化、
 *          proj_uid <-> local project_id 映射、Follower 代理改写、M3 同步与 TOPIC_PROJ 推送）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.workspace"

#include "bf_biz_workspace_priv.h"

#include "../../svc/push/bf_svc_push.h"
#include "../../svc/sync/bf_svc_sync.h"
#include "common/bf_jbuf.h"

#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

#define BF_WS_PGRP_MAX 64u
#define BF_WS_PGRP_PROJS_MAX 128u
#define BF_WS_PGRP_ID_MAX 64u
#define BF_WS_PGRP_NAME_MAX 128u
#define BF_WS_PGRP_JSON_MAX 131072u
#define BF_WS_PGRP_DOC_KEY_DEFAULT "default"

typedef struct ws_pgrp_item
{
  char acId[BF_WS_PGRP_ID_MAX + 1u];
  char acName[BF_WS_PGRP_NAME_MAX + 1u];
  char aacProjUids[BF_WS_PGRP_PROJS_MAX][BF_WS_UID_CAP];
  uint32 u32ProjUidCount;
  bool_t bCollapsed;
  int32 i32SortOrder;
  uint32 u32InputIdx;
} ws_pgrp_item_st;

typedef struct ws_pgrp_doc
{
  ws_pgrp_item_st *pastItems;
  uint32 u32Count;
  uint32 u32Cap;
  int64 i64UpdatedMs;
} ws_pgrp_doc_st;

static int64 s_i64LastSyncProjGroupsMs = 0;

static void ws__pgrp_doc_fini(dm_io ws_pgrp_doc_st *pstDoc)
{
  if (NULL != pstDoc->pastItems)
  {
    dm_free_tag(pstDoc->pastItems);
    pstDoc->pastItems = NULL;
  }
  pstDoc->u32Count = 0u;
  pstDoc->u32Cap = 0u;
}

static void ws__pgrp_set_last_sync_ms(dm_in int64 i64Ms)
{
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  s_i64LastSyncProjGroupsMs = i64Ms;
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
}

static int64 ws__pgrp_get_last_sync_ms(void)
{
  int64 i64Ms = 0;
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_lock(&g_stWsMgr.stCacheMu);
  }
  i64Ms = s_i64LastSyncProjGroupsMs;
  if (DM_TRUE == g_stWsMgr.bCacheMuInited)
  {
    dm_mutex_unlock(&g_stWsMgr.stCacheMu);
  }
  return i64Ms;
}

static void ws__emit_proj_groups_updated(dm_in int64 i64UpdatedMs)
{
  char acBuf[128];
  int iN = snprintf(acBuf, sizeof(acBuf), "{\"event\":\"proj_groups_updated\",\"updated_ms\":%lld}",
                    (long long)i64UpdatedMs);
  if ((iN > 0) && ((size_t)iN < sizeof(acBuf)))
  {
    (void)push_emit(BF_WS__TOPIC_PROJ, "proj_groups", acBuf, (uint32)iN);
  }
}

static size_t ws__pgrp_trimmed_bounds(dm_in const char *pcSrc, dm_out const char **ppcStart)
{
  const char *pcA = NULL;
  const char *pcB = NULL;
  if ((NULL == pcSrc) || (NULL == ppcStart))
  {
    return 0u;
  }
  pcA = pcSrc;
  while ((' ' == *pcA) || ('\t' == *pcA) || ('\r' == *pcA) || ('\n' == *pcA))
  {
    pcA++;
  }
  pcB = pcA + strlen(pcA);
  while ((pcB > pcA) &&
         ((' ' == pcB[-1]) || ('\t' == pcB[-1]) || ('\r' == pcB[-1]) || ('\n' == pcB[-1])))
  {
    pcB--;
  }
  *ppcStart = pcA;
  return (size_t)(pcB - pcA);
}

static bool_t ws__pgrp_uid_by_id_db(dm_in dm_db_st *pstDb, dm_in int64 i64LocalID,
                                    dm_out char *pcUidOut, dm_in size_t uCap)
{
  dm_stmt_st *pstS = NULL;
  bool_t bOk = DM_FALSE;

  if ((NULL == pstDb) || (i64LocalID <= 0) || (NULL == pcUidOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcUidOut[0] = '\0';
  if (DM_OK == dm_db_prep(pstDb, "SELECT proj_uid FROM chat_proj WHERE id=?1;", &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, i64LocalID);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      const char *pcU = dm_db_col_text(pstS, 0);
      if ((NULL != pcU) && ('\0' != pcU[0]))
      {
        bf_str_copy(pcUidOut, uCap, pcU);
        bOk = DM_TRUE;
      }
    }
    dm_db_finalize(pstS);
  }
  return bOk;
}

static bool_t ws__pgrp_id_by_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                    dm_out int64 *pi64LocalIdOut)
{
  dm_stmt_st *pstS = NULL;
  bool_t bOk = DM_FALSE;

  if ((NULL == pstDb) || (NULL == pcUid) || ('\0' == pcUid[0]) || (NULL == pi64LocalIdOut))
  {
    return DM_FALSE;
  }
  *pi64LocalIdOut = 0;
  if (DM_OK == dm_db_prep(pstDb, "SELECT id FROM chat_proj WHERE proj_uid=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      int64 i64Id = dm_db_col_int64(pstS, 0);
      if (i64Id > 0)
      {
        *pi64LocalIdOut = i64Id;
        bOk = DM_TRUE;
      }
    }
    dm_db_finalize(pstS);
  }
  return bOk;
}

static bool_t ws__pgrp_doc_has_id(dm_in const ws_pgrp_doc_st *pstDoc, dm_in const char *pcId)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < pstDoc->u32Count; u32I++)
  {
    if (0 == strcmp(pstDoc->pastItems[u32I].acId, pcId))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t ws__pgrp_uid_already_owned(dm_in const ws_pgrp_doc_st *pstDoc,
                                         dm_in const ws_pgrp_item_st *pstCur,
                                         dm_in const char *pcUid)
{
  uint32 u32I = 0u;
  uint32 u32J = 0u;
  for (u32I = 0u; u32I < pstDoc->u32Count; u32I++)
  {
    const ws_pgrp_item_st *pstIt = &pstDoc->pastItems[u32I];
    for (u32J = 0u; u32J < pstIt->u32ProjUidCount; u32J++)
    {
      if (0 == strcmp(pstIt->aacProjUids[u32J], pcUid))
      {
        return DM_TRUE;
      }
    }
  }
  for (u32J = 0u; u32J < pstCur->u32ProjUidCount; u32J++)
  {
    if (0 == strcmp(pstCur->aacProjUids[u32J], pcUid))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int ws__pgrp_parse_member_uids_db(dm_in dm_db_st *pstDb, dm_in const dm_json_val_t *pstObj,
                                         dm_in bool_t bStrict, dm_in const ws_pgrp_doc_st *pstDoc,
                                         dm_io ws_pgrp_item_st *pstItem)
{
  const dm_json_val_t *pstUids = dm_json_obj_get(pstObj, "proj_uids");
  const dm_json_val_t *pstIds = dm_json_obj_get(pstObj, "project_ids");
  bool_t bUseUids = DM_FALSE;
  size_t uCnt = 0u;
  size_t uI = 0u;

  if ((NULL != pstUids) && (DM_JSON_ARR != dm_json_val_type(pstUids)))
  {
    return (DM_TRUE == bStrict) ? DM_INVALID : DM_OK;
  }
  if ((NULL != pstIds) && (DM_JSON_ARR != dm_json_val_type(pstIds)))
  {
    return (DM_TRUE == bStrict) ? DM_INVALID : DM_OK;
  }
  if (NULL != pstUids)
  {
    size_t uUidCnt = dm_json_arr_size(pstUids);
    size_t uIdCnt = (NULL != pstIds) ? dm_json_arr_size(pstIds) : 0u;
    bUseUids = ((uUidCnt > 0u) || (0u == uIdCnt)) ? DM_TRUE : DM_FALSE;
  }
  if (DM_TRUE == bUseUids)
  {
    uCnt = dm_json_arr_size(pstUids);
    if ((DM_TRUE == bStrict) && (uCnt > BF_WS_PGRP_PROJS_MAX))
    {
      return DM_INVALID;
    }
    for (uI = 0u; (uI < uCnt) && (pstItem->u32ProjUidCount < BF_WS_PGRP_PROJS_MAX); uI++)
    {
      const dm_json_val_t *pstV = dm_json_arr_get(pstUids, uI);
      const char *pcRaw = (NULL != pstV) ? dm_json_val_str(pstV, NULL) : NULL;
      const char *pcStart = NULL;
      size_t uLen = 0u;
      char acUid[BF_WS_UID_CAP];
      if (NULL == pcRaw)
      {
        continue;
      }
      uLen = ws__pgrp_trimmed_bounds(pcRaw, &pcStart);
      if ((0u == uLen) || (uLen >= BF_WS_UID_CAP))
      {
        if ((DM_TRUE == bStrict) && (uLen >= BF_WS_UID_CAP))
        {
          return DM_INVALID;
        }
        continue;
      }
      memcpy(acUid, pcStart, uLen);
      acUid[uLen] = '\0';
      if (DM_FALSE == ws__pgrp_uid_already_owned(pstDoc, pstItem, acUid))
      {
        bf_str_copy(pstItem->aacProjUids[pstItem->u32ProjUidCount++], BF_WS_UID_CAP, acUid);
      }
    }
    return DM_OK;
  }
  if (NULL == pstIds)
  {
    return DM_OK;
  }
  uCnt = dm_json_arr_size(pstIds);
  if ((DM_TRUE == bStrict) && (uCnt > BF_WS_PGRP_PROJS_MAX))
  {
    return DM_INVALID;
  }
  for (uI = 0u; (uI < uCnt) && (pstItem->u32ProjUidCount < BF_WS_PGRP_PROJS_MAX); uI++)
  {
    const dm_json_val_t *pstV = dm_json_arr_get(pstIds, uI);
    int64 i64Pid = 0;
    char acUid[BF_WS_UID_CAP];
    if ((NULL == pstV) || (DM_FALSE == dm_json_val_int(pstV, &i64Pid)) || (i64Pid <= 0))
    {
      continue;
    }
    if ((DM_TRUE == ws__pgrp_uid_by_id_db(pstDb, i64Pid, acUid, sizeof(acUid))) &&
        (DM_FALSE == ws__pgrp_uid_already_owned(pstDoc, pstItem, acUid)))
    {
      bf_str_copy(pstItem->aacProjUids[pstItem->u32ProjUidCount++], BF_WS_UID_CAP, acUid);
    }
  }
  return DM_OK;
}

static int ws__pgrp_parse_one_group_db(dm_in dm_db_st *pstDb, dm_in const dm_json_val_t *pstObj,
                                       dm_in uint32 u32InputIdx, dm_in bool_t bStrict,
                                       dm_io ws_pgrp_doc_st *pstDoc)
{
  const dm_json_val_t *pstV = NULL;
  const char *pcRaw = NULL;
  const char *pcStart = NULL;
  size_t uLen = 0u;
  ws_pgrp_item_st *pstSlot = NULL;
  int64 i64Ord = (int64)u32InputIdx;
  bool_t bCol = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstObj) || (DM_JSON_OBJ != dm_json_val_type(pstObj)))
  {
    return (DM_TRUE == bStrict) ? DM_INVALID : DM_OK;
  }
  pstSlot = &pstDoc->pastItems[pstDoc->u32Count];
  memset(pstSlot, 0, sizeof(*pstSlot));

  pstV = dm_json_obj_get(pstObj, "id");
  pcRaw = (NULL != pstV) ? dm_json_val_str(pstV, NULL) : NULL;
  uLen = ws__pgrp_trimmed_bounds(pcRaw, &pcStart);
  if ((0u == uLen) || (uLen > BF_WS_PGRP_ID_MAX))
  {
    return (DM_TRUE == bStrict) ? DM_INVALID : DM_OK;
  }
  memcpy(pstSlot->acId, pcStart, uLen);
  pstSlot->acId[uLen] = '\0';

  pstV = dm_json_obj_get(pstObj, "name");
  pcRaw = (NULL != pstV) ? dm_json_val_str(pstV, NULL) : NULL;
  uLen = ws__pgrp_trimmed_bounds(pcRaw, &pcStart);
  if ((0u == uLen) || (uLen > BF_WS_PGRP_NAME_MAX))
  {
    return (DM_TRUE == bStrict) ? DM_INVALID : DM_OK;
  }
  memcpy(pstSlot->acName, pcStart, uLen);
  pstSlot->acName[uLen] = '\0';

  /* unique group.id: first group wins */
  if (DM_TRUE == ws__pgrp_doc_has_id(pstDoc, pstSlot->acId))
  {
    return DM_OK;
  }

  pstV = dm_json_obj_get(pstObj, "collapsed");
  if ((NULL != pstV) && (DM_TRUE == dm_json_val_bool(pstV, &bCol)))
  {
    pstSlot->bCollapsed = bCol;
  }
  pstV = dm_json_obj_get(pstObj, "sort_order");
  if ((NULL != pstV) && (DM_TRUE == dm_json_val_int(pstV, &i64Ord)))
  {
    if (i64Ord < -1000000)
    {
      i64Ord = -1000000;
    }
    if (i64Ord > 1000000)
    {
      i64Ord = 1000000;
    }
  }
  pstSlot->i32SortOrder = (int32)i64Ord;
  pstSlot->u32InputIdx = u32InputIdx;

  iRc = ws__pgrp_parse_member_uids_db(pstDb, pstObj, bStrict, pstDoc, pstSlot);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstDoc->u32Count++;
  return DM_OK;
}

static void ws__pgrp_sort_and_normalize_order(dm_io ws_pgrp_doc_st *pstDoc)
{
  uint32 u32I = 0u;
  ws_pgrp_item_st *pstTmp = NULL;

  if (pstDoc->u32Count <= 1u)
  {
    if (1u == pstDoc->u32Count)
    {
      pstDoc->pastItems[0].i32SortOrder = 0;
    }
    return;
  }
  pstTmp = (ws_pgrp_item_st *)dm_malloc_tag(sizeof(*pstTmp), DM_MEM_TAG_SCENARIO);
  if (NULL != pstTmp)
  {
    for (u32I = 1u; u32I < pstDoc->u32Count; u32I++)
    {
      uint32 u32J = u32I;
      memcpy(pstTmp, &pstDoc->pastItems[u32I], sizeof(*pstTmp));
      while ((u32J > 0u) && (pstDoc->pastItems[u32J - 1u].i32SortOrder > pstTmp->i32SortOrder))
      {
        memcpy(&pstDoc->pastItems[u32J], &pstDoc->pastItems[u32J - 1u], sizeof(*pstTmp));
        u32J--;
      }
      memcpy(&pstDoc->pastItems[u32J], pstTmp, sizeof(*pstTmp));
    }
    dm_free_tag(pstTmp);
  }
  for (u32I = 0u; u32I < pstDoc->u32Count; u32I++)
  {
    pstDoc->pastItems[u32I].i32SortOrder = (int32)u32I;
  }
}

static int ws__pgrp_parse_arr_db(dm_in dm_db_st *pstDb, dm_in const dm_json_val_t *pstGroupsArr,
                                 dm_in bool_t bStrict, dm_out ws_pgrp_doc_st *pstDocOut)
{
  size_t uRawCnt = 0u;
  size_t uCap = 0u;
  size_t uI = 0u;
  int iRc = DM_OK;

  memset(pstDocOut, 0, sizeof(*pstDocOut));
  if ((NULL == pstGroupsArr) || (DM_JSON_ARR != dm_json_val_type(pstGroupsArr)))
  {
    return DM_INVALID;
  }
  uRawCnt = dm_json_arr_size(pstGroupsArr);
  if ((DM_TRUE == bStrict) && (uRawCnt > BF_WS_PGRP_MAX))
  {
    return DM_INVALID;
  }
  uCap = (uRawCnt > BF_WS_PGRP_MAX) ? BF_WS_PGRP_MAX : uRawCnt;
  if (0u == uCap)
  {
    return DM_OK;
  }
  pstDocOut->pastItems =
      (ws_pgrp_item_st *)dm_calloc_tag(uCap, sizeof(ws_pgrp_item_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstDocOut->pastItems)
  {
    return DM_ALLOC;
  }
  pstDocOut->u32Cap = (uint32)uCap;

  for (uI = 0u; (uI < uRawCnt) && (pstDocOut->u32Count < pstDocOut->u32Cap); uI++)
  {
    const dm_json_val_t *pstObj = dm_json_arr_get(pstGroupsArr, uI);
    iRc = ws__pgrp_parse_one_group_db(pstDb, pstObj, (uint32)uI, bStrict, pstDocOut);
    if (DM_OK != iRc)
    {
      ws__pgrp_doc_fini(pstDocOut);
      return iRc;
    }
  }
  ws__pgrp_sort_and_normalize_order(pstDocOut);
  return DM_OK;
}

static int ws__pgrp_append_local_ids_json_db(dm_in dm_db_st *pstDb,
                                             dm_in const ws_pgrp_item_st *pstIt,
                                             dm_io bf_jbuf_st *pstOut)
{
  uint32 u32J = 0u;
  uint32 u32Emitted = 0u;
  char acNum[64];

  if (DM_OK != bf_jbuf_append_s(pstOut, ",\"project_ids\":["))
  {
    return DM_ALLOC;
  }
  for (u32J = 0u; u32J < pstIt->u32ProjUidCount; u32J++)
  {
    int64 i64Pid = 0;
    if (DM_FALSE == ws__pgrp_id_by_uid_db(pstDb, pstIt->aacProjUids[u32J], &i64Pid))
    {
      continue;
    }
    (void)snprintf(acNum, sizeof(acNum), "%s%lld", (u32Emitted > 0u) ? "," : "", (long long)i64Pid);
    if (DM_OK != bf_jbuf_append_s(pstOut, acNum))
    {
      return DM_ALLOC;
    }
    u32Emitted++;
  }
  return bf_jbuf_append_c(pstOut, ']');
}

static int ws__pgrp_append_one_group_json_db(dm_in dm_db_st *pstDb,
                                             dm_in const ws_pgrp_item_st *pstIt,
                                             dm_in bool_t bIncludeLocalIds,
                                             dm_io bf_jbuf_st *pstOut)
{
  uint32 u32J = 0u;
  char acNum[64];

  if ((DM_OK != bf_jbuf_append_s(pstOut, "{\"id\":")) ||
      (DM_OK != bf_jbuf_append_json_str(pstOut, pstIt->acId)) ||
      (DM_OK != bf_jbuf_append_s(pstOut, ",\"name\":")) ||
      (DM_OK != bf_jbuf_append_json_str(pstOut, pstIt->acName)) ||
      (DM_OK != bf_jbuf_append_s(pstOut, ",\"proj_uids\":[")))
  {
    return DM_ALLOC;
  }
  for (u32J = 0u; u32J < pstIt->u32ProjUidCount; u32J++)
  {
    if ((u32J > 0u) && (DM_OK != bf_jbuf_append_c(pstOut, ',')))
    {
      return DM_ALLOC;
    }
    if (DM_OK != bf_jbuf_append_json_str(pstOut, pstIt->aacProjUids[u32J]))
    {
      return DM_ALLOC;
    }
  }
  if (DM_OK != bf_jbuf_append_c(pstOut, ']'))
  {
    return DM_ALLOC;
  }
  if ((DM_TRUE == bIncludeLocalIds) &&
      (DM_OK != ws__pgrp_append_local_ids_json_db(pstDb, pstIt, pstOut)))
  {
    return DM_ALLOC;
  }
  (void)snprintf(acNum, sizeof(acNum), ",\"collapsed\":%s,\"sort_order\":%d}",
                 (DM_TRUE == pstIt->bCollapsed) ? "true" : "false", (int)pstIt->i32SortOrder);
  return bf_jbuf_append_s(pstOut, acNum);
}

static int ws__pgrp_append_groups_json_db(dm_in dm_db_st *pstDb, dm_in const ws_pgrp_doc_st *pstDoc,
                                          dm_in bool_t bIncludeLocalIds, dm_io bf_jbuf_st *pstOut)
{
  uint32 u32I = 0u;

  if (DM_OK != bf_jbuf_append_c(pstOut, '['))
  {
    return DM_ALLOC;
  }
  for (u32I = 0u; u32I < pstDoc->u32Count; u32I++)
  {
    if ((u32I > 0u) && (DM_OK != bf_jbuf_append_c(pstOut, ',')))
    {
      return DM_ALLOC;
    }
    if (DM_OK != ws__pgrp_append_one_group_json_db(pstDb, &pstDoc->pastItems[u32I],
                                                   bIncludeLocalIds, pstOut))
    {
      return DM_ALLOC;
    }
  }
  return bf_jbuf_append_c(pstOut, ']');
}

static int ws__pgrp_read_doc_db(dm_in dm_db_st *pstDb, dm_in const char *pcDocKey,
                                dm_out ws_pgrp_doc_st *pstDocOut, dm_out bool_t *pbFoundOut)
{
  dm_stmt_st *pstS = NULL;
  const char *pcGroupsJson = NULL;
  int64 i64UpdatedMs = 0;
  dm_json_doc_t *pstJson = NULL;
  int iRc = DM_OK;

  memset(pstDocOut, 0, sizeof(*pstDocOut));
  if (NULL != pbFoundOut)
  {
    *pbFoundOut = DM_FALSE;
  }
  iRc = dm_db_prep(pstDb, "SELECT groups_json, updated_ms FROM ws_proj_group_doc WHERE doc_key=?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcDocKey, -1);
  iRc = dm_db_step(pstS);
  if (DM_DB_ROW != iRc)
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_OK : iRc;
  }
  if (NULL != pbFoundOut)
  {
    *pbFoundOut = DM_TRUE;
  }
  pcGroupsJson = dm_db_col_text(pstS, 0);
  i64UpdatedMs = dm_db_col_int64(pstS, 1);
  if ((NULL != pcGroupsJson) && ('[' == pcGroupsJson[0]))
  {
    pstJson = dm_json_read(pcGroupsJson, strlen(pcGroupsJson), BF_WS_PGRP_JSON_MAX, NULL);
  }
  dm_db_finalize(pstS);

  if (NULL != pstJson)
  {
    iRc = ws__pgrp_parse_arr_db(pstDb, dm_json_doc_root(pstJson), DM_FALSE, pstDocOut);
    dm_json_doc_free(pstJson);
    if (DM_OK != iRc)
    {
      return iRc;
    }
  }
  pstDocOut->i64UpdatedMs = i64UpdatedMs;
  return DM_OK;
}

static int ws__pgrp_upsert_db(dm_in dm_db_st *pstDb, dm_in const char *pcDocKey,
                              dm_in const char *pcGroupsJson, dm_in int64 i64UpdatedMs)
{
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  iRc = dm_db_prep(pstDb,
                   "INSERT INTO ws_proj_group_doc(doc_key, groups_json, updated_ms) "
                   "VALUES(?1, ?2, ?3) "
                   "ON CONFLICT(doc_key) DO UPDATE SET "
                   "groups_json=excluded.groups_json, updated_ms=excluded.updated_ms;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcDocKey, -1);
  (void)dm_db_bind_text(pstS, 2, pcGroupsJson, -1);
  (void)dm_db_bind_int64(pstS, 3, i64UpdatedMs);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  return iRc;
}

/* ======================== DDL 初始化 ======================== */

int ws__groups_init_ddl_db(dm_in dm_db_st *pstDb)
{
  if (NULL == pstDb)
  {
    return DM_INVALID;
  }
  return dm_db_exec(pstDb, "CREATE TABLE IF NOT EXISTS ws_proj_group_doc ("
                           "doc_key TEXT PRIMARY KEY,"
                           "groups_json TEXT NOT NULL DEFAULT '[]',"
                           "updated_ms INTEGER NOT NULL DEFAULT 0"
                           ");");
}

/* ======================== 异步公开 API ======================== */

typedef enum ws_pgrp_job_kind
{
  WS_PGRP_JOB_GET = 0,
  WS_PGRP_JOB_SET = 1,
  WS_PGRP_JOB_REWRITE_PRIMARY = 2,
  WS_PGRP_JOB_REMAP_RESP = 3
} ws_pgrp_job_kind_et;

typedef struct ws_pgrp_job
{
  ws_pgrp_job_kind_et eKind;
  char *pcReqJson;
  size_t uReqLen;
  bf_ws_raw_json_cb pfDone;
  void *pvUser;
  char *pcRespJson;
  size_t uRespLen;
  int64 i64UpdatedMs;
} ws_pgrp_job_st;

static int ws__pgrp_build_resp_json(dm_in dm_db_st *pstDb, dm_in const ws_pgrp_doc_st *pstDoc,
                                    dm_in bool_t bWithOk, dm_in bool_t bWithUpdatedMs,
                                    dm_in bool_t bIncludeLocalIds, dm_out char **ppcOut,
                                    dm_out size_t *puLenOut)
{
  bf_jbuf_st stB;
  char acTail[96];
  int iRc = DM_OK;

  memset(&stB, 0, sizeof(stB));
  stB.uMaxCap = BF_WS_PGRP_JSON_MAX;
  iRc = bf_jbuf_append_s(&stB, (DM_TRUE == bWithOk) ? "{\"ok\":true,\"groups\":" : "{\"groups\":");
  if (DM_OK == iRc)
  {
    iRc = ws__pgrp_append_groups_json_db(pstDb, pstDoc, bIncludeLocalIds, &stB);
  }
  if (DM_OK == iRc)
  {
    if (DM_TRUE == bWithUpdatedMs)
    {
      (void)snprintf(acTail, sizeof(acTail), ",\"updated_ms\":%lld}",
                     (long long)pstDoc->i64UpdatedMs);
      iRc = bf_jbuf_append_s(&stB, acTail);
    }
    else
    {
      iRc = bf_jbuf_append_c(&stB, '}');
    }
  }
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stB);
    return iRc;
  }
  *ppcOut = stB.pcBuf;
  *puLenOut = stB.uLen;
  return DM_OK;
}

static int ws__pgrp_job_set_db(dm_in dm_db_st *pstDb, dm_io ws_pgrp_job_st *pstJ)
{
  dm_json_doc_t *pstReq = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const dm_json_val_t *pstArr = NULL;
  ws_pgrp_doc_st stDoc;
  bf_jbuf_st stStore;
  dm_stmt_st *pstS = NULL;
  int64 i64PrevMs = 0;
  int64 i64NowMs = bf_now_utc_ms();
  int iRc = DM_OK;

  memset(&stDoc, 0, sizeof(stDoc));
  memset(&stStore, 0, sizeof(stStore));
  stStore.uMaxCap = BF_WS_PGRP_JSON_MAX;

  if ((NULL == pstJ->pcReqJson) || (0u == pstJ->uReqLen))
  {
    return DM_INVALID;
  }
  pstReq = dm_json_read(pstJ->pcReqJson, pstJ->uReqLen, BF_WS_PGRP_JSON_MAX, NULL);
  if (NULL == pstReq)
  {
    return DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstReq);
  pstArr = (NULL != pstRoot) ? dm_json_obj_get(pstRoot, "groups") : NULL;
  iRc = ws__pgrp_parse_arr_db(pstDb, pstArr, DM_TRUE, &stDoc);
  dm_json_doc_free(pstReq);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT updated_ms FROM ws_proj_group_doc WHERE doc_key=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, BF_WS_PGRP_DOC_KEY_DEFAULT, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      i64PrevMs = dm_db_col_int64(pstS, 0);
    }
    dm_db_finalize(pstS);
  }
  if (i64NowMs <= i64PrevMs)
  {
    i64NowMs = i64PrevMs + 1;
  }
  stDoc.i64UpdatedMs = i64NowMs;

  iRc = ws__pgrp_append_groups_json_db(pstDb, &stDoc, DM_FALSE, &stStore);
  if (DM_OK == iRc)
  {
    iRc = ws__pgrp_upsert_db(pstDb, BF_WS_PGRP_DOC_KEY_DEFAULT, stStore.pcBuf, i64NowMs);
  }
  bf_jbuf_fini(&stStore);
  if (DM_OK == iRc)
  {
    pstJ->i64UpdatedMs = i64NowMs;
    iRc = ws__pgrp_build_resp_json(pstDb, &stDoc, DM_TRUE, DM_TRUE, DM_TRUE, &pstJ->pcRespJson,
                                   &pstJ->uRespLen);
  }
  ws__pgrp_doc_fini(&stDoc);
  return iRc;
}

static int ws__pgrp_job_transform_db(dm_in dm_db_st *pstDb, dm_io ws_pgrp_job_st *pstJ)
{
  dm_json_doc_t *pstReq = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const dm_json_val_t *pstArr = NULL;
  ws_pgrp_doc_st stDoc;
  bool_t bStrict = (WS_PGRP_JOB_REWRITE_PRIMARY == pstJ->eKind) ? DM_TRUE : DM_FALSE;
  int iRc = DM_OK;

  memset(&stDoc, 0, sizeof(stDoc));
  if ((NULL == pstJ->pcReqJson) || (0u == pstJ->uReqLen))
  {
    return DM_INVALID;
  }
  pstReq = dm_json_read(pstJ->pcReqJson, pstJ->uReqLen, BF_WS_PGRP_JSON_MAX, NULL);
  if (NULL == pstReq)
  {
    return DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstReq);
  pstArr = (NULL != pstRoot) ? dm_json_obj_get(pstRoot, "groups") : NULL;
  iRc = ws__pgrp_parse_arr_db(pstDb, pstArr, bStrict, &stDoc);
  if (DM_OK == iRc)
  {
    stDoc.i64UpdatedMs = dm_json_int(pstRoot, "/updated_ms", 0);
  }
  dm_json_doc_free(pstReq);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  if (WS_PGRP_JOB_REWRITE_PRIMARY == pstJ->eKind)
  {
    iRc = ws__pgrp_build_resp_json(pstDb, &stDoc, DM_FALSE, DM_FALSE, DM_FALSE, &pstJ->pcRespJson,
                                   &pstJ->uRespLen);
  }
  else
  {
    iRc = ws__pgrp_build_resp_json(pstDb, &stDoc, DM_TRUE, DM_TRUE, DM_TRUE, &pstJ->pcRespJson,
                                   &pstJ->uRespLen);
  }
  ws__pgrp_doc_fini(&stDoc);
  return iRc;
}

static int ws__pgrp_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  ws_pgrp_job_st *pstJ = (ws_pgrp_job_st *)pvUser;
  ws_pgrp_doc_st stDoc;
  int iRc = DM_OK;

  if ((NULL == pstDb) || (NULL == pstJ))
  {
    return DM_INVALID;
  }
  if (WS_PGRP_JOB_GET == pstJ->eKind)
  {
    iRc = ws__pgrp_read_doc_db(pstDb, BF_WS_PGRP_DOC_KEY_DEFAULT, &stDoc, NULL);
    if (DM_OK == iRc)
    {
      iRc = ws__pgrp_build_resp_json(pstDb, &stDoc, DM_FALSE, DM_TRUE, DM_TRUE, &pstJ->pcRespJson,
                                     &pstJ->uRespLen);
    }
    ws__pgrp_doc_fini(&stDoc);
    return iRc;
  }
  if (WS_PGRP_JOB_SET == pstJ->eKind)
  {
    return ws__pgrp_job_set_db(pstDb, pstJ);
  }
  return ws__pgrp_job_transform_db(pstDb, pstJ);
}

static void ws__pgrp_db_done(dm_in int iRc, dm_io void *pvUser)
{
  ws_pgrp_job_st *pstJ = (ws_pgrp_job_st *)pvUser;
  if (NULL == pstJ)
  {
    return;
  }
  if ((DM_OK == iRc) && (WS_PGRP_JOB_SET == pstJ->eKind) && (DM_TRUE == g_stWsMgr.bInited))
  {
    (void)sync_notify_change("proj_groups", BF_WS_PGRP_DOC_KEY_DEFAULT, NULL);
    ws__emit_proj_groups_updated(pstJ->i64UpdatedMs);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pcRespJson, pstJ->uRespLen, pstJ->pvUser);
  }
  if (NULL != pstJ->pcReqJson)
  {
    dm_free_tag(pstJ->pcReqJson);
  }
  if (NULL != pstJ->pcRespJson)
  {
    dm_free_tag(pstJ->pcRespJson);
  }
  dm_free_tag(pstJ);
}

static int ws__pgrp_submit_job(dm_in ws_pgrp_job_kind_et eKind, dm_in const char *pcReqJson,
                               dm_in size_t uReqLen, dm_in bf_ws_raw_json_cb pfDone,
                               dm_io void *pvUser)
{
  ws_pgrp_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (DM_FALSE == g_stWsMgr.bInited)
  {
    return DM_FAILD;
  }
  pstJ = (ws_pgrp_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->eKind = eKind;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  if ((NULL != pcReqJson) && (uReqLen > 0u))
  {
    pstJ->pcReqJson = (char *)dm_malloc_tag(uReqLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL == pstJ->pcReqJson)
    {
      dm_free_tag(pstJ);
      return DM_ALLOC;
    }
    memcpy(pstJ->pcReqJson, pcReqJson, uReqLen);
    pstJ->pcReqJson[uReqLen] = '\0';
    pstJ->uReqLen = uReqLen;
  }
  iRc = dm_db_submit(ws__pgrp_db_job, ws__pgrp_db_done, pstJ);
  if (DM_OK != iRc)
  {
    if (NULL != pstJ->pcReqJson)
    {
      dm_free_tag(pstJ->pcReqJson);
    }
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_ws_proj_groups_get_json(dm_in bf_ws_raw_json_cb pfDone, dm_io void *pvUser)
{
  return ws__pgrp_submit_job(WS_PGRP_JOB_GET, NULL, 0u, pfDone, pvUser);
}

int bf_ws_proj_groups_set_json(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                               dm_in bf_ws_raw_json_cb pfDone, dm_io void *pvUser)
{
  if ((NULL == pcReqJson) || (0u == uReqLen))
  {
    return DM_INVALID;
  }
  return ws__pgrp_submit_job(WS_PGRP_JOB_SET, pcReqJson, uReqLen, pfDone, pvUser);
}

int bf_ws_proj_groups_rewrite_for_primary_async(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                                dm_in bf_ws_raw_json_cb pfDone, dm_io void *pvUser)
{
  if ((NULL == pcReqJson) || (0u == uReqLen))
  {
    return DM_INVALID;
  }
  return ws__pgrp_submit_job(WS_PGRP_JOB_REWRITE_PRIMARY, pcReqJson, uReqLen, pfDone, pvUser);
}

int bf_ws_proj_groups_remap_resp_async(dm_in const char *pcRespJson, dm_in size_t uRespLen,
                                       dm_in bf_ws_raw_json_cb pfDone, dm_io void *pvUser)
{
  if ((NULL == pcRespJson) || (0u == uRespLen))
  {
    return DM_INVALID;
  }
  return ws__pgrp_submit_job(WS_PGRP_JOB_REMAP_RESP, pcRespJson, uRespLen, pfDone, pvUser);
}

/* ======================== M3 同步实体 'proj_groups' 回调 ======================== */

int ws__sync_serialize_proj_groups_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                      dm_out char **ppcJsonOut, dm_io void *pvCtx)
{
  ws_pgrp_doc_st stDoc;
  bool_t bFound = DM_FALSE;
  bf_jbuf_st stSb;
  char acTail[96];
  int iRc = DM_OK;

  (void)pvCtx;
  if ((NULL == pstDb) || (NULL == pcUid) || ('\0' == pcUid[0]) || (NULL == ppcJsonOut))
  {
    return DM_INVALID;
  }
  *ppcJsonOut = NULL;
  iRc = ws__pgrp_read_doc_db(pstDb, pcUid, &stDoc, &bFound);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_FALSE == bFound)
  {
    ws__pgrp_doc_fini(&stDoc);
    return DM_NOT_FOUND;
  }

  memset(&stSb, 0, sizeof(stSb));
  stSb.uMaxCap = BF_WS_PGRP_JSON_MAX;
  iRc = bf_jbuf_append_s(&stSb, "{\"doc_key\":");
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_json_str(&stSb, pcUid);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_jbuf_append_s(&stSb, ",\"groups\":");
  }
  if (DM_OK == iRc)
  {
    iRc = ws__pgrp_append_groups_json_db(pstDb, &stDoc, DM_FALSE, &stSb);
  }
  if (DM_OK == iRc)
  {
    (void)snprintf(acTail, sizeof(acTail), ",\"updated_ms\":%lld}", (long long)stDoc.i64UpdatedMs);
    iRc = bf_jbuf_append_s(&stSb, acTail);
  }
  ws__pgrp_doc_fini(&stDoc);
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stSb);
    return iRc;
  }
  *ppcJsonOut = stSb.pcBuf;
  return DM_OK;
}

int ws__sync_apply_proj_groups_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                  dm_in const char *pcJson, dm_io void *pvCtx)
{
  dm_json_doc_t *pstDocJson = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const dm_json_val_t *pstArr = NULL;
  ws_pgrp_doc_st stDoc;
  bf_jbuf_st stStore;
  dm_stmt_st *pstS = NULL;
  bool_t bHasRow = DM_FALSE;
  int64 i64ExistMs = 0;
  int64 i64InMs = 0;
  int iRc = DM_OK;

  (void)pvCtx;
  if ((NULL == pstDb) || (NULL == pcUid) || ('\0' == pcUid[0]) || (NULL == pcJson))
  {
    return DM_INVALID;
  }
  pstDocJson = dm_json_read(pcJson, strlen(pcJson), BF_WS_PGRP_JSON_MAX, NULL);
  if (NULL == pstDocJson)
  {
    return DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstDocJson);
  pstArr = (NULL != pstRoot) ? dm_json_obj_get(pstRoot, "groups") : NULL;
  i64InMs = (NULL != pstRoot) ? dm_json_int(pstRoot, "/updated_ms", 0) : 0;
  if ((NULL == pstArr) || (DM_JSON_ARR != dm_json_val_type(pstArr)))
  {
    dm_json_doc_free(pstDocJson);
    return DM_INVALID;
  }

  /* LWW by updated_ms */
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT updated_ms FROM ws_proj_group_doc WHERE doc_key=?1;", &pstS))
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    if (DM_DB_ROW == dm_db_step(pstS))
    {
      bHasRow = DM_TRUE;
      i64ExistMs = dm_db_col_int64(pstS, 0);
    }
    dm_db_finalize(pstS);
  }
  if ((DM_TRUE == bHasRow) && (i64InMs < i64ExistMs))
  {
    dm_json_doc_free(pstDocJson);
    return DM_OK;
  }

  iRc = ws__pgrp_parse_arr_db(pstDb, pstArr, DM_FALSE, &stDoc);
  dm_json_doc_free(pstDocJson);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  memset(&stStore, 0, sizeof(stStore));
  stStore.uMaxCap = BF_WS_PGRP_JSON_MAX;
  iRc = ws__pgrp_append_groups_json_db(pstDb, &stDoc, DM_FALSE, &stStore);
  if (DM_OK == iRc)
  {
    iRc = ws__pgrp_upsert_db(pstDb, pcUid, stStore.pcBuf, i64InMs);
  }
  bf_jbuf_fini(&stStore);
  ws__pgrp_doc_fini(&stDoc);
  if (DM_OK == iRc)
  {
    ws__pgrp_set_last_sync_ms(i64InMs);
  }
  return iRc;
}

int bf_ws__sync_delete_proj_groups_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                      dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  (void)pvCtx;
  if ((NULL == pstDb) || (NULL == pcUid) || ('\0' == pcUid[0]))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb, "DELETE FROM ws_proj_group_doc WHERE doc_key=?1;", &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  if (DM_OK == iRc)
  {
    ws__pgrp_set_last_sync_ms(bf_now_utc_ms());
  }
  return iRc;
}

int ws__sync_digest_proj_groups_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                   dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  bf_jbuf_st stArr;
  bf_jbuf_st stHash;
  uint8 au8Dig[32];
  int iRc = DM_OK;

  (void)pvCtx;
  if ((NULL == pstDb) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), "proj_groups");
  memset(&stArr, 0, sizeof(stArr));
  memset(&stHash, 0, sizeof(stHash));
  stArr.uMaxCap = BF_WS_PGRP_JSON_MAX;
  stHash.uMaxCap = BF_WS_PGRP_JSON_MAX;

  if (DM_OK != bf_jbuf_append_c(&stArr, '['))
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT doc_key, groups_json, updated_ms FROM ws_proj_group_doc "
                   "ORDER BY doc_key ASC;",
                   &pstS);
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stArr);
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    const char *pcKey = dm_db_col_text(pstS, 0);
    const char *pcJson = dm_db_col_text(pstS, 1);
    int64 i64Ms = dm_db_col_int64(pstS, 2);
    char acMs[64];
    if ((pstOut->u32LiveCount > 0u) && (DM_OK != bf_jbuf_append_c(&stArr, ',')))
    {
      dm_db_finalize(pstS);
      bf_jbuf_fini(&stArr);
      bf_jbuf_fini(&stHash);
      return DM_ALLOC;
    }
    (void)snprintf(acMs, sizeof(acMs), "|%lld|", (long long)i64Ms);
    if ((DM_OK != bf_jbuf_append_json_str(&stArr, (NULL != pcKey) ? pcKey : "")) ||
        (DM_OK != bf_jbuf_append_s(&stHash, (NULL != pcKey) ? pcKey : "")) ||
        (DM_OK != bf_jbuf_append_s(&stHash, acMs)) ||
        (DM_OK != bf_jbuf_append_s(&stHash, (NULL != pcJson) ? pcJson : "[]")) ||
        (DM_OK != bf_jbuf_append_c(&stHash, '\n')))
    {
      dm_db_finalize(pstS);
      bf_jbuf_fini(&stArr);
      bf_jbuf_fini(&stHash);
      return DM_ALLOC;
    }
    pstOut->u32LiveCount++;
  }
  dm_db_finalize(pstS);
  if (DM_OK != iRc)
  {
    bf_jbuf_fini(&stArr);
    bf_jbuf_fini(&stHash);
    return iRc;
  }
  if (DM_OK != bf_jbuf_append_c(&stArr, ']'))
  {
    bf_jbuf_fini(&stArr);
    bf_jbuf_fini(&stHash);
    return DM_ALLOC;
  }

  memset(au8Dig, 0, sizeof(au8Dig));
  if ((NULL != stHash.pcBuf) && (stHash.uLen > 0u))
  {
    (void)dm_sha256_buf(stHash.pcBuf, stHash.uLen, au8Dig);
  }
  else
  {
    (void)dm_sha256_buf(stArr.pcBuf, stArr.uLen, au8Dig);
  }
  bf_jbuf_fini(&stHash);
  (void)dm_sha256_to_hex(au8Dig, pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex));
  pstOut->pcLiveUidsJson = stArr.pcBuf;
  return DM_OK;
}

void ws__sync_after_commit_proj_groups(dm_in uint32 u32AppliedCount, dm_io void *pvCtx)
{
  (void)pvCtx;
  if (u32AppliedCount > 0u)
  {
    int64 i64Ms = ws__pgrp_get_last_sync_ms();
    if (i64Ms <= 0)
    {
      i64Ms = bf_now_utc_ms();
    }
    ws__emit_proj_groups_updated(i64Ms);
  }
}
