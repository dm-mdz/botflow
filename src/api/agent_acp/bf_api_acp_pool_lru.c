/**
 ******************************************************************************
 * @file    bf_api_acp_pool_lru.c
 * @brief   BF-575 进程池保活与双级 LRU、主共享进程常驻判定、归一化路径与
 *          extraDirs 子集匹配、独立会话级 MCP 令牌表 g_astSessTokens[512]。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.lru"

#include "bf_api_acp_priv.h"
#include "bf_vendor_caps_gen.h"
#include "common/bf_dfx_log.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <dm/crypto.h>

#include <string.h>

#define BF_ACP_SESS_TOKEN_MAX 512u

typedef struct bf_acp_sess_token_entry
{
  bool_t bUsed;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  char acNativeSessID[128];
  char acMcpToken[128];
  uint64 u64LastUsedMonoMs;
} bf_acp_sess_token_entry_st;

static bf_acp_sess_token_entry_st g_astSessTokens[BF_ACP_SESS_TOKEN_MAX];
static bf_dfx_rl_bucket_st g_stPoolLruEvictRlBkt;
static bf_dfx_rl_bucket_st g_stProcLruEvictRlBkt;

/* ========================================================================== */
/* 1. 独立会话级 MCP 令牌表（g_astSessTokens[512]）                            */
/* ========================================================================== */

static bool_t bf_acp__token_used_by_any_slot(dm_in const char *pcToken)
{
  uint32 u32I = 0u;

  if ((NULL == pcToken) || ('\0' == pcToken[0]))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && ('\0' != pstS->acMcpToken[0]) &&
        (0 == strcmp(pstS->acMcpToken, pcToken)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

void bf_acp__sess_tokens_init(void)
{
  dm_crypto_zero(g_astSessTokens, sizeof(g_astSessTokens));
}

void bf_acp__sess_tokens_fini(void)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_ACP_SESS_TOKEN_MAX; u32I++)
  {
    bf_acp_sess_token_entry_st *pstE = &g_astSessTokens[u32I];
    if ((DM_TRUE == pstE->bUsed) && ('\0' != pstE->acMcpToken[0]))
    {
      (void)gate_token_revoke(pstE->acMcpToken);
    }
  }
  dm_crypto_zero(g_astSessTokens, sizeof(g_astSessTokens));
}

bool_t bf_acp__sess_token_lookup(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                 dm_in const char *pcNativeSessID, dm_out char *pcTokOut,
                                 dm_in size_t uTokCap)
{
  uint32 u32I = 0u;

  if ((i64ProjID <= 0) || (i64BotID <= 0) || (NULL == pcNativeSessID) ||
      ('\0' == pcNativeSessID[0]) || (NULL == pcTokOut) || (0u == uTokCap))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SESS_TOKEN_MAX; u32I++)
  {
    bf_acp_sess_token_entry_st *pstE = &g_astSessTokens[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ProjID == i64ProjID) &&
        (pstE->i64BotID == i64BotID) && (0 == strcmp(pstE->acNativeSessID, pcNativeSessID)))
    {
      bf_acp__copy_str(pcTokOut, uTokCap, pstE->acMcpToken);
      pstE->u64LastUsedMonoMs = (uint64)bf_now_mono_ms();
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

void bf_acp__sess_token_upsert(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_in int64 i64ConvID,
                               dm_in const char *pcNativeSessID, dm_in const char *pcToken)
{
  uint32 u32I = 0u;
  int32 i32Free = -1;
  int32 i32Victim = -1;
  uint64 u64BestTs = 0u;

  if ((i64ProjID <= 0) || (i64BotID <= 0) || (NULL == pcNativeSessID) ||
      ('\0' == pcNativeSessID[0]) || (NULL == pcToken) || ('\0' == pcToken[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SESS_TOKEN_MAX; u32I++)
  {
    bf_acp_sess_token_entry_st *pstE = &g_astSessTokens[u32I];
    if (DM_FALSE == pstE->bUsed)
    {
      if (i32Free < 0)
      {
        i32Free = (int32)u32I;
      }
      continue;
    }
    if ((pstE->i64ProjID == i64ProjID) && (pstE->i64BotID == i64BotID) &&
        (0 == strcmp(pstE->acNativeSessID, pcNativeSessID)))
    {
      if ((0 != strcmp(pstE->acMcpToken, pcToken)) &&
          (DM_FALSE == bf_acp__token_used_by_any_slot(pstE->acMcpToken)))
      {
        (void)gate_token_revoke(pstE->acMcpToken);
      }
      bf_acp__copy_str(pstE->acMcpToken, sizeof(pstE->acMcpToken), pcToken);
      if (i64ConvID > 0)
      {
        pstE->i64ConvID = i64ConvID;
      }
      pstE->u64LastUsedMonoMs = (uint64)bf_now_mono_ms();
      return;
    }
    if ((DM_FALSE == bf_acp__token_used_by_any_slot(pstE->acMcpToken)) &&
        ((i32Victim < 0) || (pstE->u64LastUsedMonoMs < u64BestTs)))
    {
      i32Victim = (int32)u32I;
      u64BestTs = pstE->u64LastUsedMonoMs;
    }
  }
  if (i32Free < 0)
  {
    if (i32Victim < 0)
    {
      return;
    }
    (void)gate_token_revoke(g_astSessTokens[i32Victim].acMcpToken);
    dm_crypto_zero(&g_astSessTokens[i32Victim], sizeof(g_astSessTokens[i32Victim]));
    i32Free = i32Victim;
  }
  g_astSessTokens[i32Free].bUsed = DM_TRUE;
  g_astSessTokens[i32Free].i64ProjID = i64ProjID;
  g_astSessTokens[i32Free].i64BotID = i64BotID;
  g_astSessTokens[i32Free].i64ConvID = i64ConvID;
  bf_acp__copy_str(g_astSessTokens[i32Free].acNativeSessID,
                   sizeof(g_astSessTokens[i32Free].acNativeSessID), pcNativeSessID);
  bf_acp__copy_str(g_astSessTokens[i32Free].acMcpToken, sizeof(g_astSessTokens[i32Free].acMcpToken),
                   pcToken);
  g_astSessTokens[i32Free].u64LastUsedMonoMs = (uint64)bf_now_mono_ms();
}

void bf_acp__sess_token_revoke_by_sess(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                       dm_in const char *pcNativeSessID)
{
  uint32 u32I = 0u;

  if ((i64ProjID <= 0) || (i64BotID <= 0) || (NULL == pcNativeSessID) ||
      ('\0' == pcNativeSessID[0]))
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SESS_TOKEN_MAX; u32I++)
  {
    bf_acp_sess_token_entry_st *pstE = &g_astSessTokens[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64ProjID == i64ProjID) &&
        (pstE->i64BotID == i64BotID) && (0 == strcmp(pstE->acNativeSessID, pcNativeSessID)))
    {
      (void)gate_token_revoke(pstE->acMcpToken);
      dm_crypto_zero(pstE, sizeof(*pstE));
    }
  }
}

void bf_acp__sess_token_revoke_by_conv(dm_in int64 i64BotID, dm_in int64 i64ConvID)
{
  uint32 u32I = 0u;

  if (i64BotID <= 0)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SESS_TOKEN_MAX; u32I++)
  {
    bf_acp_sess_token_entry_st *pstE = &g_astSessTokens[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64BotID == i64BotID) &&
        ((i64ConvID <= 0) || (pstE->i64ConvID == i64ConvID)))
    {
      (void)gate_token_revoke(pstE->acMcpToken);
      dm_crypto_zero(pstE, sizeof(*pstE));
    }
  }
}

void bf_acp__sess_token_revoke_by_bot(dm_in int64 i64BotID)
{
  bf_acp__sess_token_revoke_by_conv(i64BotID, 0);
}

void bf_acp__sess_token_revoke_unattached_by_bot(dm_in int64 i64BotID)
{
  uint32 u32I = 0u;

  if (i64BotID <= 0)
  {
    return;
  }
  for (u32I = 0u; u32I < BF_ACP_SESS_TOKEN_MAX; u32I++)
  {
    bf_acp_sess_token_entry_st *pstE = &g_astSessTokens[u32I];
    if ((DM_TRUE == pstE->bUsed) && (pstE->i64BotID == i64BotID) &&
        (DM_FALSE == bf_acp__token_used_by_any_slot(pstE->acMcpToken)))
    {
      (void)gate_token_revoke(pstE->acMcpToken);
      dm_crypto_zero(pstE, sizeof(*pstE));
    }
  }
}

bool_t bf_acp__sess_token_is_tracked(dm_in const char *pcToken)
{
  uint32 u32I = 0u;

  if ((NULL == pcToken) || ('\0' == pcToken[0]))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SESS_TOKEN_MAX; u32I++)
  {
    const bf_acp_sess_token_entry_st *pstE = &g_astSessTokens[u32I];
    if ((DM_TRUE == pstE->bUsed) && (0 == strcmp(pstE->acMcpToken, pcToken)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

/* ========================================================================== */
/* 2. 路径归一化、.. 穿越硬拒、托管根目录与 extraDirs 子集匹配                 */
/* ========================================================================== */

static bool_t bf_acp__is_sep(dm_in char cCh)
{
  return (('/' == cCh) || ('\\' == cCh)) ? DM_TRUE : DM_FALSE;
}

bool_t bf_acp__path_has_dotdot_segment(dm_in const char *pcPath)
{
  const char *pcP = pcPath;

  if (NULL == pcP)
  {
    return DM_FALSE;
  }
  while ('\0' != *pcP)
  {
    const char *pcSeg = NULL;
    size_t uSegLen = 0u;
    while (DM_TRUE == bf_acp__is_sep(*pcP))
    {
      pcP++;
    }
    pcSeg = pcP;
    while (('\0' != *pcP) && (DM_FALSE == bf_acp__is_sep(*pcP)))
    {
      pcP++;
    }
    uSegLen = (size_t)(pcP - pcSeg);
    if ((2u == uSegLen) && ('.' == pcSeg[0]) && ('.' == pcSeg[1]))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

size_t bf_acp__path_norm_len(dm_in const char *pcPath)
{
  size_t uLen = (NULL != pcPath) ? strlen(pcPath) : 0u;
  size_t uMin = 1u;

  if (0u == uLen)
  {
    return 0u;
  }
  if ((uLen >= 3u) &&
      (((pcPath[0] >= 'A') && (pcPath[0] <= 'Z')) || ((pcPath[0] >= 'a') && (pcPath[0] <= 'z'))) &&
      (':' == pcPath[1]) && (DM_TRUE == bf_acp__is_sep(pcPath[2])))
  {
    uMin = 3u;
  }
  while ((uLen > uMin) && (DM_TRUE == bf_acp__is_sep(pcPath[uLen - 1u])))
  {
    uLen--;
  }
  return uLen;
}

bool_t bf_acp__path_prefix_eq(dm_in const char *pcA, dm_in const char *pcB, dm_in size_t uLen)
{
  size_t uI = 0u;

  for (uI = 0u; uI < uLen; uI++)
  {
    if ((DM_TRUE == bf_acp__is_sep(pcA[uI])) && (DM_TRUE == bf_acp__is_sep(pcB[uI])))
    {
      continue;
    }
    if (pcA[uI] != pcB[uI])
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

bool_t bf_acp__path_is_same_or_under(dm_in const char *pcRoot, dm_in const char *pcCand)
{
  size_t uRootLen = 0u;
  size_t uCandLen = 0u;

  if ((NULL == pcRoot) || (NULL == pcCand) || ('\0' == pcRoot[0]) || ('\0' == pcCand[0]))
  {
    return DM_FALSE;
  }
  if ((DM_TRUE == bf_acp__path_has_dotdot_segment(pcRoot)) ||
      (DM_TRUE == bf_acp__path_has_dotdot_segment(pcCand)))
  {
    return DM_FALSE;
  }
  uRootLen = bf_acp__path_norm_len(pcRoot);
  uCandLen = bf_acp__path_norm_len(pcCand);
  if ((0u == uRootLen) || (uCandLen < uRootLen) ||
      (DM_FALSE == bf_acp__path_prefix_eq(pcRoot, pcCand, uRootLen)))
  {
    return DM_FALSE;
  }
  if (uCandLen == uRootLen)
  {
    return DM_TRUE;
  }
  if ((DM_TRUE == bf_acp__is_sep(pcRoot[uRootLen - 1u])) ||
      (DM_TRUE == bf_acp__is_sep(pcCand[uRootLen])))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

static void bf_acp__get_managed_roots(dm_out char acAttach[512], dm_out char acFiles[512])
{
  size_t uLen = 0u;

  memset(acAttach, 0, 512u);
  memset(acFiles, 0, 512u);
  if ((DM_TRUE != bf_biz_tool_get_managed_attach_dir(acAttach, 512u)) || ('\0' == acAttach[0]))
  {
    acAttach[0] = '\0';
    return;
  }
  uLen = bf_acp__path_norm_len(acAttach);
  acAttach[uLen] = '\0';
  if ((uLen >= 12u) && (DM_TRUE == bf_acp__is_sep(acAttach[uLen - 12u])) &&
      (0 == memcmp(acAttach + uLen - 11u, "attachments", 11u)) && ((uLen - 11u + 5u) < 512u))
  {
    memcpy(acFiles, acAttach, uLen - 11u);
    memcpy(acFiles + uLen - 11u, "files", 6u);
  }
}

void bf_acp__append_managed_attach_roots(dm_in const char *pcCwd, dm_io char aacDirs[][512],
                                         dm_io uint32 *pu32Cnt, dm_in uint32 u32Cap)
{
  char acAttach[512];
  char acFiles[512];
  const char *apcRoots[2];
  uint32 u32R = 0u;

  if ((NULL == aacDirs) || (NULL == pu32Cnt))
  {
    return;
  }
  bf_acp__get_managed_roots(acAttach, acFiles);
  apcRoots[0] = acAttach;
  apcRoots[1] = acFiles;
  for (u32R = 0u; (u32R < 2u) && (*pu32Cnt < u32Cap); u32R++)
  {
    const char *pcRoot = apcRoots[u32R];
    uint32 u32K = 0u;
    bool_t bCovered = DM_FALSE;
    if ('\0' == pcRoot[0])
    {
      continue;
    }
    if ((NULL != pcCwd) && ('\0' != pcCwd[0]) &&
        (DM_TRUE == bf_acp__path_is_same_or_under(pcCwd, pcRoot)))
    {
      continue;
    }
    for (u32K = 0u; u32K < *pu32Cnt; u32K++)
    {
      if (DM_TRUE == bf_acp__path_is_same_or_under(aacDirs[u32K], pcRoot))
      {
        bCovered = DM_TRUE;
        break;
      }
    }
    if (DM_FALSE == bCovered)
    {
      bf_acp__copy_str(aacDirs[*pu32Cnt], 512u, pcRoot);
      (*pu32Cnt)++;
    }
  }
}

bool_t bf_acp__path_is_under_managed_roots(dm_in const char *pcPath)
{
  char acAttach[512];
  char acFiles[512];

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  bf_acp__get_managed_roots(acAttach, acFiles);
  if (('\0' != acAttach[0]) && (DM_TRUE == bf_acp__path_is_same_or_under(acAttach, pcPath)))
  {
    return DM_TRUE;
  }
  if (('\0' != acFiles[0]) && (DM_TRUE == bf_acp__path_is_same_or_under(acFiles, pcPath)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t bf_acp__extra_dirs_contained(dm_in const bf_acp_slot_st *pstSlot,
                                    dm_in const char *const *ppcReqDirs, dm_in uint32 u32ReqCnt)
{
  uint32 u32I = 0u;

  if ((NULL == ppcReqDirs) || (0u == u32ReqCnt))
  {
    return DM_TRUE;
  }
  if (NULL == pstSlot)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < u32ReqCnt; u32I++)
  {
    const char *pcDir = ppcReqDirs[u32I];
    bool_t bHit = DM_FALSE;
    uint32 u32J = 0u;
    if ((NULL == pcDir) || ('\0' == pcDir[0]))
    {
      continue;
    }
    if (DM_TRUE == bf_acp__path_has_dotdot_segment(pcDir))
    {
      return DM_FALSE;
    }
    if (('\0' != pstSlot->acCwd[0]) &&
        (DM_TRUE == bf_acp__path_is_same_or_under(pstSlot->acCwd, pcDir)))
    {
      bHit = DM_TRUE;
    }
    for (u32J = 0u; (DM_FALSE == bHit) && (u32J < pstSlot->u32ExtraDirCount); u32J++)
    {
      if (DM_TRUE == bf_acp__path_is_same_or_under(pstSlot->aacExtraDirs[u32J], pcDir))
      {
        bHit = DM_TRUE;
      }
    }
    if (DM_FALSE == bHit)
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static bool_t bf_acp__req_or_rt_matches(dm_in const char *pcReqVal, dm_in const char *pcRtVal,
                                        dm_in const char *pcWant)
{
  if ((0 == strcmp(pcReqVal, pcWant)) || (0 == strcmp(pcRtVal, pcWant)))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

bool_t bf_acp__slot_matches_key(dm_in const bf_acp_slot_st *pstSlot,
                                dm_in const bf_acp_cmd_spec_st *pstCmd,
                                dm_in const bf_acp_spawn_req_st *pstReq,
                                dm_in const char *pcLaunchFp)
{
  const char *pcUseEnv = (NULL != pstReq->pcEnvFp) ? pstReq->pcEnvFp : "";
  const char *pcUseCwd = (NULL != pstReq->pcCwd) ? pstReq->pcCwd : "";
  const char *pcUseEffort = (NULL != pstReq->pcEffort) ? pstReq->pcEffort : "";
  const char *pcSlotProf = ('\0' != pstSlot->acMcpProfile[0]) ? pstSlot->acMcpProfile : "code";
  char acReqProf[24];
  const char *pcMiss = NULL;
  bf_acp_proc_st *pstProc = bf_acp__slot_proc(pstSlot);

  if ((DM_TRUE != pstSlot->bUsed) || (BF_ACP_ST_READY != pstSlot->eState) ||
      (0u != pstSlot->u32ActiveTurns) || (DM_TRUE == pstSlot->bCancellingTurn) ||
      (NULL == pstProc) || (BF_ACP_ST_READY != pstProc->eState))
  {
    return DM_FALSE;
  }
  if ((pstSlot->i64ProjID != pstReq->i64ProjID) || (pstSlot->i64BotID != pstReq->i64BotID))
  {
    return DM_FALSE;
  }
  bf_acp__mcp_profile_resolve(pstReq->i64ProjID, pstReq->pcRolePrompt, pstReq->pcMcpProfileOpt,
                              acReqProf, sizeof(acReqProf));
  if (0 != strcmp(pstSlot->acVendor, pstCmd->acVendor))
    pcMiss = "vendor";
  else if (0 != strcmp(pstSlot->acEnvFp, pcUseEnv))
    pcMiss = "env_fp";
  else if (pstSlot->bSkipPerms != pstCmd->bSkipPerms)
    pcMiss = "skip_perms";
  else if (pstSlot->bRestrictSubagents != pstReq->bRestrictSubagents)
    pcMiss = "restrict_subagents";
  else if (0 != strcmp(pstSlot->acLaunchFp, pcLaunchFp))
    pcMiss = "launch_fp";
  else if (0 != strcmp(pcSlotProf, acReqProf))
    pcMiss = "mcp_profile";
  else if (DM_FALSE == bf_acp__req_or_rt_matches(pstSlot->acReqPermMode, pstSlot->acPermMode,
                                                 pstCmd->acPermMode))
    pcMiss = "perm_mode";
  else if (DM_FALSE ==
           bf_acp__req_or_rt_matches(pstSlot->acReqModel, pstSlot->acModel, pstCmd->acModel))
    pcMiss = "model";
  else if (DM_FALSE ==
           bf_acp__req_or_rt_matches(pstSlot->acReqEffort, pstSlot->acEffort, pcUseEffort))
    pcMiss = "effort";
  else if (DM_FALSE == bf_acp__req_or_rt_matches(pstSlot->acReqServiceTier, pstSlot->acServiceTier,
                                                 pstCmd->acServiceTier))
    pcMiss = "service_tier";
  else if (DM_TRUE != bf_acp__cwd_matches(pstSlot->acCwd, pcUseCwd))
    pcMiss = "cwd";
  else if (DM_TRUE !=
           bf_acp__extra_dirs_contained(pstSlot, pstReq->ppcExtraDirs, pstReq->u32ExtraDirCount))
    pcMiss = "extra_dirs";

  if (NULL != pcMiss)
  {
    return DM_FALSE;
  }
  return DM_TRUE;
}

/* ========================================================================== */
/* 3. 主共享进程判定、双级 LRU 淘汰与进程级空闲回收                            */
/* ========================================================================== */

static bool_t bf_acp__proc_is_live_state(dm_in bf_acp_slot_state_et eState)
{
  return ((BF_ACP_ST_STARTING == eState) || (BF_ACP_ST_HANDSHAKING == eState) ||
          (BF_ACP_ST_READY == eState))
             ? DM_TRUE
             : DM_FALSE;
}

bool_t bf_acp__proc_is_primary(dm_in const bf_acp_proc_st *pstProc)
{
  uint32 u32I = 0u;

  if ((NULL == pstProc) || (DM_TRUE != pstProc->bUsed) || (DM_TRUE != pstProc->bSharedMux) ||
      (0 != pstProc->i64OwnerProjID) || (DM_TRUE == pstProc->bDraining) ||
      (DM_TRUE != bf_acp__proc_is_live_state(pstProc->eState)))
  {
    return DM_FALSE;
  }
  /* BF-644 v2.1: 全机仅保留 1 个最低代际的非 draining 共享拼车 primary 常驻 */
  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    const bf_acp_proc_st *pstO = &g_stAcpMgr.astProcs[u32I];
    if ((pstO == pstProc) || (DM_TRUE != pstO->bUsed) || (DM_TRUE != pstO->bSharedMux) ||
        (0 != pstO->i64OwnerProjID) || (DM_TRUE == pstO->bDraining) ||
        (DM_TRUE != bf_acp__proc_is_live_state(pstO->eState)))
    {
      continue;
    }
    if (pstO->u32Gen < pstProc->u32Gen)
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

bool_t bf_acp__has_reclaimable_proc(void)
{
  uint32 u32I = 0u;

  if (DM_TRUE == bf_acp__shard_has_multi_shard_pool())
  {
    return DM_TRUE;
  }
  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    const bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    if ((DM_TRUE != pstP->bUsed) || (DM_TRUE != bf_acp__proc_is_live_state(pstP->eState)))
    {
      continue;
    }
    if ((DM_FALSE == pstP->bSharedMux) || (DM_TRUE == pstP->bDraining) ||
        (DM_FALSE == bf_acp__proc_is_primary(pstP)))
    {
      return DM_TRUE;
    }
  }
  if (BF_ACP_DEFAULT_SLOT_IDLE_SEC > 0u)
  {
    for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
    {
      if (DM_TRUE == g_stAcpMgr.astSlots[u32I].bUsed)
      {
        return DM_TRUE;
      }
    }
  }
  return DM_FALSE;
}

bool_t bf_acp__proc_has_cancelling_slot(dm_in const bf_acp_proc_st *pstProc)
{
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == pstS->bUsed) && (pstS->u32ProcID == pstProc->u32ProcID) &&
        (pstS->u32ProcGen == pstProc->u32Gen) && (DM_TRUE == pstS->bCancellingTurn))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf_acp__has_other_slot_with_sess(dm_in const bf_acp_slot_st *pstSlot)
{
  uint32 u32I = 0u;

  if ((NULL == pstSlot) || ('\0' == pstSlot->acNativeSessID[0]))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstO = &g_stAcpMgr.astSlots[u32I];
    if ((pstO == pstSlot) || (DM_TRUE != pstO->bUsed))
    {
      continue;
    }
    if ((pstO->i64ProjID == pstSlot->i64ProjID) && (pstO->i64BotID == pstSlot->i64BotID) &&
        (0 == strcmp(pstO->acNativeSessID, pstSlot->acNativeSessID)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

static bool_t bf_acp__slot_is_lru_evictable(dm_in const bf_acp_slot_st *pstS)
{
  return ((DM_TRUE == pstS->bUsed) && (BF_ACP_ST_READY == pstS->eState) &&
          (0u == pstS->u32ActiveTurns) && (DM_FALSE == pstS->bCancellingTurn) &&
          (DM_FALSE == pstS->bAsyncStreamActive) && (DM_FALSE == pstS->bAsyncSubagentArmed) &&
          (DM_FALSE == bf_acp__slot_has_active_runner(pstS->u32SlotID)))
             ? DM_TRUE
             : DM_FALSE;
}

static bool_t bf_acp__slot_is_older(dm_in const bf_acp_slot_st *pstCand,
                                    dm_in const bf_acp_slot_st *pstBest)
{
  if (NULL == pstBest)
  {
    return DM_TRUE;
  }
  if (pstCand->u64LastActiveMonoMs < pstBest->u64LastActiveMonoMs)
  {
    return DM_TRUE;
  }
  if ((pstCand->u64LastActiveMonoMs == pstBest->u64LastActiveMonoMs) &&
      (pstCand->u32Gen < pstBest->u32Gen))
  {
    return DM_TRUE;
  }
  return DM_FALSE;
}

bf_acp_slot_st *bf_acp__pool_evict_lru_idle_slot(void)
{
  bf_acp_slot_st *pstVictim = NULL;
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE == bf_acp__slot_is_lru_evictable(pstS)) &&
        (DM_TRUE == bf_acp__slot_is_older(pstS, pstVictim)))
    {
      pstVictim = pstS;
    }
  }
  if (NULL == pstVictim)
  {
    return NULL;
  }
  BF_DFX_INFO_RL(&g_stPoolLruEvictRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                 (&(bf_dfx_ctx_st){.pcOp = "POOL_LRU_EVICT",
                                   .i64ConvID = pstVictim->i64ConvID,
                                   .i64BotID = pstVictim->i64BotID,
                                   .u32SlotID = pstVictim->u32SlotID}),
                 NULL);
  bf_acp__proc_detach_slot(pstVictim, DM_TRUE);
  bf_acp__slot_release_resources_ex(pstVictim, DM_FALSE);
  return pstVictim;
}

static uint32 bf_acp__proc_count_evictable_slots(dm_in const bf_acp_proc_st *pstProc,
                                                 dm_out bf_acp_slot_st **ppstOldestOut)
{
  uint32 u32Cnt = 0u;
  uint32 u32S = 0u;
  bf_acp_slot_st *pstOldest = NULL;

  for (u32S = 0u; u32S < BF_ACP_SLOT_MAX; u32S++)
  {
    bf_acp_slot_st *pstSlot = &g_stAcpMgr.astSlots[u32S];
    if ((pstSlot->u32ProcID != pstProc->u32ProcID) || (pstSlot->u32ProcGen != pstProc->u32Gen) ||
        (DM_FALSE == bf_acp__slot_is_lru_evictable(pstSlot)))
    {
      continue;
    }
    u32Cnt++;
    if (DM_TRUE == bf_acp__slot_is_older(pstSlot, pstOldest))
    {
      pstOldest = pstSlot;
    }
  }
  if (NULL != ppstOldestOut)
  {
    *ppstOldestOut = pstOldest;
  }
  return u32Cnt;
}

static void bf_acp__proc_evict_n_lru_slots(dm_io bf_acp_proc_st *pstProc, dm_in uint32 u32NeedEvict,
                                           dm_in int64 i64OwnerProjID)
{
  uint32 u32K = 0u;

  for (u32K = 0u; u32K < u32NeedEvict; u32K++)
  {
    bf_acp_slot_st *pstVictim = NULL;
    if ((0u == bf_acp__proc_count_evictable_slots(pstProc, &pstVictim)) || (NULL == pstVictim))
    {
      break;
    }
    BF_DFX_INFO_RL(&g_stProcLruEvictRlBkt, BF_DFX_RL_DEFAULT_WIN_MS, 3u,
                   (&(bf_dfx_ctx_st){.pcOp = "PROC_LRU_EVICT", .u32SlotID = pstVictim->u32SlotID}),
                   "proc=%u owner=%lld", (unsigned)pstProc->u32ProcID, (long long)i64OwnerProjID);
    bf_acp__proc_detach_slot(pstVictim, DM_TRUE);
    bf_acp__slot_release_resources_ex(pstVictim, DM_FALSE);
  }
}

bf_acp_proc_st *bf_acp__proc_acquire_via_lru(dm_in const char *pcVendor, dm_in const char *pcEnvFp,
                                             dm_in bool_t bProcSkip, dm_in const char *pcLaunchFp,
                                             dm_in int64 i64OwnerProjID, dm_in uint32 u32MuxLim)
{
  bf_acp_proc_st *pstBestProc = NULL;
  bf_acp_slot_st *pstBestOldest = NULL;
  uint32 u32BestNeed = 1u;
  bool_t bGlobalPool = bf_vendor_harness_uses_global_pool(pcVendor);
  uint32 u32P = 0u;

  for (u32P = 0u; u32P < BF_ACP_PROC_MAX; u32P++)
  {
    bf_acp_proc_st *pstCand = &g_stAcpMgr.astProcs[u32P];
    bf_acp_slot_st *pstCandOldest = NULL;
    uint32 u32NeedEvict = 1u;
    uint32 u32Evictable = 0u;
    if ((DM_TRUE != pstCand->bUsed) || (DM_TRUE != pstCand->bSharedMux) ||
        (BF_ACP_ST_READY != pstCand->eState) ||
        ((DM_FALSE == bGlobalPool) && (pstCand->i64OwnerProjID != i64OwnerProjID)) ||
        (pstCand->u32AttachedSlots < u32MuxLim) || (DM_TRUE == pstCand->bWriteCongested) ||
        (DM_TRUE == pstCand->bDraining) ||
        ((DM_FALSE == bGlobalPool) && (DM_TRUE == bf_acp__proc_has_cancelling_slot(pstCand))))
    {
      continue;
    }
    if ((0 != strcmp(pstCand->acVendor, pcVendor)) || (0 != strcmp(pstCand->acEnvFp, pcEnvFp)) ||
        (pstCand->bSkipPerms != bProcSkip) || (0 != strcmp(pstCand->acLaunchFp, pcLaunchFp)))
    {
      continue;
    }
    if (DM_TRUE == bGlobalPool)
    {
      u32NeedEvict = (pstCand->u32AttachedSlots >= u32MuxLim)
                         ? (pstCand->u32AttachedSlots - u32MuxLim + 1u)
                         : 0u;
      if (0u == u32NeedEvict)
      {
        continue;
      }
    }
    u32Evictable = bf_acp__proc_count_evictable_slots(pstCand, &pstCandOldest);
    if ((u32Evictable < u32NeedEvict) || (NULL == pstCandOldest))
    {
      continue;
    }
    if (DM_TRUE == bf_acp__slot_is_older(pstCandOldest, pstBestOldest))
    {
      pstBestOldest = pstCandOldest;
      pstBestProc = pstCand;
      u32BestNeed = u32NeedEvict;
    }
  }
  if ((NULL == pstBestProc) || (NULL == pstBestOldest))
  {
    return NULL;
  }
  if ((DM_TRUE == pstBestProc->bRealProc) && (BF_PROC_H_INVALID != pstBestProc->hProc))
  {
    if (DM_OK != proc_hold(pstBestProc->hProc))
    {
      return NULL;
    }
  }
  bf_acp__proc_evict_n_lru_slots(pstBestProc, u32BestNeed, i64OwnerProjID);
  pstBestProc->u32AttachedSlots++;
  pstBestProc->u64LastActiveMonoMs = (uint64)bf_now_mono_ms();
  return pstBestProc;
}

static bool_t bf_acp__proc_calc_idle_last(dm_in const bf_acp_proc_st *pstP,
                                          dm_out uint64 *pu64LastOut)
{
  uint64 u64EffLast = pstP->u64LastActiveMonoMs;
  uint32 u32S = 0u;

  for (u32S = 0u; u32S < BF_ACP_SLOT_MAX; u32S++)
  {
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32S];
    if ((DM_TRUE != pstS->bUsed) || (pstS->u32ProcID != pstP->u32ProcID) ||
        (pstS->u32ProcGen != pstP->u32Gen))
    {
      continue;
    }
    if ((pstS->u32ActiveTurns > 0u) || (DM_TRUE == pstS->bCancellingTurn) ||
        (BF_ACP_ST_HANDSHAKING == pstS->eState) || (BF_ACP_ST_STARTING == pstS->eState) ||
        (DM_TRUE == bf_acp__slot_has_active_runner(pstS->u32SlotID)))
    {
      return DM_FALSE;
    }
    if (pstS->u64LastActiveMonoMs > u64EffLast)
    {
      u64EffLast = pstS->u64LastActiveMonoMs;
    }
  }
  *pu64LastOut = u64EffLast;
  return DM_TRUE;
}

static uint32 bf_acp__slots_sweep_idle(dm_in uint64 u64NowMonoMs)
{
  uint32 u32I = 0u;
  uint32 u32Swept = 0u;
  uint64 u64SlotIdleMs = (uint64)BF_ACP_DEFAULT_SLOT_IDLE_SEC * 1000ull;

  if (0u == u64SlotIdleMs)
  {
    return 0u;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    uint64 u64Idle = 0u;
    bf_acp_vendor_caps_st stVCaps;
    if ((DM_TRUE != pstS->bUsed) || (BF_ACP_ST_READY != pstS->eState) ||
        (pstS->u32ActiveTurns > 0u) || (DM_TRUE == pstS->bCancellingTurn) ||
        (DM_TRUE == pstS->bAsyncStreamActive) ||
        (DM_TRUE == bf_acp__slot_has_active_runner(pstS->u32SlotID)))
    {
      continue;
    }
    if ((0u == pstS->u64LastActiveMonoMs) || (u64NowMonoMs < pstS->u64LastActiveMonoMs))
    {
      continue;
    }
    u64Idle = u64NowMonoMs - pstS->u64LastActiveMonoMs;
    if (u64Idle < u64SlotIdleMs)
    {
      continue;
    }
    if ((DM_TRUE == pstS->bAsyncSubagentArmed) && (u64Idle < BF_ACP_ASYNC_ARMED_MAX_IDLE_MS))
    {
      continue;
    }
    memset(&stVCaps, 0, sizeof(stVCaps));
    (void)bf_acp_vendor_mux_caps_get(pstS->acVendor, &stVCaps);
    BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "SLOT_IDLE_SWEEP",
                                   .i64BotID = pstS->i64BotID,
                                   .u32SlotID = pstS->u32SlotID}),
                 "idle_sec=%u", (unsigned)BF_ACP_DEFAULT_SLOT_IDLE_SEC);
    {
      bf_acp_proc_st *pstOwnerP = bf_acp__slot_proc(pstS);
      uint64 u64SavedLast = (NULL != pstOwnerP) ? pstOwnerP->u64LastActiveMonoMs : 0u;
      if ('\0' != pstS->acNativeSessID[0])
      {
        bf_acp__persist_session_ref(pstS);
      }
      bf_acp__proc_detach_slot(pstS, stVCaps.bSupportsSessionClose);
      if ((NULL != pstOwnerP) && (DM_TRUE == pstOwnerP->bUsed) && (u64SavedLast > 0u))
      {
        pstOwnerP->u64LastActiveMonoMs = u64SavedLast;
      }
    }
    bf_acp__slot_release_resources_ex(pstS, DM_FALSE);
    u32Swept++;
  }
  return u32Swept;
}

uint32 bf_acp__procs_sweep_idle(dm_in uint64 u64NowMonoMs)
{
  uint32 u32I = 0u;
  uint32 u32Stopped = 0u;
  uint64 u64IdleMs = 0u;

  u32Stopped += bf_acp__slots_sweep_idle(u64NowMonoMs);
  /* BF-644 v2.1 P2-1: 低峰缩容与已排空 draining 进程收尾先于 u32IdleCloseSec==0 早退 */
  u32Stopped += bf_acp__shard_sweep_scale_down(u64NowMonoMs);
  if (0u == g_stAcpMgr.stCfg.u32IdleCloseSec)
  {
    bf_acp__sweep_timer_sync();
    return u32Stopped;
  }
  u64IdleMs = (uint64)g_stAcpMgr.stCfg.u32IdleCloseSec * 1000ull;
  for (u32I = 0u; u32I < BF_ACP_PROC_MAX; u32I++)
  {
    bf_acp_proc_st *pstP = &g_stAcpMgr.astProcs[u32I];
    bf_acp_vendor_caps_st stVCaps;
    uint64 u64EffLast = 0u;
    uint32 u32S = 0u;
    if ((DM_TRUE != pstP->bUsed) || (BF_ACP_ST_READY != pstP->eState) ||
        (pstP->u32ActiveTurns > 0u) || (DM_TRUE == bf_acp__proc_is_primary(pstP)) ||
        (DM_TRUE != bf_acp__proc_calc_idle_last(pstP, &u64EffLast)))
    {
      continue;
    }
    if ((u64NowMonoMs < u64EffLast) || ((u64NowMonoMs - u64EffLast) < u64IdleMs))
    {
      continue;
    }
    memset(&stVCaps, 0, sizeof(stVCaps));
    (void)bf_acp_vendor_mux_caps_get(pstP->acVendor, &stVCaps);
    for (u32S = 0u; u32S < BF_ACP_SLOT_MAX; u32S++)
    {
      bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32S];
      if ((DM_TRUE == pstS->bUsed) && (pstS->u32ProcID == pstP->u32ProcID) &&
          (pstS->u32ProcGen == pstP->u32Gen))
      {
        if ('\0' != pstS->acNativeSessID[0])
        {
          bf_acp__persist_session_ref(pstS);
        }
        bf_acp__proc_detach_slot(pstS, stVCaps.bSupportsSessionClose);
        bf_acp__slot_release_resources_ex(pstS, DM_FALSE);
      }
    }
    if ((DM_TRUE == pstP->bUsed) && (BF_ACP_ST_STOPPING != pstP->eState))
    {
      (void)bf_acp__proc_stop(pstP);
    }
    if ((DM_FALSE == pstP->bUsed) || (BF_ACP_ST_STOPPING == pstP->eState))
    {
      u32Stopped++;
      BF_DFX_DEBUG((&(bf_dfx_ctx_st){.pcOp = "PROC_IDLE_SWEEP"}),
                   "proc=%u vendor=%s mode=%s idle_sec=%u", (unsigned)pstP->u32ProcID,
                   pstP->acVendor, (DM_TRUE == pstP->bSharedMux) ? "overflow" : "dedicated",
                   (unsigned)g_stAcpMgr.stCfg.u32IdleCloseSec);
    }
  }
  bf_acp__sweep_timer_sync();
  return u32Stopped;
}

bf_acp_proc_st *bf_acp__proc_by_id(dm_in uint32 u32ProcID)
{
  if ((0u == u32ProcID) || (u32ProcID > BF_ACP_PROC_MAX) ||
      (DM_TRUE != g_stAcpMgr.astProcs[u32ProcID - 1u].bUsed))
  {
    return NULL;
  }
  return &g_stAcpMgr.astProcs[u32ProcID - 1u];
}

bf_acp_proc_st *bf_acp__slot_proc(dm_in const bf_acp_slot_st *pstSlot)
{
  bf_acp_proc_st *pstProc = NULL;

  if ((NULL == pstSlot) || (0u == pstSlot->u32ProcID))
  {
    return NULL;
  }
  pstProc = bf_acp__proc_by_id(pstSlot->u32ProcID);
  return ((NULL != pstProc) && (pstProc->u32Gen == pstSlot->u32ProcGen)) ? pstProc : NULL;
}

bf_acp_slot_st *bf_acp__slot_by_id(dm_in uint32 u32SlotID)
{
  if ((0u == u32SlotID) || (u32SlotID > BF_ACP_SLOT_MAX) ||
      (DM_TRUE != g_stAcpMgr.astSlots[u32SlotID - 1u].bUsed))
  {
    return NULL;
  }
  return &g_stAcpMgr.astSlots[u32SlotID - 1u];
}

bool_t bf_acp__proc_has_other_slot_with_sess(dm_in const bf_acp_slot_st *pstSlot)
{
  uint32 u32I = 0u;

  if ((NULL == pstSlot) || ('\0' == pstSlot->acNativeSessID[0]))
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstO = &g_stAcpMgr.astSlots[u32I];
    if ((pstO == pstSlot) || (DM_TRUE != pstO->bUsed))
    {
      continue;
    }
    if ((pstO->u32ProcID == pstSlot->u32ProcID) && (pstO->u32ProcGen == pstSlot->u32ProcGen) &&
        (0 == strcmp(pstO->acNativeSessID, pstSlot->acNativeSessID)))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

bool_t bf_acp__has_cancelling_slot(dm_in int64 i64BotID, dm_in int64 i64ConvID,
                                   dm_in const char *pcSessIDOpt)
{
  uint32 u32I = 0u;

  if (DM_TRUE != g_stAcpMgr.bInited)
  {
    return DM_FALSE;
  }
  for (u32I = 0u; u32I < BF_ACP_SLOT_MAX; u32I++)
  {
    const bf_acp_slot_st *pstS = &g_stAcpMgr.astSlots[u32I];
    if ((DM_TRUE != pstS->bUsed) || (DM_TRUE != pstS->bCancellingTurn))
    {
      continue;
    }
    if ((NULL != pcSessIDOpt) && ('\0' != pcSessIDOpt[0]) && ('\0' != pstS->acNativeSessID[0]) &&
        (0 == strcmp(pstS->acNativeSessID, pcSessIDOpt)))
    {
      return DM_TRUE;
    }
    if ((i64BotID > 0) && (pstS->i64BotID == i64BotID) &&
        ((i64ConvID <= 0) || (pstS->i64ConvID == i64ConvID)))
    {
      return DM_TRUE;
    }
    if ((i64BotID <= 0) && (i64ConvID > 0) && (pstS->i64ConvID == i64ConvID))
    {
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

void bf_acp__slot_append_req_extra_dirs(dm_io bf_acp_slot_st *pstSlot,
                                        dm_in const bf_acp_spawn_req_st *pstReq)
{
  uint32 u32I = 0u;

  bf_acp__append_managed_attach_roots(pstSlot->acCwd, pstSlot->aacExtraDirs,
                                      &pstSlot->u32ExtraDirCount, BF_ACP_EXTRA_DIRS_MAX);
  if ((NULL == pstReq->ppcExtraDirs) || (0u == pstReq->u32ExtraDirCount))
  {
    return;
  }
  for (u32I = 0u;
       (u32I < pstReq->u32ExtraDirCount) && (pstSlot->u32ExtraDirCount < BF_ACP_EXTRA_DIRS_MAX);
       u32I++)
  {
    const char *pcDir = pstReq->ppcExtraDirs[u32I];
    uint32 u32K = 0u;
    bool_t bCovered = DM_FALSE;
    if ((NULL == pcDir) || ('\0' == pcDir[0]) ||
        (DM_TRUE == bf_acp__path_has_dotdot_segment(pcDir)))
    {
      continue;
    }
    if (('\0' != pstSlot->acCwd[0]) &&
        (DM_TRUE == bf_acp__path_is_same_or_under(pstSlot->acCwd, pcDir)))
    {
      continue;
    }
    for (u32K = 0u; u32K < pstSlot->u32ExtraDirCount; u32K++)
    {
      if (DM_TRUE == bf_acp__path_is_same_or_under(pstSlot->aacExtraDirs[u32K], pcDir))
      {
        bCovered = DM_TRUE;
        break;
      }
    }
    if (DM_FALSE == bCovered)
    {
      bf_acp__copy_str(pstSlot->aacExtraDirs[pstSlot->u32ExtraDirCount],
                       sizeof(pstSlot->aacExtraDirs[0]), pcDir);
      pstSlot->u32ExtraDirCount++;
    }
  }
}
