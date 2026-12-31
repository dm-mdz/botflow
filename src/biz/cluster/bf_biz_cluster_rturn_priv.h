/**
 ******************************************************************************
 * @file    bf_biz_cluster_rturn_priv.h
 * @brief   跨设备 Bot 轮次协调器内部私有头（数据面 rturn.c 与控制面 rturn_ctrl.c 共享）。
 ******************************************************************************
 */
#ifndef BF_BIZ_CLUSTER_RTURN_PRIV_H
#define BF_BIZ_CLUSTER_RTURN_PRIV_H

#include "bf_biz_cluster_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/task/bf_biz_task.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* Channel 2 RPC ID 与推送主题（与 schema/rpc_api.json 对齐，L3 严禁反向包含 L4 头） */
#define BF_CL_RPC_DEV_TURN_DISPATCH 6409u
#define BF_CL_RPC_DEV_TURN_RECONCILE 6410u
#define BF_CL_RPC_DEV_TURN_CANCEL 6423u
#define BF_CL_RPC_DEV_TURN_STEER 6432u
#define BF_CL_TOPIC_TURN_STREAM 5u

#define BF_CL_RTURN_TABLE_MAX 32u
#define BF_CL_RTURN_SYNC_RETRY_MS 500u
#define BF_CL_RFINISH_RETRY_MS 2000u
#define BF_CL_RFINISH_MAX_RETRIES 2u
#define BF_CL_RTURN_KEEPALIVE_MS 15000u
#define BF_CL_RTURN_CANCEL_TIMEOUT_MS 5000u

typedef struct bf__cl_out_rturn
{
  bool_t bUsed;
  int64 i64TurnID;
  int64 i64ConvID;
  int64 i64BotID;
  int64 i64ProjID;
  char acTurnUid[128];
  char acBotUid[64];
  char acTargetDev[BF_CLUSTER_DEV_ID_CAP];
  char acVendor[32];
  uint64 u64StartedMonoMs;
  uint64 u64LastRealStreamMonoMs;
} bf__cl_out_rturn_st;

typedef struct bf__cl_in_rturn
{
  bool_t bUsed;
  char acOriginDev[BF_CLUSTER_DEV_ID_CAP];
  int64 i64OriginTurnID;
  int64 i64LocalBotID;
  int64 i64BindEpoch;
} bf__cl_in_rturn_st;

extern bf__cl_out_rturn_st g_astOutRTurns[BF_CL_RTURN_TABLE_MAX];
extern bf__cl_in_rturn_st g_astInRTurns[BF_CL_RTURN_TABLE_MAX];

bf__cl_out_rturn_st *bf__cl_out_find(dm_in int64 i64TurnID, dm_in int64 i64BotID);
bool_t bf__cl_out_take(dm_in int64 i64TurnID, dm_out bf__cl_out_rturn_st *pstOut);
void bf__cl_rturn_keepalive_sync(void);
void bf__cl_rturn_fini(void);
bool_t bf__cl_rturn_resp_is_error(dm_in const char *pcRespJson, dm_in size_t uRespLen);
void bf__cl_rturn_emit_err_terminal(dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                    dm_in int64 i64TurnID, dm_in const char *pcTargetDev,
                                    dm_in const char *pcErrCode, dm_in const char *pcErrMsg);
int bf__cl_rturn_send_cancel_rpc(dm_in const char *pcTargetDev, dm_in int64 i64TurnID,
                                 dm_in const char *pcTurnUid, dm_in const char *pcBotUid);
void bf__cl_rturn_fault_ring_reset(void);
void bf__cl_rturn_sanitize_utf8_in_place(dm_io char *pcStr);
void bf__cl_rturn_fail_out_turn(dm_in int64 i64ProjID, dm_in int64 i64ConvID, dm_in int64 i64BotID,
                                dm_in int64 i64TurnID, dm_in const char *pcTargetDev,
                                dm_in const char *pcErrCode, dm_in int iRc,
                                dm_in uint32 u32CooldownSec, dm_in const char *pcVendor);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_CLUSTER_RTURN_PRIV_H */
