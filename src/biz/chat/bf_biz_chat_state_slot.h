/**
 ******************************************************************************
 * @file    bf_biz_chat_state_slot.h
 * @brief   BF-690 MemKernel Trust-Tiered State-Slot Capsule & U>T>A Delta Builder:
 *          - Fixed-budget <=4096B overwrite-in-place state slots per conv
 *            (goal, redlines, decisions, rejected_paths, checkpoint);
 *          - Trust-Ring U > T > A prioritized delta builder (<=6144B: U=60%,
 *            T=25%, A=15%);
 *          - Idempotent SQLite Migration #14 (chat_state_slot table +
 *            chat_session_ref.last_seen_conv_seq column).
 ******************************************************************************
 */
#ifndef BF_BIZ_CHAT_STATE_SLOT_H
#define BF_BIZ_CHAT_STATE_SLOT_H

#include "biz/chat/bf_biz_chat.h"

#include <dm/db.h>
#include <dm/errno.h>
#include <dm/type.h>

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_STATE_RING_A 1u
#define BF_STATE_RING_T 2u
#define BF_STATE_RING_U 3u

#define BF_STATE_CAPSULE_MAX_BYTES 4096u
#define BF_STATE_DELTA_MAX_BYTES 6144u
#define BF_STATE_SLOT_KEY_CAP 32u
#define BF_STATE_SLOT_CONTENT_CAP 1024u

#define BF_STATE_DELTA_PCT_U 60u
#define BF_STATE_DELTA_PCT_T 25u
#define BF_STATE_DELTA_PCT_A 15u

typedef struct bf_chat_state_slot
{
  int64 i64ConvID;
  char acSlotKey[BF_STATE_SLOT_KEY_CAP];
  uint8 u8TrustRing;
  char acContent[BF_STATE_SLOT_CONTENT_CAP];
  int64 i64UpdatedSeq;
  int64 i64UpdatedMs;
} bf_chat_state_slot_st;

typedef struct bf_chat_trust_msg
{
  int64 i64ConvSeq;
  uint8 u8TrustRing;
  const char *pcSenderTag;
  const char *pcBody;
} bf_chat_trust_msg_st;

/**
 * @brief Idempotent Migration #14: create chat_state_slot table and add
 *        chat_session_ref.last_seen_conv_seq column if absent.
 */
int bf_chat_state_slot_migrate_v14_init(dm_in dm_db_st *pstDb);

/**
 * @brief Validate canonical overwrite slot key
 *        ("goal"|"redlines"|"decisions"|"rejected_paths"|"checkpoint").
 */
bool_t bf_chat_state_slot_key_valid(dm_in const char *pcSlotKey);

/**
 * @brief Classify message sender/kind into Trust-Ring U (3) > T (2) > A (1).
 */
uint8 bf_chat_state_slot_classify_ring(dm_in const char *pcSenderType, dm_in const char *pcMsgKind);

/**
 * @brief Upsert one canonical state slot on DB thread (overwrite-in-place,
 *        UTF-8 safe clamped so total 5-slot capsule never exceeds 4096B).
 */
int bf_chat_state_slot_upsert_db(dm_in dm_db_st *pstDb, dm_in const bf_chat_state_slot_st *pstSlot);

/**
 * @brief Async wrapper submitting bf_chat_state_slot_upsert_db to DM_LANE_DB.
 */
int bf_chat_state_slot_upsert(dm_in const bf_chat_state_slot_st *pstSlot,
                              dm_in bf_chat_rc_cb pfDone, dm_io void *pvUser);

/**
 * @brief Load and format fixed-budget [STATE_CAPSULE] (<=4096B) on DB thread.
 */
int bf_chat_state_slot_load_capsule_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                       dm_out char *pcOut, dm_in size_t uCap,
                                       dm_out size_t *puLenOut);

/**
 * @brief Pure deterministic U>T>A prioritized delta builder (<=6144B: U=60%, T=25%, A=15%).
 */
int bf_chat_state_slot_build_delta_from_msgs(dm_in const bf_chat_trust_msg_st *pastMsgs,
                                             dm_in uint32 u32Count, dm_in size_t uMaxBytes,
                                             dm_out char *pcOut, dm_in size_t uCap,
                                             dm_out size_t *puLenOut);

/**
 * @brief Query chat_msg with conv_seq > i64AfterConvSeq and build U>T>A delta on DB thread.
 */
int bf_chat_state_slot_build_away_delta_db(dm_in dm_db_st *pstDb, dm_in int64 i64ConvID,
                                           dm_in int64 i64AfterConvSeq, dm_in size_t uMaxBytes,
                                           dm_out char *pcOut, dm_in size_t uCap,
                                           dm_out size_t *puLenOut);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_CHAT_STATE_SLOT_H */
