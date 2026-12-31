/**
 ******************************************************************************
 * @file    bf_api_acp_judge.h
 * @brief   BF-868 原生注入式只读 AI 语义判定引擎公开契约（零历史上下文、无工具、
 *          128-bit Nonce 防提示词注入隔离、fail-closed uncertain、JSONL 审计日志）。
 ******************************************************************************
 */
#ifndef BF_API_ACP_JUDGE_H
#define BF_API_ACP_JUDGE_H

#include "bf_api_acp.h"

#include <dm/errno.h>
#include <dm/json.h>
#include <dm/type.h>

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_ACP_JUDGE_MAX_CONCURRENT 4u
#define BF_ACP_JUDGE_RUBRIC_MAX 16384u
#define BF_ACP_JUDGE_EVIDENCE_MAX 98304u
#define BF_ACP_JUDGE_TIMEOUT_MIN_MS 2000u
#define BF_ACP_JUDGE_TIMEOUT_MAX_MS 30000u
#define BF_ACP_JUDGE_TIMEOUT_DEF_MS 15000u
#define BF_ACP_JUDGE_REASON_CAP 256u
#define BF_ACP_JUDGE_AUDIT_MAX_BYTES (5u * 1024u * 1024u)
#define BF_ACP_JUDGE_CHOICES_MIN 2u
#define BF_ACP_JUDGE_CHOICES_MAX 10u
#define BF_ACP_JUDGE_CHOICE_CAP 64u

typedef enum bf_acp_judge_mode
{
  BF_ACP_JUDGE_MODE_BINARY = 0,
  BF_ACP_JUDGE_MODE_CHOICE = 1,
  BF_ACP_JUDGE_MODE_RUBRIC = 2
} bf_acp_judge_mode_et;

typedef struct bf_acp_judge_req
{
  const char *pcRubricPrompt;
  size_t uRubricLen;
  const char *pcEvidence;
  size_t uEvidenceLen;
  const char *pcVendorOpt;
  const char *pcModelOpt;
  const char *pcCallerOpt;
  const char *pcChannelOpt;
  uint32 u32TimeoutMs;
  const char *pcAuditDirOpt;
  bf_acp_judge_mode_et eMode;
  const char *const *ppcChoices;
  uint32 u32ChoiceCount;
  int32 i32ScaleMin;
  int32 i32ScaleMax;
} bf_acp_judge_req_st;

typedef struct bf_acp_judge_res
{
  char acJudgeID[40];
  char acDecision[16]; /* "allow" | "deny" | "uncertain" */
  char acReason[BF_ACP_JUDGE_REASON_CAP];
  bool_t bFailClosed;
  char acErrorCode[32];
  char acVendor[32];
  char acModel[128];
  uint64 u64LatencyMs;
  bf_acp_judge_mode_et eMode;
  char acEvalID[40];
  char acChoice[BF_ACP_JUDGE_CHOICE_CAP];
  bool_t bHasChoice;
  double dScore;
  bool_t bHasScore;
  bool_t bPass;
  bool_t bHasPass;
} bf_acp_judge_res_st;

typedef struct bf_acp_judge_transport_req
{
  const char *pcSystemPrompt;
  const char *pcUserMessage;
  const char *pcNonce;
  const char *pcVendor;
  const char *pcModel;
  const char *pcSandboxCwd;
  bool_t bToolLess;
  uint32 u32TimeoutMs;
} bf_acp_judge_transport_req_st;

typedef void (*bf_acp_judge_transport_cb)(dm_in int iRc, dm_in const char *pcRawOut,
                                          dm_in size_t uRawLen, dm_in bool_t bToolAttempted,
                                          dm_io void *pvCtx);

typedef struct bf_acp_judge_transport_vtbl
{
  int (*pfStart)(dm_in const bf_acp_judge_transport_req_st *pstTReq,
                 dm_in bf_acp_judge_transport_cb pfOnDone, dm_io void *pvCtx,
                 dm_out void **ppvHandleOut);
  void (*pfCancel)(dm_io void *pvHandle);
} bf_acp_judge_transport_vtbl_st;

typedef void (*bf_acp_judge_done_cb)(dm_in int iRc, dm_in const bf_acp_judge_res_st *pstRes,
                                     dm_io void *pvUser);

/* 默认生产传输层（复用现有快/轻模型 ACP/Codex 无工具一次性子进程） */
const bf_acp_judge_transport_vtbl_st *bf_acp_judge_default_transport(void);

/* 带显式传输层依赖注入的核心语义判定执行器 */
int bf_acp_judge_exec_with_transport(dm_in const bf_acp_judge_req_st *pstReq,
                                     dm_in const bf_acp_judge_transport_vtbl_st *pstVtbl,
                                     dm_in bf_acp_judge_done_cb pfDone, dm_io void *pvUser);

/* 使用默认传输层的异步语义判定入口（供 RPC 5384 与 MCP 共用） */
int bf_acp_semantic_judge_async(dm_in const bf_acp_judge_req_st *pstReq,
                                dm_in bf_acp_judge_done_cb pfDone, dm_io void *pvUser);

/* Local RPC 5384 agent.semantic.judge 处理入口 */
int bf_acp_semantic_judge_rpc(dm_in const dm_json_val_t *pstRoot, dm_in bf_acp_rpc_done_cb pfDone,
                              dm_io void *pvDoneUser);

#ifdef __cplusplus
}
#endif

#endif /* BF_API_ACP_JUDGE_H */
