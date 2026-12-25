/**
 ******************************************************************************
 * @file    bf_biz_chat_adv.c
 * @brief   B2 高级输入与轮中遥测引擎（BF-253 / BF-255 / BF-256 / R04-02-03）：
 *          - ACP mode/config 反向掩码更新（绝不覆写其他列）；
 *          - 动态 cap_audio 10 MiB / MIME 白名单校验与自动降级 ACP_B_LINK；
 *          - 轮中遥测（size==0 零 NaN）、压缩分割条持久化、Notice 非阻塞转发、Plan 持久化。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.adv"

#include "bf_biz_chat_priv.h"
#include "svc/catalog/bf_catalog_gen.h"
#include "svc/push/bf_svc_push.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/log.h>

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

void bf_chat__adv_reset_state(void)
{
  bf_chat__compact_reset_state();
  memset(g_stBfChatMgr.astAcpSlash, 0, sizeof(g_stBfChatMgr.astAcpSlash));
}

/* ======================== 2. ACP 侧 mode / config 反向掩码同步 ======================== */

typedef struct acp_sync_job
{
  bf_bot_bind_patch_st stPatch;
  bf_chat_rc_cb pfDone;
  void *pvUser;
} acp_sync_job_st;

static int bf_chat__acp_sync_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  acp_sync_job_st *pstJ = (acp_sync_job_st *)pvUser;
  bf_chat_bot_st stBot;
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = bf_chat__db_load_bot(pstDb, pstJ->stPatch.i64BotID, &stBot);
  if ((DM_OK == iRc) && ('\0' == pstJ->stPatch.acDeviceID[0]))
  {
    bf_chat__copy_str(pstJ->stPatch.acDeviceID, sizeof(pstJ->stPatch.acDeviceID),
                      stBot.acExecDeviceID);
  }
  /* BF-268: ACP 反向 mode 上报严禁将 skip-perms 档位（如 agy turbo）静默降级为 default/auto */
  if ((DM_OK == iRc) && (0u != (pstJ->stPatch.u32Mask & BF_BIND_MASK_PERM_MODE)) &&
      (DM_TRUE == stBot.bSkipPerms))
  {
    const bf_cat_perm_mode_st *pstNewPm =
        bf_cat_perm_mode_find(stBot.acVendor, pstJ->stPatch.acPermMode);
    if ((NULL == pstNewPm) || (DM_TRUE != pstNewPm->bSkipPerms))
    {
      pstJ->stPatch.u32Mask &= ~BF_BIND_MASK_PERM_MODE;
    }
  }
  if ((DM_OK == iRc) && (0u != pstJ->stPatch.u32Mask))
  {
    iRc = bf_chat__db_upsert_bind_masked(pstDb, &pstJ->stPatch, bf_now_utc_ms());
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void bf_chat__acp_sync_done(dm_in int iRc, dm_io void *pvUser)
{
  acp_sync_job_st *pstJ = (acp_sync_job_st *)pvUser;
  if ((DM_OK == iRc) && (0u != pstJ->stPatch.u32Mask))
  {
    char acPush[256];
    (void)snprintf(acPush, sizeof(acPush),
                   "{\"event\":\"acp_config_synced\",\"bot_id\":%lld,\"mask\":%u}",
                   (long long)pstJ->stPatch.i64BotID, pstJ->stPatch.u32Mask);
    bf_chat__emit_push(BF_CHAT_TOPIC_BOT, "acp.sync", acPush);
    bf_chat__emit_push(BF_CHAT_TOPIC_TURN_STREAM, "acp.sync", acPush);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  dm_free_tag(pstJ);
}

int bf_chat_acp_mode_update(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                            dm_in const char *pcPermMode, dm_in bf_chat_rc_cb pfDone,
                            dm_io void *pvUser)
{
  acp_sync_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64BotID <= 0) || bf_chat__str_blank(pcPermMode))
  {
    return DM_INVALID;
  }
  pstJ = (acp_sync_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->stPatch.i64BotID = i64BotID;
  pstJ->stPatch.u32Mask = BF_BIND_MASK_PERM_MODE;
  if (NULL != pcDeviceID)
  {
    bf_chat__copy_str(pstJ->stPatch.acDeviceID, sizeof(pstJ->stPatch.acDeviceID), pcDeviceID);
  }
  bf_chat__copy_str(pstJ->stPatch.acPermMode, sizeof(pstJ->stPatch.acPermMode), pcPermMode);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__acp_sync_db_job, bf_chat__acp_sync_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_acp_config_update(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                              dm_in const char *pcModelOpt, dm_in const char *pcEffortOpt,
                              dm_in const char *pcServiceTierOpt, dm_in bf_chat_rc_cb pfDone,
                              dm_io void *pvUser)
{
  acp_sync_job_st *pstJ = NULL;
  uint32 u32Mask = 0u;
  int iRc = DM_OK;

  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  if (NULL != pcModelOpt)
  {
    u32Mask |= BF_BIND_MASK_MODEL;
  }
  if (NULL != pcEffortOpt)
  {
    u32Mask |= BF_BIND_MASK_EFFORT;
  }
  if (NULL != pcServiceTierOpt)
  {
    u32Mask |= BF_BIND_MASK_SERVICE_TIER;
  }
  if (0u == u32Mask)
  {
    return DM_INVALID;
  }

  pstJ = (acp_sync_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->stPatch.i64BotID = i64BotID;
  pstJ->stPatch.u32Mask = u32Mask;
  if (NULL != pcDeviceID)
  {
    bf_chat__copy_str(pstJ->stPatch.acDeviceID, sizeof(pstJ->stPatch.acDeviceID), pcDeviceID);
  }
  if (NULL != pcModelOpt)
  {
    bf_chat__copy_str(pstJ->stPatch.acModel, sizeof(pstJ->stPatch.acModel), pcModelOpt);
  }
  if (NULL != pcEffortOpt)
  {
    bf_chat__copy_str(pstJ->stPatch.acEffort, sizeof(pstJ->stPatch.acEffort), pcEffortOpt);
  }
  if (NULL != pcServiceTierOpt)
  {
    bf_chat__copy_str(pstJ->stPatch.acServiceTier, sizeof(pstJ->stPatch.acServiceTier),
                      pcServiceTierOpt);
  }
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  iRc = dm_db_submit(bf_chat__acp_sync_db_job, bf_chat__acp_sync_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

/* ======================== 3. 动态 cap_audio 音频直发校验与降级（BF-255） ========================
 */

static bool_t bf_chat__ascii_ieq(dm_in const char *pcA, dm_in const char *pcB)
{
  const unsigned char *puA = (const unsigned char *)pcA;
  const unsigned char *puB = (const unsigned char *)pcB;
  if ((NULL == puA) || (NULL == puB))
  {
    return DM_FALSE;
  }
  while (('\0' != *puA) && ('\0' != *puB))
  {
    if (tolower((int)*puA) != tolower((int)*puB))
    {
      return DM_FALSE;
    }
    puA++;
    puB++;
  }
  return (*puA == *puB) ? DM_TRUE : DM_FALSE;
}

static bool_t bf_chat__audio_mime_allowed(dm_in const char *pcMime)
{
  static const char *const s_apcAllowed[] = {"audio/wav", "audio/mpeg", "audio/mp4", "audio/ogg",
                                             "audio/webm"};
  uint32 u32I = 0u;
  if (NULL == pcMime)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_apcAllowed); u32I++)
  {
    if (bf_chat__ascii_ieq(pcMime, s_apcAllowed[u32I]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

int bf_chat_audio_decide(dm_in const bf_chat_audio_in_st *pstIn,
                         dm_out bf_chat_audio_res_st *pstOut)
{
  if ((NULL == pstIn) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));

  if (!pstIn->bCapAudio)
  {
    pstOut->eBlockKind = BF_AUDIO_KIND_LINK;
    pstOut->bDowngraded = DM_TRUE;
    bf_chat__copy_str(pstOut->acReason, sizeof(pstOut->acReason), "unsupported");
    return DM_OK;
  }
  if (!bf_chat__audio_mime_allowed(pstIn->pcMime))
  {
    pstOut->eBlockKind = BF_AUDIO_KIND_LINK;
    pstOut->bDowngraded = DM_TRUE;
    bf_chat__copy_str(pstOut->acReason, sizeof(pstOut->acReason), "unsupported");
    return DM_OK;
  }
  if ((0u == pstIn->u64SizeBytes) || (pstIn->u64SizeBytes > (uint64)BF_CHAT_AUDIO_MAX_BYTES))
  {
    pstOut->eBlockKind = BF_AUDIO_KIND_LINK;
    pstOut->bDowngraded = DM_TRUE;
    bf_chat__copy_str(pstOut->acReason, sizeof(pstOut->acReason),
                      (pstIn->u64SizeBytes > (uint64)BF_CHAT_AUDIO_MAX_BYTES) ? "size_exceeded"
                                                                              : "unsupported");
    return DM_OK;
  }

  pstOut->eBlockKind = BF_AUDIO_KIND_AUDIO;
  pstOut->bDowngraded = DM_FALSE;
  pstOut->acReason[0] = '\0';
  return DM_OK;
}

/* ======================== 4. 轮中遥测、压缩分割条、告警条、计划（BF-256） ========================
 */

static uint64 bf_chat__fallback_window(dm_in const char *pcVendor, dm_in const char *pcModel)
{
  return (uint64)catalog_resolve_context_window(pcVendor, pcModel);
}

int bf_chat_on_usage(dm_in const bf_chat_usage_ev_st *pstEv, dm_out bf_chat_metric_out_st *pstOut)
{
  uint64 u64Win = 0ULL;
  uint32 u32Pct = 0u;
  bool_t bPreTriggered = DM_FALSE;
  double dTps = 0.0;
  double dCache = 0.0;
  int64 i64Ttft = 0;
  int64 i64Elapsed = 0;
  const char *pcSrc = "none";
  char acJson[896];

  if (NULL == pstEv)
  {
    return DM_INVALID;
  }

  if (pstEv->bZeroWindowExplicit)
  {
    u64Win = 0ULL;
    u32Pct = 0u;
  }
  else
  {
    u64Win = (pstEv->u64ContextWindow > 0ULL)
                 ? pstEv->u64ContextWindow
                 : bf_chat__fallback_window(pstEv->pcVendor, pstEv->pcModel);
    if (0ULL == u64Win)
    {
      u32Pct = 0u;
    }
    else
    {
      uint64 u64Raw = (pstEv->u64UsedTokens * 100ULL) / u64Win;
      u32Pct = (u64Raw > 100ULL) ? 100u : (uint32)u64Raw;
    }
  }

  dTps = (isfinite(pstEv->dOutputTps) && (pstEv->dOutputTps >= 0.0)) ? pstEv->dOutputTps : 0.0;
  dCache = (isfinite(pstEv->dCacheHitRate) && (pstEv->dCacheHitRate >= 0.0)) ? pstEv->dCacheHitRate
                                                                             : 0.0;
  if ((dCache <= 0.0) && (pstEv->u64CachedInputTokens > 0ULL))
  {
    bool_t bSplit =
        (NULL != pstEv->pcVendor) &&
        ((0 == strcmp(pstEv->pcVendor, "agy")) || (0 == strcmp(pstEv->pcVendor, "claude")) ||
         (0 == strcmp(pstEv->pcVendor, "gemini")) || (0 == strcmp(pstEv->pcVendor, "opencode")));
    uint64 u64Denom = ((DM_TRUE == bSplit) || (pstEv->u64CachedInputTokens > pstEv->u64InTokens))
                          ? (pstEv->u64InTokens + pstEv->u64CachedInputTokens)
                          : pstEv->u64InTokens;
    if (u64Denom > 0ULL)
    {
      dCache = (double)pstEv->u64CachedInputTokens / (double)u64Denom;
    }
  }
  if (dCache > 1.0)
  {
    dCache = 1.0;
  }
  i64Ttft = (pstEv->i64TtftMs >= 0) ? pstEv->i64TtftMs : 0;
  i64Elapsed = (pstEv->i64ElapsedMs >= 0) ? pstEv->i64ElapsedMs : 0;
  if ((NULL != pstEv->pcContextSource) && ('\0' != pstEv->pcContextSource[0]))
  {
    pcSrc = pstEv->pcContextSource;
  }
  else if (DM_TRUE == pstEv->bContextKnown)
  {
    pcSrc = "authoritative";
  }

  (void)snprintf(acJson, sizeof(acJson),
                 "{\"proj_id\":%lld,\"conv_id\":%lld,\"turn_id\":%lld,\"bot_id\":%lld,"
                 "\"used_tokens\":%llu,\"context_window\":%llu,\"pct\":%u,"
                 "\"context_known\":%s,\"context_source\":\"%s\","
                 "\"output_tps\":%.2f,\"cache_hit_rate\":%.4f,\"ttft_ms\":%lld,\"elapsed_ms\":%lld,"
                 "\"in_tokens\":%llu,\"out_tokens\":%llu,"
                 "\"input_tokens\":%llu,\"output_tokens\":%llu,\"cached_input_tokens\":%llu}",
                 (long long)pstEv->i64ProjID, (long long)pstEv->i64ConvID,
                 (long long)pstEv->i64TurnID, (long long)pstEv->i64BotID,
                 (unsigned long long)pstEv->u64UsedTokens, (unsigned long long)u64Win, u32Pct,
                 (DM_TRUE == pstEv->bContextKnown) ? "true" : "false", pcSrc, dTps, dCache,
                 (long long)i64Ttft, (long long)i64Elapsed, (unsigned long long)pstEv->u64InTokens,
                 (unsigned long long)pstEv->u64OutTokens, (unsigned long long)pstEv->u64InTokens,
                 (unsigned long long)pstEv->u64OutTokens,
                 (unsigned long long)pstEv->u64CachedInputTokens);
  bf_chat__emit_push(BF_CHAT_TOPIC_TURN_METRIC, "turn.metric", acJson);

  bPreTriggered = bf_chat__compact_check_usage(pstEv->i64BotID, pstEv->i64ConvID, u32Pct);
  bf_chat__handoff_on_usage_pct(pstEv->i64BotID, pstEv->i64ConvID, u32Pct);

  if (NULL != pstOut)
  {
    pstOut->u64UsedTokens = pstEv->u64UsedTokens;
    pstOut->u64ContextWindow = u64Win;
    pstOut->u32Pct = u32Pct;
    pstOut->dOutputTps = dTps;
    pstOut->dCacheHitRate = dCache;
    pstOut->i64TtftMs = (pstEv->i64TtftMs >= 0) ? pstEv->i64TtftMs : 0;
    pstOut->bPreCompactTriggered = bPreTriggered;
  }
  return DM_OK;
}

typedef struct comp_job
{
  int iStage; /* 0=start, 1=chunk, 2=done */
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64TurnID;
  int64 i64MsgID;
  int64 i64ConvSeq;
  uint64 u64BeforeTokens;
  uint64 u64AfterTokens;
  char acLocalDeviceID[BF_CHAT_DEV_CAP];
  char acVendor[BF_CHAT_SHORT_CAP];
  char acModel[BF_CHAT_NAME_CAP];
  char acMode[32];
  char acMsgUID[BF_CHAT_UID_CAP];
  bool_t bDedupHit;
  char *pcDelta;
  char *pcSummaryOut;
  char *pcHandoffMetaJson;
  uint32 u32CompactCnt;
  int64 i64DoneMs;
  bf_chat_id_cb pfIdDone;
  bf_chat_rc_cb pfRcDone;
  void *pvUser;
} comp_job_st;

static void bf_chat__compaction_load_bot(dm_in dm_db_st *pstDb, dm_io comp_job_st *pstJ,
                                         dm_in int64 i64Now)
{
  bf_chat_bot_st stBot;
  pstJ->i64DoneMs = i64Now;
  if (pstJ->i64BotID > 0)
  {
    memset(&stBot, 0, sizeof(stBot));
    if (DM_OK == bf_chat__db_load_bot(pstDb, pstJ->i64BotID, &stBot))
    {
      bf_chat__copy_str(pstJ->acVendor, sizeof(pstJ->acVendor), stBot.acVendor);
      bf_chat__copy_str(pstJ->acModel, sizeof(pstJ->acModel), stBot.acModel);
    }
  }
  bf_chat__handoff_on_compaction_done_db(pstDb, pstJ->i64BotID, pstJ->i64ConvID, i64Now,
                                         &pstJ->u32CompactCnt);
  (void)bf_chat__redline_load_meta_json_db(pstDb, pstJ->i64BotID, pstJ->i64ConvID,
                                           &pstJ->pcHandoffMetaJson);
}

static int bf_chat__compact_build_card_json(dm_in const comp_job_st *pstJ,
                                            dm_io bf_chat_strbuf_st *pstCardSb)
{
  char acCardHead[128];
  int iRc = DM_OK;

  (void)snprintf(
      acCardHead, sizeof(acCardHead), "{\"before_tokens\":%llu,\"after_tokens\":%llu,\"mode\":\"",
      (unsigned long long)pstJ->u64BeforeTokens, (unsigned long long)pstJ->u64AfterTokens);
  iRc = bf_chat__sb_append_cstr(pstCardSb, acCardHead);
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_json_escaped(pstCardSb, pstJ->acMode);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_chat__sb_append_cstr(pstCardSb, "\"}");
  }
  return iRc;
}

static int bf_chat__compact_stage0_db(dm_in dm_db_st *pstDb, dm_io comp_job_st *pstJ,
                                      dm_in int64 i64Now)
{
  char acClientID[96];
  bf_chat_strbuf_st stCardSb;
  bf_chat_sys_msg_in_st stSysIn;
  bf_chat_sys_msg_out_st stSysOut;
  int iRc = DM_OK;

  bf_chat__sb_init(&stCardSb);
  iRc = bf_chat__compact_build_card_json(pstJ, &stCardSb);
  if (DM_OK == iRc)
  {
    acClientID[0] = '\0';
    if (pstJ->i64TurnID > 0)
    {
      (void)snprintf(acClientID, sizeof(acClientID), "compact:%lld:%lld",
                     (long long)pstJ->i64ConvID, (long long)pstJ->i64TurnID);
    }
    memset(&stSysIn, 0, sizeof(stSysIn));
    stSysIn.i64ConvID = pstJ->i64ConvID;
    stSysIn.i64SenderBotID = pstJ->i64BotID;
    stSysIn.i64TurnID = pstJ->i64TurnID;
    stSysIn.pcClientMsgID = acClientID;
    stSysIn.pcMsgKind = "compaction";
    stSysIn.pcStatus = "streaming";
    stSysIn.pcBodyText = pstJ->pcDelta;
    stSysIn.pcCardJson = stCardSb.pcBuf;
    stSysIn.pcOriginDeviceID = pstJ->acLocalDeviceID;
    stSysIn.i64NowMs = i64Now;
    iRc = bf_chat__db_insert_system_msg_ex(pstDb, &stSysIn, &stSysOut);
    if (DM_OK == iRc)
    {
      pstJ->i64MsgID = stSysOut.i64MsgID;
      pstJ->i64ConvSeq = stSysOut.i64ConvSeq;
      bf_chat__copy_str(pstJ->acMsgUID, sizeof(pstJ->acMsgUID), stSysOut.acMsgUID);
      pstJ->bDedupHit = stSysOut.bDedupHit;
    }
  }
  bf_chat__sb_free(&stCardSb);
  return iRc;
}

static int bf_chat__compact_finish_db(dm_in dm_db_st *pstDb, dm_io comp_job_st *pstJ,
                                      dm_in int64 i64Now)
{
  dm_stmt_st *pstStmt = NULL;
  bf_chat_strbuf_st stCardSb;
  int iRc = DM_OK;

  bf_chat__sb_init(&stCardSb);
  iRc = bf_chat__compact_build_card_json(pstJ, &stCardSb);
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_msg SET status='done', card_json=?1, updated_ms=?2 "
                     "WHERE id=?3 AND msg_kind='compaction';",
                     &pstStmt);
  }
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, stCardSb.pcBuf, -1);
    (void)dm_db_bind_int64(pstStmt, 2, i64Now);
    (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64MsgID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  bf_chat__sb_free(&stCardSb);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT conv_id, sender_bot_id, body_text, msg_uid, conv_seq "
                          "FROM chat_msg WHERE id=?1 AND msg_kind='compaction';",
                          &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64MsgID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      const char *pcBody = dm_db_col_text(pstStmt, 2);
      if (pstJ->i64ConvID <= 0)
        pstJ->i64ConvID = dm_db_col_int64(pstStmt, 0);
      if (pstJ->i64BotID <= 0)
        pstJ->i64BotID = dm_db_col_int64(pstStmt, 1);
      if ((NULL != pcBody) && ('\0' != pcBody[0]))
        pstJ->pcSummaryOut = bf_chat__strdup(pcBody);
      bf_chat__copy_str(pstJ->acMsgUID, sizeof(pstJ->acMsgUID), dm_db_col_text(pstStmt, 3));
      if (pstJ->i64ConvSeq <= 0)
        pstJ->i64ConvSeq = dm_db_col_int64(pstStmt, 4);
    }
    dm_db_finalize(pstStmt);
  }
  bf_chat__compaction_load_bot(pstDb, pstJ, i64Now);
  return DM_OK;
}

static int bf_chat__compaction_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  comp_job_st *pstJ = (comp_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int64 i64Now = bf_now_utc_ms();
  int iRc = dm_db_begin(pstDb);

  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (0 == pstJ->iStage)
  {
    iRc = bf_chat__compact_stage0_db(pstDb, pstJ, i64Now);
  }
  else if (1 == pstJ->iStage)
  {
    iRc = dm_db_prep(pstDb,
                     "UPDATE chat_msg SET body_text = body_text || ?1, updated_ms=?2 "
                     "WHERE id=?3 AND msg_kind='compaction';",
                     &pstStmt);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstStmt, 1, pstJ->pcDelta, -1);
      (void)dm_db_bind_int64(pstStmt, 2, i64Now);
      (void)dm_db_bind_int64(pstStmt, 3, pstJ->i64MsgID);
      iRc = dm_db_step(pstStmt);
      dm_db_finalize(pstStmt);
    }
  }
  else
  {
    iRc = bf_chat__compact_finish_db(pstDb, pstJ, i64Now);
  }

  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  return iRc;
}

static void bf_chat__compaction_done(dm_in int iRc, dm_io void *pvUser)
{
  comp_job_st *pstJ = (comp_job_st *)pvUser;
  if ((DM_OK == iRc) && (!((0 == pstJ->iStage) && (DM_TRUE == pstJ->bDedupHit))))
  {
    char acPush[448];
    (void)snprintf(
        acPush, sizeof(acPush),
        "{\"kind\":\"compaction\",\"conv_id\":%lld,\"bot_id\":%lld,\"msg_id\":%lld,"
        "\"conv_seq\":%lld,\"msg_uid\":\"%s\",\"state\":\"%s\",\"before_tokens\":%llu,"
        "\"after_tokens\":%llu}",
        (long long)pstJ->i64ConvID, (long long)pstJ->i64BotID, (long long)pstJ->i64MsgID,
        (long long)pstJ->i64ConvSeq, pstJ->acMsgUID, (2 == pstJ->iStage) ? "done" : "running",
        (unsigned long long)pstJ->u64BeforeTokens, (unsigned long long)pstJ->u64AfterTokens);
    bf_chat__emit_push(BF_CHAT_TOPIC_TURN_STREAM, "turn.compaction", acPush);
    if ((0 == pstJ->iStage) && ('\0' != pstJ->acMsgUID[0]))
    {
      bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "turn.compaction", acPush);
      bf_chat__notify_sync_change("msg", pstJ->acMsgUID, NULL);
    }
    if (2 == pstJ->iStage)
    {
      bf_chat_usage_ev_st stCEv;
      const char *pcSum = ((NULL != pstJ->pcSummaryOut) && ('\0' != pstJ->pcSummaryOut[0]))
                              ? pstJ->pcSummaryOut
                              : pstJ->pcDelta;
      if ((pstJ->i64BotID > 0) || (pstJ->i64ConvID > 0))
      {
        bf_chat__compact_store_preamble_ex(pstJ->i64BotID, pstJ->i64ConvID, pcSum,
                                           pstJ->pcHandoffMetaJson);
        bf_chat__handoff_on_compaction_done_mem(pstJ->i64BotID, pstJ->i64ConvID,
                                                pstJ->u32CompactCnt, pstJ->i64DoneMs);
      }
      memset(&stCEv, 0, sizeof(stCEv));
      stCEv.i64ConvID = pstJ->i64ConvID;
      stCEv.i64BotID = pstJ->i64BotID;
      stCEv.i64TurnID = pstJ->i64TurnID;
      stCEv.pcVendor = pstJ->acVendor;
      stCEv.pcModel = pstJ->acModel;
      stCEv.u64UsedTokens = pstJ->u64AfterTokens;
      stCEv.bContextKnown = DM_TRUE;
      stCEv.pcContextSource = "compacted";
      (void)bf_chat_on_usage(&stCEv, NULL);
      bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "turn.compaction", acPush);
      if ('\0' != pstJ->acMsgUID[0])
      {
        bf_chat__notify_sync_change("msg", pstJ->acMsgUID, NULL);
      }
      if ((pstJ->i64BotID > 0) &&
          (DM_FALSE == bf_chat__cache_bot_has_active_turn(pstJ->i64BotID, NULL)))
      {
        bf_push_presence_st stCurPres;
        memset(&stCurPres, 0, sizeof(stCurPres));
        if ((DM_OK == push_presence_get(pstJ->i64BotID, &stCurPres)) &&
            ((BF_BOT_ST_THINKING == stCurPres.eState) || (BF_BOT_ST_STARTING == stCurPres.eState)))
        {
          bf_push_presence_set_st stIdle;
          memset(&stIdle, 0, sizeof(stIdle));
          stIdle.i64BotID = pstJ->i64BotID;
          stIdle.eState = BF_BOT_ST_IDLE;
          (void)push_presence_set(&stIdle);
        }
      }
    }
  }
  if (0 == pstJ->iStage)
  {
    if (NULL != pstJ->pfIdDone)
    {
      pstJ->pfIdDone(iRc, pstJ->i64MsgID, pstJ->acMsgUID, pstJ->pvUser);
    }
  }
  else
  {
    if (NULL != pstJ->pfRcDone)
    {
      pstJ->pfRcDone(iRc, pstJ->pvUser);
    }
  }
  if (NULL != pstJ->pcSummaryOut)
  {
    dm_free_tag(pstJ->pcSummaryOut);
  }
  if (NULL != pstJ->pcHandoffMetaJson)
    dm_free_tag(pstJ->pcHandoffMetaJson);
  if (NULL != pstJ->pcDelta)
  {
    dm_free_tag(pstJ->pcDelta);
  }
  dm_free_tag(pstJ);
}

int bf_chat_on_compaction_start(dm_in const bf_chat_compaction_ev_st *pstEv,
                                dm_in bf_chat_id_cb pfDone, dm_io void *pvUser)
{
  comp_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstEv) || (pstEv->i64ConvID <= 0))
  {
    return DM_INVALID;
  }
  pstJ = (comp_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->iStage = 0;
  pstJ->i64ConvID = pstEv->i64ConvID;
  pstJ->i64BotID = pstEv->i64BotID;
  pstJ->i64TurnID = pstEv->i64TurnID;
  pstJ->u64BeforeTokens = pstEv->u64BeforeTokens;
  pstJ->u64AfterTokens = pstEv->u64AfterTokens;
  bf_chat__copy_str(pstJ->acLocalDeviceID, sizeof(pstJ->acLocalDeviceID),
                    g_stBfChatMgr.acLocalDeviceID);
  bf_chat__copy_str(pstJ->acMode, sizeof(pstJ->acMode),
                    ((NULL != pstEv->pcMode) && ('\0' != pstEv->pcMode[0])) ? pstEv->pcMode
                                                                            : "native");
  pstJ->pcDelta = bf_chat__strdup((NULL != pstEv->pcDeltaSummary) ? pstEv->pcDeltaSummary : "");
  pstJ->pfIdDone = pfDone;
  pstJ->pvUser = pvUser;
  if (NULL == pstJ->pcDelta)
  {
    dm_free_tag(pstJ);
    return DM_ALLOC;
  }
  iRc = dm_db_submit(bf_chat__compaction_db_job, bf_chat__compaction_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pcDelta);
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_on_compaction_chunk(dm_in const bf_chat_compaction_ev_st *pstEv,
                                dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser)
{
  comp_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((NULL == pstEv) || (pstEv->i64MsgID <= 0))
  {
    return DM_INVALID;
  }
  pstJ = (comp_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->iStage = 1;
  pstJ->i64MsgID = pstEv->i64MsgID;
  pstJ->pcDelta = bf_chat__strdup((NULL != pstEv->pcDeltaSummary) ? pstEv->pcDeltaSummary : "");
  pstJ->pfRcDone = pfDone;
  pstJ->pvUser = pvUser;
  if (NULL == pstJ->pcDelta)
  {
    dm_free_tag(pstJ);
    return DM_ALLOC;
  }
  iRc = dm_db_submit(bf_chat__compaction_db_job, bf_chat__compaction_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pcDelta);
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_on_compaction_done(dm_in const bf_chat_compaction_ev_st *pstEv,
                               dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser)
{
  comp_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (NULL == pstEv)
  {
    return DM_INVALID;
  }
  if (pstEv->i64MsgID <= 0)
  {
    if ((pstEv->i64ConvID <= 0) || (pstEv->i64BotID <= 0))
    {
      return DM_INVALID;
    }
    bf_chat__compact_store_preamble(pstEv->i64BotID, pstEv->i64ConvID, pstEv->pcDeltaSummary);
    if (NULL != pfDone)
    {
      pfDone(DM_OK, pvUser);
    }
    return DM_OK;
  }
  pstJ = (comp_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->iStage = 2;
  pstJ->i64ConvID = pstEv->i64ConvID;
  pstJ->i64BotID = pstEv->i64BotID;
  pstJ->i64MsgID = pstEv->i64MsgID;
  pstJ->u64BeforeTokens = pstEv->u64BeforeTokens;
  pstJ->u64AfterTokens = pstEv->u64AfterTokens;
  bf_chat__copy_str(pstJ->acLocalDeviceID, sizeof(pstJ->acLocalDeviceID),
                    g_stBfChatMgr.acLocalDeviceID);
  bf_chat__copy_str(pstJ->acMode, sizeof(pstJ->acMode),
                    ((NULL != pstEv->pcMode) && ('\0' != pstEv->pcMode[0])) ? pstEv->pcMode
                                                                            : "native");
  pstJ->pcDelta = bf_chat__strdup((NULL != pstEv->pcDeltaSummary) ? pstEv->pcDeltaSummary : "");
  pstJ->pfRcDone = pfDone;
  pstJ->pvUser = pvUser;
  if (NULL == pstJ->pcDelta)
  {
    dm_free_tag(pstJ);
    return DM_ALLOC;
  }
  iRc = dm_db_submit(bf_chat__compaction_db_job, bf_chat__compaction_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pcDelta);
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_on_notice(dm_in const bf_chat_notice_ev_st *pstEv)
{
  bf_chat_strbuf_st stSb;
  char acHead[160];

  if (NULL == pstEv)
  {
    return DM_INVALID;
  }
  bf_chat__sb_init(&stSb);
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"kind\":\"notice\",\"conv_id\":%lld,\"bot_id\":%lld,\"level\":\"",
                 (long long)pstEv->i64ConvID, (long long)pstEv->i64BotID);
  (void)bf_chat__sb_append_cstr(&stSb, acHead);
  (void)bf_chat__sb_append_json_escaped(
      &stSb, ((NULL != pstEv->pcLevel) && ('\0' != pstEv->pcLevel[0])) ? pstEv->pcLevel : "info");
  (void)bf_chat__sb_append_cstr(&stSb, "\",\"code\":\"");
  (void)bf_chat__sb_append_json_escaped(&stSb, (NULL != pstEv->pcCode) ? pstEv->pcCode : "");
  (void)bf_chat__sb_append_cstr(&stSb, "\",\"message\":\"");
  (void)bf_chat__sb_append_json_escaped(&stSb, (NULL != pstEv->pcMessage) ? pstEv->pcMessage : "");
  (void)bf_chat__sb_append_cstr(&stSb, "\"}");
  if (NULL != stSb.pcBuf)
  {
    bf_chat__emit_push(BF_CHAT_TOPIC_TURN_STREAM, "turn.notice", stSb.pcBuf);
  }
  bf_chat__sb_free(&stSb);
  return DM_OK;
}

typedef struct plan_job
{
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  char *pcPlanJson;
  bf_chat_rc_cb pfDone;
  void *pvUser;
} plan_job_st;

static int bf_chat__plan_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  plan_job_st *pstJ = (plan_job_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  if (DM_OK == dm_db_prep(pstDb, "SELECT conv_id, bot_id FROM chat_turn WHERE id=?1;", &pstStmt))
  {
    (void)dm_db_bind_int64(pstStmt, 1, pstJ->i64TurnID);
    if (DM_DB_ROW == dm_db_step(pstStmt))
    {
      pstJ->i64ConvID = dm_db_col_int64(pstStmt, 0);
      pstJ->i64BotID = dm_db_col_int64(pstStmt, 1);
    }
    dm_db_finalize(pstStmt);
    pstStmt = NULL;
  }
  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
    return iRc;
  iRc = dm_db_prep(pstDb, "UPDATE chat_turn SET steps_json=?1 WHERE id=?2;", &pstStmt);
  if (DM_OK == iRc)
  {
    (void)dm_db_bind_text(pstStmt, 1, pstJ->pcPlanJson, -1);
    (void)dm_db_bind_int64(pstStmt, 2, pstJ->i64TurnID);
    iRc = dm_db_step(pstStmt);
    dm_db_finalize(pstStmt);
  }
  if (DM_OK == iRc)
    iRc = dm_db_commit(pstDb);
  else
    dm_db_rollback(pstDb);
  return iRc;
}

static void bf_chat__plan_done(dm_in int iRc, dm_io void *pvUser)
{
  plan_job_st *pstJ = (plan_job_st *)pvUser;
  if ((DM_OK == iRc) && (pstJ->i64ConvID > 0))
  {
    bf_chat_strbuf_st stSb;
    char acHead[160];
    bf_chat__sb_init(&stSb);
    (void)snprintf(
        acHead, sizeof(acHead),
        "{\"kind\":\"plan\",\"conv_id\":%lld,\"bot_id\":%lld,\"turn_id\":%lld,\"items\":",
        (long long)pstJ->i64ConvID, (long long)pstJ->i64BotID, (long long)pstJ->i64TurnID);
    (void)bf_chat__sb_append_cstr(&stSb, acHead);
    (void)bf_chat__sb_append_cstr(&stSb, pstJ->pcPlanJson);
    (void)bf_chat__sb_append_cstr(&stSb, "}");
    if (NULL != stSb.pcBuf)
      bf_chat__emit_push(BF_CHAT_TOPIC_TURN_STREAM, "turn.plan", stSb.pcBuf);
    bf_chat__sb_free(&stSb);
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, pstJ->pvUser);
  }
  if (NULL != pstJ->pcPlanJson)
  {
    dm_free_tag(pstJ->pcPlanJson);
  }
  dm_free_tag(pstJ);
}

int bf_chat_on_plan(dm_in int64 i64TurnID, dm_in const char *pcPlanItemsJson,
                    dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser)
{
  plan_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64TurnID <= 0) || (NULL == pcPlanItemsJson))
  {
    return DM_INVALID;
  }
  pstJ = (plan_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64TurnID = i64TurnID;
  pstJ->pcPlanJson = bf_chat__strdup(pcPlanItemsJson);
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  if (NULL == pstJ->pcPlanJson)
  {
    dm_free_tag(pstJ);
    return DM_ALLOC;
  }
  iRc = dm_db_submit(bf_chat__plan_db_job, bf_chat__plan_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ->pcPlanJson);
    dm_free_tag(pstJ);
  }
  return iRc;
}
