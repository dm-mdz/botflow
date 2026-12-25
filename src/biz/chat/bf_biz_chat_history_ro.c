/**
 ******************************************************************************
 * @file    bf_biz_chat_history_ro.c
 * @brief   BF-724 L3 全项目/全角色只读历史发现与分页读取实现。
 *          - 纯 SELECT（零 INSERT/UPDATE/DELETE、零 last_read_seq 修改、零唤醒）；
 *          - 严格仅查 B2 独占表 chat_conv / chat_conv_member / chat_bot / chat_msg /
 *            chat_session_ref（零 chat_proj / sec_* 访问，满格 BF-ARCH-02）；
 *          - 严格兼容 Migration #9（chat_session_ref 仅 UNIQUE(bot_id,device_id,vendor)）。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.history_ro"

#include "biz/chat/bf_biz_chat_history_ro.h"
#include "common/bf_common_util.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

#define BF_CHAT_RO_OWNER_CAP 64u

typedef struct bf_chat_ro_discover_job
{
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  char acSessionID[160];
  char acKind[32];
  bool_t bIncludeDissolved;
  bool_t bIncludeRetired;
  char acQuery[128];
  int64 ai64QueryProjIDs[BF_CHAT_RO_QUERY_PROJ_CAP];
  uint32 u32QueryProjCount;
  uint32 u32Limit;
  uint32 u32Offset;
  bf_chat_ro_discover_res_st stRes;
  bf_chat_ro_discover_cb pfDone;
  void *pvUser;
} bf_chat_ro_discover_job_st;

typedef struct bf_chat_ro_read_job
{
  int64 i64ConvID;
  char acSessionID[160];
  int64 i64BotID;
  char acKind[32];
  int64 i64BeforeSeq;
  int64 i64AfterSeq;
  bool_t bForward;
  uint32 u32Limit;
  bool_t bIncludeThinking;
  bf_chat_ro_read_res_st stRes;
  bf_chat_ro_read_cb pfDone;
  void *pvUser;
} bf_chat_ro_read_job_st;

static bool_t bf_ro__contains_ci(dm_in const char *pcHay, dm_in const char *pcNeedle)
{
  size_t uH = 0u;
  size_t uN = 0u;
  size_t uI = 0u;

  if ((NULL == pcNeedle) || ('\0' == pcNeedle[0]))
  {
    return DM_TRUE;
  }
  if ((NULL == pcHay) || ('\0' == pcHay[0]))
  {
    return DM_FALSE;
  }
  uH = strlen(pcHay);
  uN = strlen(pcNeedle);
  if (uN > uH)
  {
    return DM_FALSE;
  }
  for (uI = 0u; (uI + uN) <= uH; uI++)
  {
    size_t uK = 0u;
    for (uK = 0u; uK < uN; uK++)
    {
      if (bf_ascii_lower(pcHay[uI + uK]) != bf_ascii_lower(pcNeedle[uK]))
      {
        break;
      }
    }
    if (uK == uN)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static char *bf_ro__dup_text(dm_in const char *pcSrc)
{
  size_t uLen = 0u;
  char *pcOut = NULL;

  if (NULL == pcSrc)
  {
    pcSrc = "";
  }
  uLen = strlen(pcSrc);
  pcOut = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL != pcOut)
  {
    memcpy(pcOut, pcSrc, uLen + 1u);
  }
  return pcOut;
}

static bool_t bf_ro__i64_in_arr(dm_in const int64 *pi64Arr, dm_in uint32 u32Cnt, dm_in int64 i64Val)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (pi64Arr[u32I] == i64Val)
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static void bf_ro__fill_conv_meta(dm_in dm_stmt_st *pstS, dm_out bf_chat_ro_conv_meta_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64ConvID = dm_db_col_int64(pstS, 0);
  bf_str_copy(pstOut->acConvUID, sizeof(pstOut->acConvUID), dm_db_col_text(pstS, 1));
  pstOut->i64ProjID = dm_db_col_int64(pstS, 2);
  bf_str_copy(pstOut->acKind, sizeof(pstOut->acKind), dm_db_col_text(pstS, 3));
  bf_str_copy(pstOut->acTitle, sizeof(pstOut->acTitle), dm_db_col_text(pstS, 4));
  pstOut->bDissolved = (0 != dm_db_col_int(pstS, 5)) ? DM_TRUE : DM_FALSE;
  pstOut->i64LastSeq = dm_db_col_int64(pstS, 6);
  pstOut->i64LastMsgMs = dm_db_col_int64(pstS, 7);
}

static void bf_ro__load_conv_members_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                        dm_in bool_t bIncludeRetired,
                                        dm_io bf_chat_ro_discover_item_st *pstItem)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(
      pstDb,
      "SELECT b.id, b.bot_uid, b.name, COALESCE(b.role_name, ''), COALESCE(b.org_role, 'worker'), "
      "COALESCE(b.ephemeral, 0), COALESCE(b.retired_ms, 0) "
      "FROM chat_conv_member m JOIN chat_bot b ON b.id = m.bot_id "
      "WHERE m.conv_id = ?1 AND (?2 = 1 OR COALESCE(b.retired_ms, 0) = 0) "
      "ORDER BY b.id ASC;",
      &pstS);
  if (DM_OK != iRc)
  {
    return;
  }
  (void)dm_db_bind_int64(pstS, 1, i64ConvID);
  (void)dm_db_bind_int(pstS, 2, (DM_TRUE == bIncludeRetired) ? 1 : 0);
  while ((DM_DB_ROW == dm_db_step(pstS)) && (pstItem->u32MemberCount < BF_CHAT_RO_MEMBER_CAP))
  {
    bf_chat_ro_member_st *pstM = &pstItem->astMembers[pstItem->u32MemberCount++];
    memset(pstM, 0, sizeof(*pstM));
    pstM->i64BotID = dm_db_col_int64(pstS, 0);
    bf_str_copy(pstM->acBotUID, sizeof(pstM->acBotUID), dm_db_col_text(pstS, 1));
    bf_str_copy(pstM->acName, sizeof(pstM->acName), dm_db_col_text(pstS, 2));
    bf_str_copy(pstM->acRoleName, sizeof(pstM->acRoleName), dm_db_col_text(pstS, 3));
    bf_str_copy(pstM->acOrgRole, sizeof(pstM->acOrgRole), dm_db_col_text(pstS, 4));
    pstM->bEphemeral = (0 != dm_db_col_int(pstS, 5)) ? DM_TRUE : DM_FALSE;
    pstM->i64RetiredMs = dm_db_col_int64(pstS, 6);
  }
  dm_db_finalize(pstS);
}

static void bf_ro__load_conv_sessions_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                         dm_io bf_chat_ro_discover_item_st *pstItem)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb,
                       "SELECT s.bot_id, s.device_id, s.vendor, s.native_sess_id, "
                       "COALESCE(s.watermark_zone, 'GREEN'), s.updated_ms "
                       "FROM chat_session_ref s "
                       "JOIN chat_conv_member m ON m.bot_id = s.bot_id "
                       "WHERE m.conv_id = ?1 "
                       "ORDER BY s.updated_ms DESC, s.id DESC;",
                       &pstS);
  if (DM_OK != iRc)
  {
    return;
  }
  (void)dm_db_bind_int64(pstS, 1, i64ConvID);
  while ((DM_DB_ROW == dm_db_step(pstS)) && (pstItem->u32SessionCount < BF_CHAT_RO_SESS_CAP))
  {
    bf_chat_ro_session_st *pstE = &pstItem->astSessions[pstItem->u32SessionCount++];
    memset(pstE, 0, sizeof(*pstE));
    pstE->i64BotID = dm_db_col_int64(pstS, 0);
    bf_str_copy(pstE->acDeviceID, sizeof(pstE->acDeviceID), dm_db_col_text(pstS, 1));
    bf_str_copy(pstE->acVendor, sizeof(pstE->acVendor), dm_db_col_text(pstS, 2));
    bf_str_copy(pstE->acSessionID, sizeof(pstE->acSessionID), dm_db_col_text(pstS, 3));
    bf_str_copy(pstE->acWatermarkZone, sizeof(pstE->acWatermarkZone), dm_db_col_text(pstS, 4));
    pstE->i64UpdatedMs = dm_db_col_int64(pstS, 5);
  }
  dm_db_finalize(pstS);
}

static int bf_ro__lookup_session_owners_db(dm_in dm_db_st *pstDb, dm_in const char *pcSess,
                                           dm_in bool_t bAllowPrefix, dm_out int64 *pi64OwnerIDs,
                                           dm_in uint32 u32OwnerCap, dm_out uint32 *pu32OwnerCnt,
                                           dm_out bf_chat_ro_session_st *pastSessOut,
                                           dm_in uint32 u32SessCap, dm_out uint32 *pu32SessCnt)
{
  dm_stmt_st *pstS = NULL;
  size_t uPrefLen = strlen(pcSess);
  int iRc = DM_OK;

  *pu32OwnerCnt = 0u;
  if (NULL != pu32SessCnt)
  {
    *pu32SessCnt = 0u;
  }
  iRc = dm_db_prep(pstDb,
                   "SELECT bot_id, device_id, vendor, native_sess_id, "
                   "COALESCE(watermark_zone, 'GREEN'), updated_ms "
                   "FROM chat_session_ref "
                   "ORDER BY updated_ms DESC, id DESC;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    const char *pcSid = dm_db_col_text(pstS, 3);
    bool_t bMatch = (DM_TRUE == bAllowPrefix)
                        ? ((0 == strncmp(pcSid, pcSess, uPrefLen)) ? DM_TRUE : DM_FALSE)
                        : ((0 == strcmp(pcSid, pcSess)) ? DM_TRUE : DM_FALSE);
    int64 i64Bid = 0;
    if (DM_FALSE == bMatch)
    {
      continue;
    }
    i64Bid = dm_db_col_int64(pstS, 0);
    if ((i64Bid > 0) && (*pu32OwnerCnt < u32OwnerCap) &&
        (DM_FALSE == bf_ro__i64_in_arr(pi64OwnerIDs, *pu32OwnerCnt, i64Bid)))
    {
      pi64OwnerIDs[(*pu32OwnerCnt)++] = i64Bid;
    }
    if ((NULL != pastSessOut) && (NULL != pu32SessCnt) && (*pu32SessCnt < u32SessCap))
    {
      bf_chat_ro_session_st *pstE = &pastSessOut[(*pu32SessCnt)++];
      memset(pstE, 0, sizeof(*pstE));
      pstE->i64BotID = i64Bid;
      bf_str_copy(pstE->acDeviceID, sizeof(pstE->acDeviceID), dm_db_col_text(pstS, 1));
      bf_str_copy(pstE->acVendor, sizeof(pstE->acVendor), dm_db_col_text(pstS, 2));
      bf_str_copy(pstE->acSessionID, sizeof(pstE->acSessionID), pcSid);
      bf_str_copy(pstE->acWatermarkZone, sizeof(pstE->acWatermarkZone), dm_db_col_text(pstS, 4));
      pstE->i64UpdatedMs = dm_db_col_int64(pstS, 5);
    }
  }
  dm_db_finalize(pstS);
  return (DM_OK == iRc) ? DM_OK : iRc;
}

static bool_t bf_ro__conv_has_any_owner_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                           dm_in const int64 *pi64Owners, dm_in uint32 u32OwnerCnt)
{
  dm_stmt_st *pstS = NULL;
  bool_t bFound = DM_FALSE;

  if (DM_OK != dm_db_prep(pstDb, "SELECT bot_id FROM chat_conv_member WHERE conv_id = ?1;", &pstS))
  {
    return DM_FALSE;
  }
  (void)dm_db_bind_int64(pstS, 1, i64ConvID);
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    if (DM_TRUE == bf_ro__i64_in_arr(pi64Owners, u32OwnerCnt, dm_db_col_int64(pstS, 0)))
    {
      bFound = DM_TRUE;
      break;
    }
  }
  dm_db_finalize(pstS);
  return bFound;
}

static bool_t bf_ro__discover_item_matches_query(dm_in const bf_chat_ro_discover_job_st *pstJ,
                                                 dm_in const bf_chat_ro_discover_item_st *pstItem)
{
  uint32 u32I = 0u;
  if ('\0' == pstJ->acQuery[0])
  {
    return DM_TRUE;
  }
  if (DM_TRUE == bf_ro__contains_ci(pstItem->stConv.acTitle, pstJ->acQuery))
  {
    return DM_TRUE;
  }
  if ((pstJ->u32QueryProjCount > 0u) &&
      (DM_TRUE == bf_ro__i64_in_arr(pstJ->ai64QueryProjIDs, pstJ->u32QueryProjCount,
                                    pstItem->stConv.i64ProjID)))
  {
    return DM_TRUE;
  }
  for (u32I = 0u; u32I < pstItem->u32MemberCount; u32I++)
  {
    if (DM_TRUE == bf_ro__contains_ci(pstItem->astMembers[u32I].acName, pstJ->acQuery))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static int bf_ro__discover_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_chat_ro_discover_job_st *pstJ = (bf_chat_ro_discover_job_st *)pvUser;
  int64 ai64Owners[BF_CHAT_RO_OWNER_CAP];
  uint32 u32OwnerCnt = 0u;
  bool_t bHasOwnerFilter = DM_FALSE;
  dm_stmt_st *pstS = NULL;
  uint32 u32Matched = 0u;
  int iRc = DM_OK;

  if ('\0' != pstJ->acSessionID[0])
  {
    iRc = bf_ro__lookup_session_owners_db(pstDb, pstJ->acSessionID, DM_TRUE, ai64Owners,
                                          BF_CHAT_RO_OWNER_CAP, &u32OwnerCnt, NULL, 0u, NULL);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    if (0u == u32OwnerCnt)
    {
      return DM_OK;
    }
    if (pstJ->i64BotID > 0)
    {
      if (DM_FALSE == bf_ro__i64_in_arr(ai64Owners, u32OwnerCnt, pstJ->i64BotID))
      {
        return DM_OK;
      }
      ai64Owners[0] = pstJ->i64BotID;
      u32OwnerCnt = 1u;
    }
    bHasOwnerFilter = DM_TRUE;
  }
  else if (pstJ->i64BotID > 0)
  {
    ai64Owners[0] = pstJ->i64BotID;
    u32OwnerCnt = 1u;
    bHasOwnerFilter = DM_TRUE;
  }

  pstJ->stRes.pastItems = (bf_chat_ro_discover_item_st *)dm_calloc_tag(
      pstJ->u32Limit, sizeof(bf_chat_ro_discover_item_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->stRes.pastItems)
  {
    return DM_ALLOC;
  }

  iRc = dm_db_prep(pstDb,
                   "SELECT id, conv_uid, proj_id, kind, title, dissolved, last_seq, last_msg_ms "
                   "FROM chat_conv "
                   "WHERE (?1 <= 0 OR proj_id = ?1) "
                   "  AND (?2 <= 0 OR id = ?2) "
                   "  AND (?3 = '' OR kind = ?3) "
                   "  AND (?4 = 1 OR dissolved = 0 OR id = ?2) "
                   "ORDER BY last_msg_ms DESC, id DESC;",
                   &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, pstJ->i64ProjID);
  (void)dm_db_bind_int64(pstS, 2, pstJ->i64ConvID);
  (void)dm_db_bind_text(pstS, 3, pstJ->acKind, -1);
  (void)dm_db_bind_int(pstS, 4, (DM_TRUE == pstJ->bIncludeDissolved) ? 1 : 0);

  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    bf_chat_ro_discover_item_st stCand;
    memset(&stCand, 0, sizeof(stCand));
    bf_ro__fill_conv_meta(pstS, &stCand.stConv);
    if ((DM_TRUE == bHasOwnerFilter) &&
        (DM_FALSE ==
         bf_ro__conv_has_any_owner_db(pstDb, stCand.stConv.i64ConvID, ai64Owners, u32OwnerCnt)))
    {
      continue;
    }
    bf_ro__load_conv_members_db(pstDb, stCand.stConv.i64ConvID, pstJ->bIncludeRetired, &stCand);
    if (DM_FALSE == bf_ro__discover_item_matches_query(pstJ, &stCand))
    {
      continue;
    }
    if (u32Matched < pstJ->u32Offset)
    {
      u32Matched++;
      continue;
    }
    if (pstJ->stRes.u32Count >= pstJ->u32Limit)
    {
      pstJ->stRes.bHasMore = DM_TRUE;
      break;
    }
    bf_ro__load_conv_sessions_db(pstDb, stCand.stConv.i64ConvID, &stCand);
    pstJ->stRes.pastItems[pstJ->stRes.u32Count++] = stCand;
    u32Matched++;
  }
  dm_db_finalize(pstS);
  if (DM_DB_ROW == iRc)
  {
    iRc = DM_OK;
  }
  pstJ->stRes.u32NextOffset =
      (DM_TRUE == pstJ->stRes.bHasMore) ? (pstJ->u32Offset + pstJ->stRes.u32Count) : 0u;
  return iRc;
}

static void bf_ro__discover_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_chat_ro_discover_job_st *pstJ = (bf_chat_ro_discover_job_st *)pvUser;
  if (NULL == pstJ)
  {
    return;
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, (DM_OK == iRc) ? &pstJ->stRes : NULL, pstJ->pvUser);
  }
  if (NULL != pstJ->stRes.pastItems)
  {
    dm_free_tag(pstJ->stRes.pastItems);
  }
  dm_free_tag(pstJ);
}

int bf_chat_history_ro_discover(dm_in const bf_chat_ro_discover_req_st *pstReq,
                                dm_in bf_chat_ro_discover_cb pfDone, dm_io void *pvUser)
{
  bf_chat_ro_discover_job_st *pstJ = NULL;
  uint32 u32Lim = BF_CHAT_RO_LIMIT_DEFAULT;
  int iRc = DM_OK;

  if ((NULL == pstReq) || (NULL == pfDone))
  {
    return DM_INVALID;
  }
  if (pstReq->u32Limit > 0u)
  {
    u32Lim = (pstReq->u32Limit <= BF_CHAT_RO_LIMIT_MAX) ? pstReq->u32Limit : BF_CHAT_RO_LIMIT_MAX;
  }
  pstJ = (bf_chat_ro_discover_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = pstReq->i64ProjID;
  pstJ->i64BotID = pstReq->i64BotID;
  pstJ->i64ConvID = pstReq->i64ConvID;
  bf_str_copy(pstJ->acSessionID, sizeof(pstJ->acSessionID),
              (NULL != pstReq->pcSessionID) ? pstReq->pcSessionID : "");
  bf_str_copy(pstJ->acKind, sizeof(pstJ->acKind), (NULL != pstReq->pcKind) ? pstReq->pcKind : "");
  pstJ->bIncludeDissolved = pstReq->bIncludeDissolved;
  pstJ->bIncludeRetired = pstReq->bIncludeRetired;
  bf_str_copy(pstJ->acQuery, sizeof(pstJ->acQuery),
              (NULL != pstReq->pcQuery) ? pstReq->pcQuery : "");
  if ((NULL != pstReq->pi64QueryProjIDs) && (pstReq->u32QueryProjCount > 0u))
  {
    uint32 u32N = (pstReq->u32QueryProjCount <= BF_CHAT_RO_QUERY_PROJ_CAP)
                      ? pstReq->u32QueryProjCount
                      : BF_CHAT_RO_QUERY_PROJ_CAP;
    memcpy(pstJ->ai64QueryProjIDs, pstReq->pi64QueryProjIDs, (size_t)u32N * sizeof(int64));
    pstJ->u32QueryProjCount = u32N;
  }
  pstJ->u32Limit = u32Lim;
  pstJ->u32Offset = pstReq->u32Offset;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_ro__discover_db_job, bf_ro__discover_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

static int bf_ro__collect_candidates_db(dm_in dm_db_st *pstDb, dm_in const int64 *pi64Owners,
                                        dm_in uint32 u32OwnerCnt, dm_in const char *pcKind,
                                        dm_in int64 i64AllowDissolvedID,
                                        dm_io bf_chat_ro_read_res_st *pstRes)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb,
                       "SELECT DISTINCT c.id, c.conv_uid, c.proj_id, c.kind, c.title, "
                       "c.dissolved, c.last_seq, c.last_msg_ms "
                       "FROM chat_conv c "
                       "JOIN chat_conv_member m ON m.conv_id = c.id "
                       "WHERE (?1 = '' OR c.kind = ?1) "
                       "  AND (c.dissolved = 0 OR c.id = ?2) "
                       "ORDER BY c.last_msg_ms DESC, c.id DESC;",
                       &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstS, 1, (NULL != pcKind) ? pcKind : "", -1);
  (void)dm_db_bind_int64(pstS, 2, i64AllowDissolvedID);
  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    int64 i64Cid = dm_db_col_int64(pstS, 0);
    if (DM_FALSE == bf_ro__conv_has_any_owner_db(pstDb, i64Cid, pi64Owners, u32OwnerCnt))
    {
      continue;
    }
    pstRes->u32TotalCandidates++;
    if (pstRes->u32CandidateCount < BF_CHAT_RO_CAND_CAP)
    {
      bf_ro__fill_conv_meta(pstS, &pstRes->astCandidates[pstRes->u32CandidateCount++]);
    }
  }
  dm_db_finalize(pstS);
  return (DM_OK == iRc) ? DM_OK : iRc;
}

static int bf_ro__load_conv_by_id_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                     dm_out bf_chat_ro_conv_meta_st *pstOut)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb,
                       "SELECT id, conv_uid, proj_id, kind, title, dissolved, last_seq, "
                       "last_msg_ms FROM chat_conv WHERE id = ?1;",
                       &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64ConvID);
  if (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    bf_ro__fill_conv_meta(pstS, pstOut);
    dm_db_finalize(pstS);
    return DM_OK;
  }
  dm_db_finalize(pstS);
  return (DM_OK == iRc) ? DM_NOT_FOUND : iRc;
}

static int bf_ro__resolve_target_conv_db(dm_in dm_db_st *pstDb, dm_io bf_chat_ro_read_job_st *pstJ,
                                         dm_out int64 *pi64TargetConvOut)
{
  int64 ai64Owners[BF_CHAT_RO_OWNER_CAP];
  uint32 u32OwnerCnt = 0u;
  int iRc = DM_OK;

  *pi64TargetConvOut = 0;
  if ('\0' != pstJ->acSessionID[0])
  {
    iRc = bf_ro__lookup_session_owners_db(
        pstDb, pstJ->acSessionID, DM_FALSE, ai64Owners, BF_CHAT_RO_OWNER_CAP, &u32OwnerCnt,
        pstJ->stRes.astResolvedSessions, BF_CHAT_RO_SESS_CAP, &pstJ->stRes.u32ResolvedSessionCount);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    if (0u == u32OwnerCnt)
    {
      bf_str_copy(pstJ->stRes.acErrDetail, sizeof(pstJ->stRes.acErrDetail),
                  "session_id not found in local chat_session_ref");
      return DM_NOT_FOUND;
    }
    if (pstJ->i64BotID > 0)
    {
      if (DM_FALSE == bf_ro__i64_in_arr(ai64Owners, u32OwnerCnt, pstJ->i64BotID))
      {
        bf_str_copy(pstJ->stRes.acErrDetail, sizeof(pstJ->stRes.acErrDetail),
                    "bot_id does not match session_id owner");
        return DM_INVALID;
      }
      ai64Owners[0] = pstJ->i64BotID;
      u32OwnerCnt = 1u;
    }
    if (pstJ->i64ConvID > 0)
    {
      if (DM_FALSE == bf_ro__conv_has_any_owner_db(pstDb, pstJ->i64ConvID, ai64Owners, u32OwnerCnt))
      {
        bf_str_copy(pstJ->stRes.acErrDetail, sizeof(pstJ->stRes.acErrDetail),
                    "conv_id does not belong to session_id owner bot");
        return DM_INVALID;
      }
      *pi64TargetConvOut = pstJ->i64ConvID;
      return DM_OK;
    }
    iRc =
        bf_ro__collect_candidates_db(pstDb, ai64Owners, u32OwnerCnt, pstJ->acKind, 0, &pstJ->stRes);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    if (0u == pstJ->stRes.u32TotalCandidates)
    {
      bf_str_copy(pstJ->stRes.acErrDetail, sizeof(pstJ->stRes.acErrDetail),
                  "no conversation found for session_id");
      return DM_NOT_FOUND;
    }
    if (pstJ->stRes.u32TotalCandidates > 1u)
    {
      pstJ->stRes.bAmbiguous = DM_TRUE;
      pstJ->stRes.eAmbKind = BF_CHAT_RO_AMB_SESSION;
      return DM_OK;
    }
    *pi64TargetConvOut = pstJ->stRes.astCandidates[0].i64ConvID;
    return DM_OK;
  }

  if (pstJ->i64ConvID > 0)
  {
    if (pstJ->i64BotID > 0)
    {
      int64 i64One = pstJ->i64BotID;
      if (DM_FALSE == bf_ro__conv_has_any_owner_db(pstDb, pstJ->i64ConvID, &i64One, 1u))
      {
        bf_str_copy(pstJ->stRes.acErrDetail, sizeof(pstJ->stRes.acErrDetail),
                    "bot_id is not a member of conv_id");
        return DM_INVALID;
      }
    }
    *pi64TargetConvOut = pstJ->i64ConvID;
    return DM_OK;
  }

  if (pstJ->i64BotID > 0)
  {
    const char *pcKind = ('\0' != pstJ->acKind[0]) ? pstJ->acKind : "dm_human";
    int64 i64One = pstJ->i64BotID;
    iRc = bf_ro__collect_candidates_db(pstDb, &i64One, 1u, pcKind, 0, &pstJ->stRes);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    if (0u == pstJ->stRes.u32TotalCandidates)
    {
      bf_str_copy(pstJ->stRes.acErrDetail, sizeof(pstJ->stRes.acErrDetail),
                  "no conversation found for bot_id");
      return DM_NOT_FOUND;
    }
    if (pstJ->stRes.u32TotalCandidates > 1u)
    {
      pstJ->stRes.bAmbiguous = DM_TRUE;
      pstJ->stRes.eAmbKind = BF_CHAT_RO_AMB_BOT;
      return DM_OK;
    }
    *pi64TargetConvOut = pstJ->stRes.astCandidates[0].i64ConvID;
    return DM_OK;
  }

  bf_str_copy(pstJ->stRes.acErrDetail, sizeof(pstJ->stRes.acErrDetail),
              "provide conv_id, session_id, or bot_id");
  return DM_INVALID;
}

static int bf_ro__read_msgs_db(dm_in dm_db_st *pstDb, dm_io bf_chat_ro_read_job_st *pstJ,
                               dm_in int64 i64ConvID)
{
  const char *pcSql =
      (DM_TRUE == pstJ->bForward)
          ? "SELECT m.id, m.conv_seq, m.sender_type, m.sender_bot_id, COALESCE(b.name, ''), "
            "m.msg_kind, m.status, m.queue_state, m.created_ms, m.reply_to_msg_id, m.turn_id, "
            "m.body_text, COALESCE(m.thinking_text, ''), m.attachments_json, m.card_json "
            "FROM chat_msg m LEFT JOIN chat_bot b ON b.id = m.sender_bot_id "
            "WHERE m.conv_id = ?1 AND m.queue_state != 'WITHDRAWN' AND m.conv_seq > ?2 "
            "ORDER BY m.conv_seq ASC LIMIT ?3;"
          : "SELECT m.id, m.conv_seq, m.sender_type, m.sender_bot_id, COALESCE(b.name, ''), "
            "m.msg_kind, m.status, m.queue_state, m.created_ms, m.reply_to_msg_id, m.turn_id, "
            "m.body_text, COALESCE(m.thinking_text, ''), m.attachments_json, m.card_json "
            "FROM chat_msg m LEFT JOIN chat_bot b ON b.id = m.sender_bot_id "
            "WHERE m.conv_id = ?1 AND m.queue_state != 'WITHDRAWN' "
            "  AND (?2 <= 0 OR m.conv_seq < ?2) "
            "ORDER BY m.conv_seq DESC LIMIT ?3;";
  dm_stmt_st *pstS = NULL;
  int64 i64Bound = (DM_TRUE == pstJ->bForward) ? pstJ->i64AfterSeq : pstJ->i64BeforeSeq;
  int iRc = DM_OK;

  pstJ->stRes.pastMsgs = (bf_chat_ro_msg_row_st *)dm_calloc_tag(
      pstJ->u32Limit, sizeof(bf_chat_ro_msg_row_st), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ->stRes.pastMsgs)
  {
    return DM_ALLOC;
  }
  iRc = dm_db_prep(pstDb, pcSql, &pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_int64(pstS, 1, i64ConvID);
  (void)dm_db_bind_int64(pstS, 2, i64Bound);
  (void)dm_db_bind_int(pstS, 3, (int)(pstJ->u32Limit + 1u));

  while (DM_DB_ROW == (iRc = dm_db_step(pstS)))
  {
    bf_chat_ro_msg_row_st *pstRow = NULL;
    const char *pcBotName = NULL;
    if (pstJ->stRes.u32MsgCount >= pstJ->u32Limit)
    {
      pstJ->stRes.bDbHasMore = DM_TRUE;
      break;
    }
    pstRow = &pstJ->stRes.pastMsgs[pstJ->stRes.u32MsgCount++];
    pstRow->i64MsgID = dm_db_col_int64(pstS, 0);
    pstRow->i64ConvSeq = dm_db_col_int64(pstS, 1);
    bf_str_copy(pstRow->acSenderType, sizeof(pstRow->acSenderType), dm_db_col_text(pstS, 2));
    pstRow->i64SenderBotID = dm_db_col_int64(pstS, 3);
    pcBotName = dm_db_col_text(pstS, 4);
    bf_str_copy(pstRow->acSenderName, sizeof(pstRow->acSenderName),
                ('\0' != pcBotName[0]) ? pcBotName : pstRow->acSenderType);
    bf_str_copy(pstRow->acMsgKind, sizeof(pstRow->acMsgKind), dm_db_col_text(pstS, 5));
    bf_str_copy(pstRow->acStatus, sizeof(pstRow->acStatus), dm_db_col_text(pstS, 6));
    bf_str_copy(pstRow->acQueueState, sizeof(pstRow->acQueueState), dm_db_col_text(pstS, 7));
    pstRow->i64CreatedMs = dm_db_col_int64(pstS, 8);
    pstRow->i64ReplyToMsgID = dm_db_col_int64(pstS, 9);
    pstRow->i64TurnID = dm_db_col_int64(pstS, 10);
    pstRow->pcBodyText = bf_ro__dup_text(dm_db_col_text(pstS, 11));
    pstRow->pcThinkingText =
        (DM_TRUE == pstJ->bIncludeThinking) ? bf_ro__dup_text(dm_db_col_text(pstS, 12)) : NULL;
    pstRow->pcAttachmentsJson = bf_ro__dup_text(dm_db_col_text(pstS, 13));
    pstRow->pcCardJson = bf_ro__dup_text(dm_db_col_text(pstS, 14));
  }
  dm_db_finalize(pstS);
  return (DM_DB_ROW == iRc) ? DM_OK : iRc;
}

static int bf_ro__read_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_chat_ro_read_job_st *pstJ = (bf_chat_ro_read_job_st *)pvUser;
  int64 i64TargetConvID = 0;
  int iRc = bf_ro__resolve_target_conv_db(pstDb, pstJ, &i64TargetConvID);

  if ((DM_OK != iRc) || (DM_TRUE == pstJ->stRes.bAmbiguous))
  {
    return iRc;
  }
  iRc = bf_ro__load_conv_by_id_db(pstDb, i64TargetConvID, &pstJ->stRes.stConv);
  if (DM_OK != iRc)
  {
    if (DM_NOT_FOUND == iRc)
    {
      bf_str_copy(pstJ->stRes.acErrDetail, sizeof(pstJ->stRes.acErrDetail),
                  "conversation not found");
    }
    return iRc;
  }
  return bf_ro__read_msgs_db(pstDb, pstJ, i64TargetConvID);
}

static void bf_ro__read_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_chat_ro_read_job_st *pstJ = (bf_chat_ro_read_job_st *)pvUser;
  uint32 u32I = 0u;

  if (NULL == pstJ)
  {
    return;
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stRes, pstJ->pvUser);
  }
  if (NULL != pstJ->stRes.pastMsgs)
  {
    for (u32I = 0u; u32I < pstJ->stRes.u32MsgCount; u32I++)
    {
      if (NULL != pstJ->stRes.pastMsgs[u32I].pcBodyText)
      {
        dm_free_tag(pstJ->stRes.pastMsgs[u32I].pcBodyText);
      }
      if (NULL != pstJ->stRes.pastMsgs[u32I].pcThinkingText)
      {
        dm_free_tag(pstJ->stRes.pastMsgs[u32I].pcThinkingText);
      }
      if (NULL != pstJ->stRes.pastMsgs[u32I].pcAttachmentsJson)
      {
        dm_free_tag(pstJ->stRes.pastMsgs[u32I].pcAttachmentsJson);
      }
      if (NULL != pstJ->stRes.pastMsgs[u32I].pcCardJson)
      {
        dm_free_tag(pstJ->stRes.pastMsgs[u32I].pcCardJson);
      }
    }
    dm_free_tag(pstJ->stRes.pastMsgs);
  }
  dm_free_tag(pstJ);
}

int bf_chat_history_ro_read(dm_in const bf_chat_ro_read_req_st *pstReq,
                            dm_in bf_chat_ro_read_cb pfDone, dm_io void *pvUser)
{
  bf_chat_ro_read_job_st *pstJ = NULL;
  uint32 u32Lim = BF_CHAT_RO_LIMIT_DEFAULT;
  int iRc = DM_OK;

  if ((NULL == pstReq) || (NULL == pfDone))
  {
    return DM_INVALID;
  }
  if (pstReq->u32Limit > 0u)
  {
    u32Lim = (pstReq->u32Limit <= BF_CHAT_RO_LIMIT_MAX) ? pstReq->u32Limit : BF_CHAT_RO_LIMIT_MAX;
  }
  pstJ = (bf_chat_ro_read_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ConvID = pstReq->i64ConvID;
  bf_str_copy(pstJ->acSessionID, sizeof(pstJ->acSessionID),
              (NULL != pstReq->pcSessionID) ? pstReq->pcSessionID : "");
  pstJ->i64BotID = pstReq->i64BotID;
  bf_str_copy(pstJ->acKind, sizeof(pstJ->acKind), (NULL != pstReq->pcKind) ? pstReq->pcKind : "");
  pstJ->i64BeforeSeq = pstReq->i64BeforeSeq;
  pstJ->i64AfterSeq = pstReq->i64AfterSeq;
  pstJ->bForward = pstReq->bForward;
  pstJ->u32Limit = u32Lim;
  pstJ->bIncludeThinking = pstReq->bIncludeThinking;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_ro__read_db_job, bf_ro__read_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}
