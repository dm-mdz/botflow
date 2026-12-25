/**
 ******************************************************************************
 * @file    bf_biz_chat_slash.c
 * @brief   B2 三层 `/` 斜杠命令引擎（BF-253）：
 *          - L1 内置（/clear, /compact, /pause, /history）+ L2 ACP + L3 Skill；
 *          - `/compact` 原生能力探测与 handoff 自动平滑降级。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.chat.slash"

#include "bf_biz_chat_priv.h"
#include "svc/push/bf_svc_push.h"

#include <dm.h>
#include <dm/log.h>

#include <stdio.h>
#include <string.h>

/* ======================== 1. 三层 `/` 斜杠命令（BF-253） ======================== */

static const bf_slash_cmd_st g_astBuiltinSlashCmds[] = {
    {BF_SLASH_L1_BUILTIN, "clear", "Clear session and optionally write handoff summary", "",
     "builtin"},
    {BF_SLASH_L1_BUILTIN, "compact", "Compact context (native ACP or handoff fallback)", "",
     "builtin"},
    {BF_SLASH_L1_BUILTIN, "pause", "Pause current bot via task.pause", "[reason]", "builtin"},
    {BF_SLASH_L1_BUILTIN, "history", "Load full conversation message history", "[limit]",
     "builtin"},
};

static bool_t bf_chat__slash_exists_in(dm_in const bf_slash_cmd_st *pastList, dm_in uint32 u32Count,
                                       dm_in const char *pcName)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Count; u32I++)
  {
    if (0 == strcmp(pastList[u32I].acName, pcName))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bf_chat_acp_slash_slot_st *bf_chat__find_acp_slash_slot(dm_in int64 i64BotID,
                                                               dm_in bool_t bAlloc)
{
  uint32 u32I = 0u;
  int iFree = -1;
  for (u32I = 0u; u32I < BF_CHAT_ACP_SLASH_SLOTS; u32I++)
  {
    if (g_stBfChatMgr.astAcpSlash[u32I].bUsed &&
        (g_stBfChatMgr.astAcpSlash[u32I].i64BotID == i64BotID))
    {
      return &g_stBfChatMgr.astAcpSlash[u32I];
    }
    if ((!g_stBfChatMgr.astAcpSlash[u32I].bUsed) && (iFree < 0))
    {
      iFree = (int)u32I;
    }
  }
  if (bAlloc && (iFree >= 0))
  {
    bf_chat_acp_slash_slot_st *pstS = &g_stBfChatMgr.astAcpSlash[iFree];
    memset(pstS, 0, sizeof(*pstS));
    pstS->bUsed = DM_TRUE;
    pstS->i64BotID = i64BotID;
    return pstS;
  }
  return NULL;
}

int bf_chat_slash_update_acp(dm_in int64 i64BotID, dm_in const char *pcSessID,
                             dm_in const bf_slash_cmd_st *pastCmds, dm_in uint32 u32Count)
{
  bf_chat_acp_slash_slot_st *pstSlot = NULL;
  uint32 u32I = 0u;
  uint32 u32Copy = 0u;

  if (i64BotID <= 0)
  {
    return DM_INVALID;
  }
  pstSlot = bf_chat__find_acp_slash_slot(i64BotID, DM_TRUE);
  if (NULL == pstSlot)
  {
    return DM_BUSY;
  }
  bf_chat__copy_str(pstSlot->acSessID, sizeof(pstSlot->acSessID),
                    (NULL != pcSessID) ? pcSessID : "");
  u32Copy = (u32Count > BF_CHAT_ACP_SLASH_PER_BOT) ? BF_CHAT_ACP_SLASH_PER_BOT : u32Count;
  pstSlot->u32Count = 0u;
  for (u32I = 0u; u32I < u32Copy; u32I++)
  {
    if ((NULL != pastCmds) && ('\0' != pastCmds[u32I].acName[0]))
    {
      pstSlot->astCmds[pstSlot->u32Count] = pastCmds[u32I];
      pstSlot->astCmds[pstSlot->u32Count].eLayer = BF_SLASH_L2_ACP;
      pstSlot->u32Count++;
    }
  }

  {
    bf_chat_strbuf_st stSb;
    char acHead[160];
    bf_chat__sb_init(&stSb);
    (void)snprintf(acHead, sizeof(acHead),
                   "{\"type\":\"ACP_U_COMMANDS\",\"event\":\"slash_commands_updated\","
                   "\"bot_id\":%lld,\"count\":%u,\"commands\":[",
                   (long long)i64BotID, pstSlot->u32Count);
    (void)bf_chat__sb_append_cstr(&stSb, acHead);
    for (u32I = 0u; u32I < pstSlot->u32Count; u32I++)
    {
      if (u32I > 0u)
        (void)bf_chat__sb_append_cstr(&stSb, ",");
      (void)bf_chat__sb_append_cstr(&stSb, "{\"name\":\"");
      (void)bf_chat__sb_append_json_escaped(&stSb, pstSlot->astCmds[u32I].acName);
      (void)bf_chat__sb_append_cstr(&stSb, "\",\"description\":\"");
      (void)bf_chat__sb_append_json_escaped(&stSb, pstSlot->astCmds[u32I].acDesc);
      (void)bf_chat__sb_append_cstr(&stSb, "\",\"hint\":\"");
      (void)bf_chat__sb_append_json_escaped(&stSb, pstSlot->astCmds[u32I].acArgHint);
      (void)bf_chat__sb_append_cstr(&stSb, "\"}");
    }
    (void)bf_chat__sb_append_cstr(&stSb, "]}");
    if (NULL != stSb.pcBuf)
      bf_chat__emit_push(BF_CHAT_TOPIC_BOT, "slash.update", stSb.pcBuf);
    bf_chat__sb_free(&stSb);
  }
  return DM_OK;
}

int bf_chat_slash_list(dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                       dm_out bf_slash_cmd_st *pastOut, dm_in uint32 u32Cap,
                       dm_out uint32 *pu32Count)
{
  uint32 u32N = 0u;
  uint32 u32I = 0u;
  bf_chat_acp_slash_slot_st *pstAcp = NULL;

  (void)i64ConvID;
  if ((NULL == pastOut) || (NULL == pu32Count) || (0u == u32Cap))
  {
    return DM_INVALID;
  }
  if (u32Cap > BF_CHAT_SLASH_CMD_MAX)
  {
    u32Cap = BF_CHAT_SLASH_CMD_MAX;
  }

  /* Layer 1: BotFlow 内置命令（优先级最高） */
  for (u32I = 0u; (u32I < (uint32)ARRAY_SIZE(g_astBuiltinSlashCmds)) && (u32N < u32Cap); u32I++)
  {
    pastOut[u32N++] = g_astBuiltinSlashCmds[u32I];
  }

  /* Layer 2: 厂商 ACP 原生动态命令（跳过与 L1 重名项，/compact 由 L1 统一路由） */
  if (i64BotID > 0)
  {
    pstAcp = bf_chat__find_acp_slash_slot(i64BotID, DM_FALSE);
    if (NULL != pstAcp)
    {
      for (u32I = 0u; (u32I < pstAcp->u32Count) && (u32N < u32Cap); u32I++)
      {
        if (!bf_chat__slash_exists_in(pastOut, u32N, pstAcp->astCmds[u32I].acName))
        {
          pastOut[u32N] = pstAcp->astCmds[u32I];
          pastOut[u32N].eLayer = BF_SLASH_L2_ACP;
          u32N++;
        }
      }
    }
  }

  /* Layer 3: M6 已启用 Skill 快捷触发 */
  if ((NULL != g_stBfChatMgr.stHooks.pfListSkills) && (u32N < u32Cap))
  {
    bf_slash_cmd_st astSkills[32];
    uint32 u32SkillCnt = 0u;
    memset(astSkills, 0, sizeof(astSkills));
    if (DM_OK == g_stBfChatMgr.stHooks.pfListSkills(i64ProjID, i64BotID, astSkills,
                                                    (uint32)ARRAY_SIZE(astSkills), &u32SkillCnt,
                                                    g_stBfChatMgr.stHooks.pvUser))
    {
      for (u32I = 0u; (u32I < u32SkillCnt) && (u32N < u32Cap); u32I++)
      {
        if (('\0' != astSkills[u32I].acName[0]) &&
            !bf_chat__slash_exists_in(pastOut, u32N, astSkills[u32I].acName))
        {
          pastOut[u32N] = astSkills[u32I];
          pastOut[u32N].eLayer = BF_SLASH_L3_SKILL;
          u32N++;
        }
      }
    }
  }

  *pu32Count = u32N;
  return DM_OK;
}

typedef struct slash_exec_job
{
  int64 i64ProjID;
  int64 i64ConvID;
  int64 i64BotID;
  char acLocalDeviceID[BF_CHAT_DEV_CAP];
  char acVendor[BF_CHAT_SHORT_CAP];
  char acModel[BF_CHAT_NAME_CAP];
  char acCmd[64];
  char acArgs[256];
  char acActionId[96];
  int64 i64CompactionSeq;
  char acCompactionMsgUID[BF_CHAT_UID_CAP];
  bool_t bCompactionDedupHit;
  bool_t bHasNativeCompact;
  bool_t bIsKnownCmd;
  bool_t bStoreHandoffPreamble;
  char *pcHandoffSummary;
  bf_slash_layer_en eLayer;
  bf_chat_slash_exec_out_st stOut;
  bf_chat_slash_exec_cb pfDone;
  void *pvUser;
} slash_exec_job_st;

static int bf_chat__slash_insert_card_db(dm_in dm_db_st *pstDb, dm_io slash_exec_job_st *pstJ,
                                         dm_in const char *pcPfx, dm_in const char *pcBody,
                                         dm_in const char *pcCard, dm_in int64 i64Now)
{
  char acClientID[160];
  char acNonce[BF_CHAT_UID_CAP];
  bf_chat_sys_msg_in_st stSysIn;
  bf_chat_sys_msg_out_st stSysOut;
  int iRc = DM_OK;

  if ('\0' != pstJ->acActionId[0])
  {
    (void)snprintf(acClientID, sizeof(acClientID), "%s:%lld:%lld:%s", pcPfx,
                   (long long)pstJ->i64ConvID, (long long)pstJ->i64BotID, pstJ->acActionId);
  }
  else
  {
    bf_chat__gen_uuid(acNonce, sizeof(acNonce));
    (void)snprintf(acClientID, sizeof(acClientID), "%s:%lld:%lld:%s", pcPfx,
                   (long long)pstJ->i64ConvID, (long long)pstJ->i64BotID, acNonce);
  }
  memset(&stSysIn, 0, sizeof(stSysIn));
  stSysIn.i64ConvID = pstJ->i64ConvID;
  stSysIn.i64SenderBotID = pstJ->i64BotID;
  stSysIn.pcClientMsgID = acClientID;
  stSysIn.pcMsgKind = "compaction";
  stSysIn.pcBodyText = pcBody;
  stSysIn.pcCardJson = pcCard;
  stSysIn.pcOriginDeviceID = pstJ->acLocalDeviceID;
  stSysIn.i64NowMs = i64Now;
  iRc = bf_chat__db_insert_system_msg_ex(pstDb, &stSysIn, &stSysOut);
  if (DM_OK == iRc)
  {
    pstJ->stOut.i64CompactionMsgID = stSysOut.i64MsgID;
    pstJ->i64CompactionSeq = stSysOut.i64ConvSeq;
    bf_chat__copy_str(pstJ->acCompactionMsgUID, sizeof(pstJ->acCompactionMsgUID),
                      stSysOut.acMsgUID);
    pstJ->bCompactionDedupHit = stSysOut.bDedupHit;
  }
  return iRc;
}

static int bf_chat__slash_exec_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  slash_exec_job_st *pstJ = (slash_exec_job_st *)pvUser;
  bool_t bDissolved = DM_FALSE;
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;

  iRc = dm_db_begin(pstDb);
  if (DM_OK != iRc)
    return iRc;

  iRc = bf_chat__db_is_conv_dissolved(pstDb, pstJ->i64ConvID, &bDissolved, NULL, NULL, 0u);
  if ((DM_OK != iRc) || bDissolved)
  {
    dm_db_rollback(pstDb);
    return (DM_OK != iRc) ? iRc : BF_CHAT_E_DISSOLVED;
  }

  if (0 == strcmp(pstJ->acCmd, "compact"))
  {
    bf_chat_bot_st stBot;
    if (DM_OK == bf_chat__db_load_bot(pstDb, pstJ->i64BotID, &stBot))
    {
      bf_chat__copy_str(pstJ->acVendor, sizeof(pstJ->acVendor), stBot.acVendor);
      bf_chat__copy_str(pstJ->acModel, sizeof(pstJ->acModel), stBot.acModel);
    }
    if (pstJ->bHasNativeCompact)
      bf_chat__copy_str(pstJ->stOut.acMode, sizeof(pstJ->stOut.acMode), "native");
    else
    {
      const char *pcCard = "{\"mode\":\"handoff_fallback\",\"before_tokens\":0,\"after_tokens\":0}";
      iRc = bf_chat__db_slash_reset_session(
          pstDb, pstJ->i64BotID, pstJ->i64ConvID, DM_TRUE, "## Compact Handoff Summary\n",
          "## Compact Handoff Summary\nContinue cleanly in a fresh session.", i64Now,
          &pstJ->pcHandoffSummary);
      if (DM_OK == iRc)
        iRc = bf_chat__slash_insert_card_db(pstDb, pstJ, "slash_compact", pstJ->pcHandoffSummary,
                                            pcCard, i64Now);
      if (DM_OK == iRc)
      {
        bf_chat__copy_str(pstJ->stOut.acMode, sizeof(pstJ->stOut.acMode), "handoff_fallback");
        pstJ->stOut.bSessionReset = DM_TRUE;
        pstJ->bStoreHandoffPreamble = DM_TRUE;
      }
    }
  }
  else if (0 == strcmp(pstJ->acCmd, "clear"))
  {
    bf_chat_bot_st stBot;
    bool_t bHandoff = DM_FALSE;
    memset(&stBot, 0, sizeof(stBot));
    if (DM_OK == bf_chat__db_load_bot(pstDb, pstJ->i64BotID, &stBot))
    {
      bHandoff = stBot.bHandoffSummary;
      bf_chat__copy_str(pstJ->acVendor, sizeof(pstJ->acVendor), stBot.acVendor);
      bf_chat__copy_str(pstJ->acModel, sizeof(pstJ->acModel), stBot.acModel);
    }
    pstJ->bStoreHandoffPreamble = bHandoff;
    iRc = bf_chat__db_slash_reset_session(
        pstDb, pstJ->i64BotID, pstJ->i64ConvID, bHandoff, "## Clear Handoff Summary\n",
        "## Clear Handoff Summary\nFresh session started.", i64Now, &pstJ->pcHandoffSummary);
    if ((DM_OK == iRc) && (DM_FALSE == bHandoff))
    {
      dm_stmt_st *pstBotStmt = NULL;
      iRc = dm_db_prep(pstDb,
                       "UPDATE chat_bot SET handoff_summary_text='', handoff_updated_ms=?1, "
                       "updated_ms=?1 WHERE id=?2;",
                       &pstBotStmt);
      if (DM_OK == iRc)
      {
        (void)dm_db_bind_int64(pstBotStmt, 1, i64Now);
        (void)dm_db_bind_int64(pstBotStmt, 2, pstJ->i64BotID);
        iRc = dm_db_step(pstBotStmt);
        dm_db_finalize(pstBotStmt);
      }
    }
    if (DM_OK == iRc)
    {
      const char *pcClearMsg = bHandoff ? "已执行 /clear 新开干净会话并保存交接摘要。"
                                        : "已执行 /clear 清空会话上下文。";
      const char *pcClearCard =
          bHandoff ? "{\"mode\":\"clear_handoff\",\"before_tokens\":0,\"after_tokens\":0}"
                   : "{\"mode\":\"clear\",\"before_tokens\":0,\"after_tokens\":0}";
      iRc = bf_chat__slash_insert_card_db(pstDb, pstJ, "slash_clear", pcClearMsg, pcClearCard,
                                          i64Now);
    }
    if (DM_OK == iRc)
    {
      bf_chat__copy_str(pstJ->stOut.acMode, sizeof(pstJ->stOut.acMode), "builtin");
      pstJ->stOut.bSessionReset = DM_TRUE;
    }
  }
  else if (0 == strcmp(pstJ->acCmd, "history"))
  {
    char *pcHist = NULL;
    size_t uHLen = 0u;
    (void)bf_chat__db_build_history_summary(pstDb, pstJ->i64ConvID, 10u,
                                            sizeof(pstJ->stOut.acOutput) - 1u, "", &pcHist, &uHLen);
    bf_chat__copy_str(pstJ->stOut.acOutput, sizeof(pstJ->stOut.acOutput),
                      ((NULL != pcHist) && (uHLen > 0u)) ? pcHist : "(no history)");
    if (NULL != pcHist)
      dm_free_tag(pcHist);
    bf_chat__copy_str(pstJ->stOut.acMode, sizeof(pstJ->stOut.acMode), "builtin");
  }
  else if (0 == strcmp(pstJ->acCmd, "pause"))
    bf_chat__copy_str(pstJ->stOut.acMode, sizeof(pstJ->stOut.acMode), "builtin");
  else if (BF_SLASH_L2_ACP == pstJ->eLayer)
  {
    bf_chat__copy_str(pstJ->stOut.acMode, sizeof(pstJ->stOut.acMode), "native");
  }
  else
  {
    bf_chat__copy_str(pstJ->stOut.acMode, sizeof(pstJ->stOut.acMode), "skill");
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

static void bf_chat__slash_exec_done(dm_in int iRc, dm_io void *pvUser)
{
  slash_exec_job_st *pstJ = (slash_exec_job_st *)pvUser;
  if (DM_OK == iRc)
  {
    if ((pstJ->stOut.i64CompactionMsgID > 0) && (DM_FALSE == pstJ->bCompactionDedupHit))
    {
      bf_chat_strbuf_st stSb;
      char acHead[320];
      bf_chat__sb_init(&stSb);
      (void)snprintf(acHead, sizeof(acHead),
                     "{\"kind\":\"compaction\",\"conv_id\":%lld,\"bot_id\":%lld,\"msg_id\":%lld,"
                     "\"conv_seq\":%lld,\"msg_uid\":\"%s\",\"state\":\"done\","
                     "\"after_tokens\":0,\"mode\":\"",
                     (long long)pstJ->i64ConvID, (long long)pstJ->i64BotID,
                     (long long)pstJ->stOut.i64CompactionMsgID, (long long)pstJ->i64CompactionSeq,
                     pstJ->acCompactionMsgUID);
      if ((DM_OK == bf_chat__sb_append_cstr(&stSb, acHead)) &&
          (DM_OK == bf_chat__sb_append_json_escaped(&stSb, pstJ->stOut.acMode)) &&
          (DM_OK == bf_chat__sb_append_cstr(&stSb, "\"}")))
      {
        bf_chat__emit_push(BF_CHAT_TOPIC_TURN_STREAM, "slash.compact", stSb.pcBuf);
        bf_chat__emit_push(BF_CHAT_TOPIC_MSG, "slash.compact", stSb.pcBuf);
      }
      bf_chat__sb_free(&stSb);
      if ('\0' != pstJ->acCompactionMsgUID[0])
      {
        bf_chat__notify_sync_change("msg", pstJ->acCompactionMsgUID, NULL);
      }
    }
    if (DM_TRUE == pstJ->bStoreHandoffPreamble)
    {
      bf_chat__compact_store_handoff_preamble(pstJ->i64BotID, pstJ->i64ConvID,
                                              pstJ->pcHandoffSummary, "{}");
    }
    else if (0 == strcmp(pstJ->acCmd, "clear"))
    {
      bf_chat__redline_clear_mem(pstJ->i64BotID, pstJ->i64ConvID);
    }
    if ((DM_TRUE == pstJ->stOut.bSessionReset) && (DM_FALSE == pstJ->bCompactionDedupHit))
    {
      bf_chat_usage_ev_st stResetEv;
      if (NULL != g_stBfChatMgr.stHooks.pfOnSessionReset)
      {
        g_stBfChatMgr.stHooks.pfOnSessionReset(pstJ->i64BotID, pstJ->i64ConvID, 0u,
                                               g_stBfChatMgr.stHooks.pvUser);
      }
      memset(&stResetEv, 0, sizeof(stResetEv));
      stResetEv.i64ProjID = pstJ->i64ProjID;
      stResetEv.i64ConvID = pstJ->i64ConvID;
      stResetEv.i64BotID = pstJ->i64BotID;
      stResetEv.pcVendor = pstJ->acVendor;
      stResetEv.pcModel = pstJ->acModel;
      stResetEv.u64UsedTokens = 0ULL;
      stResetEv.bContextKnown = DM_TRUE;
      stResetEv.pcContextSource = "compacted";
      (void)bf_chat_on_usage(&stResetEv, NULL);
    }

    /* P0-7: 实装 /pause、L2 ACP 原生命令（含原生 /compact）与 L3 Skill 真实执行 */
    if (0 == strcmp(pstJ->acCmd, "pause"))
    {
      if (NULL != g_stBfChatMgr.stHooks.pfOnPauseBot)
      {
        const char *pcReason = ('\0' != pstJ->acArgs[0]) ? pstJ->acArgs : "Paused via /pause";
        (void)g_stBfChatMgr.stHooks.pfOnPauseBot(pstJ->i64ProjID, pstJ->i64BotID, pcReason,
                                                 g_stBfChatMgr.stHooks.pvUser);
      }
    }
    else if ((0 == strcmp(pstJ->stOut.acMode, "native")) ||
             (0 == strcmp(pstJ->stOut.acMode, "skill")))
    {
      char acPrompt[512];
      bf_chat_msg_send_in_st stSend;
      memset(&stSend, 0, sizeof(stSend));
      if (0 == strcmp(pstJ->stOut.acMode, "skill"))
      {
        if ('\0' != pstJ->acArgs[0])
        {
          (void)snprintf(acPrompt, sizeof(acPrompt), "Use skill \"%s\": %s", pstJ->acCmd,
                         pstJ->acArgs);
        }
        else
        {
          (void)snprintf(acPrompt, sizeof(acPrompt), "Use skill \"%s\"", pstJ->acCmd);
        }
      }
      else
      {
        if ('\0' != pstJ->acArgs[0])
        {
          (void)snprintf(acPrompt, sizeof(acPrompt), "/%s %s", pstJ->acCmd, pstJ->acArgs);
        }
        else
        {
          (void)snprintf(acPrompt, sizeof(acPrompt), "/%s", pstJ->acCmd);
        }
      }
      stSend.i64ConvID = pstJ->i64ConvID;
      stSend.i64TargetBotID = pstJ->i64BotID;
      stSend.pcSenderType = "human";
      stSend.pcBodyText = acPrompt;
      (void)bf_chat_msg_send(&stSend, NULL, NULL);
    }
  }
  if (NULL != pstJ->pfDone)
  {
    pstJ->pfDone(iRc, &pstJ->stOut, pstJ->pvUser);
  }
  if (NULL != pstJ->pcHandoffSummary)
    dm_free_tag(pstJ->pcHandoffSummary);
  dm_free_tag(pstJ);
}

int bf_chat_slash_exec_ex(dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                          dm_in const char *pcCmd, dm_in const char *pcArgs,
                          dm_in const char *pcActionIdOpt, dm_in bf_chat_slash_exec_cb pfDone,
                          dm_io void *pvUser)
{
  bf_slash_cmd_st astAll[BF_CHAT_SLASH_CMD_MAX];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  const char *pcCleanCmd = pcCmd;
  bool_t bFound = DM_FALSE;
  bf_slash_layer_en eFoundLayer = BF_SLASH_L1_BUILTIN;
  bool_t bNativeCompact = DM_FALSE;
  bf_chat_acp_slash_slot_st *pstAcp = NULL;
  slash_exec_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if ((i64ConvID <= 0) || (i64BotID <= 0) || bf_chat__str_blank(pcCmd))
  {
    return DM_INVALID;
  }
  if ('/' == pcCleanCmd[0])
  {
    pcCleanCmd++;
  }
  if ('\0' == pcCleanCmd[0])
  {
    return DM_INVALID;
  }

  (void)bf_chat_slash_list(i64ProjID, i64ConvID, i64BotID, astAll, BF_CHAT_SLASH_CMD_MAX, &u32Cnt);
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if (0 == strcmp(astAll[u32I].acName, pcCleanCmd))
    {
      bFound = DM_TRUE;
      eFoundLayer = astAll[u32I].eLayer;
      break;
    }
  }
  if (!bFound)
  {
    return DM_NOT_FOUND;
  }

  pstAcp = bf_chat__find_acp_slash_slot(i64BotID, DM_FALSE);
  if ((NULL != pstAcp) && ('\0' != pstAcp->acSessID[0]))
  {
    for (u32I = 0u; u32I < pstAcp->u32Count; u32I++)
    {
      if (0 == strcmp(pstAcp->astCmds[u32I].acName, "compact"))
      {
        bNativeCompact = DM_TRUE;
        break;
      }
    }
  }

  pstJ = (slash_exec_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), DM_MEM_TAG_SCENARIO);
  if (NULL == pstJ)
  {
    return DM_ALLOC;
  }
  pstJ->i64ProjID = i64ProjID;
  pstJ->i64ConvID = i64ConvID;
  pstJ->i64BotID = i64BotID;
  bf_chat__copy_str(pstJ->acLocalDeviceID, sizeof(pstJ->acLocalDeviceID),
                    g_stBfChatMgr.acLocalDeviceID);
  bf_chat__copy_str(pstJ->acCmd, sizeof(pstJ->acCmd), pcCleanCmd);
  bf_chat__copy_str(pstJ->acArgs, sizeof(pstJ->acArgs), (NULL != pcArgs) ? pcArgs : "");
  if ((NULL != pcActionIdOpt) && ('\0' != pcActionIdOpt[0]))
  {
    bf_chat__copy_str(pstJ->acActionId, sizeof(pstJ->acActionId), pcActionIdOpt);
  }
  pstJ->bHasNativeCompact = bNativeCompact;
  pstJ->bIsKnownCmd = DM_TRUE;
  pstJ->eLayer = eFoundLayer;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;

  iRc = dm_db_submit(bf_chat__slash_exec_db_job, bf_chat__slash_exec_done, pstJ);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstJ);
  }
  return iRc;
}

int bf_chat_slash_exec(dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                       dm_in const char *pcCmd, dm_in const char *pcArgs,
                       dm_in bf_chat_slash_exec_cb pfDone, dm_io void *pvUser)
{
  return bf_chat_slash_exec_ex(i64ProjID, i64ConvID, i64BotID, pcCmd, pcArgs, NULL, pfDone, pvUser);
}
