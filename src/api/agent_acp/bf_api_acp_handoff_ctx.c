/**
 ******************************************************************************
 * @file    bf_api_acp_handoff_ctx.c
 * @brief   BF-690 MemKernel Boundary-Only Seamless Handoff Context Composer:
 *          Zero-mutation same-session prefix invariant (0B injected), plus
 *          bounded [STATE_CAPSULE] (<=4096B) & [AWAY_DELTA] (<=6144B) composer
 *          strictly at First Arrival, Switch-Back Gap, or Watermark Shift.
 ******************************************************************************
 */

#define DM_LOG_MOD "api.acp.handoff_ctx"

#include "bf_api_acp_handoff_ctx.h"
#include "bf_api_acp_priv.h"

#include <stdio.h>
#include <string.h>

#define BF_HANDOFF_SHEET_MAX_BYTES 4096u

static size_t bf_hctx__utf8_clamp(dm_in const char *pcStr, dm_in size_t uMaxBytes)
{
  const uint8 *pu = (const uint8 *)pcStr;
  size_t uLen = 0u;
  size_t uI = 0u;
  size_t uLastGood = 0u;

  if ((NULL == pcStr) || (0u == uMaxBytes))
  {
    return 0u;
  }
  uLen = strlen(pcStr);
  if (uLen <= uMaxBytes)
  {
    return uLen;
  }
  while (uI < uMaxBytes)
  {
    uint8 b0 = pu[uI];
    size_t uNeed = 1u;
    if (b0 <= 0x7Fu)
    {
      uNeed = 1u;
    }
    else if ((b0 >= 0xC2u) && (b0 <= 0xDFu))
    {
      uNeed = 2u;
    }
    else if ((b0 >= 0xE0u) && (b0 <= 0xEFu))
    {
      uNeed = 3u;
    }
    else if ((b0 >= 0xF0u) && (b0 <= 0xF4u))
    {
      uNeed = 4u;
    }
    else
    {
      break;
    }
    if ((uI + uNeed) > uMaxBytes)
    {
      break;
    }
    uI += uNeed;
    uLastGood = uI;
  }
  return uLastGood;
}

int bf_acp_handoff_ctx_format_session_key(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                                          dm_in const char *pcVendor,
                                          dm_in const char *pcNativeSessID, dm_out char *pcOut,
                                          dm_in size_t uCap)
{
  int iN = 0;

  if ((i64BotID <= 0) || (NULL == pcOut) || (0u == uCap))
  {
    return DM_INVALID;
  }
  iN = snprintf(pcOut, uCap, "%lld:%s:%s:%s", (long long)i64BotID,
                ((NULL != pcDeviceID) && ('\0' != pcDeviceID[0])) ? pcDeviceID : "local",
                ((NULL != pcVendor) && ('\0' != pcVendor[0])) ? pcVendor : "unknown",
                (NULL != pcNativeSessID) ? pcNativeSessID : "");
  if ((iN <= 0) || ((size_t)iN >= uCap))
  {
    pcOut[0] = '\0';
    return DM_OVERFLOW;
  }
  return DM_OK;
}

bf_acp_handoff_boundary_et
bf_acp_handoff_ctx_detect_boundary(dm_in const bf_acp_handoff_ctx_req_st *pstReq)
{
  bool_t bSameKey = DM_FALSE;

  if (NULL == pstReq)
  {
    return BF_ACP_BND_NONE;
  }
  if (DM_TRUE == pstReq->bWatermarkShift)
  {
    return BF_ACP_BND_WATERMARK_SHIFT;
  }
  if (DM_FALSE == pstReq->bSessionFound)
  {
    return (pstReq->i64LatestConvSeq > 0) ? BF_ACP_BND_FIRST_ARRIVAL : BF_ACP_BND_NONE;
  }
  bSameKey = ((NULL != pstReq->pcLastSessionKey) && (NULL != pstReq->pcCurrSessionKey) &&
              ('\0' != pstReq->pcLastSessionKey[0]) &&
              (0 == strcmp(pstReq->pcLastSessionKey, pstReq->pcCurrSessionKey)))
                 ? DM_TRUE
                 : DM_FALSE;
  /* Zero-mutation same-session prefix invariant: 0 bytes when no away gap. */
  if ((DM_TRUE == bSameKey) && (pstReq->i64LatestConvSeq <= pstReq->i64LastSeenConvSeq))
  {
    return BF_ACP_BND_NONE;
  }
  if (pstReq->i64LatestConvSeq > pstReq->i64LastSeenConvSeq)
  {
    return BF_ACP_BND_SWITCH_BACK;
  }
  return BF_ACP_BND_NONE;
}

static int bf_hctx__append_section(dm_io char **ppcBuf, dm_io size_t *puLen, dm_io size_t *puCap,
                                   dm_in const char *pcHdrOpt, dm_in const char *pcBody,
                                   dm_in size_t uMaxBodyBytes)
{
  size_t uBodyLen = 0u;
  int iRc = DM_OK;

  if ((NULL == pcBody) || ('\0' == pcBody[0]))
  {
    return DM_OK;
  }
  uBodyLen = bf_hctx__utf8_clamp(pcBody, uMaxBodyBytes);
  if (0u == uBodyLen)
  {
    return DM_OK;
  }
  if (*puLen > 0u)
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "\n");
  }
  if ((DM_OK == iRc) && (NULL != pcHdrOpt) && ('\0' != pcHdrOpt[0]))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, pcHdrOpt);
  }
  if (DM_OK == iRc)
  {
    iRc = bf_acp__sb_append(ppcBuf, puLen, puCap, pcBody, uBodyLen);
  }
  if ((DM_OK == iRc) && ('\n' != pcBody[uBodyLen - 1u]))
  {
    iRc = bf_acp__sb_append_cstr(ppcBuf, puLen, puCap, "\n");
  }
  return iRc;
}

int bf_acp_handoff_ctx_compose(dm_in const bf_acp_handoff_ctx_req_st *pstReq,
                               dm_out bf_acp_handoff_ctx_res_st *pstOut)
{
  bf_acp_handoff_boundary_et eBnd = BF_ACP_BND_NONE;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acBanner[160];
  bool_t bHasPayload = DM_FALSE;
  int iRc = DM_OK;

  if ((NULL == pstReq) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  eBnd = bf_acp_handoff_ctx_detect_boundary(pstReq);
  pstOut->eBoundary = eBnd;
  if (BF_ACP_BND_NONE == eBnd)
  {
    return DM_OK;
  }

  bHasPayload = (((NULL != pstReq->pcStateCapsuleOpt) && ('\0' != pstReq->pcStateCapsuleOpt[0])) ||
                 ((NULL != pstReq->pcAwayDeltaOpt) && ('\0' != pstReq->pcAwayDeltaOpt[0])) ||
                 ((BF_ACP_BND_WATERMARK_SHIFT == eBnd) && (NULL != pstReq->pcHandoffSheetOpt) &&
                  ('\0' != pstReq->pcHandoffSheetOpt[0])))
                    ? DM_TRUE
                    : DM_FALSE;
  if (DM_FALSE == bHasPayload)
  {
    return DM_OK;
  }

  if (BF_ACP_BND_FIRST_ARRIVAL == eBnd)
  {
    (void)snprintf(acBanner, sizeof(acBanner),
                   "[HANDOFF_BOUNDARY kind=first_arrival latest=%lld]\n",
                   (long long)pstReq->i64LatestConvSeq);
  }
  else if (BF_ACP_BND_SWITCH_BACK == eBnd)
  {
    (void)snprintf(
        acBanner, sizeof(acBanner), "[HANDOFF_BOUNDARY kind=switch_back seq=%lld..%lld]\n",
        (long long)(pstReq->i64LastSeenConvSeq + 1), (long long)pstReq->i64LatestConvSeq);
  }
  else
  {
    (void)snprintf(acBanner, sizeof(acBanner), "[HANDOFF_BOUNDARY kind=watermark_shift]\n");
  }

  iRc = bf_acp__sb_append_cstr(&pcBuf, &uLen, &uCap, acBanner);
  if (DM_OK == iRc)
  {
    iRc = bf_hctx__append_section(&pcBuf, &uLen, &uCap, NULL, pstReq->pcStateCapsuleOpt,
                                  BF_STATE_CAPSULE_MAX_BYTES);
  }
  if ((DM_OK == iRc) && (BF_ACP_BND_WATERMARK_SHIFT == eBnd) &&
      (NULL != pstReq->pcHandoffSheetOpt) && ('\0' != pstReq->pcHandoffSheetOpt[0]))
  {
    iRc = bf_hctx__append_section(&pcBuf, &uLen, &uCap, "[HANDOFF_SHEET]\n",
                                  pstReq->pcHandoffSheetOpt, BF_HANDOFF_SHEET_MAX_BYTES);
  }
  else if (DM_OK == iRc)
  {
    const char *pcDeltaHdr =
        (BF_ACP_BND_SWITCH_BACK == eBnd) ? "[AWAY_DELTA]\n" : "[HISTORY_DELTA]\n";
    iRc = bf_hctx__append_section(&pcBuf, &uLen, &uCap, pcDeltaHdr, pstReq->pcAwayDeltaOpt,
                                  BF_STATE_DELTA_MAX_BYTES);
  }
  if (DM_OK != iRc)
  {
    if (NULL != pcBuf)
    {
      dm_free_tag(pcBuf);
    }
    return iRc;
  }
  pstOut->pcComposed = pcBuf;
  pstOut->uComposedLen = uLen;
  return DM_OK;
}

void bf_acp_handoff_ctx_free_res(dm_io bf_acp_handoff_ctx_res_st *pstRes)
{
  if (NULL == pstRes)
  {
    return;
  }
  if (NULL != pstRes->pcComposed)
  {
    dm_free_tag(pstRes->pcComposed);
    pstRes->pcComposed = NULL;
  }
  pstRes->uComposedLen = 0u;
}

int bf_acp_handoff_ctx_on_turn_committed(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                                         dm_in const char *pcVendor, dm_in int64 i64ConvSeq)
{
  if ((i64BotID <= 0) || (NULL == pcVendor) || ('\0' == pcVendor[0]) || (i64ConvSeq <= 0))
  {
    return DM_INVALID;
  }
  return bf_chat_session_update_seen_seq(i64BotID, pcDeviceID, pcVendor, i64ConvSeq, NULL, NULL);
}

int bf_acp_handoff_ctx_record_slot(dm_in int64 i64ConvID, dm_in const char *pcSlotKey,
                                   dm_in uint8 u8TrustRing, dm_in const char *pcContent,
                                   dm_in int64 i64UpdatedSeq)
{
  bf_chat_state_slot_st stSlot;

  if ((i64ConvID <= 0) || (DM_FALSE == bf_chat_state_slot_key_valid(pcSlotKey)) ||
      (NULL == pcContent))
  {
    return DM_INVALID;
  }
  memset(&stSlot, 0, sizeof(stSlot));
  stSlot.i64ConvID = i64ConvID;
  bf_acp__copy_str(stSlot.acSlotKey, sizeof(stSlot.acSlotKey), pcSlotKey);
  stSlot.u8TrustRing = u8TrustRing;
  bf_acp__copy_str(stSlot.acContent, sizeof(stSlot.acContent), pcContent);
  stSlot.i64UpdatedSeq = i64UpdatedSeq;
  stSlot.i64UpdatedMs = bf_now_utc_ms();
  return bf_chat_state_slot_upsert(&stSlot, NULL, NULL);
}
