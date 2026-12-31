/**
 ******************************************************************************
 * @file    bf_biz_chat_wake_dedup.h
 * @brief   BF-649 (原 BF-685 / #369801) 多 Bot 高上下文无效唤醒引擎级精准去重：
 *          - 全局免去重守卫（人类 / 任务链 / 暂停态 / 紧急 P0 驳回故障消息）；
 *          - R1 新鲜窗口 chat_unread_pending 唤醒合并辅助常量；
 *          - R2 同任务跨路径 task_{create,submit} + chat_send 有界去重；
 *          - R3 整消息围栏/结构化 no_reply_needed=true 识别 + 两阶段净载哈希幂等。
 *          归属 L3 biz/chat 公开头文件（非 *_priv.h），供 biz/chat、biz/task、
 *          api/mcp_server 单向引用（严守 BF-ARCH-01 / BF-ARCH-16）。
 ******************************************************************************
 */
#ifndef BF_BIZ_CHAT_WAKE_DEDUP_H
#define BF_BIZ_CHAT_WAKE_DEDUP_H

#include <dm/type.h>

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_CHAT_R1_IDLE_HANDOFF_MS 5000LL
#define BF_CHAT_R1_REMOTE_BUSY_TTL_MS 120000LL
#define BF_CHAT_TASK_CHAT_COALESCE_TTL_MS 15000LL
#define BF_CHAT_TASK_CHAT_EXTRA_LEN_MAX 128u
#define BF_CHAT_PAYLOAD_DEDUP_TTL_MS 120000LL
#define BF_CHAT_TASK_STATUS_DEDUP_TTL_MS 60000LL
#define BF_CHAT_DEDUP_REASON_CAP 40u

#define BF_CHAT_DEDUP_REASON_PENDING "pending_wake_coalesced"
#define BF_CHAT_DEDUP_REASON_TASK_ID "recent_task_wake_same_id"
#define BF_CHAT_DEDUP_REASON_DUP_PAYLOAD "dup_payload_ttl"
#define BF_CHAT_DEDUP_REASON_TASK_STATUS "dup_task_status_wake"

/**
 * @brief 初始化唤醒去重模块状态与叶子锁（由 bf_chat__collab_init_state 调用）。
 */
void bf_chat_wake_dedup_init(void);

/**
 * @brief 清理唤醒去重模块状态并销毁叶子锁（由 bf_chat__collab_reset_state 调用）。
 */
void bf_chat_wake_dedup_fini(void);

/**
 * @brief 检测紧急/阻断/驳回/故障消息；命中时无条件绕过全部 R1/R2/R3 去重规则。
 */
bool_t bf_chat_wake_dedup_is_urgent(dm_in const char *pcText);

/**
 * @brief R3-A 扩展免唤醒标记检测：仅整消息单一代码围栏拆包与独立/纯结构化 k=v
 *        no_reply_needed=true 生效，严防正文、反引号与引用块误杀。
 */
bool_t bf_chat_wake_dedup_has_extra_nowake(dm_in const char *pcText);

/**
 * @brief R2 生产者记录：仅在 task_create(有 desc/accept_criteria) 或 task_submit(有 note)
 *        系统唤醒消息落库成功后调用，记录正文裁剪长度用于防新上下文漏醒。
 */
void bf_chat_wake_dedup_record_task_wake(dm_in int64 i64ProjID, dm_in int64 i64ConvID,
                                         dm_in int64 i64SenderBotID, dm_in int64 i64TargetBotID,
                                         dm_in int64 i64TaskID, dm_in const char *pcTaskUID,
                                         dm_in uint32 u32TaskBodyLen, dm_in int64 i64NowMs);

/**
 * @brief R2 按任务失效：task_submit 状态迁移前与 task_reject 时清理既有同任务条目。
 */
void bf_chat_wake_dedup_clear_task(dm_in int64 i64ProjID, dm_in int64 i64TaskID);

/**
 * @brief R2 消费者匹配：校验 15s 窗口、精确 #task_id / task_uid 边界与长度差 <= 128B。
 */
bool_t bf_chat_wake_dedup_match_task_chat(dm_in int64 i64ConvID, dm_in int64 i64SenderBotID,
                                          dm_in int64 i64TargetBotID, dm_in const char *pcBodyText,
                                          dm_in int64 i64NowMs, dm_out int64 *pi64MatchedTaskIDOut);

/**
 * @brief R3-B 阶段一（只读）：校验同会话同收发方 120s 内是否重复发送同一裁剪净载。
 */
bool_t bf_chat_wake_dedup_is_dup_payload(dm_in int64 i64ConvID, dm_in int64 i64SenderBotID,
                                         dm_in int64 i64TargetBotID, dm_in const char *pcBodyText,
                                         dm_in int64 i64NowMs);

/**
 * @brief R3-B 阶段二（仅事务提交成功后）：为实际唤醒的目标记录净载指纹，绝不污染失败/回滚发送。
 */
void bf_chat_wake_dedup_record_payload(dm_in int64 i64ProjID, dm_in int64 i64ConvID,
                                       dm_in int64 i64SenderBotID, dm_in int64 i64TargetBotID,
                                       dm_in const char *pcBodyText, dm_in int64 i64NowMs);

/**
 * @brief 事务提交成功后记录消息去重原因，并在释放叶子锁后按 60s 限频输出 0-PII DFX 日志。
 */
void bf_chat_wake_dedup_record_reason(dm_in int64 i64MsgID, dm_in const char *pcReason,
                                      dm_in int64 i64ConvID, dm_in int64 i64SenderBotID,
                                      dm_in int64 i64TargetBotID, dm_in int64 i64TaskID);

/**
 * @brief 按 msg_id 一次性消费去重原因（供 MCP chat_send 构造 dedup_coalesced/dedup_reason）。
 */
bool_t bf_chat_wake_dedup_consume_reason(dm_in int64 i64MsgID, dm_out char *pcReasonOut,
                                         dm_in size_t uReasonCap);

/**
 * @brief 按项目重置去重状态：始终清空 R3 净载环（保障返工重提不被抑制），按需清空 R2 任务环。
 */
void bf_chat_wake_dedup_reset_proj(dm_in int64 i64ProjID, dm_in bool_t bClearTaskRing);

/**
 * @brief BF-1105: 校验并登记 (task_id, status, target_bot_id) 60s 窗口内重复任务唤醒信封。
 * @return DM_TRUE 表示 60s 内已发送过相同任务/状态/目标唤醒（调用方应抑制）；DM_FALSE
 * 表示首次放行。
 */
bool_t bf_chat_wake_dedup_check_mark_task_status(dm_in int64 i64ProjID, dm_in int64 i64TaskID,
                                                 dm_in const char *pcStatus,
                                                 dm_in int64 i64TargetBotID, dm_in int64 i64NowMs);

/**
 * @brief BF-1105: 清理指定任务的 60s 状态信封去重记录（用于 REJECT 返工放行）。
 */
void bf_chat_wake_dedup_clear_task_status(dm_in int64 i64ProjID, dm_in int64 i64TaskID);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_CHAT_WAKE_DEDUP_H */
