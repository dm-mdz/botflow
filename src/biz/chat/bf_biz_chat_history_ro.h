/**
 ******************************************************************************
 * @file    bf_biz_chat_history_ro.h
 * @brief   BF-724 L3 全项目/全角色只读历史发现与分页读取公开契约。
 *          严格遵守 BF-ARCH-01/02/05：
 *          - 仅执行 SELECT，零写表、零唤醒、零修改 last_read_seq、零访问 chat_proj/sec_*；
 *          - 严格兼容 Migration #9 单 Session 架构（chat_session_ref 无 conv_id 列）。
 ******************************************************************************
 */
#ifndef BF_BIZ_CHAT_HISTORY_RO_H
#define BF_BIZ_CHAT_HISTORY_RO_H

#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_CHAT_RO_LIMIT_DEFAULT 20u
#define BF_CHAT_RO_LIMIT_MAX 50u
#define BF_CHAT_RO_CAND_CAP 20u
#define BF_CHAT_RO_MEMBER_CAP 32u
#define BF_CHAT_RO_SESS_CAP 16u
#define BF_CHAT_RO_QUERY_PROJ_CAP 64u

typedef enum bf_chat_ro_amb_kind
{
  BF_CHAT_RO_AMB_NONE = 0,
  BF_CHAT_RO_AMB_SESSION = 1,
  BF_CHAT_RO_AMB_BOT = 2
} bf_chat_ro_amb_kind_et;

typedef struct bf_chat_ro_conv_meta
{
  int64 i64ConvID;
  char acConvUID[64];
  int64 i64ProjID;
  char acKind[32];
  char acTitle[128];
  bool_t bDissolved;
  int64 i64LastSeq;
  int64 i64LastMsgMs;
} bf_chat_ro_conv_meta_st;

typedef struct bf_chat_ro_member
{
  int64 i64BotID;
  char acBotUID[64];
  char acName[128];
  char acRoleName[128];
  char acOrgRole[32];
  bool_t bEphemeral;
  int64 i64RetiredMs;
} bf_chat_ro_member_st;

typedef struct bf_chat_ro_session
{
  int64 i64BotID;
  char acDeviceID[64];
  char acVendor[32];
  char acSessionID[160];
  char acWatermarkZone[32];
  int64 i64UpdatedMs;
} bf_chat_ro_session_st;

typedef struct bf_chat_ro_discover_item
{
  bf_chat_ro_conv_meta_st stConv;
  bf_chat_ro_member_st astMembers[BF_CHAT_RO_MEMBER_CAP];
  uint32 u32MemberCount;
  bf_chat_ro_session_st astSessions[BF_CHAT_RO_SESS_CAP];
  uint32 u32SessionCount;
} bf_chat_ro_discover_item_st;

typedef struct bf_chat_ro_discover_req
{
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  const char *pcSessionID;
  const char *pcKind;
  bool_t bIncludeDissolved;
  bool_t bIncludeRetired;
  const char *pcQuery;
  const int64 *pi64QueryProjIDs;
  uint32 u32QueryProjCount;
  uint32 u32Limit;
  uint32 u32Offset;
} bf_chat_ro_discover_req_st;

typedef struct bf_chat_ro_discover_res
{
  bf_chat_ro_discover_item_st *pastItems;
  uint32 u32Count;
  bool_t bHasMore;
  uint32 u32NextOffset;
} bf_chat_ro_discover_res_st;

typedef struct bf_chat_ro_msg_row
{
  int64 i64MsgID;
  int64 i64ConvSeq;
  char acSenderType[32];
  int64 i64SenderBotID;
  char acSenderName[128];
  char acMsgKind[32];
  char acStatus[32];
  char acQueueState[32];
  int64 i64CreatedMs;
  int64 i64ReplyToMsgID;
  int64 i64TurnID;
  char *pcBodyText;
  char *pcThinkingText;
  char *pcAttachmentsJson;
  char *pcCardJson;
} bf_chat_ro_msg_row_st;

typedef struct bf_chat_ro_read_req
{
  int64 i64ConvID;
  const char *pcSessionID;
  int64 i64BotID;
  const char *pcKind;
  int64 i64BeforeSeq;
  int64 i64AfterSeq;
  bool_t bForward;
  uint32 u32Limit;
  bool_t bIncludeThinking;
} bf_chat_ro_read_req_st;

typedef struct bf_chat_ro_read_res
{
  bool_t bAmbiguous;
  bf_chat_ro_amb_kind_et eAmbKind;
  uint32 u32TotalCandidates;
  bf_chat_ro_conv_meta_st astCandidates[BF_CHAT_RO_CAND_CAP];
  uint32 u32CandidateCount;
  bf_chat_ro_session_st astResolvedSessions[BF_CHAT_RO_SESS_CAP];
  uint32 u32ResolvedSessionCount;
  bf_chat_ro_conv_meta_st stConv;
  bf_chat_ro_msg_row_st *pastMsgs; /* 按 SQL 抓取顺序排列：backward=DESC, forward=ASC */
  uint32 u32MsgCount;
  bool_t bDbHasMore;
  char acErrDetail[160];
} bf_chat_ro_read_res_st;

typedef void (*bf_chat_ro_discover_cb)(dm_in int iRc,
                                       dm_in const bf_chat_ro_discover_res_st *pstRes,
                                       dm_io void *pvUser);
typedef void (*bf_chat_ro_read_cb)(dm_in int iRc, dm_in const bf_chat_ro_read_res_st *pstRes,
                                   dm_io void *pvUser);

int bf_chat_history_ro_discover(dm_in const bf_chat_ro_discover_req_st *pstReq,
                                dm_in bf_chat_ro_discover_cb pfDone, dm_io void *pvUser);

int bf_chat_history_ro_read(dm_in const bf_chat_ro_read_req_st *pstReq,
                            dm_in bf_chat_ro_read_cb pfDone, dm_io void *pvUser);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_CHAT_HISTORY_RO_H */
