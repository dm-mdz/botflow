/**
 ******************************************************************************
 * @file    bf_api_acp_handoff_ctx.h
 * @brief   BF-690 MemKernel Boundary-Only Seamless Handoff Context Composer:
 *          - Strictly 0 bytes injected on same-session turns (100% Prompt Cache
 *            prefix preservation);
 *          - Injects [STATE_CAPSULE] + U>T>A delta ONLY at 3 exact boundaries:
 *            (1) first arrival on new (device_id, vendor),
 *            (2) switch-back to existing native_sess_id with away conv_seq gap,
 *            (3) watermark shift (92% x 2 turns or native compaction cap).
 ******************************************************************************
 */
#ifndef BF_API_ACP_HANDOFF_CTX_H
#define BF_API_ACP_HANDOFF_CTX_H

#include "biz/chat/bf_biz_chat_state_slot.h"

#include <dm/errno.h>
#include <dm/type.h>

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

typedef enum bf_acp_handoff_boundary
{
  BF_ACP_BND_NONE = 0,
  BF_ACP_BND_FIRST_ARRIVAL = 1,
  BF_ACP_BND_SWITCH_BACK = 2,
  BF_ACP_BND_WATERMARK_SHIFT = 3
} bf_acp_handoff_boundary_et;

typedef struct bf_acp_handoff_ctx_req
{
  const char *pcLastSessionKey;
  const char *pcCurrSessionKey;
  bool_t bSessionFound;
  bool_t bWatermarkShift;
  int64 i64LastSeenConvSeq;
  int64 i64LatestConvSeq;
  const char *pcStateCapsuleOpt;
  const char *pcAwayDeltaOpt;
  const char *pcHandoffSheetOpt;
} bf_acp_handoff_ctx_req_st;

typedef struct bf_acp_handoff_ctx_res
{
  bf_acp_handoff_boundary_et eBoundary;
  char *pcComposed; /* NULL and uComposedLen==0 when eBoundary==BF_ACP_BND_NONE */
  size_t uComposedLen;
} bf_acp_handoff_ctx_res_st;

/**
 * @brief Format canonical session identity key "<bot_id>:<device_id>:<vendor>:<native_sess_id>".
 */
int bf_acp_handoff_ctx_format_session_key(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                                          dm_in const char *pcVendor,
                                          dm_in const char *pcNativeSessID, dm_out char *pcOut,
                                          dm_in size_t uCap);

/**
 * @brief Classify whether a turn crosses one of the 3 MemKernel handoff boundaries.
 */
bf_acp_handoff_boundary_et
bf_acp_handoff_ctx_detect_boundary(dm_in const bf_acp_handoff_ctx_req_st *pstReq);

/**
 * @brief Compose boundary-only handoff context. Guarantees 0 bytes & 0 allocations
 *        when same session has no away gap (Prompt Cache safe).
 */
int bf_acp_handoff_ctx_compose(dm_in const bf_acp_handoff_ctx_req_st *pstReq,
                               dm_out bf_acp_handoff_ctx_res_st *pstOut);

/**
 * @brief Release pcComposed allocated by bf_acp_handoff_ctx_compose.
 */
void bf_acp_handoff_ctx_free_res(dm_io bf_acp_handoff_ctx_res_st *pstRes);

/**
 * @brief Persist monotonic last_seen_conv_seq for (bot_id, device_id, vendor).
 */
int bf_acp_handoff_ctx_on_turn_committed(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                                         dm_in const char *pcVendor, dm_in int64 i64ConvSeq);

/**
 * @brief Record/overwrite a canonical MemKernel state slot asynchronously.
 */
int bf_acp_handoff_ctx_record_slot(dm_in int64 i64ConvID, dm_in const char *pcSlotKey,
                                   dm_in uint8 u8TrustRing, dm_in const char *pcContent,
                                   dm_in int64 i64UpdatedSeq);

#ifdef __cplusplus
}
#endif

#endif /* BF_API_ACP_HANDOFF_CTX_H */
