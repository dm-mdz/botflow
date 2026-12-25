/**
 ******************************************************************************
 * @file    bf_api_acp_mux.c
 * @brief   BF-277 5 家 Harness 特异性能力矩阵、按进程级硬边界共享单进程池、
 *          以及单进程多 sessionId 并发 JSON-RPC 2.0 零串流路由器。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.mux"

#include "bf_api_acp_priv.h"
#include "svc/catalog/bf_catalog_gen.h"
#include "svc/push/bf_dfx_log.h"

#include <dm/crypto.h>
#include <dm/sha256.h>

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static bf_dfx_rl_bucket_st g_stAcpTeardownRlBkt;

static void *bf_acp__proc_pack_user(dm_in uint32 u32ProcID, dm_in uint32 u32Gen)
{
  uintptr_t uVal = (((uintptr_t)(u32ProcID & 0xFFu)) << 24u) | ((uintptr_t)(u32Gen & 0xFFFFFFu));
  return (void *)uVal;
}

static bf_acp_proc_st *bf_acp__proc_from_user(dm_in void *pvUser)
{
  uintptr_t uVal = (uintptr_t)pvUser;
  uint32 u32ProcID = (uint32)((uVal >> 24u) & 0xFFu);
  uint32 u32ExpGen = (uint32)(uVal & 0xFFFFFFu);
  bf_acp_proc_st *pstProc = NULL;

  if ((0u == u32ProcID) || (0u == u32ExpGen))
  {
    return NULL;
  }
  pstProc = bf_acp__proc_by_id(u32ProcID);
  if ((NULL == pstProc) || (DM_TRUE != pstProc->bUsed) ||
      ((pstProc->u32Gen & 0xFFFFFFu) != u32ExpGen))
  {
    return NULL;
  }
  return pstProc;
}

/* ========================================================================== */
/* 5 家 Harness 特异性能力矩阵（基于真实 CLI 实测与协议规范）                  */
/* ========================================================================== */

static const bf_acp_vendor_caps_st g_astVendorMuxCaps[] = {
    {"agy", DM_TRUE, DM_TRUE, DM_TRUE, 64u, BF_ACP_STEER_CONCURRENT_PROMPT,
     "env_fp + turbo(--dangerously-skip-permissions) + extra_flags"},
    {"claude", DM_TRUE, DM_TRUE, DM_TRUE, 64u, BF_ACP_STEER_CONCURRENT_PROMPT,
     "env_fp + extra_flags (session-level perms)"},
    {"codex", DM_TRUE, DM_TRUE, DM_TRUE, 64u, BF_ACP_STEER_RPC,
     "env_fp + extra_flags (native codex app-server; session-level perms)"},
    {"gemini", DM_FALSE, DM_TRUE, DM_FALSE, 1u, BF_ACP_STEER_NONE,
     "conservative per-session isolation + env_fp + yolo(skip_perms) + extra_flags"},
    {"deepseek", DM_FALSE, DM_FALSE, DM_FALSE, 1u, BF_ACP_STEER_NONE,
     "per-session isolation + SQLite history recovery fallback (loadSession unsupported)"},
    {"opencode", DM_TRUE, DM_TRUE, DM_TRUE, 64u, BF_ACP_STEER_RPC,
     "env_fp + mode(build/plan) + extra_flags"},
};

int bf_acp_vendor_mux_caps_get(dm_in const char *pcVendor, dm_out bf_acp_vendor_caps_st *pstOut)
{
  uint32 u32I = 0u;

  if ((NULL == pcVendor) || ('\0' == pcVendor[0]) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(g_astVendorMuxCaps); u32I++)
  {
    if (0 == strcmp(g_astVendorMuxCaps[u32I].acVendor, pcVendor))
    {
      *pstOut = g_astVendorMuxCaps[u32I];
      return DM_OK;
    }
  }
  return BF_CAT_E_VENDOR_UNKNOWN;
}

static uint32 bf_acp__effective_mux_limit(dm_in const bf_acp_vendor_caps_st *pstVCaps)
{
  uint32 u32CfgLim = g_stAcpMgr.stCfg.u32MaxSessions;

  if ((NULL == pstVCaps) || (DM_TRUE != pstVCaps->bSupportsMux))
  {
    return 1u;
  }
  if (0u == u32CfgLim)
  {
    return (pstVCaps->u32MaxMuxSessions > 0u) ? pstVCaps->u32MaxMuxSessions : 1u;
  }
  if (u32CfgLim > pstVCaps->u32MaxMuxSessions)
  {
    return pstVCaps->u32MaxMuxSessions;
  }
  return u32CfgLim;
}

/* ========================================================================== */
/* 通用通知辅助                                                                */
/* ========================================================================== */

void bf_acp__emit_acp_notice(dm_in int64 i64ConvID, dm_in int64 i64BotID, dm_in const char *pcLevel,
                             dm_in const char *pcCode, dm_in const char *pcMsg)
{
  bf_chat_notice_ev_st stEv;

  if (DM_TRUE != g_stAcpMgr.stHooks.bDispatchToBiz)
  {
    return;
  }
  memset(&stEv, 0, sizeof(stEv));
  stEv.i64ConvID = i64ConvID;
  stEv.i64BotID = i64BotID;
  stEv.pcLevel = (NULL != pcLevel) ? pcLevel : "info";
  stEv.pcCode = (NULL != pcCode) ? pcCode : "";
  stEv.pcMessage = (NULL != pcMsg) ? pcMsg : "";
  (void)bf_chat_on_notice(&stEv);
}

/* ========================================================================== */
/* 进程级硬边界指纹与参数解析（proxy_env / perm_mode skip / extra_flags）       */
/* ========================================================================== */

static uint32 bf_acp__split_extra_flags(dm_in const char *pcFlags,
                                        dm_out char aacOut[BF_ACP_CMD_ARGS_MAX][256],
                                        dm_in uint32 u32BaseCnt)
{
  uint32 u32Cnt = u32BaseCnt;
  const char *pcP = pcFlags;

  if ((NULL == pcFlags) || ('\0' == pcFlags[0]))
  {
    return u32Cnt;
  }
  while (('\0' != *pcP) && (u32Cnt < BF_ACP_CMD_ARGS_MAX))
  {
    const char *pcStart = NULL;
    size_t uLen = 0u;
    while ((' ' == *pcP) || ('\t' == *pcP))
    {
      pcP++;
    }
    if ('\0' == *pcP)
    {
      break;
    }
    pcStart = pcP;
    while (('\0' != *pcP) && (' ' != *pcP) && ('\t' != *pcP))
    {
      pcP++;
    }
    uLen = (size_t)(pcP - pcStart);
    if (uLen >= sizeof(aacOut[0]))
    {
      uLen = sizeof(aacOut[0]) - 1u;
    }
    memcpy(aacOut[u32Cnt], pcStart, uLen);
    aacOut[u32Cnt][uLen] = '\0';
    u32Cnt++;
  }
  return u32Cnt;
}

void bf_acp__compute_launch_fp_ex(dm_in const bf_acp_cmd_spec_st *pstCmd,
                                  dm_in const char *pcResolvedExe, dm_in const char *pcExtraFlags,
                                  dm_in bool_t bRestrictSubagents, dm_in const char *pcMcpProfile,
                                  dm_out char acOut[65])
{
  dm_sha256_ctx_t stSha;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  uint8 u8Skip = 0u;
  const char *pcUseProf =
      ((NULL != pcMcpProfile) && ('\0' != pcMcpProfile[0])) ? pcMcpProfile : "code";
  char acResolvedExtra[512];
  char acGuardEnv[256];
  uint32 u32I = 0u;

  memset(acOut, 0, 65u);
  if (NULL == pstCmd)
  {
    return;
  }
  bf_acp__guard_resolve_launch(pstCmd->acVendor, bRestrictSubagents, pcExtraFlags, acResolvedExtra,
                               sizeof(acResolvedExtra), acGuardEnv, sizeof(acGuardEnv));
  u8Skip = (DM_TRUE == bf_acp__proc_requires_skip_isolation(pstCmd)) ? 1u : 0u;
  dm_sha256_init(&stSha);
  (void)dm_sha256_update(&stSha, pstCmd->acVendor, strlen(pstCmd->acVendor) + 1u);
  if (NULL != pcResolvedExe)
  {
    (void)dm_sha256_update(&stSha, pcResolvedExe, strlen(pcResolvedExe) + 1u);
  }
  (void)dm_sha256_update(&stSha, &u8Skip, 1u);
  if (0 != strcmp(pstCmd->acVendor, "codex"))
  {
    (void)dm_sha256_update(&stSha, pcUseProf, strlen(pcUseProf) + 1u);
  }
  for (u32I = 0u; u32I < pstCmd->u32ArgCount; u32I++)
  {
    (void)dm_sha256_update(&stSha, pstCmd->aacArgs[u32I], strlen(pstCmd->aacArgs[u32I]) + 1u);
  }
  if ('\0' != acResolvedExtra[0])
  {
    char aacTmp[BF_ACP_CMD_ARGS_MAX][256];
    uint32 u32Tot = bf_acp__split_extra_flags(acResolvedExtra, aacTmp, 0u);
    for (u32I = 0u; u32I < u32Tot; u32I++)
    {
      (void)dm_sha256_update(&stSha, aacTmp[u32I], strlen(aacTmp[u32I]) + 1u);
    }
  }
  if ('\0' != acGuardEnv[0])
  {
    (void)dm_sha256_update(&stSha, acGuardEnv, strlen(acGuardEnv) + 1u);
  }
  (void)dm_sha256_final(&stSha, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, acOut, DM_SHA256_HEX_SIZE);
}

/* ========================================================================== */
/* 进程级定时器盒管理                                                          */
/* ========================================================================== */

static void bf_acp__proc_fail_all_slots(dm_io bf_acp_proc_st *pstProc, dm_in int iReadyRc,
                                        dm_in const char *pcReason);

static void bf_acp__on_proc_timer_close(dm_io dm_handle_st *pstHandle)
{
  bf_acp_timer_box_st *pstBox = container_of(pstHandle, bf_acp_timer_box_st, stTimer);
  dm_free_tag(pstBox);
}

static void bf_acp__on_proc_timer_fire(dm_io dm_timer_st *pstTimer)
{
  bf_acp_timer_box_st *pstBox = container_of(pstTimer, bf_acp_timer_box_st, stTimer);
  bf_acp_proc_st *pstProc = pstBox->pstProc;
  uint8 u8Kind = pstBox->u8Kind;

  if ((DM_TRUE == pstBox->bCancelled) || (NULL == pstProc) || (DM_TRUE != pstProc->bUsed))
  {
    return;
  }
  if (pstProc->pstTimerBox == pstBox)
  {
    pstProc->pstTimerBox = NULL;
  }
  (void)dm_timer_stop(&pstBox->stTimer);
  dm_close((dm_handle_st *)&pstBox->stTimer, bf_acp__on_proc_timer_close);

  if (1u == u8Kind)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PROC_INIT_TIMEOUT"}), "proc=%u vendor=%s",
                pstProc->u32ProcID, pstProc->acVendor);
    pstProc->bCleanStopRequested = DM_TRUE;
    pstProc->eState = BF_ACP_ST_STOPPING;
    bf_acp__proc_fail_all_slots(pstProc, BF_AGENT_E_HANDSHAKE, "ACP initialize handshake timeout");
    if (BF_PROC_H_INVALID != pstProc->hProc)
    {
      (void)proc_kill(pstProc->hProc);
    }
  }
  else if (3u == u8Kind)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PROC_STOP_FORCE_KILL"}), "proc=%u", pstProc->u32ProcID);
    if (BF_PROC_H_INVALID != pstProc->hProc)
    {
      (void)proc_kill(pstProc->hProc);
    }
  }
}

void bf_acp__proc_stop_timer(dm_io bf_acp_proc_st *pstProc)
{
  bf_acp_timer_box_st *pstBox = NULL;

  if ((NULL == pstProc) || (NULL == pstProc->pstTimerBox))
  {
    return;
  }
  pstBox = pstProc->pstTimerBox;
  pstProc->pstTimerBox = NULL;
  pstBox->bCancelled = DM_TRUE;
  pstBox->pstProc = NULL;
  (void)dm_timer_stop(&pstBox->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstBox->stTimer))
  {
    dm_close((dm_handle_st *)&pstBox->stTimer, bf_acp__on_proc_timer_close);
  }
}

void bf_acp__proc_start_timer(dm_io bf_acp_proc_st *pstProc, dm_in uint8 u8Kind, dm_in uint32 u32Ms)
{
  bf_acp_timer_box_st *pstBox = NULL;

  if ((NULL == pstProc) || (0u == u32Ms))
  {
    return;
  }
  bf_acp__proc_stop_timer(pstProc);
  pstBox = (bf_acp_timer_box_st *)dm_calloc_tag(1u, sizeof(*pstBox), DM_MEM_TAG_UV_TIMER);
  if (NULL == pstBox)
  {
    return;
  }
  pstBox->pstProc = pstProc;
  pstBox->u8Kind = u8Kind;
  if (DM_OK != dm_timer_init(dm_default_loop(), &pstBox->stTimer))
  {
    dm_free_tag(pstBox);
    return;
  }
  if (DM_OK != dm_timer_start(&pstBox->stTimer, bf_acp__on_proc_timer_fire, (uint64)u32Ms, 0u))
  {
    dm_close((dm_handle_st *)&pstBox->stTimer, bf_acp__on_proc_timer_close);
    return;
  }
  pstProc->pstTimerBox = pstBox;
}

static void bf_acp__proc_free_rx(dm_io bf_acp_proc_st *pstProc)
{
  if ((NULL != pstProc) && (NULL != pstProc->pcRxBuf))
  {
    dm_free_tag(pstProc->pcRxBuf);
    pstProc->pcRxBuf = NULL;
    pstProc->uRxOff = 0u;
    pstProc->uRxLen = 0u;
    pstProc->uRxCap = 0u;
  }
}

/* ========================================================================== */
/* 单进程多 sessionId 并发路由器（按 id / sessionId 严格分流，零串流）          */
/* ========================================================================== */

static bf_acp_slot_st *bf_acp__proc_find_slot_by_req_id(dm_in const bf_acp_proc_st *pstProc,
                                                        dm_in uint64 u64ID)
{
  uint32 u32I = 0u;

  if ((NULL == pstProc) || (0u == u64ID))
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE != pstS->bUsed) || (pstS->u32ProcID != pstProc->u32ProcID) ||
        (pstS->u32ProcGen != pstProc->u32Gen))
    {
      continue;
    }
    if ((u64ID == pstS->u64SessNewReqID) || (u64ID == pstS->u64SteerReqID) ||
        (DM_TRUE == bf_acp__slot_has_prompt_req(pstS, u64ID)) || (u64ID == pstS->u64CompactReqID))
    {
      return pstS;
    }
  }
  return NULL;
}

static bf_acp_slot_st *bf_acp__proc_find_slot_by_sess_id(dm_in const bf_acp_proc_st *pstProc,
                                                         dm_in const char *pcSessID)
{
  uint32 u32I = 0u;
  bf_acp_slot_st *pstSole = NULL;
  bf_acp_slot_st *pstLoading = NULL;
  bf_acp_slot_st *pstHandshaking = NULL;
  bf_acp_slot_st *pstActiveReady = NULL;
  bf_acp_slot_st *pstMatched = NULL;
  uint32 u32Cnt = 0u;

  if (NULL == pstProc)
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    bool_t bMatchNative = DM_FALSE;
    bool_t bMatchWanted = DM_FALSE;
    if ((DM_TRUE != pstS->bUsed) || (pstS->u32ProcID != pstProc->u32ProcID) ||
        (pstS->u32ProcGen != pstProc->u32Gen))
    {
      continue;
    }
    u32Cnt++;
    pstSole = pstS;
    if ((NULL == pcSessID) || ('\0' == pcSessID[0]))
    {
      continue;
    }
    bMatchNative = (0 == strcmp(pstS->acNativeSessID, pcSessID)) ? DM_TRUE : DM_FALSE;
    bMatchWanted = (0 == strcmp(pstS->acWantedResumeSessID, pcSessID)) ? DM_TRUE : DM_FALSE;
    /* BF-639 Layer 2: 优先匹配正在 session/load 或握手中的槽位，确保历史回放被栅栏吞没 */
    if ((DM_TRUE == pstS->bSessionLoading) &&
        ((DM_TRUE == bMatchWanted) || (DM_TRUE == bMatchNative)) && (NULL == pstLoading))
    {
      pstLoading = pstS;
    }
    else if (((BF_ACP_ST_HANDSHAKING == pstS->eState) || (BF_ACP_ST_STARTING == pstS->eState)) &&
             ((DM_TRUE == bMatchWanted) || (DM_TRUE == bMatchNative)) && (NULL == pstHandshaking))
    {
      pstHandshaking = pstS;
    }
    else if (DM_TRUE == bMatchNative)
    {
      if (((pstS->u32ActiveTurns > 0u) || (pstS->u32PromptRouteCount > 0u) ||
           (0u != pstS->u64PromptReqID) || (0u != pstS->u64SteerReqID) ||
           (0u != pstS->u64CompactReqID)) &&
          (NULL == pstActiveReady))
      {
        pstActiveReady = pstS;
      }
      else if (NULL == pstMatched)
      {
        pstMatched = pstS;
      }
    }
  }
  if (NULL != pstLoading)
  {
    return pstLoading;
  }
  if (NULL != pstHandshaking)
  {
    return pstHandshaking;
  }
  if (NULL != pstActiveReady)
  {
    return pstActiveReady;
  }
  if (NULL != pstMatched)
  {
    return pstMatched;
  }
  /* 仅当本进程只挂了唯一会话槽时才安全回退（无串流可能）；多会话并发时严格按 sessionId 精确匹配 */
  if (1u == u32Cnt)
  {
    return pstSole;
  }
  return NULL;
}

static void bf_acp__proc_on_init_resp(dm_io bf_acp_proc_st *pstProc,
                                      dm_in const dm_json_val_t *pstRoot, dm_in bool_t bHasErr,
                                      dm_in const char *pcErrMsg)
{
  bf_acp_vendor_caps_st stVCaps;
  uint32 u32I = 0u;
  uint32 au32WaitSlots[BF_ACP_SLOT_MAX];
  uint32 u32WaitCnt = 0u;

  if (DM_TRUE == bHasErr)
  {
    bf_acp__proc_stop_timer(pstProc);
    pstProc->bCleanStopRequested = DM_TRUE;
    pstProc->eState = BF_ACP_ST_STOPPING;
    bf_acp__proc_fail_all_slots(pstProc, BF_AGENT_E_HANDSHAKE, pcErrMsg);
    if (BF_PROC_H_INVALID != pstProc->hProc)
    {
      (void)proc_kill(pstProc->hProc);
    }
    return;
  }

  memset(&stVCaps, 0, sizeof(stVCaps));
  (void)bf_acp_vendor_mux_caps_get(pstProc->acVendor, &stVCaps);

  pstProc->stCaps.bCapAudio =
      dm_json_bool(pstRoot, "/result/agentCapabilities/promptCapabilities/audio",
                   dm_json_bool(pstRoot, "/result/capabilities/audio", pstProc->stCaps.bCapAudio));
  pstProc->stCaps.bCapImage =
      dm_json_bool(pstRoot, "/result/agentCapabilities/promptCapabilities/image",
                   dm_json_bool(pstRoot, "/result/capabilities/image", pstProc->stCaps.bCapImage));
  pstProc->stCaps.bCapEmbeddedContext =
      dm_json_bool(pstRoot, "/result/agentCapabilities/promptCapabilities/embeddedContext",
                   dm_json_bool(pstRoot, "/result/capabilities/embeddedContext",
                                pstProc->stCaps.bCapEmbeddedContext));
  pstProc->stCaps.bCapExtraDirs = dm_json_bool(
      pstRoot, "/result/agentCapabilities/extraDirs",
      dm_json_bool(pstRoot, "/result/capabilities/extraDirs", pstProc->stCaps.bCapExtraDirs));
  {
    bool_t bLoadCap = dm_json_bool(pstRoot, "/result/agentCapabilities/loadSession",
                                   dm_json_bool(pstRoot, "/result/agentCapabilities/load_session",
                                                dm_json_bool(pstRoot, "/result/capabilities/resume",
                                                             stVCaps.bSupportsSessionLoad)));
    pstProc->stCaps.bCapResume = bLoadCap;
    pstProc->stCaps.bCapLoadSession =
        ((DM_TRUE == bLoadCap) && (DM_TRUE == stVCaps.bSupportsSessionLoad)) ? DM_TRUE : DM_FALSE;
  }
  pstProc->stCaps.bCapNativeCompact =
      dm_json_bool(pstRoot, "/result/agentCapabilities/nativeCompact",
                   dm_json_bool(pstRoot, "/result/capabilities/compact", DM_FALSE));
  if (DM_TRUE == bf_acp__is_codex_vendor(pstProc->acVendor))
  {
    pstProc->stCaps.bCapImage = DM_TRUE;
    pstProc->stCaps.bCapExtraDirs = DM_TRUE;
    pstProc->stCaps.bCapResume = DM_TRUE;
    pstProc->stCaps.bCapLoadSession = DM_TRUE;
    pstProc->stCaps.bCapNativeCompact = DM_FALSE;
    pstProc->stCaps.bCapMux = pstProc->bSharedMux;
    pstProc->stCaps.bCapSteer = DM_TRUE;
    bf_acp__codex_send_initialized(pstProc);
  }
  else
  {
    pstProc->stCaps.bCapMux = pstProc->bSharedMux;
    if (0 == strcmp(pstProc->acVendor, "opencode"))
    {
      pstProc->stCaps.bCapSteer = dm_json_bool(
          pstRoot, "/result/_meta/steering/supported",
          dm_json_bool(pstRoot, "/result/agentCapabilities/_meta/steering/supported", DM_FALSE));
    }
    else
    {
      pstProc->stCaps.bCapSteer = (BF_ACP_STEER_NONE != stVCaps.eSteerMode) ? DM_TRUE : DM_FALSE;
    }
  }

  bf_acp__proc_stop_timer(pstProc);
  pstProc->eState = BF_ACP_ST_READY;
  pstProc->u64LastActiveMonoMs = (uint64)bf_now_mono_ms();

  /* 唤醒所有挂靠在该共享进程上等待 initialize 的逻辑会话槽，批量并发打开各自 session */
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (pstS->u32ProcID == pstProc->u32ProcID) &&
        (pstS->u32ProcGen == pstProc->u32Gen) && (DM_FALSE == pstS->bHandshakeDone) &&
        (0u == pstS->u64SessNewReqID))
    {
      pstS->stCaps = pstProc->stCaps;
      au32WaitSlots[u32WaitCnt++] = pstS->u32SlotID;
    }
  }
  for (u32I = 0u; u32I < u32WaitCnt; u32I++)
  {
    bf_acp_slot_st *pstS = bf_acp__slot_by_id(au32WaitSlots[u32I]);
    if (NULL == pstS)
    {
      continue;
    }
    bf_acp__runner_on_slot_phase(pstS->u32SlotID, "session");
    if (DM_OK != bf_acp__slot_open_session(pstS))
    {
      uint32 u32Sid = pstS->u32SlotID;
      bf_acp_caps_st stCaps = pstS->stCaps;
      bf_acp__proc_detach_slot(pstS, DM_FALSE);
      bf_acp__slot_release_resources_ex(pstS, DM_FALSE);
      if (NULL != g_stAcpMgr.stHooks.pfOnReady)
      {
        g_stAcpMgr.stHooks.pfOnReady(u32Sid, BF_AGENT_E_HANDSHAKE, &stCaps, "",
                                     g_stAcpMgr.stHooks.pvUser);
      }
      bf_acp__runner_on_slot_failed(u32Sid, "failed to send ACP session open request");
    }
  }
}

int bf_acp__proc_decode_line(dm_io bf_acp_proc_st *pstProc, dm_in const char *pcLine,
                             dm_in size_t uLen)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcMethod = NULL;
  uint64 u64ID = 0u;
  int iErr = DM_OK;

  if ((NULL == pstProc) || (NULL == pcLine) || (0u == uLen))
  {
    return DM_INVALID;
  }
  /* 非复用独占单会话进程在 initialize 完成后直接走单槽解码，零串流风险且复用公共入口 */
  if ((DM_FALSE == pstProc->bSharedMux) && (BF_ACP_ST_READY == pstProc->eState) &&
      (1u == pstProc->u32AttachedSlots))
  {
    bf_acp_slot_st *pstSole = bf_acp__proc_find_slot_by_sess_id(pstProc, NULL);
    if (NULL != pstSole)
    {
      bf_acp_update_ev_st stEv;
      return bf_acp_decode_update_line(pstSole->u32SlotID, pcLine, uLen, &stEv);
    }
  }
  pstDoc = dm_json_read(pcLine, uLen, BF_ACP_RX_LINE_MAX, &iErr);
  if (NULL == pstDoc)
  {
    bf_acp__trace_record(0, "rx", pcLine, uLen);
    bf_acp__watchdog_on_proc_non_json(pstProc, pcLine);
    return (DM_OK != iErr) ? iErr : DM_JSON_SYNTAX;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  u64ID = dm_json_u64(pstRoot, "/id", 0u);
  pcMethod = dm_json_str(pstRoot, "/method", NULL);

  /* 1. JSON-RPC Response：按 id 精准分流到进程 initialize 或具体 Session Slot */
  if ((NULL == pcMethod) && (u64ID > 0u))
  {
    if ((u64ID == pstProc->u64InitReqID) && (0u != u64ID))
    {
      const char *pcErrMsg = dm_json_str(pstRoot, "/error/message", NULL);
      int64 i64ErrCode = dm_json_int(pstRoot, "/error/code", -999999);
      bool_t bHasErr = ((NULL != pcErrMsg) || (-999999 != i64ErrCode)) ? DM_TRUE : DM_FALSE;
      bf_acp__trace_record(0, "rx", pcLine, uLen);
      bf_acp__proc_on_init_resp(pstProc, pstRoot, bHasErr,
                                ((NULL != pcErrMsg) && ('\0' != pcErrMsg[0])) ? pcErrMsg
                                                                              : "ACP init error");
    }
    else
    {
      bf_acp_slot_st *pstSlot = bf_acp__proc_find_slot_by_req_id(pstProc, u64ID);
      if (NULL != pstSlot)
      {
        bf_acp_update_ev_st stEv;
        memset(&stEv, 0, sizeof(stEv));
        pstSlot->u64LastRxMonoMs = (uint64)bf_now_mono_ms();
        bf_acp__trace_record(pstSlot->i64ActiveTurnID, "rx", pcLine, uLen);
        bf_acp__handle_slot_rpc_response(pstSlot, pstRoot, u64ID, &stEv);
      }
      else
      {
        bf_acp__trace_record(0, "rx", pcLine, uLen);
      }
    }
    dm_json_doc_free(pstDoc);
    return DM_OK;
  }

  /* 2. Agent Request（带 id 与 method，如 session/request_permission 或 Codex requestApproval） */
  if (NULL != pcMethod)
  {
    int64 i64ReqID = dm_json_int(pstRoot, "/id", -1);
    const char *pcStrID = (i64ReqID < 0) ? dm_json_str(pstRoot, "/id", NULL) : NULL;
    if ((i64ReqID >= 0) || (NULL != pcStrID))
    {
      const char *pcSessID = dm_json_str(pstRoot, "/params/sessionId", NULL);
      bf_acp_slot_st *pstSlot = NULL;
      if ((NULL == pcSessID) || ('\0' == pcSessID[0]))
      {
        pcSessID = dm_json_str(pstRoot, "/params/threadId", NULL);
      }
      pstSlot = bf_acp__proc_find_slot_by_sess_id(pstProc, pcSessID);
      bf_acp__trace_record((NULL != pstSlot) ? pstSlot->i64ActiveTurnID : 0, "rx", pcLine, uLen);
      if (NULL != pstSlot)
      {
        pstSlot->u64LastRxMonoMs = (uint64)bf_now_mono_ms();
        bf_acp__handle_agent_request(pstSlot, pstRoot, i64ReqID, pcStrID, pcMethod);
      }
      dm_json_doc_free(pstDoc);
      return DM_OK;
    }
  }

  /* 3. Notification（session/update 或 Codex v2 通知）：按 sessionId / threadId 路由，杜绝串流 */
  {
    const char *pcSessID = dm_json_str(pstRoot, "/params/sessionId", NULL);
    bf_acp_slot_st *pstSlot = NULL;
    if ((NULL == pcSessID) || ('\0' == pcSessID[0]))
    {
      pcSessID = dm_json_str(pstRoot, "/params/update/sessionId", NULL);
    }
    if ((NULL == pcSessID) || ('\0' == pcSessID[0]))
    {
      pcSessID = dm_json_str(pstRoot, "/params/threadId", NULL);
    }
    if ((NULL == pcSessID) || ('\0' == pcSessID[0]))
    {
      pcSessID = dm_json_str(pstRoot, "/params/thread/id", NULL);
    }
    pstSlot = bf_acp__proc_find_slot_by_sess_id(pstProc, pcSessID);
    bf_acp__trace_record((NULL != pstSlot) ? pstSlot->i64ActiveTurnID : 0, "rx", pcLine, uLen);
    if (NULL != pstSlot)
    {
      bf_acp_update_ev_st stEv;
      pstSlot->u64LastRxMonoMs = (uint64)bf_now_mono_ms();
      if ((NULL == pcMethod) ||
          (DM_FALSE == bf_acp__codex_handle_notification(pstSlot, pstRoot, pcMethod, &stEv)))
      {
        (void)bf_acp__decode_parsed_update(pstSlot, pstRoot, &stEv);
      }
    }
  }
  dm_json_doc_free(pstDoc);
  return DM_OK;
}

static void bf_acp__proc_compact_rx(dm_io bf_acp_proc_st *pstProc)
{
  size_t uRem = 0u;

  if ((NULL == pstProc) || (NULL == pstProc->pcRxBuf) || (0u == pstProc->uRxOff))
  {
    return;
  }
  if (pstProc->uRxOff >= pstProc->uRxLen)
  {
    pstProc->uRxOff = 0u;
    pstProc->uRxLen = 0u;
    pstProc->pcRxBuf[0] = '\0';
    return;
  }
  uRem = pstProc->uRxLen - pstProc->uRxOff;
  memmove(pstProc->pcRxBuf, pstProc->pcRxBuf + pstProc->uRxOff, uRem);
  pstProc->uRxOff = 0u;
  pstProc->uRxLen = uRem;
  pstProc->pcRxBuf[uRem] = '\0';
}

static void bf_acp__proc_on_out(dm_in const uint8 *pu8Data, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf_acp_proc_st *pstProc = bf_acp__proc_from_user(pvUser);
  uint32 u32Gen = 0u;

  if ((NULL == pstProc) || (NULL == pu8Data) || (0u == u32Len))
  {
    return;
  }
  pstProc->u64LastRxMonoMs = (uint64)bf_now_mono_ms();
  if (pstProc->u32AttachedSlots > 0u)
  {
    pstProc->u64LastActiveMonoMs = pstProc->u64LastRxMonoMs;
  }
  pstProc->u32WriteBusyStreak = 0u;
  pstProc->bWriteCongested = DM_FALSE;
  u32Gen = pstProc->u32Gen;
  if (DM_FALSE == bf_acp__proc_rx_prepare_chunk(pstProc, &pu8Data, &u32Len))
  {
    return;
  }
  if ((pstProc->uRxOff > 0u) &&
      ((pstProc->uRxOff >= 65536u) || ((pstProc->uRxLen + (size_t)u32Len + 1u) > pstProc->uRxCap)))
  {
    bf_acp__proc_compact_rx(pstProc);
  }
  if (DM_OK != bf_acp__sb_append(&pstProc->pcRxBuf, &pstProc->uRxLen, &pstProc->uRxCap,
                                 (const char *)pu8Data, (size_t)u32Len))
  {
    return;
  }

  while ((DM_TRUE == g_stAcpMgr.bInited) && (DM_TRUE == pstProc->bUsed) &&
         (pstProc->u32Gen == u32Gen) && (NULL != pstProc->pcRxBuf) &&
         (pstProc->uRxLen > pstProc->uRxOff))
  {
    const char *pcBase = pstProc->pcRxBuf + pstProc->uRxOff;
    size_t uAvail = pstProc->uRxLen - pstProc->uRxOff;
    const char *pcNl = (const char *)memchr(pcBase, '\n', uAvail);
    size_t uRawLen = 0u;
    size_t uConsume = 0u;
    size_t uLineLen = 0u;
    char *pcCopy = NULL;

    if (NULL == pcNl)
    {
      break;
    }
    uRawLen = (size_t)(pcNl - pcBase);
    uConsume = uRawLen + 1u;
    uLineLen = uRawLen;
    while ((uLineLen > 0u) && ('\r' == pcBase[uLineLen - 1u]))
    {
      uLineLen--;
    }
    if (uLineLen > 0u)
    {
      pcCopy = (char *)dm_malloc_tag(uLineLen + 1u, DM_MEM_TAG_SCENARIO);
      if (NULL != pcCopy)
      {
        memcpy(pcCopy, pcBase, uLineLen);
        pcCopy[uLineLen] = '\0';
      }
    }
    pstProc->uRxOff += uConsume;
    if (pstProc->uRxOff >= pstProc->uRxLen)
    {
      pstProc->uRxOff = 0u;
      pstProc->uRxLen = 0u;
      pstProc->pcRxBuf[0] = '\0';
    }
    if (NULL != pcCopy)
    {
      (void)bf_acp__proc_decode_line(pstProc, pcCopy, uLineLen);
      dm_free_tag(pcCopy);
    }
  }
  if ((DM_TRUE == g_stAcpMgr.bInited) && (DM_TRUE == pstProc->bUsed) &&
      (pstProc->u32Gen == u32Gen) && (pstProc->uRxOff >= 65536u))
  {
    bf_acp__proc_compact_rx(pstProc);
  }
}

/* ========================================================================== */
/* 进程退出回调（重入安全快照 + 崩溃灾难自愈分发）                             */
/* ========================================================================== */

typedef struct acp_exit_snap
{
  uint32 u32SlotID;
  uint32 u32SlotGen;
  bool_t bWasHandshaking;
  bool_t bWasCancelling;
  int64 i64BotID;
  int64 i64ConvID;
  int64 i64ActiveTurnID;
  bf_acp_caps_st stCaps;
  char acSavedSessID[128];
} acp_exit_snap_st;

static void bf_acp__snap_slot_and_release(dm_io bf_acp_slot_st *pstS,
                                          dm_out acp_exit_snap_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->u32SlotID = pstS->u32SlotID;
  pstOut->u32SlotGen = pstS->u32Gen;
  pstOut->bWasHandshaking =
      ((BF_ACP_ST_HANDSHAKING == pstS->eState) || (BF_ACP_ST_STARTING == pstS->eState)) ? DM_TRUE
                                                                                        : DM_FALSE;
  pstOut->bWasCancelling = pstS->bCancellingTurn;
  pstOut->i64BotID = pstS->i64BotID;
  pstOut->i64ConvID = pstS->i64ConvID;
  pstOut->i64ActiveTurnID = pstS->i64ActiveTurnID;
  pstOut->stCaps = pstS->stCaps;
  bf_acp__copy_str(pstOut->acSavedSessID, sizeof(pstOut->acSavedSessID),
                   ('\0' != pstS->acNativeSessID[0]) ? pstS->acNativeSessID
                                                     : pstS->acWantedResumeSessID);
  bf_acp__slot_release_resources_ex(pstS, DM_FALSE);
}

static uint32 bf_acp__proc_release_all_slots(dm_in uint32 u32ProcID, dm_in uint32 u32ProcGen,
                                             dm_out acp_exit_snap_st *pastSnap)
{
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE != pstS->bUsed) || (pstS->u32ProcID != u32ProcID) ||
        (pstS->u32ProcGen != u32ProcGen))
    {
      continue;
    }
    bf_acp__snap_slot_and_release(pstS, &pastSnap[u32Cnt]);
    u32Cnt++;
  }
  return u32Cnt;
}

static void bf_acp__notify_one_exit_snap(dm_in const acp_exit_snap_st *pstSnap, dm_in int iExitCode,
                                         dm_in int iSig, dm_in bool_t bAllowCrashRecover,
                                         dm_in uint32 u32SkipRunnerSlotID,
                                         dm_in const char *pcReason)
{
  if ((DM_TRUE == pstSnap->bWasHandshaking) && (NULL != g_stAcpMgr.stHooks.pfOnReady))
  {
    g_stAcpMgr.stHooks.pfOnReady(pstSnap->u32SlotID, BF_AGENT_E_HANDSHAKE, &pstSnap->stCaps, "",
                                 g_stAcpMgr.stHooks.pvUser);
  }
  if (NULL != g_stAcpMgr.stHooks.pfOnExit)
  {
    g_stAcpMgr.stHooks.pfOnExit(pstSnap->u32SlotID, iExitCode, iSig, g_stAcpMgr.stHooks.pvUser);
  }
  if (pstSnap->u32SlotID != u32SkipRunnerSlotID)
  {
    if (DM_TRUE == bAllowCrashRecover)
    {
      bf_acp__runner_on_proc_crashed_checked(pstSnap->u32SlotID, pstSnap->u32SlotGen,
                                             pstSnap->i64BotID, pstSnap->i64ActiveTurnID,
                                             pstSnap->acSavedSessID, pcReason);
    }
    else
    {
      bf_acp__runner_on_slot_failed_checked(pstSnap->u32SlotID, pstSnap->u32SlotGen,
                                            pstSnap->i64BotID, pstSnap->i64ActiveTurnID, pcReason);
    }
  }
  if (DM_TRUE == pstSnap->bWasCancelling)
  {
    bf_acp__runner_on_cancel_settled(pstSnap->i64BotID, pstSnap->i64ConvID);
  }
}

static void bf_acp__proc_fail_all_slots(dm_io bf_acp_proc_st *pstProc, dm_in int iReadyRc,
                                        dm_in const char *pcReason)
{
  acp_exit_snap_st *pastSnap = NULL;
  uint32 u32ProcID = 0u;
  uint32 u32ProcGen = 0u;
  uint32 u32I = 0u;

  if ((NULL == pstProc) || (DM_TRUE != pstProc->bUsed))
  {
    return;
  }
  u32ProcID = pstProc->u32ProcID;
  u32ProcGen = pstProc->u32Gen;
  pstProc->u32AttachedSlots = 0u;
  pstProc->u32ActiveTurns = 0u;
  pastSnap =
      (acp_exit_snap_st *)dm_calloc_tag(BF_ACP_SLOT_MAX, sizeof(*pastSnap), DM_MEM_TAG_SCENARIO);
  if (NULL != pastSnap)
  {
    uint32 u32Cnt = bf_acp__proc_release_all_slots(u32ProcID, u32ProcGen, pastSnap);
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      if ((DM_TRUE == pastSnap[u32I].bWasHandshaking) && (NULL != g_stAcpMgr.stHooks.pfOnReady))
      {
        g_stAcpMgr.stHooks.pfOnReady(pastSnap[u32I].u32SlotID, iReadyRc, &pastSnap[u32I].stCaps, "",
                                     g_stAcpMgr.stHooks.pvUser);
      }
      bf_acp__runner_on_slot_failed_checked(pastSnap[u32I].u32SlotID, pastSnap[u32I].u32SlotGen,
                                            pastSnap[u32I].i64BotID, pastSnap[u32I].i64ActiveTurnID,
                                            pcReason);
    }
    dm_free_tag(pastSnap);
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    acp_exit_snap_st stOne;
    if ((DM_TRUE != pstS->bUsed) || (pstS->u32ProcID != u32ProcID) ||
        (pstS->u32ProcGen != u32ProcGen))
    {
      continue;
    }
    bf_acp__snap_slot_and_release(pstS, &stOne);
    if ((DM_TRUE == stOne.bWasHandshaking) && (NULL != g_stAcpMgr.stHooks.pfOnReady))
    {
      g_stAcpMgr.stHooks.pfOnReady(stOne.u32SlotID, iReadyRc, &stOne.stCaps, "",
                                   g_stAcpMgr.stHooks.pvUser);
    }
    bf_acp__runner_on_slot_failed_checked(stOne.u32SlotID, stOne.u32SlotGen, stOne.i64BotID,
                                          stOne.i64ActiveTurnID, pcReason);
  }
}

void bf_acp__proc_teardown_and_notify(dm_io bf_acp_proc_st *pstProc, dm_in int iExitCode,
                                      dm_in int iSig, dm_in bool_t bAllowCrashRecover,
                                      dm_in uint32 u32SkipRunnerSlotID, dm_in const char *pcReason)
{
  acp_exit_snap_st *pastSnap = NULL;
  uint32 u32ProcID = 0u;
  uint32 u32ProcGen = 0u;
  char acVendor[32];
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;

  if ((NULL == pstProc) || (DM_TRUE != pstProc->bUsed))
  {
    return;
  }
  u32ProcID = pstProc->u32ProcID;
  u32ProcGen = pstProc->u32Gen;
  bf_acp__copy_str(acVendor, sizeof(acVendor), pstProc->acVendor);

  /* 防线 1：先原子置死进程槽，再释放会话槽与通知上层，彻底杜绝同步重入互毁 */
  bf_acp__proc_stop_timer(pstProc);
  bf_acp__proc_free_rx(pstProc);
  pstProc->hProc = BF_PROC_H_INVALID;
  pstProc->eState = BF_ACP_ST_GONE;
  pstProc->u32Gen = (pstProc->u32Gen + 1u) & 0xFFFFFFu;
  if (0u == pstProc->u32Gen)
  {
    pstProc->u32Gen = 1u;
  }
  pstProc->u32AttachedSlots = 0u;
  pstProc->u32ActiveTurns = 0u;
  pstProc->bUsed = DM_FALSE;

  pastSnap =
      (acp_exit_snap_st *)dm_calloc_tag(BF_ACP_SLOT_MAX, sizeof(*pastSnap), DM_MEM_TAG_SCENARIO);
  if (NULL != pastSnap)
  {
    u32Cnt = bf_acp__proc_release_all_slots(u32ProcID, u32ProcGen, pastSnap);
  }
  bf_acp__sweep_timer_sync();
  {
    bf_dfx_ctx_st stDfx;
    memset(&stDfx, 0, sizeof(stDfx));
    stDfx.pcOp = "PROC_STALL_TEARDOWN";
    stDfx.i32Rc = iExitCode;
    BF_DFX_WARN_RL(&g_stAcpTeardownRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 5u, &stDfx,
                   "proc=%u gen=%u vendor=%s runners=%u recover=%d sig=%d", (unsigned)u32ProcID,
                   (unsigned)u32ProcGen, acVendor, (unsigned)u32Cnt, (int)bAllowCrashRecover, iSig);
  }
  if (NULL != pastSnap)
  {
    for (u32I = 0u; u32I < u32Cnt; u32I++)
    {
      bf_acp__notify_one_exit_snap(&pastSnap[u32I], iExitCode, iSig, bAllowCrashRecover,
                                   u32SkipRunnerSlotID, pcReason);
    }
    dm_free_tag(pastSnap);
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    acp_exit_snap_st stOne;
    if ((DM_TRUE != pstS->bUsed) || (pstS->u32ProcID != u32ProcID) ||
        (pstS->u32ProcGen != u32ProcGen))
    {
      continue;
    }
    bf_acp__snap_slot_and_release(pstS, &stOne);
    u32Cnt++;
    bf_acp__notify_one_exit_snap(&stOne, iExitCode, iSig, bAllowCrashRecover, u32SkipRunnerSlotID,
                                 pcReason);
  }
}

static void bf_acp__proc_on_exit(dm_in int iExitCode, dm_in int iSig, dm_io void *pvUser)
{
  bf_acp_proc_st *pstProc = bf_acp__proc_from_user(pvUser);
  bool_t bWasCleanStop = DM_FALSE;
  bool_t bProcWasHandshaking = DM_FALSE;

  if (NULL == pstProc)
    return;
  bWasCleanStop =
      ((DM_TRUE == pstProc->bCleanStopRequested) || (BF_ACP_ST_STOPPING == pstProc->eState) ||
       (BF_ACP_ST_DRAINING == pstProc->eState))
          ? DM_TRUE
          : DM_FALSE;
  bProcWasHandshaking =
      ((BF_ACP_ST_HANDSHAKING == pstProc->eState) || (BF_ACP_ST_STARTING == pstProc->eState))
          ? DM_TRUE
          : DM_FALSE;
  bf_acp__proc_teardown_and_notify(
      pstProc, iExitCode, iSig,
      ((DM_FALSE == bWasCleanStop) && (DM_FALSE == bProcWasHandshaking)) ? DM_TRUE : DM_FALSE, 0u,
      "ACP process exited unexpectedly");
}

/* ========================================================================== */
/* 代理/中转环境拼装与共享进程申请/释放/排空/空闲回收                          */
/* ========================================================================== */

static int bf_acp__spawn_proc_with_env(dm_io bf_acp_proc_st *pstProc,
                                       dm_in const bf_acp_spawn_req_st *pstReq,
                                       dm_io bf_proc_spawn_opt_st *pstOpt)
{
  const char *apcEnvMerged[64];
  char acProxyUrl[768];
  char acNoProxy[512];
  char acRelayUrl[256];
  char acRelayTok[128];
  char aacProxyEnv[8][800];
  char aacRelayEnv[6][640];
  char acGuardEnv[256];
  bool_t bHasProxy = DM_FALSE;
  bool_t bHasRelay = DM_FALSE;
  bool_t bHasGuardEnv = DM_FALSE;
  uint32 u32EnvCnt = 0u;
  int iRc = DM_OK;

  memset(acProxyUrl, 0, sizeof(acProxyUrl));
  memset(acNoProxy, 0, sizeof(acNoProxy));
  memset(acRelayUrl, 0, sizeof(acRelayUrl));
  memset(acRelayTok, 0, sizeof(acRelayTok));
  memset(aacProxyEnv, 0, sizeof(aacProxyEnv));
  memset(aacRelayEnv, 0, sizeof(aacRelayEnv));
  bf_acp__guard_resolve_launch(pstProc->acVendor, pstReq->bRestrictSubagents, NULL, NULL, 0u,
                               acGuardEnv, sizeof(acGuardEnv));
  bHasGuardEnv = ('\0' != acGuardEnv[0]) ? DM_TRUE : DM_FALSE;

  if ((NULL != g_stAcpMgr.stHooks.pfGetOutboundProxy) &&
      (DM_TRUE == g_stAcpMgr.stHooks.pfGetOutboundProxy(acProxyUrl, sizeof(acProxyUrl), acNoProxy,
                                                        sizeof(acNoProxy),
                                                        g_stAcpMgr.stHooks.pvUser)) &&
      ('\0' != acProxyUrl[0]))
  {
    bHasProxy = DM_TRUE;
  }
  if ((NULL != g_stAcpMgr.stHooks.pfGetApiRelay) &&
      (DM_TRUE == g_stAcpMgr.stHooks.pfGetApiRelay(
                      pstProc->acVendor, acRelayUrl, sizeof(acRelayUrl), acRelayTok,
                      sizeof(acRelayTok), g_stAcpMgr.stHooks.pvUser)) &&
      ('\0' != acRelayUrl[0]) && ('\0' != acRelayTok[0]))
  {
    bHasRelay = DM_TRUE;
  }
  pstProc->bViaApiRelay = bHasRelay;

  if ((DM_TRUE == bHasProxy) || (DM_TRUE == bHasRelay) || (DM_TRUE == bHasGuardEnv))
  {
    if (NULL != pstReq->ppcEnvAdd)
    {
      while ((NULL != pstReq->ppcEnvAdd[u32EnvCnt]) && (u32EnvCnt < 45u))
      {
        apcEnvMerged[u32EnvCnt] = pstReq->ppcEnvAdd[u32EnvCnt];
        u32EnvCnt++;
      }
    }
    if (DM_TRUE == bHasGuardEnv)
    {
      apcEnvMerged[u32EnvCnt++] = acGuardEnv;
    }
    if (DM_TRUE == bHasProxy)
    {
      (void)snprintf(aacProxyEnv[0], sizeof(aacProxyEnv[0]), "HTTP_PROXY=%s", acProxyUrl);
      (void)snprintf(aacProxyEnv[1], sizeof(aacProxyEnv[1]), "HTTPS_PROXY=%s", acProxyUrl);
      (void)snprintf(aacProxyEnv[2], sizeof(aacProxyEnv[2]), "ALL_PROXY=%s", acProxyUrl);
      (void)snprintf(aacProxyEnv[3], sizeof(aacProxyEnv[3]), "http_proxy=%s", acProxyUrl);
      (void)snprintf(aacProxyEnv[4], sizeof(aacProxyEnv[4]), "https_proxy=%s", acProxyUrl);
      (void)snprintf(aacProxyEnv[5], sizeof(aacProxyEnv[5]), "all_proxy=%s", acProxyUrl);
      apcEnvMerged[u32EnvCnt++] = aacProxyEnv[0];
      apcEnvMerged[u32EnvCnt++] = aacProxyEnv[1];
      apcEnvMerged[u32EnvCnt++] = aacProxyEnv[2];
      apcEnvMerged[u32EnvCnt++] = aacProxyEnv[3];
      apcEnvMerged[u32EnvCnt++] = aacProxyEnv[4];
      apcEnvMerged[u32EnvCnt++] = aacProxyEnv[5];
      if ('\0' != acNoProxy[0])
      {
        (void)snprintf(aacProxyEnv[6], sizeof(aacProxyEnv[6]), "NO_PROXY=%s", acNoProxy);
        (void)snprintf(aacProxyEnv[7], sizeof(aacProxyEnv[7]), "no_proxy=%s", acNoProxy);
        apcEnvMerged[u32EnvCnt++] = aacProxyEnv[6];
        apcEnvMerged[u32EnvCnt++] = aacProxyEnv[7];
      }
    }
    if (DM_TRUE == bHasRelay)
    {
      bf_acp__append_relay_env(pstProc->acVendor, acRelayUrl, acRelayTok, aacRelayEnv, apcEnvMerged,
                               &u32EnvCnt);
    }
    apcEnvMerged[u32EnvCnt] = NULL;
    pstOpt->ppcEnvAdd = apcEnvMerged;
  }

  iRc = proc_spawn_managed(pstOpt, &pstProc->hProc);
  if (DM_TRUE == bHasProxy)
  {
    dm_crypto_zero(acProxyUrl, sizeof(acProxyUrl));
    dm_crypto_zero(aacProxyEnv, sizeof(aacProxyEnv));
  }
  if (DM_TRUE == bHasRelay)
  {
    dm_crypto_zero(acRelayTok, sizeof(acRelayTok));
    dm_crypto_zero(aacRelayEnv, sizeof(aacRelayEnv));
  }
  return iRc;
}

int bf_acp__proc_acquire(dm_in const bf_acp_cmd_spec_st *pstCmd,
                         dm_in const bf_acp_spawn_req_st *pstReq, dm_in const char *pcResolvedExe,
                         dm_in const char *pcLaunchFp, dm_out bf_acp_proc_st **ppstOut)
{
  bf_acp_vendor_caps_st stVCaps;
  const bf_cat_vendor_st *pstVendor = NULL;
  const char *pcUseEnv = (NULL != pstReq->pcEnvFp) ? pstReq->pcEnvFp : "";
  uint32 u32MuxLim = 1u;
  int64 i64TargetOwner = 0;
  uint32 u32I = 0u;
  bf_acp_proc_st *pstProc = NULL;
  char aacAllArgs[BF_ACP_CMD_ARGS_MAX][256];
  const char *apcOrigArgs[BF_ACP_CMD_ARGS_MAX];
  uint32 u32ArgCnt = 0u;
  bf_acp_spawn_cmd_st stSpawnCmd;
  bf_proc_spawn_opt_st stOpt;
  char acLabel[48];
  int iRc = DM_OK;
  bool_t bIsCodex = (0 == strcmp(pstCmd->acVendor, "codex")) ? DM_TRUE : DM_FALSE;

  *ppstOut = NULL;
  memset(&stVCaps, 0, sizeof(stVCaps));
  (void)bf_acp_vendor_mux_caps_get(pstCmd->acVendor, &stVCaps);
  u32MuxLim = bf_acp__effective_mux_limit(&stVCaps);

  /* 1. BF-644 混合项目亲和分池 + 四阶段最少负载路由 + 10 进程硬顶三级退让 + 同池 LRU */
  if ((u32MuxLim > 1u) || (DM_TRUE == bIsCodex))
  {
    bool_t bCapBlocked = DM_FALSE;
    i64TargetOwner = (DM_TRUE == bIsCodex)
                         ? 0
                         : bf_acp__shard_resolve_owner_proj(pstReq->i64ProjID,
                                                            pstReq->u32ProjActiveBotCount, NULL);
    pstProc = bf_acp__shard_try_acquire_proc(pstCmd, pstReq, pcUseEnv, pcLaunchFp, i64TargetOwner,
                                             u32MuxLim, &bCapBlocked);
    if (NULL != pstProc)
    {
      *ppstOut = pstProc;
      return DM_OK;
    }
    if (DM_TRUE == bCapBlocked)
    {
      return BF_PROC_E_FULL;
    }
  }

  /* 2. 全机活进程硬顶门控（兼顾单会话独占进程派生）并分配新进程槽 */
  pstProc = bf_acp__shard_alloc_proc_slot();
  if (NULL == pstProc)
  {
    return BF_PROC_E_FULL;
  }

  bf_acp__copy_str(pstProc->acVendor, sizeof(pstProc->acVendor), pstCmd->acVendor);
  bf_acp__copy_str(pstProc->acEnvFp, sizeof(pstProc->acEnvFp), pcUseEnv);
  bf_acp__copy_str(pstProc->acLaunchFp, sizeof(pstProc->acLaunchFp), pcLaunchFp);
  bf_acp__mcp_profile_resolve(pstReq->i64ProjID, pstReq->pcRolePrompt, pstReq->pcMcpProfileOpt,
                              pstProc->acMcpProfile, sizeof(pstProc->acMcpProfile));
  pstProc->bSkipPerms = bf_acp__proc_requires_skip_isolation(pstCmd);
  pstProc->bSharedMux = ((u32MuxLim > 1u) || (DM_TRUE == bIsCodex)) ? DM_TRUE : DM_FALSE;
  pstProc->i64OwnerProjID = (DM_TRUE == pstProc->bSharedMux) ? i64TargetOwner : 0;
  pstProc->u32AttachedSlots = 1u;
  pstProc->u64LastActiveMonoMs = (uint64)bf_now_mono_ms();

  pstVendor = bf_cat_vendor_by_id(pstCmd->acVendor);
  if (NULL != pstVendor)
  {
    pstProc->stCaps.bCapAudio = pstVendor->bCapAudio;
    pstProc->stCaps.bCapExtraDirs = pstVendor->bCapExtraDirs;
    pstProc->stCaps.bCapResume = pstVendor->bCapResume;
    pstProc->stCaps.bCapNativeCompact = DM_FALSE;
  }
  pstProc->stCaps.bCapMux = pstProc->bSharedMux;
  pstProc->stCaps.bCapLoadSession = stVCaps.bSupportsSessionLoad;
  pstProc->stCaps.bCapSteer = (BF_ACP_STEER_NONE != stVCaps.eSteerMode) ? DM_TRUE : DM_FALSE;

  memset(aacAllArgs, 0, sizeof(aacAllArgs));
  for (u32I = 0u; (u32I < pstCmd->u32ArgCount) && (u32I < BF_ACP_CMD_ARGS_MAX); u32I++)
  {
    bf_acp__copy_str(aacAllArgs[u32ArgCnt], sizeof(aacAllArgs[0]), pstCmd->aacArgs[u32I]);
    u32ArgCnt++;
  }
  {
    char acResolvedExtra[512];
    bf_acp__guard_resolve_launch(pstCmd->acVendor, pstReq->bRestrictSubagents, pstReq->pcExtraFlags,
                                 acResolvedExtra, sizeof(acResolvedExtra), NULL, 0u);
    u32ArgCnt = bf_acp__split_extra_flags(acResolvedExtra, aacAllArgs, u32ArgCnt);
    /* BF-740: Codex 全局单进程不在启动期按单角色禁 TOML MCP，改在 thread/start & thread/resume
     * 按槽位 acMcpProfile 下发 config.mcp_servers.<name>.enabled=false，避免压死 QA/Creative。 */
    if (DM_FALSE == bIsCodex)
    {
      u32ArgCnt = bf_acp__mcp_profile_append_launch_args(pstCmd->acVendor, pstProc->acMcpProfile,
                                                         NULL, aacAllArgs, u32ArgCnt);
    }
  }
  memset((void *)apcOrigArgs, 0, sizeof(apcOrigArgs));
  for (u32I = 0u; u32I < u32ArgCnt; u32I++)
  {
    apcOrigArgs[u32I] = aacAllArgs[u32I];
  }
  bf_acp__prepare_spawn_cmd(pcResolvedExe, apcOrigArgs, u32ArgCnt, &stSpawnCmd);

  (void)snprintf(acLabel, sizeof(acLabel), "acp-proc:%s:%u", pstCmd->acVendor, pstProc->u32ProcID);
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLabel = acLabel;
  stOpt.pcProgram = stSpawnCmd.pcProgram;
  stOpt.ppcArgs = (stSpawnCmd.u32ArgCount > 0u) ? stSpawnCmd.apcArgs : NULL;
  stOpt.ppcEnvAdd = pstReq->ppcEnvAdd;
  stOpt.pcCwd = ((NULL != pstReq->pcCwd) && ('\0' != pstReq->pcCwd[0])) ? pstReq->pcCwd : NULL;
  stOpt.u8Kind = (uint8)BF_PROC_OWNED;
  stOpt.bPty = DM_FALSE;
  stOpt.u32IdleSec = 0u;
  stOpt.bExitWatchdog = DM_TRUE;
  stOpt.pfOut = bf_acp__proc_on_out;
  stOpt.pfExit = bf_acp__proc_on_exit;
  stOpt.pvUser = bf_acp__proc_pack_user(pstProc->u32ProcID, pstProc->u32Gen);

  iRc = bf_acp__spawn_proc_with_env(pstProc, pstReq, &stOpt);
  if (DM_OK != iRc)
  {
    pstProc->eState = BF_ACP_ST_GONE;
    pstProc->bUsed = DM_FALSE;
    return iRc;
  }

  pstProc->bRealProc = DM_TRUE;
  pstProc->eState = BF_ACP_ST_HANDSHAKING;
  bf_acp__proc_start_timer(pstProc, 1u, g_stAcpMgr.stCfg.u32HandshakeTimeoutMs);
  iRc = bf_acp__send_initialize_proc(pstProc);
  if (DM_OK != iRc)
  {
    bf_acp__proc_stop_timer(pstProc);
    pstProc->bCleanStopRequested = DM_TRUE;
    (void)proc_kill(pstProc->hProc);
    pstProc->hProc = BF_PROC_H_INVALID;
    pstProc->eState = BF_ACP_ST_GONE;
    pstProc->bUsed = DM_FALSE;
    return iRc;
  }

  bf_acp__sweep_timer_sync();
  *ppstOut = pstProc;
  return DM_OK;
}

int bf_acp__proc_send_line(dm_io bf_acp_proc_st *pstProc, dm_in int64 i64TraceTurnID,
                           dm_in const char *pcJson, dm_in size_t uLen)
{
  char *pcFrame = NULL;
  int iRc = DM_OK;

  if ((NULL == pstProc) || (NULL == pcJson) || (0u == uLen))
  {
    return DM_INVALID;
  }
  if (BF_PROC_H_INVALID == pstProc->hProc)
  {
    return BF_PROC_E_GONE;
  }
  pcFrame = (char *)dm_malloc_tag(uLen + 2u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcFrame)
  {
    return DM_ALLOC;
  }
  memcpy(pcFrame, pcJson, uLen);
  pcFrame[uLen] = '\n';
  pcFrame[uLen + 1u] = '\0';

  bf_acp__trace_record(i64TraceTurnID, "tx", pcJson, uLen);
  pstProc->u64LastActiveMonoMs = (uint64)bf_now_mono_ms();
  iRc = proc_write(pstProc->hProc, pcFrame, (uint32)(uLen + 1u));
  dm_free_tag(pcFrame);
  bf_acp__proc_on_write_result(pstProc, iRc);
  return iRc;
}

bool_t bf_acp__proc_handle_dead_pipe_slot(dm_in uint32 u32SlotID, dm_out char *pcSavedSessOut,
                                          dm_in size_t uSavedCap)
{
  bf_acp_slot_st *pstSlot = bf_acp__slot_by_id(u32SlotID);
  bf_acp_proc_st *pstProc = NULL;
  bool_t bProcWasHandshaking = DM_FALSE;

  if ((NULL != pcSavedSessOut) && (uSavedCap > 0u))
    pcSavedSessOut[0] = '\0';
  if (NULL == pstSlot)
    return DM_FALSE;
  if ((NULL != pcSavedSessOut) && (uSavedCap > 0u))
  {
    bf_acp__copy_str(pcSavedSessOut, uSavedCap,
                     ('\0' != pstSlot->acNativeSessID[0]) ? pstSlot->acNativeSessID
                                                          : pstSlot->acWantedResumeSessID);
  }
  pstProc = bf_acp__slot_proc(pstSlot);
  BF_DFX_ERROR((&(bf_dfx_ctx_st){.pcOp = "DEAD_PIPE_SLOT",
                                 .i64ConvID = pstSlot->i64ConvID,
                                 .i64BotID = pstSlot->i64BotID,
                                 .i64TurnID = pstSlot->i64ActiveTurnID,
                                 .u32SlotID = u32SlotID}),
               "proc=%u shared=%d state=%d active=%u cancelling=%d",
               (NULL != pstProc) ? (unsigned)pstProc->u32ProcID : 0u,
               (NULL != pstProc) ? (int)pstProc->bSharedMux : 0, (int)pstSlot->eState,
               (unsigned)pstSlot->u32ActiveTurns, (int)pstSlot->bCancellingTurn);
  pstSlot->eState = BF_ACP_ST_GONE;
  if (NULL == pstProc)
  {
    bf_acp__slot_release_resources_ex(pstSlot, DM_FALSE);
    return DM_TRUE;
  }
  /* 共享复用进程实际仍存活时仅摘除异常单槽，绝不误杀同进程其他健康会话 */
  if ((DM_TRUE == pstProc->bSharedMux) && (BF_PROC_H_INVALID != pstProc->hProc) &&
      (DM_TRUE == bf_acp__proc_handle_is_alive(pstProc->hProc)))
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "DEAD_PIPE_DETACH", .u32SlotID = u32SlotID}), "proc=%u",
                (unsigned)pstProc->u32ProcID);
    if (pstProc->u32ActiveTurns >= pstSlot->u32ActiveTurns)
      pstProc->u32ActiveTurns -= pstSlot->u32ActiveTurns;
    else
      pstProc->u32ActiveTurns = 0u;
    bf_acp__proc_detach_slot(pstSlot, DM_FALSE);
    bf_acp__slot_release_resources_ex(pstSlot, DM_FALSE);
    return DM_TRUE;
  }
  bProcWasHandshaking =
      ((BF_ACP_ST_HANDSHAKING == pstProc->eState) || (BF_ACP_ST_STARTING == pstProc->eState))
          ? DM_TRUE
          : DM_FALSE;
  /* 标 GONE 避免立即复用死进程，保留 bUsed 待真实 pfExit 回收杜绝 pvUser 悬空别名 */
  pstProc->eState = BF_ACP_ST_GONE;
  if ((BF_PROC_H_INVALID == pstProc->hProc) || (DM_OK != proc_kill(pstProc->hProc)))
  {
    bf_acp__proc_teardown_and_notify(pstProc, -1, 0,
                                     (DM_FALSE == bProcWasHandshaking) ? DM_TRUE : DM_FALSE,
                                     u32SlotID, "ACP process pipe dead");
  }
  return DM_TRUE;
}

int bf_acp__proc_stop(dm_io bf_acp_proc_st *pstProc)
{
  if ((NULL == pstProc) || (DM_TRUE != pstProc->bUsed))
  {
    return DM_NOT_FOUND;
  }
  pstProc->bCleanStopRequested = DM_TRUE;
  pstProc->eState = BF_ACP_ST_STOPPING;
  bf_acp__proc_start_timer(pstProc, 3u, g_stAcpMgr.stCfg.u32StopGraceMs);
  if (BF_PROC_H_INVALID != pstProc->hProc)
  {
    return proc_stop(pstProc->hProc);
  }
  return DM_OK;
}

void bf_acp__proc_detach_slot(dm_io bf_acp_slot_st *pstSlot, dm_in bool_t bSendClose)
{
  bf_acp_proc_st *pstProc = bf_acp__slot_proc(pstSlot);

  if (NULL == pstProc)
  {
    return;
  }
  if ((DM_TRUE == bSendClose) && ('\0' != pstSlot->acNativeSessID[0]))
  {
    /* BF-565 防线1：同进程另有在用槽位持有同一 native_session_id 时严禁发 close 误杀 */
    if (DM_TRUE == bf_acp__proc_has_other_slot_with_sess(pstSlot))
    {
      BF_DFX_DEBUG(
          (&(bf_dfx_ctx_st){.pcOp = "SHARED_SESS_SKIP_CLOSE", .u32SlotID = pstSlot->u32SlotID}),
          "proc=%u sess=%s", (unsigned)pstSlot->u32ProcID, pstSlot->acNativeSessID);
    }
    else
    {
      bf_acp__send_slot_close(pstProc, pstSlot->acNativeSessID);
    }
  }
  if (pstProc->u32AttachedSlots > 0u)
  {
    pstProc->u32AttachedSlots--;
    if ((DM_TRUE == pstProc->bRealProc) && (BF_PROC_H_INVALID != pstProc->hProc))
    {
      (void)proc_release(pstProc->hProc);
    }
  }
  if ((0u == pstProc->u32AttachedSlots) &&
      ((BF_ACP_ST_DRAINING == pstProc->eState) || (DM_FALSE == pstProc->bSharedMux)))
  {
    (void)bf_acp__proc_stop(pstProc);
  }
}

void bf_acp__procs_fini(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    bf_acp__proc_stop_timer(pstP);
    if ((DM_TRUE == pstP->bUsed) && (BF_PROC_H_INVALID != pstP->hProc))
    {
      pstP->bCleanStopRequested = DM_TRUE;
      (void)proc_kill(pstP->hProc);
      pstP->hProc = BF_PROC_H_INVALID;
    }
    bf_acp__proc_free_rx(pstP);
    pstP->u32Gen++;
    pstP->bUsed = DM_FALSE;
    pstP->eState = BF_ACP_ST_FREE;
  }
}

int bf_acp__procs_on_env_changed(dm_in const char *pcVendorOpt, dm_in const char *pcNewEnvFp)
{
  uint32 u32I = 0u;
  uint32 u32S = 0u;
  const char *pcFp = (NULL != pcNewEnvFp) ? pcNewEnvFp : "";

  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    char acMsg[192];
    int64 i64NoticeConv = 0;
    int64 i64NoticeBot = 0;

    if (DM_TRUE != pstP->bUsed)
    {
      continue;
    }
    if ((NULL != pcVendorOpt) && ('\0' != pcVendorOpt[0]) &&
        (0 != strcmp(pstP->acVendor, pcVendorOpt)))
    {
      continue;
    }
    if (0 == strcmp(pstP->acEnvFp, pcFp))
    {
      continue;
    }
    pstP->eState = BF_ACP_ST_DRAINING;
    for (u32S = 0u; u32S < BF_ACP_SLOT_MAX; u32S++)
    {
      bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32S];
      if ((DM_TRUE == pstS->bUsed) && (pstS->u32ProcID == pstP->u32ProcID) &&
          (pstS->u32ProcGen == pstP->u32Gen))
      {
        pstS->eState = BF_ACP_ST_DRAINING;
        if (0 == i64NoticeConv)
        {
          i64NoticeConv = pstS->i64ConvID;
          i64NoticeBot = pstS->i64BotID;
        }
      }
    }
    (void)snprintf(acMsg, sizeof(acMsg),
                   "共享进程 %s 因代理/环境配置变更将优雅重启，会话上下文将自动续接。",
                   pstP->acVendor);
    bf_acp__emit_acp_notice(i64NoticeConv, i64NoticeBot, "info", "ACP_PROC_RESTART_BOUNDARY",
                            acMsg);
    if (0u == pstP->u32ActiveTurns)
    {
      (void)bf_acp__proc_stop(pstP);
    }
  }
  return DM_OK;
}
