/**
 ******************************************************************************
 * @file    bf_svc_sec_sync.c
 * @brief   M4 sec_gate_pending M3 跨设备同步实体注册与主循环线程安全事件回放。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.sec.sync"

#include "bf_svc_sec_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm/codec.h>
#include <dm/db.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <string.h>

static bf_dfx_rl_bucket_st g_stSecSyncApplyRlBkt;

#define BF_SEC_SYNC_EV_MAX 32u
#define BF_SEC_SYNC_UNMAPPED_SEEN_MAX 64u

static dm_mutex_t g_stSecSyncMu;
static bool_t g_bSecSyncMuInit = DM_FALSE;
static bf_sec_todo_sync_ev_st g_astSecSyncEv[BF_SEC_SYNC_EV_MAX];
static uint32 g_u32SecSyncEvCnt = 0u;
static char g_aacSecUnmappedSeen[BF_SEC_SYNC_UNMAPPED_SEEN_MAX][BF_SEC_ID_CAP];
static uint32 g_u32SecUnmappedHead = 0u;
static uint32 g_u32SecUnmappedCnt = 0u;
static bf_sync_ref_resolver_vtbl_st g_stSecRefRes;
static bool_t g_bSecRefResSet = DM_FALSE;

void bf_svc_sec_set_ref_resolver(dm_in const bf_sync_ref_resolver_vtbl_st *pstVtbl)
{
  if (NULL != pstVtbl)
  {
    g_stSecRefRes = *pstVtbl;
    g_bSecRefResSet = DM_TRUE;
  }
  else
  {
    memset(&g_stSecRefRes, 0, sizeof(g_stSecRefRes));
    g_bSecRefResSet = DM_FALSE;
  }
}

char *sec__dup_capped(dm_in const char *pcSrc, dm_in size_t uCap)
{
  size_t uLen = 0u;
  char *pcOut = NULL;

  if ((NULL == pcSrc) || (0u == uCap))
  {
    return NULL;
  }
  uLen = strlen(pcSrc);
  if (uLen >= uCap)
  {
    uLen = uCap - 1u;
  }
  pcOut = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcOut)
  {
    return NULL;
  }
  if (uLen > 0u)
  {
    memcpy(pcOut, pcSrc, uLen);
  }
  pcOut[uLen] = '\0';
  return pcOut;
}

void sec__free_str(dm_io char **ppcStr)
{
  if ((NULL != ppcStr) && (NULL != *ppcStr))
  {
    dm_free_tag(*ppcStr);
    *ppcStr = NULL;
  }
}

void sec__slot_detail_set(dm_io char **ppcHeap, dm_out char *pcInline, dm_in size_t uInlineCap,
                          dm_in const char *pcSrc)
{
  const char *pcEff = ((NULL != pcSrc) && ('\0' != pcSrc[0])) ? pcSrc : "{}";
  size_t uLen = strlen(pcEff);

  if ((NULL == ppcHeap) || (NULL == pcInline) || (0u == uInlineCap))
  {
    return;
  }
  if (uLen < uInlineCap)
  {
    sec__free_str(ppcHeap);
    memcpy(pcInline, pcEff, uLen + 1u);
  }
  else
  {
    char *pcNew = sec__dup_capped(pcEff, BF_SEC_OPT_CAP);
    sec__free_str(ppcHeap);
    *ppcHeap = pcNew;
    pcInline[0] = '\0';
  }
}

const char *sec__slot_detail_get(dm_in const char *pcHeap, dm_in const char *pcInline)
{
  if ((NULL != pcHeap) && ('\0' != pcHeap[0]))
  {
    return pcHeap;
  }
  if ((NULL != pcInline) && ('\0' != pcInline[0]))
  {
    return pcInline;
  }
  return "{}";
}

void sec__bytes_to_hex(dm_in const uint8 *pu8In, dm_in size_t uLen, dm_out char *pcOut)
{
  if ((NULL == pcOut) || ((NULL == pu8In) && (uLen > 0u)))
  {
    return;
  }
  if (uLen > ((SIZE_MAX - 1u) / 2u))
  {
    pcOut[0] = '\0';
    return;
  }
  (void)dm_hex_encode(pu8In, uLen, pcOut, (uLen * 2u) + 1u, DM_HEX_FLAG_LOWER);
}

bool_t sec__hex_to_bytes(dm_in const char *pcHex, dm_out uint8 *pu8Out, dm_in size_t uOutBytes)
{
  size_t uHexLen = 0u;
  size_t uDecoded = uOutBytes;

  if ((NULL == pcHex) || (NULL == pu8Out))
  {
    return DM_FALSE;
  }
  uHexLen = strlen(pcHex);
  if (uHexLen != (uOutBytes * 2u))
  {
    return DM_FALSE;
  }
  if ((DM_OK != dm_hex_decode(pcHex, uHexLen, pu8Out, &uDecoded)) || (uDecoded != uOutBytes))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

static void sec_sync__free_ev(dm_io bf_sec_todo_sync_ev_st *pstEv)
{
  if (NULL == pstEv)
  {
    return;
  }
  sec__free_str(&pstEv->pcOptionsJson);
  sec__free_str(&pstEv->pcAnswerJson);
}

static void sec_sync__ensure_mu(void)
{
  if (DM_FALSE == g_bSecSyncMuInit)
  {
    (void)dm_mutex_init(&g_stSecSyncMu);
    g_bSecSyncMuInit = DM_TRUE;
  }
}

static void sec_sync__push_ev(dm_io bf_sec_todo_sync_ev_st *pstEv)
{
  bool_t bPushed = DM_FALSE;

  sec_sync__ensure_mu();
  dm_mutex_lock(&g_stSecSyncMu);
  if (g_u32SecSyncEvCnt < BF_SEC_SYNC_EV_MAX)
  {
    g_astSecSyncEv[g_u32SecSyncEvCnt++] = *pstEv;
    bPushed = DM_TRUE;
  }
  dm_mutex_unlock(&g_stSecSyncMu);
  if (DM_FALSE == bPushed)
  {
    sec_sync__free_ev(pstEv);
  }
  else
  {
    pstEv->pcOptionsJson = NULL;
    pstEv->pcAnswerJson = NULL;
  }
}

void bf_svc_sec_flush_synced_events(void)
{
  bf_sec_todo_sync_ev_st astCopy[BF_SEC_SYNC_EV_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if (DM_FALSE == g_bSecSyncMuInit)
  {
    return;
  }
  dm_mutex_lock(&g_stSecSyncMu);
  u32Cnt = g_u32SecSyncEvCnt;
  if (u32Cnt > 0u)
  {
    memcpy(astCopy, g_astSecSyncEv, (size_t)u32Cnt * sizeof(astCopy[0]));
    g_u32SecSyncEvCnt = 0u;
  }
  dm_mutex_unlock(&g_stSecSyncMu);

  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    sec__todo_apply_synced_mem(&astCopy[u32I]);
    sec_sync__free_ev(&astCopy[u32I]);
  }
}

static bool_t sec_sync__ref_ready_db(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind)
{
  if ((DM_FALSE == g_bSecRefResSet) || (NULL == g_stSecRefRes.pfTableReadyDb) || (NULL == pstDb))
  {
    return DM_FALSE;
  }
  return g_stSecRefRes.pfTableReadyDb(pstDb, eKind);
}

static bool_t sec_sync__ref_uid_by_id_db(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                                         dm_in int64 i64ID, dm_out char *pcUidOut,
                                         dm_in size_t uCap)
{
  if ((NULL != pcUidOut) && (uCap > 0u))
  {
    pcUidOut[0] = '\0';
  }
  if ((DM_FALSE == g_bSecRefResSet) || (NULL == g_stSecRefRes.pfUidByIdDb) || (NULL == pstDb) ||
      (i64ID <= 0) || (NULL == pcUidOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  return g_stSecRefRes.pfUidByIdDb(pstDb, eKind, i64ID, pcUidOut, uCap);
}

static int64 sec_sync__ref_id_by_uid_db(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                                        dm_in const char *pcUid)
{
  int64 i64ID = 0;

  if ((DM_FALSE == g_bSecRefResSet) || (NULL == g_stSecRefRes.pfIdByUidDb) || (NULL == pstDb) ||
      (NULL == pcUid) || ('\0' == pcUid[0]))
  {
    return 0;
  }
  if (DM_TRUE == g_stSecRefRes.pfIdByUidDb(pstDb, eKind, pcUid, &i64ID))
  {
    return (i64ID > 0) ? i64ID : 0;
  }
  return 0;
}

static bool_t sec_sync__ref_exists_db(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                                      dm_in int64 i64ID)
{
  if (i64ID <= 0)
  {
    return DM_TRUE;
  }
  if ((DM_FALSE == g_bSecRefResSet) || (NULL == g_stSecRefRes.pfExistsByIdDb) || (NULL == pstDb))
  {
    return DM_TRUE;
  }
  return g_stSecRefRes.pfExistsByIdDb(pstDb, eKind, i64ID);
}

static bool_t sec_sync__unmapped_seen_check_add(dm_in const char *pcTodoID)
{
  uint32 u32I = 0u;
  uint32 u32Lim = 0u;
  bool_t bSeen = DM_FALSE;

  if ((NULL == pcTodoID) || ('\0' == pcTodoID[0]))
  {
    return DM_FALSE;
  }
  sec_sync__ensure_mu();
  dm_mutex_lock(&g_stSecSyncMu);
  u32Lim = (g_u32SecUnmappedCnt < BF_SEC_SYNC_UNMAPPED_SEEN_MAX) ? g_u32SecUnmappedCnt
                                                                 : BF_SEC_SYNC_UNMAPPED_SEEN_MAX;
  for (u32I = 0u; u32I < u32Lim; u32I++)
  {
    if (0 == strcmp(g_aacSecUnmappedSeen[u32I], pcTodoID))
    {
      bSeen = DM_TRUE;
      break;
    }
  }
  if (DM_FALSE == bSeen)
  {
    bf_str_copy(g_aacSecUnmappedSeen[g_u32SecUnmappedHead % BF_SEC_SYNC_UNMAPPED_SEEN_MAX],
                BF_SEC_ID_CAP, pcTodoID);
    g_u32SecUnmappedHead = (g_u32SecUnmappedHead + 1u) % BF_SEC_SYNC_UNMAPPED_SEEN_MAX;
    if (g_u32SecUnmappedCnt < BF_SEC_SYNC_UNMAPPED_SEEN_MAX)
    {
      g_u32SecUnmappedCnt++;
    }
  }
  dm_mutex_unlock(&g_stSecSyncMu);
  return bSeen;
}

typedef struct sec_sync_ref_tbls
{
  bool_t bHasProj;
  bool_t bHasConv;
  bool_t bHasBot;
} sec_sync_ref_tbls_st;

static void sec_sync__probe_ref_tbls_db(dm_in dm_db_st *pstDb, dm_out sec_sync_ref_tbls_st *pstOut)
{
  pstOut->bHasProj = sec_sync__ref_ready_db(pstDb, BF_SYNC_REF_PROJ);
  pstOut->bHasConv = sec_sync__ref_ready_db(pstDb, BF_SYNC_REF_CONV);
  pstOut->bHasBot = sec_sync__ref_ready_db(pstDb, BF_SYNC_REF_BOT);
}

static bool_t sec_sync__fk_resolve_export_db(dm_in dm_db_st *pstDb, dm_in bool_t bTableExists,
                                             dm_in bf_sync_ref_kind_et eKind, dm_in int64 i64ID,
                                             dm_out char *pcUidOut, dm_in size_t uCap)
{
  if ((NULL != pcUidOut) && (uCap > 0u))
  {
    pcUidOut[0] = '\0';
  }
  if ((i64ID <= 0) || (DM_FALSE == bTableExists))
  {
    return DM_TRUE;
  }
  return sec_sync__ref_uid_by_id_db(pstDb, eKind, i64ID, pcUidOut, uCap);
}

static bool_t sec_sync__row_refs_valid_db(dm_in dm_db_st *pstDb,
                                          dm_in const sec_sync_ref_tbls_st *pstTbls,
                                          dm_in int64 i64ProjID, dm_in int64 i64ConvID,
                                          dm_in int64 i64BotID)
{
  if ((DM_TRUE == pstTbls->bHasProj) && (i64ProjID > 0) &&
      (DM_FALSE == sec_sync__ref_exists_db(pstDb, BF_SYNC_REF_PROJ, i64ProjID)))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == pstTbls->bHasConv) && (i64ConvID > 0) &&
      (DM_FALSE == sec_sync__ref_exists_db(pstDb, BF_SYNC_REF_CONV, i64ConvID)))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == pstTbls->bHasBot) && (i64BotID > 0) &&
      (DM_FALSE == sec_sync__ref_exists_db(pstDb, BF_SYNC_REF_BOT, i64BotID)))
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

void sec__sync_prune_orphan_nonpending_db(dm_in dm_db_st *pstDb)
{
  sec_sync_ref_tbls_st stTbls;
  dm_stmt_st *pstS = NULL;
  char (*pacOrphans)[BF_SEC_ID_CAP] = NULL;
  uint32 u32Cnt = 0u;
  uint32 u32Cap = 0u;
  uint32 u32I = 0u;
  int iDeleted = 0;

  if (NULL == pstDb)
  {
    return;
  }
  sec_sync__probe_ref_tbls_db(pstDb, &stTbls);
  if ((DM_FALSE == stTbls.bHasProj) && (DM_FALSE == stTbls.bHasConv) &&
      (DM_FALSE == stTbls.bHasBot))
  {
    return;
  }
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT todo_id, proj_id, conv_id, bot_id FROM sec_gate_pending "
                          "WHERE status!='pending';",
                          &pstS))
  {
    return;
  }
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcTodoID = dm_db_col_text(pstS, 0);
    if ((NULL == pcTodoID) || ('\0' == pcTodoID[0]) ||
        (DM_TRUE == sec_sync__row_refs_valid_db(pstDb, &stTbls, dm_db_col_int64(pstS, 1),
                                                dm_db_col_int64(pstS, 2),
                                                dm_db_col_int64(pstS, 3))))
    {
      continue;
    }
    if (u32Cnt >= u32Cap)
    {
      uint32 u32NC = (0u == u32Cap) ? 16u : (u32Cap * 2u);
      char (*pacN)[BF_SEC_ID_CAP] =
          (NULL == pacOrphans)
              ? (char (*)[BF_SEC_ID_CAP])dm_malloc_tag((size_t)u32NC * BF_SEC_ID_CAP,
                                                       DM_MEM_TAG_SCENARIO)
              : (char (*)[BF_SEC_ID_CAP])dm_realloc_tag(pacOrphans, (size_t)u32NC * BF_SEC_ID_CAP);
      if (NULL == pacN)
      {
        break;
      }
      pacOrphans = pacN;
      u32Cap = u32NC;
    }
    bf_str_copy(pacOrphans[u32Cnt++], BF_SEC_ID_CAP, pcTodoID);
  }
  dm_db_finalize(pstS);
  pstS = NULL;

  if ((u32Cnt > 0u) &&
      (DM_OK == dm_db_prep(pstDb, "DELETE FROM sec_gate_pending WHERE todo_id=?1;", &pstS)))
  {
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      (void)dm_db_reset(pstS);
      (void)dm_db_bind_text(pstS, 1, pacOrphans[u32I], -1);
      if (DM_OK == dm_db_step(pstS))
      {
        iDeleted += dm_db_changes(pstDb);
      }
    }
    dm_db_finalize(pstS);
  }
  if (NULL != pacOrphans)
  {
    dm_free_tag(pacOrphans);
  }
  if (iDeleted > 0)
  {
    bf_dfx_ctx_st stDfx = {.pcOp = "SEC_SYNC_APPLY", .i32Rc = DM_OK};
    BF_DFX_INFO_RL(&g_stSecSyncApplyRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                   "action=prune deleted=%d msg=\"pruned %d orphaned non-pending\"", iDeleted,
                   iDeleted);
  }
}

static bool_t sec_sync__remap_fk_db(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                                    dm_in const char *pcUid, dm_in int64 i64RawID,
                                    dm_out int64 *pi64LocalOut)
{
  *pi64LocalOut = 0;
  if ((NULL != pcUid) && ('\0' != pcUid[0]))
  {
    int64 i64Local = sec_sync__ref_id_by_uid_db(pstDb, eKind, pcUid);
    if (i64Local <= 0)
    {
      return DM_FALSE;
    }
    *pi64LocalOut = i64Local;
    return DM_TRUE;
  }
  if (i64RawID <= 0)
  {
    *pi64LocalOut = 0;
    return DM_TRUE;
  }
  if (DM_TRUE == sec_sync__ref_ready_db(pstDb, eKind))
  {
    return DM_FALSE;
  }
  *pi64LocalOut = i64RawID;
  return DM_TRUE;
}

static void sec_sync__maybe_grant_always_db(dm_in dm_db_st *pstDb,
                                            dm_in const bf_sec_todo_sync_ev_st *pstEv,
                                            dm_in int64 i64NowMs)
{
  bf_sec_scope_norm_st stNorm;
  dm_stmt_st *pstS = NULL;

  if ((NULL == pstDb) || (NULL == pstEv) || (0 != strcmp(pstEv->acStatus, "answered")) ||
      (0 != strcmp(pstEv->acAction, "allow_always")) || (pstEv->i64ProjID <= 0) ||
      ('\0' == pstEv->acScopeRaw[0]))
  {
    return;
  }
  memset(&stNorm, 0, sizeof(stNorm));
  if ((DM_FALSE == gate_scope_normalize(pstEv->acScopeRaw, &stNorm)) ||
      (DM_TRUE == stNorm.bDangerous) || ('\0' == stNorm.acTool[0]))
  {
    return;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "INSERT OR IGNORE INTO sec_grant(proj_id, bot_id, tool_or_cmd, pattern, "
                          "created_ms) VALUES(?1, ?2, ?3, ?4, ?5);",
                          &pstS))
  {
    (void)dm_db_bind_int64(pstS, 1, pstEv->i64ProjID);
    (void)dm_db_bind_int64(pstS, 2, pstEv->i64BotID);
    (void)dm_db_bind_text(pstS, 3, stNorm.acTool, -1);
    (void)dm_db_bind_text(pstS, 4, stNorm.acPattern, -1);
    (void)dm_db_bind_int64(pstS, 5, i64NowMs);
    (void)dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
}

static bool_t sec_sync__lookup_proj_uid_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                           dm_out char *pcProjUidOut, dm_in size_t uCap)
{
  return sec_sync__ref_uid_by_id_db(pstDb, BF_SYNC_REF_PROJ, i64ProjID, pcProjUidOut, uCap);
}

static bool_t sec_sync__resolve_proj_uid_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                            dm_in const char *pcJsonOpt, dm_out char *pcProjUidOut,
                                            dm_in size_t uCap, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  int64 i64ProjID = 0;

  (void)pvCtx;
  if ((NULL == pcProjUidOut) || (0u == uCap))
  {
    return DM_FALSE;
  }
  pcProjUidOut[0] = '\0';
  if ((NULL != pcJsonOpt) && ('\0' != pcJsonOpt[0]))
  {
    dm_json_doc_t *pstDoc = dm_json_read(pcJsonOpt, strlen(pcJsonOpt), 65536u, NULL);
    if (NULL != pstDoc)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
      const char *pcP = dm_json_str(pstR, "/proj_uid", "");
      if ('\0' != pcP[0])
      {
        bf_str_copy(pcProjUidOut, uCap, pcP);
        dm_json_doc_free(pstDoc);
        return DM_TRUE;
      }
      i64ProjID = dm_json_int(pstR, "/proj_id", 0);
      dm_json_doc_free(pstDoc);
      if ((i64ProjID > 0) &&
          (DM_TRUE == sec_sync__lookup_proj_uid_db(pstDb, i64ProjID, pcProjUidOut, uCap)))
      {
        return DM_TRUE;
      }
    }
  }
  if ((NULL == pstDb) || (NULL == pcUid) || ('\0' == pcUid[0]))
  {
    return DM_FALSE;
  }
  if (DM_OK != dm_db_prep(pstDb, "SELECT proj_id FROM sec_gate_pending WHERE todo_id=?1;", &pstS))
  {
    return DM_FALSE;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW == dm_db_step(pstS))
  {
    i64ProjID = dm_db_col_int64(pstS, 0);
  }
  dm_db_finalize(pstS);
  return sec_sync__lookup_proj_uid_db(pstDb, i64ProjID, pcProjUidOut, uCap);
}

static int sec_sync__ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_out char **ppcOut,
                            dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;
  sec_sync_ref_tbls_st stTbls;
  char acProjUid[96];
  char acConvUid[96];
  char acBotUid[96];
  char acActorUid[96];
  int64 i64ProjID = 0;
  int64 i64ConvID = 0;
  int64 i64BotID = 0;
  int64 i64ActorBotID = 0;
  const char *pcOrigDev = NULL;
  int iRc = DM_OK;

  (void)pvCtx;
  iRc = dm_db_prep(pstDb,
                   "SELECT todo_id, kind, status, proj_id, conv_id, bot_id, turn_id, title, "
                   "scope, scope_pattern, options_json, origin_device_id, action, answer_json, "
                   "ref_id, note, actor_bot_id, version, created_ms, updated_ms, turn_uid "
                   "FROM sec_gate_pending WHERE todo_id=?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }

  i64ProjID = dm_db_col_int64(pstS, 3);
  i64ConvID = dm_db_col_int64(pstS, 4);
  i64BotID = dm_db_col_int64(pstS, 5);
  i64ActorBotID = dm_db_col_int64(pstS, 16);
  sec_sync__probe_ref_tbls_db(pstDb, &stTbls);
  if ((DM_FALSE == sec_sync__fk_resolve_export_db(pstDb, stTbls.bHasProj, BF_SYNC_REF_PROJ,
                                                  i64ProjID, acProjUid, sizeof(acProjUid))) ||
      (DM_FALSE == sec_sync__fk_resolve_export_db(pstDb, stTbls.bHasConv, BF_SYNC_REF_CONV,
                                                  i64ConvID, acConvUid, sizeof(acConvUid))) ||
      (DM_FALSE == sec_sync__fk_resolve_export_db(pstDb, stTbls.bHasBot, BF_SYNC_REF_BOT, i64BotID,
                                                  acBotUid, sizeof(acBotUid))))
  {
    DM_LOG_DEBUG("sec_gate_pending skip export unmapped todo=%s proj=%lld conv=%lld bot=%lld",
                 pcUid, (long long)i64ProjID, (long long)i64ConvID, (long long)i64BotID);
    dm_db_finalize(pstS);
    return DM_NOT_FOUND;
  }

  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "todo_id", dm_db_col_text(pstS, 0));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "kind", dm_db_col_text(pstS, 1));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "status", dm_db_col_text(pstS, 2));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "proj_id", i64ProjID);
  if ('\0' != acProjUid[0])
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "proj_uid", acProjUid);
  }
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "conv_id", i64ConvID);
  if ('\0' != acConvUid[0])
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "conv_uid", acConvUid);
  }
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "bot_id", i64BotID);
  if ('\0' != acBotUid[0])
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "bot_uid", acBotUid);
  }
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "turn_id", dm_db_col_int64(pstS, 6));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "turn_uid", dm_db_col_text(pstS, 20));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "title", dm_db_col_text(pstS, 7));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "scope", dm_db_col_text(pstS, 8));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "scope_pattern", dm_db_col_text(pstS, 9));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "options_json", dm_db_col_text(pstS, 10));
  pcOrigDev = dm_db_col_text(pstS, 11);
  if ((NULL == pcOrigDev) || ('\0' == pcOrigDev[0]) || (0 == strcmp(pcOrigDev, "local")))
  {
    pcOrigDev = sec__local_device_id();
  }
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "origin_device_id", pcOrigDev);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "action", dm_db_col_text(pstS, 12));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "answer_json", dm_db_col_text(pstS, 13));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "ref_id", dm_db_col_text(pstS, 14));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "note", dm_db_col_text(pstS, 15));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "actor_bot_id", i64ActorBotID);
  if (DM_TRUE == sec_sync__ref_uid_by_id_db(pstDb, BF_SYNC_REF_BOT, i64ActorBotID, acActorUid,
                                            sizeof(acActorUid)))
  {
    (void)dm_json_mut_obj_add_str(pstDoc, pstO, "actor_bot_uid", acActorUid);
  }
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "version", dm_db_col_int64(pstS, 17));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "created_ms", dm_db_col_int64(pstS, 18));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 19));
  dm_db_finalize(pstS);

  pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  *ppcOut = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == *ppcOut)
  {
    dm_json_free(pcRaw);
    return DM_ALLOC;
  }
  memcpy(*ppcOut, pcRaw, uLen);
  (*ppcOut)[uLen] = '\0';
  dm_json_free(pcRaw);
  return DM_OK;
}

static int sec_sync__apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                              dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  const dm_json_val_t *pstR = NULL;
  dm_stmt_st *pstS = NULL;
  bf_sec_todo_sync_ev_st stEv;
  const char *pcScope = "";
  const char *pcRefID = "";
  const char *pcNote = "";
  int64 i64ActorBot = 0;
  int64 i64Ver = 1;
  int64 i64UpdMs = 0;
  int iRc = DM_OK;

  (void)pvCtx;
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  memset(&stEv, 0, sizeof(stEv));
  bf_str_copy(stEv.acTodoID, sizeof(stEv.acTodoID), dm_json_str(pstR, "/todo_id", pcUid));
  bf_str_copy(stEv.acKind, sizeof(stEv.acKind), dm_json_str(pstR, "/kind", "acp_perm"));
  bf_str_copy(stEv.acStatus, sizeof(stEv.acStatus), dm_json_str(pstR, "/status", "pending"));
  if ((DM_FALSE == sec_sync__remap_fk_db(pstDb, BF_SYNC_REF_PROJ,
                                         dm_json_str(pstR, "/proj_uid", ""),
                                         dm_json_int(pstR, "/proj_id", 0), &stEv.i64ProjID)) ||
      (DM_FALSE == sec_sync__remap_fk_db(pstDb, BF_SYNC_REF_CONV,
                                         dm_json_str(pstR, "/conv_uid", ""),
                                         dm_json_int(pstR, "/conv_id", 0), &stEv.i64ConvID)) ||
      (DM_FALSE == sec_sync__remap_fk_db(pstDb, BF_SYNC_REF_BOT, dm_json_str(pstR, "/bot_uid", ""),
                                         dm_json_int(pstR, "/bot_id", 0), &stEv.i64BotID)))
  {
    if (DM_FALSE == sec_sync__unmapped_seen_check_add(stEv.acTodoID))
    {
      if (0 == strcmp(stEv.acStatus, "pending"))
      {
        bf_dfx_ctx_st stDfx = {.pcOp = "SEC_SYNC_APPLY", .i32Rc = DM_OK};
        BF_DFX_INFO_RL(&g_stSecSyncApplyRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u, &stDfx,
                       "action=skip_unmapped todo=%s", stEv.acTodoID);
      }
      else
      {
        BF_LOG_DEBUG("sec_gate_pending skip unmapped %s todo=%s "
                     "(missing or unknown proj/conv/bot uid)",
                     stEv.acStatus, stEv.acTodoID);
      }
    }
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }
  bf_str_copy(stEv.acTurnUID, sizeof(stEv.acTurnUID), dm_json_str(pstR, "/turn_uid", ""));
  stEv.i64TurnID = 0;
  bf_str_copy(stEv.acTitle, sizeof(stEv.acTitle), dm_json_str(pstR, "/title", ""));
  pcScope = dm_json_str(pstR, "/scope", "");
  bf_str_copy(stEv.acScopeRaw, sizeof(stEv.acScopeRaw), dm_json_str(pstR, "/scope_pattern", ""));
  stEv.pcOptionsJson = sec__dup_capped(dm_json_str(pstR, "/options_json", "{}"), BF_SEC_OPT_CAP);
  bf_str_copy(stEv.acOriginDeviceID, sizeof(stEv.acOriginDeviceID),
              dm_json_str(pstR, "/origin_device_id", "local"));
  bf_str_copy(stEv.acAction, sizeof(stEv.acAction), dm_json_str(pstR, "/action", ""));
  stEv.pcAnswerJson = sec__dup_capped(dm_json_str(pstR, "/answer_json", ""), BF_SEC_OPT_CAP);
  pcRefID = dm_json_str(pstR, "/ref_id", "");
  pcNote = dm_json_str(pstR, "/note", "");
  (void)sec_sync__remap_fk_db(pstDb, BF_SYNC_REF_BOT, dm_json_str(pstR, "/actor_bot_uid", ""),
                              dm_json_int(pstR, "/actor_bot_id", 0), &i64ActorBot);
  i64Ver = dm_json_int(pstR, "/version", 1);
  stEv.i64CreatedMs = dm_json_int(pstR, "/created_ms", bf_now_utc_ms());
  i64UpdMs = dm_json_int(pstR, "/updated_ms", stEv.i64CreatedMs);

  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO sec_gate_pending(todo_id, kind, status, proj_id, conv_id, bot_id, turn_id, "
      "title, scope, scope_pattern, options_json, origin_device_id, action, answer_json, ref_id, "
      "note, actor_bot_id, version, created_ms, updated_ms, turn_uid) "
      "VALUES(?1,?2,?3,?4,?5,?6,?7,?8,?9,?10,?11,?12,?13,?14,?15,?16,?17,?18,?19,?20,?21) "
      "ON CONFLICT(todo_id) DO UPDATE SET status=excluded.status, proj_id=excluded.proj_id, "
      "conv_id=excluded.conv_id, bot_id=excluded.bot_id, "
      "turn_uid=CASE WHEN excluded.turn_uid!='' THEN excluded.turn_uid "
      "ELSE sec_gate_pending.turn_uid END, "
      "origin_device_id=CASE WHEN excluded.origin_device_id!='' AND "
      "excluded.origin_device_id!='local' THEN excluded.origin_device_id "
      "ELSE sec_gate_pending.origin_device_id END, "
      "action=excluded.action, answer_json=excluded.answer_json, ref_id=excluded.ref_id, "
      "note=excluded.note, actor_bot_id=excluded.actor_bot_id, version=excluded.version, "
      "updated_ms=excluded.updated_ms "
      "WHERE excluded.version > sec_gate_pending.version OR "
      "(excluded.version = sec_gate_pending.version AND excluded.status != 'pending' AND "
      "sec_gate_pending.status = 'pending') OR "
      "(excluded.version = sec_gate_pending.version AND excluded.status = 'pending' AND "
      "sec_gate_pending.status = 'pending' AND (sec_gate_pending.proj_id != excluded.proj_id OR "
      "sec_gate_pending.conv_id != excluded.conv_id OR "
      "sec_gate_pending.bot_id != excluded.bot_id));",
      &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, stEv.acTodoID, -1);
    (void)dm_db_bind_text(pstS, 2, stEv.acKind, -1);
    (void)dm_db_bind_text(pstS, 3, stEv.acStatus, -1);
    (void)dm_db_bind_int64(pstS, 4, stEv.i64ProjID);
    (void)dm_db_bind_int64(pstS, 5, stEv.i64ConvID);
    (void)dm_db_bind_int64(pstS, 6, stEv.i64BotID);
    (void)dm_db_bind_int64(pstS, 7, stEv.i64TurnID);
    (void)dm_db_bind_text(pstS, 8, stEv.acTitle, -1);
    (void)dm_db_bind_text(pstS, 9, pcScope, -1);
    (void)dm_db_bind_text(pstS, 10, stEv.acScopeRaw, -1);
    (void)dm_db_bind_text(pstS, 11, (NULL != stEv.pcOptionsJson) ? stEv.pcOptionsJson : "{}", -1);
    (void)dm_db_bind_text(pstS, 12, stEv.acOriginDeviceID, -1);
    (void)dm_db_bind_text(pstS, 13, stEv.acAction, -1);
    (void)dm_db_bind_text(pstS, 14, (NULL != stEv.pcAnswerJson) ? stEv.pcAnswerJson : "", -1);
    (void)dm_db_bind_text(pstS, 15, pcRefID, -1);
    (void)dm_db_bind_text(pstS, 16, pcNote, -1);
    (void)dm_db_bind_int64(pstS, 17, i64ActorBot);
    (void)dm_db_bind_int64(pstS, 18, i64Ver);
    (void)dm_db_bind_int64(pstS, 19, stEv.i64CreatedMs);
    (void)dm_db_bind_int64(pstS, 20, i64UpdMs);
    (void)dm_db_bind_text(pstS, 21, stEv.acTurnUID, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  dm_json_doc_free(pstDoc);
  if (DM_OK == iRc)
  {
    sec_sync__maybe_grant_always_db(pstDb, &stEv, i64UpdMs);
    sec_sync__push_ev(&stEv);
  }
  else
  {
    sec_sync__free_ev(&stEv);
  }
  return iRc;
}

static bool_t sec_sync__arr_grow(dm_io char **ppcBuf, dm_io size_t *puCap, dm_in size_t uNeed)
{
  size_t uNC = (*puCap == 0u) ? 256u : (*puCap * 2u);
  char *pcN = NULL;

  if (uNeed <= *puCap)
  {
    return DM_TRUE;
  }
  while (uNC < uNeed)
  {
    uNC *= 2u;
  }
  pcN = (NULL == *ppcBuf) ? (char *)dm_malloc_tag(uNC, DM_MEM_TAG_SCENARIO)
                          : (char *)dm_realloc_tag(*ppcBuf, uNC);
  if (NULL == pcN)
  {
    return DM_FALSE;
  }
  *ppcBuf = pcN;
  *puCap = uNC;
  return DM_TRUE;
}

static bool_t sec_sync__arr_append_str(dm_io char **ppcBuf, dm_io size_t *puLen,
                                       dm_io size_t *puCap, dm_in const char *pcStr,
                                       dm_in bool_t bComma)
{
  size_t uI = 0u;
  size_t uSL = (NULL != pcStr) ? strlen(pcStr) : 0u;

  if (!sec_sync__arr_grow(ppcBuf, puCap, *puLen + (uSL * 6u) + 8u))
  {
    return DM_FALSE;
  }
  if (DM_TRUE == bComma)
  {
    (*ppcBuf)[(*puLen)++] = ',';
  }
  (*ppcBuf)[(*puLen)++] = '"';
  for (uI = 0u; uI < uSL; uI++)
  {
    unsigned char u8Ch = (unsigned char)pcStr[uI];
    if (('"' == u8Ch) || ('\\' == u8Ch))
    {
      (*ppcBuf)[(*puLen)++] = '\\';
      (*ppcBuf)[(*puLen)++] = (char)u8Ch;
    }
    else if (u8Ch < 0x20u)
    {
      int iN = snprintf(*ppcBuf + *puLen, 7u, "\\u%04x", (unsigned)u8Ch);
      if (iN > 0)
      {
        *puLen += (size_t)iN;
      }
    }
    else
    {
      (*ppcBuf)[(*puLen)++] = (char)u8Ch;
    }
  }
  (*ppcBuf)[(*puLen)++] = '"';
  (*ppcBuf)[*puLen] = '\0';
  return DM_TRUE;
}

static int sec_sync__dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                            dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  char *pcBuf = NULL;
  size_t uLen = 1u;
  size_t uCap = 256u;
  dm_sha256_ctx_t stSha;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  uint32 u32Cnt = 0u;
  sec_sync_ref_tbls_st stTbls;
  int iRc = DM_OK;

  (void)pvCtx;
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), "sec_gate_pending");
  pcBuf = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    return DM_ALLOC;
  }
  pcBuf[0] = '[';
  pcBuf[1] = '\0';
  dm_sha256_init(&stSha);
  sec_sync__probe_ref_tbls_db(pstDb, &stTbls);
  iRc = dm_db_prep(pstDb,
                   "SELECT todo_id, status, version, proj_id, conv_id, bot_id "
                   "FROM sec_gate_pending ORDER BY todo_id;",
                   &pstS);
  if (DM_OK != iRc)
  {
    dm_free_tag(pcBuf);
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    const char *pcTodoID = dm_db_col_text(pstS, 0);
    char acLine[128];
    int iN = 0;

    if (DM_FALSE == sec_sync__row_refs_valid_db(pstDb, &stTbls, dm_db_col_int64(pstS, 3),
                                                dm_db_col_int64(pstS, 4), dm_db_col_int64(pstS, 5)))
    {
      continue;
    }
    iN = snprintf(acLine, sizeof(acLine), "%s:%s:%lld\n", (NULL != pcTodoID) ? pcTodoID : "",
                  dm_db_col_text(pstS, 1), (long long)dm_db_col_int64(pstS, 2));
    if (iN > 0)
    {
      dm_sha256_update(&stSha, (const uint8 *)acLine, (size_t)iN);
    }
    if ((NULL != pcTodoID) && ('\0' != pcTodoID[0]))
    {
      if (!sec_sync__arr_append_str(&pcBuf, &uLen, &uCap, pcTodoID,
                                    (u32Cnt > 0u) ? DM_TRUE : DM_FALSE))
      {
        dm_db_finalize(pstS);
        dm_free_tag(pcBuf);
        return DM_ALLOC;
      }
      u32Cnt++;
    }
  }
  dm_db_finalize(pstS);
  if ((DM_OK != iRc) || !sec_sync__arr_grow(&pcBuf, &uCap, uLen + 2u))
  {
    dm_free_tag(pcBuf);
    return (DM_OK != iRc) ? iRc : DM_ALLOC;
  }
  pcBuf[uLen++] = ']';
  pcBuf[uLen] = '\0';
  dm_sha256_final(&stSha, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex));
  pstOut->u32LiveCount = u32Cnt;
  pstOut->pcLiveUidsJson = pcBuf;
  return DM_OK;
}

static int sec_vault__ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_out char **ppcOut,
                             dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstO = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;
  int iRc = DM_OK;

  (void)pvCtx;
  if ((NULL == pstDb) || (NULL == pcUid) || ('\0' == pcUid[0]) || (NULL == ppcOut))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT ref_id, scope, username, note, owner_device_id, secret_kind, "
                   "meta_json, updated_ms FROM sec_vault_item WHERE ref_id=?1;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, pcUid, -1);
  if (DM_DB_ROW != (iRc = dm_db_step(pstS)))
  {
    dm_db_finalize(pstS);
    return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
  }

  /* BF-660: sync_delta STRICTLY serializes non-sensitive metadata ONLY (0B ciphertext/secret!) */
  pstDoc = dm_json_mut_new(DM_FALSE);
  if (NULL == pstDoc)
  {
    dm_db_finalize(pstS);
    return DM_ALLOC;
  }
  pstO = dm_json_mut_obj(pstDoc);
  dm_json_mut_set_root(pstDoc, pstO);
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "ref_id", dm_db_col_text(pstS, 0));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "scope", dm_db_col_text(pstS, 1));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "username", dm_db_col_text(pstS, 2));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "note", dm_db_col_text(pstS, 3));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "owner_device_id", dm_db_col_text(pstS, 4));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "secret_kind", dm_db_col_text(pstS, 5));
  (void)dm_json_mut_obj_add_str(pstDoc, pstO, "meta_json", dm_db_col_text(pstS, 6));
  (void)dm_json_mut_obj_add_int(pstDoc, pstO, "updated_ms", dm_db_col_int64(pstS, 7));
  dm_db_finalize(pstS);

  pcRaw = dm_json_write(pstDoc, &uLen);
  dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
  {
    return DM_ALLOC;
  }
  *ppcOut = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == *ppcOut)
  {
    dm_json_free(pcRaw);
    return DM_ALLOC;
  }
  memcpy(*ppcOut, pcRaw, uLen);
  (*ppcOut)[uLen] = '\0';
  dm_json_free(pcRaw);
  return DM_OK;
}

static int sec_vault__apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                               dm_in const char *pcJson, dm_io void *pvCtx)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcRefID = NULL;
  const char *pcScope = "";
  const char *pcUser = "";
  const char *pcNote = "";
  const char *pcOwnerDev = "";
  const char *pcSecretKind = "credential";
  const char *pcMetaJson = "{}";
  int64 i64UpdMs = 0;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  (void)pvCtx;
  if ((NULL == pstDb) || (NULL == pcJson))
  {
    return DM_INVALID;
  }
  pstDoc = dm_json_read(pcJson, strlen(pcJson), 65536u, &iErr);
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstR = dm_json_doc_root(pstDoc);
  pcRefID = dm_json_str(pstR, "/ref_id", pcUid);
  if ((NULL == pcRefID) || ('\0' == pcRefID[0]))
  {
    dm_json_doc_free(pstDoc);
    return DM_INVALID;
  }
  pcScope = dm_json_str(pstR, "/scope", "");
  pcUser = dm_json_str(pstR, "/username", "");
  pcNote = dm_json_str(pstR, "/note", "");
  pcOwnerDev = dm_json_str(pstR, "/owner_device_id", "");
  pcSecretKind = dm_json_str(pstR, "/secret_kind", "credential");
  pcMetaJson = dm_json_str(pstR, "/meta_json", "{}");
  i64UpdMs = dm_json_int(pstR, "/updated_ms", 0);

  iRc = dm_db_prep(pstDb,
                   "INSERT INTO sec_vault_item(ref_id, scope, username, note, owner_device_id, "
                   "secret_kind, meta_json, updated_ms) "
                   "VALUES(?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8) "
                   "ON CONFLICT(ref_id) DO UPDATE SET "
                   "scope=excluded.scope, username=excluded.username, note=excluded.note, "
                   "owner_device_id=excluded.owner_device_id, secret_kind=excluded.secret_kind, "
                   "meta_json=excluded.meta_json, updated_ms=excluded.updated_ms "
                   "WHERE excluded.updated_ms >= sec_vault_item.updated_ms;",
                   &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcRefID, -1);
    (void)dm_db_bind_text(pstS, 2, pcScope, -1);
    (void)dm_db_bind_text(pstS, 3, pcUser, -1);
    (void)dm_db_bind_text(pstS, 4, pcNote, -1);
    (void)dm_db_bind_text(pstS, 5, pcOwnerDev, -1);
    (void)dm_db_bind_text(pstS, 6, pcSecretKind, -1);
    (void)dm_db_bind_text(pstS, 7, pcMetaJson, -1);
    (void)dm_db_bind_int64(pstS, 8, i64UpdMs);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if (DM_OK == iRc)
  {
    sec__vault_sync_meta_upsert_mem(pcRefID, pcScope, pcUser, pcNote, pcOwnerDev, pcSecretKind,
                                    pcMetaJson, i64UpdMs);
  }
  dm_json_doc_free(pstDoc);
  return iRc;
}

static int sec_vault__del_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid, dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  (void)pvCtx;
  if ((NULL == pstDb) || (NULL == pcUid) || ('\0' == pcUid[0]))
  {
    return DM_INVALID;
  }
  iRc = dm_db_prep(pstDb, "DELETE FROM sec_vault_item WHERE ref_id=?1;", &pstS);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstS, 1, pcUid, -1);
    iRc = dm_db_step(pstS);
    dm_db_finalize(pstS);
  }
  if (DM_OK == iRc)
  {
    sec__vault_sync_meta_delete_mem(pcUid);
  }
  return iRc;
}

static int sec_vault__dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                             dm_io void *pvCtx)
{
  dm_stmt_st *pstS = NULL;
  char *pcBuf = NULL;
  size_t uLen = 1u;
  size_t uCap = 256u;
  dm_sha256_ctx_t stSha;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  uint32 u32Cnt = 0u;
  int iRc = DM_OK;

  (void)pvCtx;
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), "sec_vault_item");
  pcBuf = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    return DM_ALLOC;
  }
  pcBuf[0] = '[';
  pcBuf[1] = '\0';
  dm_sha256_init(&stSha);
  iRc = dm_db_prep(pstDb,
                   "SELECT ref_id, scope, username, note, owner_device_id, secret_kind, "
                   "meta_json, updated_ms FROM sec_vault_item ORDER BY ref_id ASC;",
                   &pstS);
  if (DM_OK != iRc)
  {
    dm_free_tag(pcBuf);
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    const char *pcRefID = dm_db_col_text(pstS, 0);
    const char *pcScope = dm_db_col_text(pstS, 1);
    const char *pcUser = dm_db_col_text(pstS, 2);
    const char *pcNote = dm_db_col_text(pstS, 3);
    const char *pcOwner = dm_db_col_text(pstS, 4);
    const char *pcKind = dm_db_col_text(pstS, 5);
    const char *pcMeta = dm_db_col_text(pstS, 6);
    char acLine[1536];
    int iN = snprintf(acLine, sizeof(acLine), "%s\x1f%s\x1f%s\x1f%s\x1f%s\x1f%s\x1f%s\x1f%lld\n",
                      (NULL != pcRefID) ? pcRefID : "", (NULL != pcScope) ? pcScope : "",
                      (NULL != pcUser) ? pcUser : "", (NULL != pcNote) ? pcNote : "",
                      (NULL != pcOwner) ? pcOwner : "", (NULL != pcKind) ? pcKind : "",
                      (NULL != pcMeta) ? pcMeta : "", (long long)dm_db_col_int64(pstS, 7));
    if (iN > 0)
    {
      size_t uUse = ((size_t)iN < sizeof(acLine)) ? (size_t)iN : (sizeof(acLine) - 1u);
      dm_sha256_update(&stSha, (const uint8 *)acLine, uUse);
    }
    if ((NULL != pcRefID) && ('\0' != pcRefID[0]))
    {
      if (!sec_sync__arr_append_str(&pcBuf, &uLen, &uCap, pcRefID,
                                    (u32Cnt > 0u) ? DM_TRUE : DM_FALSE))
      {
        dm_db_finalize(pstS);
        dm_free_tag(pcBuf);
        return DM_ALLOC;
      }
      u32Cnt++;
    }
  }
  dm_db_finalize(pstS);
  if ((DM_OK != iRc) || !sec_sync__arr_grow(&pcBuf, &uCap, uLen + 2u))
  {
    dm_free_tag(pcBuf);
    return (DM_OK != iRc) ? iRc : DM_ALLOC;
  }
  pcBuf[uLen++] = ']';
  pcBuf[uLen] = '\0';
  dm_sha256_final(&stSha, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex));
  pstOut->u32LiveCount = u32Cnt;
  pstOut->pcLiveUidsJson = pcBuf;
  return DM_OK;
}

void sec__vault_sync_notify(dm_in const char *pcRefID, dm_in bool_t bDelete)
{
  if ((NULL == pcRefID) || ('\0' == pcRefID[0]))
  {
    return;
  }
  if (DM_TRUE == bDelete)
  {
    (void)sync_notify_delete("sec_vault_item", pcRefID);
  }
  else
  {
    (void)sync_notify_change("sec_vault_item", pcRefID, NULL);
  }
}

void sec__sync_register(void)
{
  bf_sync_entity_reg_st stReg;
  sec_sync__ensure_mu();
  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "sec_gate_pending";
  stReg.u32SchemaVer = 1u;
  stReg.pfSerialize = sec_sync__ser_db;
  stReg.pfApply = sec_sync__apply_db;
  stReg.pfDigest = sec_sync__dig_db;
  stReg.bProjectScoped = DM_TRUE;
  stReg.pfResolveProjUid = sec_sync__resolve_proj_uid_db;
  (void)sync_register_entity(&stReg);

  memset(&stReg, 0, sizeof(stReg));
  stReg.pcEntityType = "sec_vault_item";
  stReg.u32SchemaVer = 1u;
  stReg.pfSerialize = sec_vault__ser_db;
  stReg.pfApply = sec_vault__apply_db;
  stReg.pfDelete = sec_vault__del_db;
  stReg.pfDigest = sec_vault__dig_db;
  stReg.bProjectScoped = DM_FALSE;
  (void)sync_register_entity(&stReg);
}

void sec__sync_fini(void)
{
  uint32 u32I = 0u;

  if (DM_TRUE == g_bSecSyncMuInit)
  {
    dm_mutex_lock(&g_stSecSyncMu);
    for (u32I = 0u; u32I < g_u32SecSyncEvCnt; u32I++)
    {
      sec_sync__free_ev(&g_astSecSyncEv[u32I]);
    }
    g_u32SecSyncEvCnt = 0u;
    memset(g_aacSecUnmappedSeen, 0, sizeof(g_aacSecUnmappedSeen));
    g_u32SecUnmappedHead = 0u;
    g_u32SecUnmappedCnt = 0u;
    dm_mutex_unlock(&g_stSecSyncMu);
  }
}
