/**
 ******************************************************************************
 * @file    bf_api_mcp_sched_bot.c
 * @brief   BF-537 / BF-538 / BF-540 新增 7 项内置 MCP 工具实现：
 *          - botflow_task_schedule_list / upsert / delete（管理 Bot 写、子 Bot 只读）
 *          - botflow_task_batch_create（管理 Bot 建 ALL/QUORUM 双阶段栅栏批次）
 *          - botflow_bot_list / create / update（联查 role_prompt/work_dir/presence、
 *            7 套 PlushRoleId + 研发别名序列化标准 avatar_json、5s 幂等去重）
 ******************************************************************************
 */

#define DM_LOG_MOD "api.mcp.sched_bot"

#include "bf_api_mcp_priv.h"
#include "bf_mem_tags.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sync/bf_svc_sync.h"

#include <stdio.h>
#include <string.h>

#define BF_MCP_BOT_DEDUP_CAP 16u
#define BF_MCP_BOT_DEDUP_TTL_MS 5000ull

typedef struct bf_mcp_sb_async
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64BotID;
  bool_t bCompact;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
} bf_mcp_sb_async_st;

typedef struct bf_mcp_bot_dedup_ent
{
  bool_t bUsed;
  int64 i64ProjID;
  char acNormName[128];
  int64 i64BotID;
  int64 i64RoleID;
  int64 i64DmConvID;
  char acBotUID[BF_CHAT_UID_CAP];
  char acAvatarJson[512];
  char acWorkDir[BF_WS_PATH_CAP];
  uint64 u64AtMs;
} bf_mcp_bot_dedup_ent_st;

typedef struct bf_mcp_bot_op
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID;
  int64 i64TargetBotID;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP];
  bool_t bIsUpdate;
  bool_t bHasName;
  bool_t bHasRoleName;
  bool_t bHasRolePrompt;
  bool_t bHasVendor;
  bool_t bHasModel;
  bool_t bHasEffort;
  bool_t bHasPermMode;
  bool_t bHasAvatar;
  bool_t bHasWorkDir;
  bool_t bHasOrgRole;
  bool_t bHasParentBotUID;
  char acName[128];
  char acRoleName[128];
  char acRolePrompt[BF_CHAT_ROLE_PROMPT_CAP];
  char acVendor[32];
  char acModel[128];
  char acEffort[32];
  char acPermMode[32];
  char acAvatarJson[512];
  char acWorkDir[BF_WS_PATH_CAP];
  char acExecDev[BF_CHAT_DEV_CAP];
  char acBotUID[BF_CHAT_UID_CAP];
  char acOrgRole[BF_CHAT_ORG_ROLE_CAP];
  char acParentBotUID[BF_CHAT_UID_CAP];
  int64 i64RoleID;
  int64 i64DmConvID;
} bf_mcp_bot_op_st;

static bf_mcp_bot_dedup_ent_st g_astBotDedup[BF_MCP_BOT_DEDUP_CAP];
static uint32 g_u32BotDedupCursor = 0u;

void bf_mcp__sched_bot_reset(void)
{
  memset(g_astBotDedup, 0, sizeof(g_astBotDedup));
  g_u32BotDedupCursor = 0u;
}

static bf_mcp_sb_async_st *bf_mcp__sb_async_new(dm_in const bf_mcp_call_ctx_st *pstCtx)
{
  bf_mcp_sb_async_st *pstA =
      (bf_mcp_sb_async_st *)dm_calloc_tag(1u, sizeof(*pstA), BF_MEM_TAG_HTTP);
  if (NULL != pstA)
  {
    pstA->u64ConnID = pstCtx->u64ConnID;
    pstA->i64ProjID = pstCtx->i64ProjID;
    pstA->i64BotID = pstCtx->i64BotID;
    bf_str_copy(pstA->acRpcIDRaw, sizeof(pstA->acRpcIDRaw), pstCtx->acRpcIDRaw);
  }
  return pstA;
}

static void bf_mcp__sb_append_kv_str(dm_io int *piRc, dm_io char **ppcBuf, dm_io size_t *puLen,
                                     dm_io size_t *puCap, dm_in const char *pcPrefix,
                                     dm_in const char *pcVal)
{
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_cstr(ppcBuf, puLen, puCap, pcPrefix);
  if (DM_OK == *piRc)
    *piRc = bf_mcp__sb_append_json_str(ppcBuf, puLen, puCap, pcVal);
}

static const char *bf_mcp__presence_name(dm_in bf_bot_presence_state_et eSt)
{
  static const struct
  {
    bf_bot_presence_state_et eSt;
    const char *pcName;
  } s_astMap[] = {
      {BF_BOT_ST_QUEUED, "QUEUED"},
      {BF_BOT_ST_STARTING, "STARTING"},
      {BF_BOT_ST_STREAMING, "STREAMING"},
      {BF_BOT_ST_CANCELLING, "CANCELLING"},
      {BF_BOT_ST_THINKING, "THINKING"},
      {BF_BOT_ST_TOOL_CALLING, "TOOL_CALLING"},
      {BF_BOT_ST_WAITING_USER, "WAITING_USER"},
      {BF_BOT_ST_PAUSED, "PAUSED"},
      {BF_BOT_ST_ERROR, "ERROR"},
      {BF_BOT_ST_OFFLINE, "OFFLINE"},
  };
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_astMap); u32I++)
    if (s_astMap[u32I].eSt == eSt)
      return s_astMap[u32I].pcName;
  return "IDLE";
}

static void bf_mcp__norm_lower_trim(dm_in const char *pcIn, dm_out char *pcOut, dm_in size_t uCap)
{
  size_t uLen = 0u;
  size_t uStart = 0u;
  size_t uEnd = 0u;
  size_t uW = 0u;

  if ((NULL == pcOut) || (0u == uCap))
    return;
  pcOut[0] = '\0';
  if (NULL == pcIn)
    return;
  uLen = strlen(pcIn);
  while ((uStart < uLen) && ((' ' == pcIn[uStart]) || ('\t' == pcIn[uStart])))
    uStart++;
  uEnd = uLen;
  while ((uEnd > uStart) && ((' ' == pcIn[uEnd - 1u]) || ('\t' == pcIn[uEnd - 1u])))
    uEnd--;
  while ((uStart < uEnd) && ((uW + 1u) < uCap))
  {
    char cCh = pcIn[uStart++];
    if ((cCh >= 'A') && (cCh <= 'Z'))
      cCh = (char)(cCh + ('a' - 'A'));
    pcOut[uW++] = cCh;
  }
  pcOut[uW] = '\0';
}

/* ========================================================================== */
/* 1. 7 套 PlushRoleId + 研发语义别名展开（对齐 plush-presets.ts:110-160）    */
/* ========================================================================== */

static bool_t bf_mcp__resolve_plush_preset(dm_in const char *pcPreset, dm_out char *pcOut,
                                           dm_in size_t uCap)
{
  static const char *const s_apcPresets[7] = {
      /* 0: director */
      "{\"kind\":\"plush\",\"plush\":{\"shape\":\"cloud\",\"color\":\"#4D8DFF\","
      "\"eyes\":\"sparkle\",\"eyewear\":null,\"accessories\":[\"cap\",\"vest\"],"
      "\"accessoryColors\":{\"cap\":\"#2B3A67\",\"vest\":\"#272639\"}}}",
      /* 1: writer */
      "{\"kind\":\"plush\",\"plush\":{\"shape\":\"cloud\",\"color\":\"#FF8A3D\","
      "\"eyes\":\"sparkle\",\"eyewear\":null,\"accessories\":[\"beanie\",\"scarf\"],"
      "\"accessoryColors\":{\"beanie\":\"#2B3A67\",\"scarf\":\"#D5A779\"}}}",
      /* 2: visual */
      "{\"kind\":\"plush\",\"plush\":{\"shape\":\"round\",\"color\":\"#C462E8\","
      "\"eyes\":\"sparkle\",\"eyewear\":null,\"accessories\":[\"beret\",\"bowtie\"],"
      "\"accessoryColors\":{\"beret\":\"#EFE3CB\",\"bowtie\":\"#FF8FA3\"}}}",
      /* 3: editor */
      "{\"kind\":\"plush\",\"plush\":{\"shape\":\"squircle\",\"color\":\"#8BC34A\","
      "\"eyes\":\"sparkle\",\"eyewear\":null,\"accessories\":[\"cap\",\"hoodie\"],"
      "\"accessoryColors\":{\"cap\":\"#3A3F4B\",\"hoodie\":\"#3A3F4B\"}}}",
      /* 4: audio */
      "{\"kind\":\"plush\",\"plush\":{\"shape\":\"cloud\",\"color\":\"#12B5A5\","
      "\"eyes\":\"smile\",\"eyewear\":null,\"accessories\":[\"scarf\"],"
      "\"accessoryColors\":{\"scarf\":\"#EFE3CB\"}}}",
      /* 5: qa */
      "{\"kind\":\"plush\",\"plush\":{\"shape\":\"soft_triangle\",\"color\":\"#4D8DFF\","
      "\"eyes\":\"sparkle\",\"eyewear\":null,\"accessories\":[\"vest\"],"
      "\"accessoryColors\":{\"vest\":\"#F5C542\"}}}",
      /* 6: dev */
      "{\"kind\":\"plush\",\"plush\":{\"shape\":\"drop\",\"color\":\"#E7B416\","
      "\"eyes\":\"sparkle\",\"eyewear\":null,\"accessories\":[\"beanie\"],"
      "\"accessoryColors\":{\"beanie\":\"#2F7D6D\"}}}",
  };
  static const struct
  {
    const char *pcAlias;
    int iIdx;
  } s_astAliases[] = {
      {"director", 0},  {"manager", 0},  {"lead", 0},   {"总监", 0}, {"writer", 1},
      {"architect", 1}, {"spec", 1},     {"docs", 1},   {"架构", 1}, {"visual", 2},
      {"ui", 2},        {"frontend", 2}, {"design", 2}, {"前端", 2}, {"editor", 3},
      {"shell", 3},     {"ops", 3},      {"build", 3},  {"壳", 3},   {"audio", 4},
      {"test", 4},      {"qc", 4},       {"测试", 4},   {"qa", 5},   {"audit", 5},
      {"review", 5},    {"质检", 5},     {"审计", 5},   {"dev", 6},  {"core", 6},
      {"backend", 6},   {"engineer", 6}, {"核心", 6},   {"研发", 6},
  };
  char acKey[64];
  uint32 u32I = 0u;

  if ((NULL == pcPreset) || ('\0' == pcPreset[0]))
    return DM_FALSE;
  bf_mcp__norm_lower_trim(pcPreset, acKey, sizeof(acKey));
  for (u32I = 0u; u32I < (uint32)ARRAY_SIZE(s_astAliases); u32I++)
  {
    if (0 == strcmp(acKey, s_astAliases[u32I].pcAlias))
    {
      bf_str_copy(pcOut, uCap, s_apcPresets[s_astAliases[u32I].iIdx]);
      return DM_TRUE;
    }
  }
  return DM_FALSE;
}

/* ========================================================================== */
/* 2. 定时日程 MCP（BF-537）与并行批次 MCP（BF-538）                           */
/* ========================================================================== */

static void bf_mcp__on_sched_list_done(dm_in int iRc,
                                       dm_in const bf_task_schedule_list_res_st *pstRes,
                                       dm_io void *pvUser)
{
  bf_mcp_sb_async_st *pstA = (bf_mcp_sb_async_st *)pvUser;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;
  int iB = DM_OK;

  if (NULL == pstA)
    return;
  if ((DM_OK != iRc) || (NULL == pstRes))
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw,
                          (DM_OK != iRc) ? iRc : DM_FAILD, bf_errno_name(iRc));
    dm_free_tag(pstA);
    return;
  }
  iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"items\":[");
  for (u32I = 0u; (DM_OK == iB) && (u32I < pstRes->u32Count); u32I++)
  {
    const bf_task_schedule_st *pstS = &pstRes->pstItems[u32I];
    char acHead[192];
    char acTail[192];
    if (u32I > 0u)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    (void)snprintf(acHead, sizeof(acHead),
                   "{\"id\":%lld,\"schedule_id\":%lld,\"proj_id\":%lld,\"bot_id\":%lld,"
                   "\"enabled\":%s,\"sched_uid\":",
                   (long long)pstS->i64ID, (long long)pstS->i64ID, (long long)pstS->i64ProjID,
                   (long long)pstS->i64BotID, (DM_TRUE == pstS->bEnabled) ? "true" : "false");
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstS->acSchedUID);
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"expr\":", pstS->acExpr);
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"timezone\":", pstS->acTimezone);
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"prompt\":", pstS->acPrompt);
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"last_status\":", pstS->acLastStatus);
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"last_error\":", pstS->acLastError);
    if (DM_OK == iB)
    {
      (void)snprintf(acTail, sizeof(acTail),
                     ",\"last_run_ms\":%lld,\"next_run_ms\":%lld,\"run_count\":%u,"
                     "\"skip_count\":%u}",
                     (long long)pstS->i64LastRunMs, (long long)pstS->i64NextRunMs,
                     (unsigned)pstS->u32RunCount, (unsigned)pstS->u32SkipCount);
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acTail);
    }
  }
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}");
  if ((DM_OK == iB) && (NULL != pcBuf))
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, pcBuf);
  else
    bf_mcp__reply_rpc_err(pstA->u64ConnID, 500, pstA->acRpcIDRaw, DM_ALLOC, "out of memory");
  dm_free_tag(pcBuf);
  dm_free_tag(pstA);
}

static void bf_mcp__on_batch_create_done(dm_in int iRc,
                                         dm_in const bf_task_batch_create_res_st *pstRes,
                                         dm_io void *pvUser)
{
  bf_mcp_sb_async_st *pstA = (bf_mcp_sb_async_st *)pvUser;
  char *pcBuf = NULL;
  size_t uLen = 0u, uCap = 0u;
  uint32 u32I = 0u;
  char acHead[192];
  int iB = DM_OK;
  if (NULL == pstA)
    return;
  if ((DM_OK != iRc) || (NULL == pstRes))
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw,
                          (DM_OK != iRc) ? iRc : DM_FAILD, bf_errno_name(iRc));
    dm_free_tag(pstA);
    return;
  }
  (void)snprintf(acHead, sizeof(acHead),
                 "{\"ok\":true,\"batch_id\":%lld,\"batch_uid\":\"%s\",\"task_count\":%u,"
                 "\"task_ids\":[",
                 (long long)pstRes->i64BatchID, pstRes->acBatchUID, (unsigned)pstRes->u32TaskCount);
  iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  for (u32I = 0u;
       (DM_OK == iB) && (u32I < pstRes->u32TaskCount) && (u32I < BF_TASK_BATCH_ITEMS_MAX); u32I++)
  {
    char acNum[32];
    (void)snprintf(acNum, sizeof(acNum), "%s%lld", (u32I > 0u) ? "," : "",
                   (long long)pstRes->ai64TaskIDs[u32I]);
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acNum);
  }
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "],\"task_uids\":[");
  for (u32I = 0u;
       (DM_OK == iB) && (u32I < pstRes->u32TaskCount) && (u32I < BF_TASK_BATCH_ITEMS_MAX); u32I++)
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, (u32I > 0u) ? "," : "",
                             pstRes->aacTaskUIDs[u32I]);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}");
  if ((DM_OK == iB) && (NULL != pcBuf))
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, pcBuf);
  else
    bf_mcp__reply_rpc_err(pstA->u64ConnID, 500, pstA->acRpcIDRaw, DM_ALLOC, "out of memory");
  dm_free_tag(pcBuf);
  dm_free_tag(pstA);
}

#define BF_MCP_BATCH_FWD_TMO_MS 12000u

typedef struct bf_mcp_batch_fwd_ctx
{
  dm_conn_id_t u64ConnID;
  int64 i64ProjID, i64WakeupBotID, i64CreatorBotID, ai64AssigneeIDs[BF_TASK_BATCH_ITEMS_MAX];
  uint32 u32TaskCount;
  char acRpcIDRaw[BF_MCP_ID_STR_CAP], acProjUID[64], acWakeupBotUID[BF_CHAT_UID_CAP];
  char acCreatorBotUID[BF_CHAT_UID_CAP], aacAssigneeUIDs[BF_TASK_BATCH_ITEMS_MAX][BF_CHAT_UID_CAP];
  char *pcHeadJson, *apcTaskJson[BF_TASK_BATCH_ITEMS_MAX];
} bf_mcp_batch_fwd_ctx_st;

static void bf_mcp__batch_fwd_end(dm_io bf_mcp_batch_fwd_ctx_st *pstF, dm_in int iRc,
                                  dm_in const char *pcMsg, dm_in const char *pcOkJson)
{
  uint32 u32I = 0u;
  if (NULL == pstF)
    return;
  if (NULL != pcOkJson)
    bf_mcp__reply_tool_ok(pstF->u64ConnID, pstF->acRpcIDRaw, pcOkJson);
  else
    bf_mcp__reply_rpc_err(pstF->u64ConnID, bf_mcp__http_status_for_err(iRc), pstF->acRpcIDRaw, iRc,
                          (NULL != pcMsg) ? pcMsg : bf_errno_name(iRc));
  dm_free_tag(pstF->pcHeadJson);
  for (u32I = 0u; u32I < pstF->u32TaskCount; u32I++)
    dm_free_tag(pstF->apcTaskJson[u32I]);
  dm_free_tag(pstF);
}

static bool_t bf_mcp__batch_find_bot_uid(dm_in const bf_chat_bot_st *pastBots, dm_in uint32 u32Cnt,
                                         dm_in int64 i64BotID, dm_io char *pcOut, dm_in size_t uCap)
{
  uint32 u32I = 0u;
  if ('\0' != pcOut[0])
    return DM_TRUE;
  if ((DM_OK == bf_chat_bot_get_uid_cached(i64BotID, pcOut, uCap)) && ('\0' != pcOut[0]))
    return DM_TRUE;
  for (u32I = 0u; (NULL != pastBots) && (u32I < u32Cnt); u32I++)
    if ((pastBots[u32I].i64ID == i64BotID) && ('\0' != pastBots[u32I].acBotUID[0]))
    {
      bf_str_copy(pcOut, uCap, pastBots[u32I].acBotUID);
      return DM_TRUE;
    }
  return DM_FALSE;
}

static void bf_mcp__on_batch_fwd_rpc_done(dm_in int iRc, dm_in const char *pcResp,
                                          dm_in size_t uLen, dm_io void *pvU)
{
  bf_mcp_batch_fwd_ctx_st *pstF = (bf_mcp_batch_fwd_ctx_st *)pvU;
  char *pcCopy = NULL;
  if ((NULL == pstF) || (DM_OK != iRc) || (NULL == pcResp) || (0u == uLen))
  {
    bf_mcp__batch_fwd_end(pstF, (DM_OK != iRc) ? iRc : DM_FAILD, NULL, NULL);
    return;
  }
  if (NULL == (pcCopy = (char *)dm_malloc_tag(uLen + 1u, BF_MEM_TAG_HTTP)))
  {
    bf_mcp__batch_fwd_end(pstF, DM_ALLOC, "out of memory", NULL);
    return;
  }
  memcpy(pcCopy, pcResp, uLen);
  pcCopy[uLen] = '\0';
  bf_mcp__batch_fwd_end(pstF, DM_OK, NULL, pcCopy);
  dm_free_tag(pcCopy);
}

static void bf_mcp__on_batch_fwd_bots(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots,
                                      dm_in uint32 u32Cnt, dm_io void *pvU)
{
  bf_mcp_batch_fwd_ctx_st *pstF = (bf_mcp_batch_fwd_ctx_st *)pvU;
  char *pcBuf = NULL;
  size_t uLen = 0u, uCap = 0u;
  uint32 u32I = 0u;
  int iB = DM_OK;
  if ((NULL == pstF) || (DM_OK != iRc) ||
      !bf_mcp__batch_find_bot_uid(pastBots, u32Cnt, pstF->i64WakeupBotID, pstF->acWakeupBotUID,
                                  BF_CHAT_UID_CAP) ||
      !bf_mcp__batch_find_bot_uid(pastBots, u32Cnt, pstF->i64CreatorBotID, pstF->acCreatorBotUID,
                                  BF_CHAT_UID_CAP))
  {
    bf_mcp__batch_fwd_end(pstF, (DM_OK != iRc) ? iRc : DM_NOT_FOUND, NULL, NULL);
    return;
  }
  iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{");
  bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, "\"proj_uid\":", pstF->acProjUID);
  bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"wakeup_bot_uid\":", pstF->acWakeupBotUID);
  bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap,
                           ",\"creator_bot_uid\":", pstF->acCreatorBotUID);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, pstF->pcHeadJson);
  for (u32I = 0u; (DM_OK == iB) && (u32I < pstF->u32TaskCount); u32I++)
  {
    if (!bf_mcp__batch_find_bot_uid(pastBots, u32Cnt, pstF->ai64AssigneeIDs[u32I],
                                    pstF->aacAssigneeUIDs[u32I], BF_CHAT_UID_CAP))
    {
      dm_free_tag(pcBuf);
      bf_mcp__batch_fwd_end(pstF, DM_NOT_FOUND, NULL, NULL);
      return;
    }
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap,
                             (u32I > 0u) ? ",{\"assignee_bot_uid\":" : "{\"assignee_bot_uid\":",
                             pstF->aacAssigneeUIDs[u32I]);
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, pstF->apcTaskJson[u32I]);
  }
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}");
  iRc = ((DM_OK == iB) && (NULL != pcBuf))
            ? bf_svc_sync_rpc_call_primary(BF_RPC_TASK_BATCH_CREATE, 0u, pcBuf, uLen,
                                           BF_MCP_BATCH_FWD_TMO_MS, bf_mcp__on_batch_fwd_rpc_done,
                                           pstF)
            : DM_ALLOC;
  dm_free_tag(pcBuf);
  if (DM_OK != iRc)
  {
    bool_t bOff =
        ((DM_NOT_FOUND == iRc) || ((DM_INVALID == iRc) && !bf_svc_sync_has_authed_peer(NULL)))
            ? DM_TRUE
            : DM_FALSE;
    bf_mcp__batch_fwd_end(pstF, bOff ? BF_CLUSTER_E_DEVICE_OFFLINE : iRc,
                          bOff ? "primary device offline" : NULL, NULL);
  }
}

static void bf_mcp__on_batch_fwd_proj_uid(dm_in int iRc, dm_in const char *pcTU,
                                          dm_in const char *pcPU, dm_io void *pvU)
{
  bf_mcp_batch_fwd_ctx_st *pstF = (bf_mcp_batch_fwd_ctx_st *)pvU;
  (void)pcTU;
  if ((NULL == pstF) || (DM_OK != iRc) || (NULL == pcPU) || ('\0' == pcPU[0]))
  {
    bf_mcp__batch_fwd_end(pstF, (DM_OK != iRc) ? iRc : DM_NOT_FOUND, NULL, NULL);
    return;
  }
  bf_str_copy(pstF->acProjUID, sizeof(pstF->acProjUID), pcPU);
  if (DM_OK != (iRc = bf_chat_bot_list(pstF->i64ProjID, DM_TRUE, bf_mcp__on_batch_fwd_bots, pstF)))
    bf_mcp__batch_fwd_end(pstF, iRc, NULL, NULL);
}

static void bf_mcp__batch_fwd_start(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                    dm_in const char *pcPrimaryDev,
                                    dm_in const bf_task_batch_create_req_st *pstReq)
{
  bf_mcp_batch_fwd_ctx_st *pstF = NULL;
  size_t uLen = 0u, uCap = 0u;
  char acMid[96];
  uint32 u32I = 0u;
  int iB = DM_OK, iRc = DM_OK;
  if (!bf_svc_sync_has_authed_peer(pcPrimaryDev))
  {
    bf_mcp__reply_rpc_err(
        pstCtx->u64ConnID, bf_mcp__http_status_for_err(BF_CLUSTER_E_DEVICE_OFFLINE),
        pstCtx->acRpcIDRaw, BF_CLUSTER_E_DEVICE_OFFLINE, "primary device offline");
    return;
  }
  if (NULL == (pstF = (bf_mcp_batch_fwd_ctx_st *)dm_calloc_tag(1u, sizeof(*pstF), BF_MEM_TAG_HTTP)))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstF->u64ConnID = pstCtx->u64ConnID;
  pstF->i64ProjID = pstReq->i64ProjID;
  pstF->i64WakeupBotID = pstReq->i64WakeupBotID;
  pstF->i64CreatorBotID = pstReq->i64CreatorBotID;
  pstF->u32TaskCount = pstReq->u32TaskCount;
  bf_str_copy(pstF->acRpcIDRaw, sizeof(pstF->acRpcIDRaw), pstCtx->acRpcIDRaw);
  if (NULL != pstReq->pcWakeupBotUIDOpt)
    bf_str_copy(pstF->acWakeupBotUID, sizeof(pstF->acWakeupBotUID), pstReq->pcWakeupBotUIDOpt);
  bf_mcp__sb_append_kv_str(&iB, &pstF->pcHeadJson, &uLen, &uCap, ",\"title\":", pstReq->pcTitle);
  bf_mcp__sb_append_kv_str(&iB, &pstF->pcHeadJson, &uLen, &uCap,
                           ",\"mode\":", (NULL != pstReq->pcMode) ? pstReq->pcMode : "ALL");
  if ((DM_OK == iB) && (pstReq->i64ParentTaskID > 0))
  {
    (void)snprintf(acMid, sizeof(acMid), ",\"parent_task_id\":%lld",
                   (long long)pstReq->i64ParentTaskID);
    iB = bf_mcp__sb_append_cstr(&pstF->pcHeadJson, &uLen, &uCap, acMid);
  }
  if ((NULL != pstReq->pcParentTaskUIDOpt) && ('\0' != pstReq->pcParentTaskUIDOpt[0]))
    bf_mcp__sb_append_kv_str(&iB, &pstF->pcHeadJson, &uLen, &uCap,
                             ",\"parent_task_uid\":", pstReq->pcParentTaskUIDOpt);
  if ((NULL != pstReq->pcVerbatimIntent) && ('\0' != pstReq->pcVerbatimIntent[0]))
    bf_mcp__sb_append_kv_str(&iB, &pstF->pcHeadJson, &uLen, &uCap,
                             ",\"verbatim_intent\":", pstReq->pcVerbatimIntent);
  if ((DM_OK == iB) && (NULL != pstReq->pcRefFilesJson) && ('\0' != pstReq->pcRefFilesJson[0]))
  {
    iB = bf_mcp__sb_append_cstr(&pstF->pcHeadJson, &uLen, &uCap, ",\"ref_files\":");
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_cstr(&pstF->pcHeadJson, &uLen, &uCap, pstReq->pcRefFilesJson);
  }
  (void)snprintf(acMid, sizeof(acMid), ",\"quorum_cnt\":%d,\"timeout_sec\":%u,\"tasks\":[",
                 (int)pstReq->i32QuorumCnt, (unsigned)pstReq->u32TimeoutSec);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pstF->pcHeadJson, &uLen, &uCap, acMid);
  for (u32I = 0u; (DM_OK == iB) && (u32I < pstReq->u32TaskCount); u32I++)
  {
    const bf_task_batch_sub_req_st *pstIn = &pstReq->pstTasks[u32I];
    size_t uTL = 0u, uTC = 0u;
    pstF->ai64AssigneeIDs[u32I] = pstIn->i64AssigneeBotID;
    if (NULL != pstIn->pcAssigneeBotUIDOpt)
      bf_str_copy(pstF->aacAssigneeUIDs[u32I], BF_CHAT_UID_CAP, pstIn->pcAssigneeBotUIDOpt);
    bf_mcp__sb_append_kv_str(&iB, &pstF->apcTaskJson[u32I], &uTL, &uTC,
                             ",\"title\":", pstIn->pcTitle);
    if ((NULL != pstIn->pcStage) && ('\0' != pstIn->pcStage[0]))
      bf_mcp__sb_append_kv_str(&iB, &pstF->apcTaskJson[u32I], &uTL, &uTC,
                               ",\"stage\":", pstIn->pcStage);
    if ((NULL != pstIn->pcDesc) && ('\0' != pstIn->pcDesc[0]))
      bf_mcp__sb_append_kv_str(&iB, &pstF->apcTaskJson[u32I], &uTL, &uTC,
                               ",\"description\":", pstIn->pcDesc);
    if ((NULL != pstIn->pcAcceptCriteria) && ('\0' != pstIn->pcAcceptCriteria[0]))
      bf_mcp__sb_append_kv_str(&iB, &pstF->apcTaskJson[u32I], &uTL, &uTC,
                               ",\"accept_criteria\":", pstIn->pcAcceptCriteria);
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_cstr(&pstF->apcTaskJson[u32I], &uTL, &uTC, "}");
  }
  if (DM_OK != iB)
  {
    bf_mcp__batch_fwd_end(pstF, DM_ALLOC, "out of memory", NULL);
    return;
  }
  iRc = bf_ws_proj_get_uid_cached(pstF->i64ProjID, pstF->acProjUID, sizeof(pstF->acProjUID))
            ? bf_chat_bot_list(pstF->i64ProjID, DM_TRUE, bf_mcp__on_batch_fwd_bots, pstF)
            : bf_task_lookup_uid_async(0, pstF->i64ProjID, bf_mcp__on_batch_fwd_proj_uid, pstF);
  if (DM_OK != iRc)
    bf_mcp__batch_fwd_end(pstF, iRc, NULL, NULL);
}

static const char *bf_mcp__task_arg_str(dm_in const dm_json_val_t *pstRoot, dm_in uint32 u32I,
                                        dm_in const char *pcK1, dm_in const char *pcK2)
{
  char acP[80];
  const char *pcV = NULL;
  (void)snprintf(acP, sizeof(acP), "/params/arguments/tasks/%u/%s", (unsigned)u32I, pcK1);
  pcV = dm_json_str(pstRoot, acP, NULL);
  if (((NULL == pcV) || ('\0' == pcV[0])) && (NULL != pcK2))
  {
    (void)snprintf(acP, sizeof(acP), "/params/arguments/tasks/%u/%s", (unsigned)u32I, pcK2);
    pcV = dm_json_str(pstRoot, acP, NULL);
  }
  return pcV;
}

static int bf_mcp__sb_dup_arg_arr(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcKey,
                                  dm_in size_t uMaxBytes, dm_out char **ppcOut)
{
  const dm_json_val_t *pstP = dm_json_obj_get(pstRoot, "params");
  const dm_json_val_t *pstA = (NULL != pstP) ? dm_json_obj_get(pstP, "arguments") : NULL;
  const dm_json_val_t *pstV = (NULL != pstA) ? dm_json_obj_get(pstA, pcKey) : NULL;
  dm_json_mut_doc_t *pstDoc = NULL;
  dm_json_mut_val_t *pstCp = NULL;
  char *pcRaw = NULL;
  size_t uLen = 0u;
  *ppcOut = NULL;
  if (NULL == pstV)
    return DM_OK;
  if (DM_JSON_ARR != dm_json_val_type(pstV))
    return DM_INVALID;
  pstDoc = dm_json_mut_new(DM_FALSE);
  pstCp = (NULL != pstDoc) ? dm_json_mut_copy(pstDoc, pstV) : NULL;
  if (NULL != pstCp)
  {
    dm_json_mut_set_root(pstDoc, pstCp);
    pcRaw = dm_json_write(pstDoc, &uLen);
  }
  if (NULL != pstDoc)
    dm_json_mut_free(pstDoc);
  if (NULL == pcRaw)
    return DM_ALLOC;
  if (uLen > uMaxBytes)
  {
    dm_json_free(pcRaw);
    return DM_RANGE;
  }
  *ppcOut = pcRaw;
  return DM_OK;
}

static void bf_mcp__tool_task_batch_create(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                           dm_in const dm_json_val_t *pstRoot)
{
  bf_task_batch_sub_req_st astSubs[BF_TASK_BATCH_ITEMS_MAX];
  bf_task_batch_create_req_st stReq;
  bf_mcp_sb_async_st *pstA = NULL;
  const char *pcTitle = dm_json_str(pstRoot, "/params/arguments/title", "");
  const char *pcIntent = dm_json_str(pstRoot, "/params/arguments/verbatim_intent", NULL);
  const dm_json_val_t *pstP = dm_json_obj_get(pstRoot, "params");
  const dm_json_val_t *pstArgs = (NULL != pstP) ? dm_json_obj_get(pstP, "arguments") : NULL;
  const dm_json_val_t *pstIV =
      (NULL != pstArgs) ? dm_json_obj_get(pstArgs, "verbatim_intent") : NULL;
  char *pcRefJson = NULL;
  char acPrimaryDev[64];
  uint32 u32I = 0u, u32Cnt = 0u;
  int iRc = DM_OK;

  if (DM_TRUE != bf_mcp__require_tier(pstCtx, BF_MCP_TIER_FOREMAN,
                                      "botflow_task_batch_create requires foreman or director bot"))
    return;
  if ((NULL != pstIV) && (DM_JSON_STR != dm_json_val_type(pstIV)))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "verbatim_intent must be string");
    return;
  }
  if ((NULL != pcIntent) && (strlen(pcIntent) > BF_TASK_VERBATIM_INTENT_MAX))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, DM_RANGE,
                          "verbatim_intent exceeds 8192 bytes");
    return;
  }
  memset(astSubs, 0, sizeof(astSubs));
  for (u32I = 0u; u32I < BF_TASK_BATCH_ITEMS_MAX; u32I++)
  {
    char acP[80];
    const char *pcT = bf_mcp__task_arg_str(pstRoot, u32I, "title", NULL);
    int64 i64Bid = 0;
    if ((NULL == pcT) || ('\0' == pcT[0]))
      break;
    astSubs[u32Cnt].pcTitle = pcT;
    (void)snprintf(acP, sizeof(acP), "/params/arguments/tasks/%u/assignee_bot_id", (unsigned)u32I);
    i64Bid = dm_json_int(pstRoot, acP, 0);
    if (i64Bid <= 0)
    {
      (void)snprintf(acP, sizeof(acP), "/params/arguments/tasks/%u/bot_id", (unsigned)u32I);
      i64Bid = dm_json_int(pstRoot, acP, 0);
    }
    astSubs[u32Cnt].i64AssigneeBotID = i64Bid;
    astSubs[u32Cnt].pcStage = bf_mcp__task_arg_str(pstRoot, u32I, "stage", "stage_name");
    astSubs[u32Cnt].pcDesc = bf_mcp__task_arg_str(pstRoot, u32I, "description", "desc");
    astSubs[u32Cnt].pcAssigneeBotUIDOpt =
        bf_mcp__task_arg_str(pstRoot, u32I, "assignee_bot_uid", NULL);
    astSubs[u32Cnt].pcAcceptCriteria = bf_mcp__task_arg_str(pstRoot, u32I, "accept_criteria", NULL);
    u32Cnt++;
  }
  if (('\0' == pcTitle[0]) || (0u == u32Cnt))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing title or tasks");
    return;
  }
  if (DM_TRUE != bf_mcp__check_text_limit(pstCtx, "title", pcTitle, BF_TASK_TITLE_MAX))
    return;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    if ((DM_TRUE !=
         bf_mcp__check_text_limit(pstCtx, "title", astSubs[u32I].pcTitle, BF_TASK_TITLE_MAX)) ||
        (DM_TRUE !=
         bf_mcp__check_text_limit(pstCtx, "desc", astSubs[u32I].pcDesc, BF_TASK_DESC_MAX)) ||
        (DM_TRUE != bf_mcp__check_text_limit(pstCtx, "accept_criteria",
                                             astSubs[u32I].pcAcceptCriteria, BF_TASK_CRITERIA_MAX)))
      return;
  }
  iRc = bf_mcp__sb_dup_arg_arr(pstRoot, "ref_files", BF_TASK_REF_FILES_JSON_MAX, &pcRefJson);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(
        pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, (DM_RANGE == iRc) ? DM_RANGE : BF_MCP_E_BAD_REQ,
        (DM_RANGE == iRc) ? "ref_files exceeds 2048 bytes" : "ref_files must be string array");
    return;
  }
  memset(&stReq, 0, sizeof(stReq));
  stReq.i64ProjID = pstCtx->i64ProjID;
  stReq.pcTitle = pcTitle;
  stReq.pcMode = dm_json_str(pstRoot, "/params/arguments/mode", "ALL");
  stReq.i32QuorumCnt = (int32)dm_json_int(pstRoot, "/params/arguments/quorum_cnt", 0);
  stReq.i64WakeupBotID = dm_json_int(pstRoot, "/params/arguments/wakeup_bot_id", pstCtx->i64BotID);
  stReq.pcWakeupBotUIDOpt = dm_json_str(pstRoot, "/params/arguments/wakeup_bot_uid", NULL);
  stReq.i64CreatorBotID = pstCtx->i64BotID;
  stReq.u32TimeoutSec = (uint32)dm_json_u64(pstRoot, "/params/arguments/timeout_sec", 0u);
  stReq.i64ParentTaskID = dm_json_int(pstRoot, "/params/arguments/parent_task_id", 0);
  stReq.pcParentTaskUIDOpt = dm_json_str(pstRoot, "/params/arguments/parent_task_uid", NULL);
  stReq.pcVerbatimIntent = pcIntent;
  stReq.pcRefFilesJson = pcRefJson;
  stReq.pstTasks = astSubs;
  stReq.u32TaskCount = u32Cnt;
  if (DM_TRUE == bf_svc_sync_rpc_resolve_primary(acPrimaryDev, sizeof(acPrimaryDev)))
  {
    bf_mcp__batch_fwd_start(pstCtx, acPrimaryDev, &stReq);
    dm_json_free(pcRefJson);
    return;
  }
  pstA = bf_mcp__sb_async_new(pstCtx);
  if (NULL == pstA)
  {
    dm_json_free(pcRefJson);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  iRc = bf_task_batch_create(&stReq, bf_mcp__on_batch_create_done, pstA);
  dm_json_free(pcRefJson);
  if (DM_OK != iRc)
  {
    dm_free_tag(pstA);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
  }
}

/* ========================================================================== */
/* 3. Bot 花名册与建制装扮 MCP（BF-540）                                       */
/* ========================================================================== */

static void bf_mcp__on_bot_list_done(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots,
                                     dm_in uint32 u32Count, dm_io void *pvUser)
{
  bf_mcp_sb_async_st *pstA = (bf_mcp_sb_async_st *)pvUser;
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  uint32 u32I = 0u;
  int64 i64MgrID = 0;
  int iB = DM_OK;

  if (NULL == pstA)
    return;
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstA->u64ConnID, bf_mcp__http_status_for_err(iRc), pstA->acRpcIDRaw, iRc,
                          bf_errno_name(iRc));
    dm_free_tag(pstA);
    return;
  }
  i64MgrID = bf_ws_manager_bot_id(pstA->i64ProjID);
  iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "{\"items\":[");
  for (u32I = 0u; (DM_OK == iB) && (u32I < u32Count) && (NULL != pastBots); u32I++)
  {
    const bf_chat_bot_st *pstBot = &pastBots[u32I];
    bf_push_presence_st stPres;
    char acDir[BF_WS_PATH_CAP];
    char acHead[160];
    bool_t bDirEx = DM_FALSE;
    bool_t bIsMgr = (pstBot->i64ID == i64MgrID) ? DM_TRUE : DM_FALSE;

    acDir[0] = '\0';
    if ('\0' != pstBot->acBotUID[0])
    {
      if (DM_OK != bf_ws_resolve_bot_dir(pstBot->acBotUID, pstBot->acExecDeviceID, acDir,
                                         sizeof(acDir), &bDirEx))
      {
        (void)bf_ws_resolve_bot_dir(pstBot->acBotUID, NULL, acDir, sizeof(acDir), &bDirEx);
      }
    }
    memset(&stPres, 0, sizeof(stPres));
    stPres.eState = BF_BOT_ST_IDLE;
    (void)push_presence_get(pstBot->i64ID, &stPres);

    if (u32I > 0u)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, ",");
    (void)snprintf(acHead, sizeof(acHead),
                   "{\"bot_id\":%lld,\"id\":%lld,\"role_id\":%lld,\"is_manager\":%s,\"bot_uid\":",
                   (long long)pstBot->i64ID, (long long)pstBot->i64ID, (long long)pstBot->i64RoleID,
                   (DM_TRUE == bIsMgr) ? "true" : "false");
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstBot->acBotUID);
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"name\":", pstBot->acName);
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"role_name\":", pstBot->acRole);
    if (DM_FALSE == pstA->bCompact)
      bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap,
                               ",\"role_prompt\":", pstBot->acRolePrompt);
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"vendor\":", pstBot->acVendor);
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"model\":", pstBot->acModel);
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"effort\":", pstBot->acEffort);
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"perm_mode\":", pstBot->acPermMode);
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap,
                             ",\"exec_device_id\":", pstBot->acExecDeviceID);
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"work_dir\":", acDir);
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap,
                             ",\"presence_state\":", bf_mcp__presence_name(stPres.eState));
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap,
                                  (DM_TRUE == pstBot->bEphemeral) ? ",\"ephemeral\":true"
                                                                  : ",\"ephemeral\":false");
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"org_role\":",
                             ('\0' != pstBot->acOrgRole[0]) ? pstBot->acOrgRole
                                                            : BF_CHAT_ORG_ROLE_WORKER);
    if (DM_OK == iB)
    {
      char acParent[48];
      (void)snprintf(acParent, sizeof(acParent), ",\"parent_bot_id\":%lld",
                     (long long)pstBot->i64ParentBotID);
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acParent);
    }
    bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap,
                             ",\"parent_bot_uid\":", pstBot->acParentBotUID);
    if (DM_FALSE == pstA->bCompact)
      bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap,
                               ",\"avatar_json\":", pstBot->acAvatarJson);
    if (DM_OK == iB)
      iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  }
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "]}");
  if ((DM_OK == iB) && (NULL != pcBuf))
    bf_mcp__reply_tool_ok(pstA->u64ConnID, pstA->acRpcIDRaw, pcBuf);
  else
    bf_mcp__reply_rpc_err(pstA->u64ConnID, 500, pstA->acRpcIDRaw, DM_ALLOC, "out of memory");
  dm_free_tag(pcBuf);
  dm_free_tag(pstA);
}

static void bf_mcp__bot_op_reply_ok(dm_io bf_mcp_bot_op_st *pstOp, dm_in bool_t bDedup)
{
  char *pcBuf = NULL;
  size_t uLen = 0u;
  size_t uCap = 0u;
  char acHead[192];
  int iB = DM_OK;

  (void)snprintf(acHead, sizeof(acHead),
                 "{\"ok\":true,\"dedup\":%s,\"bot_id\":%lld,\"id\":%lld,\"role_id\":%lld,"
                 "\"dm_conv_id\":%lld,\"bot_uid\":",
                 (DM_TRUE == bDedup) ? "true" : "false", (long long)pstOp->i64TargetBotID,
                 (long long)pstOp->i64TargetBotID, (long long)pstOp->i64RoleID,
                 (long long)pstOp->i64DmConvID);
  iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, acHead);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_json_str(&pcBuf, &uLen, &uCap, pstOp->acBotUID);
  bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"avatar_json\":", pstOp->acAvatarJson);
  bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap, ",\"work_dir\":", pstOp->acWorkDir);
  bf_mcp__sb_append_kv_str(
      &iB, &pcBuf, &uLen, &uCap,
      ",\"org_role\":", ('\0' != pstOp->acOrgRole[0]) ? pstOp->acOrgRole : BF_CHAT_ORG_ROLE_WORKER);
  bf_mcp__sb_append_kv_str(&iB, &pcBuf, &uLen, &uCap,
                           ",\"parent_bot_uid\":", pstOp->acParentBotUID);
  if (DM_OK == iB)
    iB = bf_mcp__sb_append_cstr(&pcBuf, &uLen, &uCap, "}");
  if ((DM_OK == iB) && (NULL != pcBuf))
    bf_mcp__reply_tool_ok(pstOp->u64ConnID, pstOp->acRpcIDRaw, pcBuf);
  else
    bf_mcp__reply_rpc_err(pstOp->u64ConnID, 500, pstOp->acRpcIDRaw, DM_ALLOC, "out of memory");
  dm_free_tag(pcBuf);
  dm_free_tag(pstOp);
}

static void bf_mcp__bot_dedup_record(dm_in const bf_mcp_bot_op_st *pstOp)
{
  bf_mcp_bot_dedup_ent_st *pstE = &g_astBotDedup[g_u32BotDedupCursor % BF_MCP_BOT_DEDUP_CAP];
  g_u32BotDedupCursor++;
  memset(pstE, 0, sizeof(*pstE));
  pstE->bUsed = DM_TRUE;
  pstE->i64ProjID = pstOp->i64ProjID;
  bf_mcp__norm_lower_trim(pstOp->acName, pstE->acNormName, sizeof(pstE->acNormName));
  pstE->i64BotID = pstOp->i64TargetBotID;
  pstE->i64RoleID = pstOp->i64RoleID;
  pstE->i64DmConvID = pstOp->i64DmConvID;
  bf_str_copy(pstE->acBotUID, sizeof(pstE->acBotUID), pstOp->acBotUID);
  bf_str_copy(pstE->acAvatarJson, sizeof(pstE->acAvatarJson), pstOp->acAvatarJson);
  bf_str_copy(pstE->acWorkDir, sizeof(pstE->acWorkDir), pstOp->acWorkDir);
  pstE->u64AtMs = bf_mcp__now_mono_ms();
}

static const bf_mcp_bot_dedup_ent_st *bf_mcp__bot_dedup_find(dm_in int64 i64ProjID,
                                                             dm_in const char *pcName)
{
  char acNorm[128];
  uint64 u64Now = bf_mcp__now_mono_ms();
  uint32 u32I = 0u;

  bf_mcp__norm_lower_trim(pcName, acNorm, sizeof(acNorm));
  for (u32I = 0u; u32I < BF_MCP_BOT_DEDUP_CAP; u32I++)
  {
    const bf_mcp_bot_dedup_ent_st *pstE = &g_astBotDedup[u32I];
    if ((DM_TRUE != pstE->bUsed) || (pstE->i64ProjID != i64ProjID) ||
        (0 != strcmp(pstE->acNormName, acNorm)))
    {
      continue;
    }
    if ((u64Now >= pstE->u64AtMs) && ((u64Now - pstE->u64AtMs) <= BF_MCP_BOT_DEDUP_TTL_MS))
    {
      return pstE;
    }
  }
  return NULL;
}

static void bf_mcp__on_bot_workdir_done(dm_in int iRc, dm_in const bf_ws_bot_dir_st *pstDir,
                                        dm_io void *pvUser)
{
  bf_mcp_bot_op_st *pstOp = (bf_mcp_bot_op_st *)pvUser;
  if (NULL == pstOp)
    return;
  if ((DM_OK == iRc) && (NULL != pstDir))
  {
    bf_str_copy(pstOp->acWorkDir, sizeof(pstOp->acWorkDir), pstDir->acLocalWorkDir);
  }
  if (DM_FALSE == pstOp->bIsUpdate)
  {
    bf_mcp__bot_dedup_record(pstOp);
  }
  bf_mcp__bot_op_reply_ok(pstOp, DM_FALSE);
}

static void bf_mcp__on_bot_create_done(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                                       dm_io void *pvUser)
{
  bf_mcp_bot_op_st *pstOp = (bf_mcp_bot_op_st *)pvUser;
  if (NULL == pstOp)
    return;
  if ((DM_OK != iRc) || (NULL == pstOut))
  {
    bf_mcp__reply_rpc_err(pstOp->u64ConnID, bf_mcp__http_status_for_err(iRc), pstOp->acRpcIDRaw,
                          (DM_OK != iRc) ? iRc : DM_FAILD, bf_errno_name(iRc));
    dm_free_tag(pstOp);
    return;
  }
  pstOp->i64TargetBotID = pstOut->i64BotID;
  pstOp->i64RoleID = pstOut->i64RoleID;
  pstOp->i64DmConvID = pstOut->i64DmConvID;
  bf_str_copy(pstOp->acBotUID, sizeof(pstOp->acBotUID), pstOut->acBotUID);
  bf_str_copy(pstOp->acExecDev, sizeof(pstOp->acExecDev), pstOut->acExecDeviceID);
  if ((DM_TRUE == pstOp->bHasWorkDir) && ('\0' != pstOp->acWorkDir[0]) &&
      ('\0' != pstOp->acBotUID[0]))
  {
    if (DM_OK == bf_ws_bot_work_dir_set(pstOp->acBotUID, pstOp->acExecDev, NULL, pstOp->acWorkDir,
                                        bf_mcp__on_bot_workdir_done, pstOp))
    {
      return;
    }
  }
  bf_mcp__bot_dedup_record(pstOp);
  bf_mcp__bot_op_reply_ok(pstOp, DM_FALSE);
}

static void bf_mcp__bot_create_submit(dm_io bf_mcp_bot_op_st *pstOp)
{
  bf_chat_bot_create_in_st stIn;
  int iRc = DM_OK;

  memset(&stIn, 0, sizeof(stIn));
  stIn.i64ProjID = pstOp->i64ProjID;
  stIn.pcName = pstOp->acName;
  stIn.pcRole = ('\0' != pstOp->acRoleName[0]) ? pstOp->acRoleName : "助手";
  stIn.i64RoleID = pstOp->i64RoleID;
  stIn.pcVendor = ('\0' != pstOp->acVendor[0]) ? pstOp->acVendor : "agy";
  stIn.pcModel = ('\0' != pstOp->acModel[0]) ? pstOp->acModel : NULL;
  stIn.pcEffort = ('\0' != pstOp->acEffort[0]) ? pstOp->acEffort : NULL;
  stIn.pcPermMode = ('\0' != pstOp->acPermMode[0]) ? pstOp->acPermMode : NULL;
  stIn.pcAvatarJson = ('\0' != pstOp->acAvatarJson[0]) ? pstOp->acAvatarJson : NULL;
  stIn.pcExecDeviceID = ('\0' != pstOp->acExecDev[0]) ? pstOp->acExecDev : NULL;
  iRc = bf_chat_bot_create(&stIn, bf_mcp__on_bot_create_done, pstOp);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstOp->u64ConnID, bf_mcp__http_status_for_err(iRc), pstOp->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    dm_free_tag(pstOp);
  }
}

static void bf_mcp__on_bot_update_done(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                                       dm_io void *pvUser)
{
  bf_mcp_bot_op_st *pstOp = (bf_mcp_bot_op_st *)pvUser;
  if (NULL == pstOp)
    return;
  if ((DM_OK != iRc) || (NULL == pstBot))
  {
    bf_mcp__reply_rpc_err(pstOp->u64ConnID, bf_mcp__http_status_for_err(iRc), pstOp->acRpcIDRaw,
                          (DM_OK != iRc) ? iRc : DM_FAILD, bf_errno_name(iRc));
    dm_free_tag(pstOp);
    return;
  }
  pstOp->i64RoleID = pstBot->i64RoleID;
  bf_str_copy(pstOp->acBotUID, sizeof(pstOp->acBotUID), pstBot->acBotUID);
  bf_str_copy(pstOp->acAvatarJson, sizeof(pstOp->acAvatarJson), pstBot->acAvatarJson);
  bf_str_copy(pstOp->acOrgRole, sizeof(pstOp->acOrgRole), pstBot->acOrgRole);
  bf_str_copy(pstOp->acParentBotUID, sizeof(pstOp->acParentBotUID), pstBot->acParentBotUID);
  if ('\0' == pstOp->acExecDev[0])
    bf_str_copy(pstOp->acExecDev, sizeof(pstOp->acExecDev), pstBot->acExecDeviceID);
  if ((DM_TRUE == pstOp->bHasWorkDir) && ('\0' != pstOp->acBotUID[0]))
  {
    if (DM_OK == bf_ws_bot_work_dir_set(pstOp->acBotUID, pstOp->acExecDev, NULL, pstOp->acWorkDir,
                                        bf_mcp__on_bot_workdir_done, pstOp))
    {
      return;
    }
  }
  bf_mcp__bot_op_reply_ok(pstOp, DM_FALSE);
}

static void bf_mcp__bot_update_submit(dm_io bf_mcp_bot_op_st *pstOp)
{
  bf_chat_bot_update_in_st stUpd;
  int iRc = DM_OK;

  memset(&stUpd, 0, sizeof(stUpd));
  stUpd.i64BotID = pstOp->i64TargetBotID;
  if (DM_TRUE == pstOp->bHasName)
  {
    stUpd.u32BotMask |= BF_BOT_UPD_NAME;
    stUpd.pcName = pstOp->acName;
  }
  if (DM_TRUE == pstOp->bHasRoleName)
  {
    stUpd.u32BotMask |= BF_BOT_UPD_ROLE_NAME;
    stUpd.pcRole = pstOp->acRoleName;
  }
  if ((DM_TRUE == pstOp->bHasRolePrompt) && (pstOp->i64RoleID > 0))
  {
    stUpd.u32BotMask |= BF_BOT_UPD_ROLE;
    stUpd.i64RoleID = pstOp->i64RoleID;
  }
  if (DM_TRUE == pstOp->bHasAvatar)
  {
    stUpd.u32BotMask |= BF_BOT_UPD_AVATAR;
    stUpd.pcAvatarJson = pstOp->acAvatarJson;
  }
  if (DM_TRUE == pstOp->bHasOrgRole)
  {
    stUpd.u32BotMask |= BF_BOT_UPD_ORG_ROLE;
    stUpd.pcOrgRole = pstOp->acOrgRole;
  }
  if (DM_TRUE == pstOp->bHasParentBotUID)
  {
    stUpd.u32BotMask |= BF_BOT_UPD_PARENT_BOT_UID;
    stUpd.bSetParentBotUID = DM_TRUE;
    stUpd.pcParentBotUID = pstOp->acParentBotUID;
  }
  stUpd.stBindPatch.i64BotID = pstOp->i64TargetBotID;
  bf_str_copy(stUpd.stBindPatch.acDeviceID, sizeof(stUpd.stBindPatch.acDeviceID), pstOp->acExecDev);
  if (DM_TRUE == pstOp->bHasVendor)
  {
    stUpd.stBindPatch.u32Mask |= BF_BIND_MASK_VENDOR;
    bf_str_copy(stUpd.stBindPatch.acVendor, sizeof(stUpd.stBindPatch.acVendor), pstOp->acVendor);
  }
  if (DM_TRUE == pstOp->bHasModel)
  {
    stUpd.stBindPatch.u32Mask |= BF_BIND_MASK_MODEL;
    bf_str_copy(stUpd.stBindPatch.acModel, sizeof(stUpd.stBindPatch.acModel), pstOp->acModel);
  }
  if (DM_TRUE == pstOp->bHasEffort)
  {
    stUpd.stBindPatch.u32Mask |= BF_BIND_MASK_EFFORT;
    bf_str_copy(stUpd.stBindPatch.acEffort, sizeof(stUpd.stBindPatch.acEffort), pstOp->acEffort);
  }
  if (DM_TRUE == pstOp->bHasPermMode)
  {
    stUpd.stBindPatch.u32Mask |= BF_BIND_MASK_PERM_MODE;
    bf_str_copy(stUpd.stBindPatch.acPermMode, sizeof(stUpd.stBindPatch.acPermMode),
                pstOp->acPermMode);
  }
  if ((0u == stUpd.u32BotMask) && (0u == stUpd.stBindPatch.u32Mask))
  {
    if ((DM_TRUE == pstOp->bHasWorkDir) && ('\0' != pstOp->acBotUID[0]))
    {
      iRc = bf_ws_bot_work_dir_set(pstOp->acBotUID, pstOp->acExecDev, NULL, pstOp->acWorkDir,
                                   bf_mcp__on_bot_workdir_done, pstOp);
      if (DM_OK == iRc)
        return;
      bf_mcp__reply_rpc_err(pstOp->u64ConnID, bf_mcp__http_status_for_err(iRc), pstOp->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      dm_free_tag(pstOp);
      return;
    }
    bf_mcp__bot_op_reply_ok(pstOp, DM_FALSE);
    return;
  }
  iRc = bf_chat_bot_update(&stUpd, bf_mcp__on_bot_update_done, pstOp);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstOp->u64ConnID, bf_mcp__http_status_for_err(iRc), pstOp->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    dm_free_tag(pstOp);
  }
}

static void bf_mcp__on_role_upsert_done(dm_in int iRc, dm_in int64 i64RoleID,
                                        dm_in const char *pcUID, dm_io void *pvUser)
{
  bf_mcp_bot_op_st *pstOp = (bf_mcp_bot_op_st *)pvUser;
  (void)pcUID;
  if (NULL == pstOp)
    return;
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstOp->u64ConnID, bf_mcp__http_status_for_err(iRc), pstOp->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    dm_free_tag(pstOp);
    return;
  }
  pstOp->i64RoleID = i64RoleID;
  if (DM_TRUE == pstOp->bIsUpdate)
    bf_mcp__bot_update_submit(pstOp);
  else
    bf_mcp__bot_create_submit(pstOp);
}

static void bf_mcp__on_upd_bot_got(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot,
                                   dm_io void *pvUser)
{
  bf_mcp_bot_op_st *pstOp = (bf_mcp_bot_op_st *)pvUser;
  if (NULL == pstOp)
    return;
  if ((DM_OK != iRc) || (NULL == pstBot))
  {
    bf_mcp__reply_rpc_err(pstOp->u64ConnID, bf_mcp__http_status_for_err(iRc), pstOp->acRpcIDRaw,
                          (DM_OK != iRc) ? iRc : DM_NOT_FOUND, "bot not found");
    dm_free_tag(pstOp);
    return;
  }
  if (pstBot->i64ProjID != pstOp->i64ProjID)
  {
    bf_mcp__reply_rpc_err(pstOp->u64ConnID, 403, pstOp->acRpcIDRaw, BF_MCP_E_FORBIDDEN,
                          "cannot update bot from another project");
    dm_free_tag(pstOp);
    return;
  }
  pstOp->i64RoleID = pstBot->i64RoleID;
  bf_str_copy(pstOp->acBotUID, sizeof(pstOp->acBotUID), pstBot->acBotUID);
  if ('\0' == pstOp->acExecDev[0])
    bf_str_copy(pstOp->acExecDev, sizeof(pstOp->acExecDev), pstBot->acExecDeviceID);
  if (DM_FALSE == pstOp->bHasAvatar)
    bf_str_copy(pstOp->acAvatarJson, sizeof(pstOp->acAvatarJson), pstBot->acAvatarJson);
  if (DM_FALSE == pstOp->bHasOrgRole)
    bf_str_copy(pstOp->acOrgRole, sizeof(pstOp->acOrgRole), pstBot->acOrgRole);
  if (DM_FALSE == pstOp->bHasParentBotUID)
    bf_str_copy(pstOp->acParentBotUID, sizeof(pstOp->acParentBotUID), pstBot->acParentBotUID);
  if (DM_TRUE == pstOp->bHasRolePrompt)
  {
    bf_chat_role_st stRole;
    int iURc = DM_OK;
    memset(&stRole, 0, sizeof(stRole));
    stRole.i64ID = pstBot->i64RoleID;
    stRole.i64ProjID = pstOp->i64ProjID;
    bf_str_copy(stRole.acName, sizeof(stRole.acName),
                (DM_TRUE == pstOp->bHasName) ? pstOp->acName : pstBot->acName);
    bf_str_copy(stRole.acRolePrompt, sizeof(stRole.acRolePrompt), pstOp->acRolePrompt);
    iURc = bf_chat_role_upsert(&stRole, bf_mcp__on_role_upsert_done, pstOp);
    if (DM_OK != iURc)
    {
      bf_mcp__reply_rpc_err(pstOp->u64ConnID, bf_mcp__http_status_for_err(iURc), pstOp->acRpcIDRaw,
                            iURc, bf_errno_name(iURc));
      dm_free_tag(pstOp);
    }
    return;
  }
  bf_mcp__bot_update_submit(pstOp);
}

static void bf_mcp__parse_bot_avatar(dm_in const dm_json_val_t *pstRoot,
                                     dm_io bf_mcp_bot_op_st *pstOp)
{
  const char *pcAvJson = dm_json_str(pstRoot, "/params/arguments/avatar_json", NULL);
  const char *pcPreset = dm_json_str(pstRoot, "/params/arguments/avatar_preset", NULL);

  if ((NULL != pcAvJson) && ('{' == pcAvJson[0]))
  {
    bf_str_copy(pstOp->acAvatarJson, sizeof(pstOp->acAvatarJson), pcAvJson);
    pstOp->bHasAvatar = DM_TRUE;
  }
  else if ((NULL != pcPreset) && ('\0' != pcPreset[0]) &&
           (DM_TRUE == bf_mcp__resolve_plush_preset(pcPreset, pstOp->acAvatarJson,
                                                    sizeof(pstOp->acAvatarJson))))
  {
    pstOp->bHasAvatar = DM_TRUE;
  }
}

static void bf_mcp__tool_bot_create(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                    dm_in const dm_json_val_t *pstRoot)
{
  const char *pcName = dm_json_str(pstRoot, "/params/arguments/name", NULL);
  const bf_mcp_bot_dedup_ent_st *pstDup = NULL;
  bf_mcp_bot_op_st *pstOp = NULL;
  const char *pcVal = NULL;

  if (DM_TRUE == bf_mcp__reject_vault_perm_arg(pstCtx, pstRoot, "botflow_bot_create"))
    return;
  if (DM_TRUE != bf_mcp__require_tier(pstCtx, BF_MCP_TIER_DIRECTOR,
                                      "botflow_bot_create requires director bot"))
    return;
  if ((NULL == pcName) || ('\0' == pcName[0]))
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing name");
    return;
  }
  pstOp = (bf_mcp_bot_op_st *)dm_calloc_tag(1u, sizeof(*pstOp), BF_MEM_TAG_HTTP);
  if (NULL == pstOp)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstOp->u64ConnID = pstCtx->u64ConnID;
  pstOp->i64ProjID = pstCtx->i64ProjID;
  bf_str_copy(pstOp->acRpcIDRaw, sizeof(pstOp->acRpcIDRaw), pstCtx->acRpcIDRaw);
  pstDup = bf_mcp__bot_dedup_find(pstCtx->i64ProjID, pcName);
  if (NULL != pstDup)
  {
    pstOp->i64TargetBotID = pstDup->i64BotID;
    pstOp->i64RoleID = pstDup->i64RoleID;
    pstOp->i64DmConvID = pstDup->i64DmConvID;
    bf_str_copy(pstOp->acBotUID, sizeof(pstOp->acBotUID), pstDup->acBotUID);
    bf_str_copy(pstOp->acAvatarJson, sizeof(pstOp->acAvatarJson), pstDup->acAvatarJson);
    bf_str_copy(pstOp->acWorkDir, sizeof(pstOp->acWorkDir), pstDup->acWorkDir);
    bf_mcp__bot_op_reply_ok(pstOp, DM_TRUE);
    return;
  }
  bf_str_copy(pstOp->acName, sizeof(pstOp->acName), pcName);
  pcVal = dm_json_str(pstRoot, "/params/arguments/role_name",
                      dm_json_str(pstRoot, "/params/arguments/role", ""));
  bf_str_copy(pstOp->acRoleName, sizeof(pstOp->acRoleName), pcVal);
  pcVal = dm_json_str(pstRoot, "/params/arguments/role_prompt", NULL);
  if ((NULL != pcVal) && ('\0' != pcVal[0]))
  {
    pstOp->bHasRolePrompt = DM_TRUE;
    bf_str_copy(pstOp->acRolePrompt, sizeof(pstOp->acRolePrompt), pcVal);
  }
  bf_str_copy(pstOp->acVendor, sizeof(pstOp->acVendor),
              dm_json_str(pstRoot, "/params/arguments/vendor", "agy"));
  bf_str_copy(pstOp->acModel, sizeof(pstOp->acModel),
              dm_json_str(pstRoot, "/params/arguments/model", ""));
  bf_str_copy(pstOp->acEffort, sizeof(pstOp->acEffort),
              dm_json_str(pstRoot, "/params/arguments/effort", ""));
  bf_str_copy(pstOp->acPermMode, sizeof(pstOp->acPermMode),
              dm_json_str(pstRoot, "/params/arguments/perm_mode", ""));
  bf_str_copy(pstOp->acExecDev, sizeof(pstOp->acExecDev),
              dm_json_str(pstRoot, "/params/arguments/exec_device_id", ""));
  bf_mcp__parse_bot_avatar(pstRoot, pstOp);
  pcVal = dm_json_str(pstRoot, "/params/arguments/work_dir",
                      dm_json_str(pstRoot, "/params/arguments/local_work_dir", NULL));
  if (NULL != pcVal)
  {
    pstOp->bHasWorkDir = DM_TRUE;
    bf_str_copy(pstOp->acWorkDir, sizeof(pstOp->acWorkDir), pcVal);
  }
  if (DM_TRUE == pstOp->bHasRolePrompt)
  {
    bf_chat_role_st stRole;
    int iRc = DM_OK;
    memset(&stRole, 0, sizeof(stRole));
    stRole.i64ProjID = pstOp->i64ProjID;
    bf_str_copy(stRole.acName, sizeof(stRole.acName),
                ('\0' != pstOp->acRoleName[0]) ? pstOp->acRoleName : pstOp->acName);
    bf_str_copy(stRole.acRolePrompt, sizeof(stRole.acRolePrompt), pstOp->acRolePrompt);
    iRc = bf_chat_role_upsert(&stRole, bf_mcp__on_role_upsert_done, pstOp);
    if (DM_OK != iRc)
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                            iRc, bf_errno_name(iRc));
      dm_free_tag(pstOp);
    }
    return;
  }
  bf_mcp__bot_create_submit(pstOp);
}

static void bf_mcp__opt_copy_str(dm_in const char *pcVal, dm_out bool_t *pbHas, dm_out char *pcDst,
                                 dm_in size_t uCap)
{
  if (NULL != pcVal)
  {
    *pbHas = DM_TRUE;
    bf_str_copy(pcDst, uCap, pcVal);
  }
}

static void bf_mcp__tool_bot_update(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                    dm_in const dm_json_val_t *pstRoot)
{
  int64 i64Bid = dm_json_int(pstRoot, "/params/arguments/bot_id",
                             dm_json_int(pstRoot, "/params/arguments/id", 0));
  bf_mcp_bot_op_st *pstOp = NULL;
  const char *pcVal = NULL;
  int iRc = DM_OK;

  if (DM_TRUE == bf_mcp__reject_vault_perm_arg(pstCtx, pstRoot, "botflow_bot_update"))
    return;
  if (DM_TRUE != bf_mcp__require_tier(pstCtx, BF_MCP_TIER_DIRECTOR,
                                      "botflow_bot_update requires director bot"))
  {
    return;
  }
  if (i64Bid <= 0)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                          "missing bot_id");
    return;
  }
  pstOp = (bf_mcp_bot_op_st *)dm_calloc_tag(1u, sizeof(*pstOp), BF_MEM_TAG_HTTP);
  if (NULL == pstOp)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
    return;
  }
  pstOp->bIsUpdate = DM_TRUE;
  pstOp->u64ConnID = pstCtx->u64ConnID;
  pstOp->i64ProjID = pstCtx->i64ProjID;
  pstOp->i64TargetBotID = i64Bid;
  bf_str_copy(pstOp->acRpcIDRaw, sizeof(pstOp->acRpcIDRaw), pstCtx->acRpcIDRaw);
  bf_mcp__opt_copy_str(dm_json_str(pstRoot, "/params/arguments/name", NULL), &pstOp->bHasName,
                       pstOp->acName, sizeof(pstOp->acName));
  bf_mcp__opt_copy_str(dm_json_str(pstRoot, "/params/arguments/role_name",
                                   dm_json_str(pstRoot, "/params/arguments/role", NULL)),
                       &pstOp->bHasRoleName, pstOp->acRoleName, sizeof(pstOp->acRoleName));
  bf_mcp__opt_copy_str(dm_json_str(pstRoot, "/params/arguments/role_prompt", NULL),
                       &pstOp->bHasRolePrompt, pstOp->acRolePrompt, sizeof(pstOp->acRolePrompt));
  bf_mcp__opt_copy_str(dm_json_str(pstRoot, "/params/arguments/vendor", NULL), &pstOp->bHasVendor,
                       pstOp->acVendor, sizeof(pstOp->acVendor));
  bf_mcp__opt_copy_str(dm_json_str(pstRoot, "/params/arguments/model", NULL), &pstOp->bHasModel,
                       pstOp->acModel, sizeof(pstOp->acModel));
  bf_mcp__opt_copy_str(dm_json_str(pstRoot, "/params/arguments/effort", NULL), &pstOp->bHasEffort,
                       pstOp->acEffort, sizeof(pstOp->acEffort));
  bf_mcp__opt_copy_str(dm_json_str(pstRoot, "/params/arguments/perm_mode", NULL),
                       &pstOp->bHasPermMode, pstOp->acPermMode, sizeof(pstOp->acPermMode));
  bf_str_copy(pstOp->acExecDev, sizeof(pstOp->acExecDev),
              dm_json_str(pstRoot, "/params/arguments/exec_device_id", ""));
  bf_mcp__parse_bot_avatar(pstRoot, pstOp);
  bf_mcp__opt_copy_str(dm_json_str(pstRoot, "/params/arguments/work_dir",
                                   dm_json_str(pstRoot, "/params/arguments/local_work_dir", NULL)),
                       &pstOp->bHasWorkDir, pstOp->acWorkDir, sizeof(pstOp->acWorkDir));
  pcVal = dm_json_str(pstRoot, "/params/arguments/org_role", NULL);
  if (NULL != pcVal)
  {
    if ((0 != strcmp(pcVal, BF_CHAT_ORG_ROLE_WORKER)) &&
        (0 != strcmp(pcVal, BF_CHAT_ORG_ROLE_FOREMAN)))
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 400, pstCtx->acRpcIDRaw, BF_MCP_E_BAD_REQ,
                            "invalid org_role (expected worker|foreman)");
      dm_free_tag(pstOp);
      return;
    }
    pstOp->bHasOrgRole = DM_TRUE;
    bf_str_copy(pstOp->acOrgRole, sizeof(pstOp->acOrgRole), pcVal);
  }
  bf_mcp__opt_copy_str(dm_json_str(pstRoot, "/params/arguments/parent_bot_uid", NULL),
                       &pstOp->bHasParentBotUID, pstOp->acParentBotUID,
                       sizeof(pstOp->acParentBotUID));
  iRc = bf_chat_bot_get(i64Bid, bf_mcp__on_upd_bot_got, pstOp);
  if (DM_OK != iRc)
  {
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
    dm_free_tag(pstOp);
  }
}

/* ========================================================================== */
/* 4. 总分派入口（bf_api_mcp_tools.c 调用）                                    */
/* ========================================================================== */

bool_t bf_mcp__dispatch_sched_bot(dm_in const bf_mcp_call_ctx_st *pstCtx,
                                  dm_in const char *pcToolName, dm_in const dm_json_val_t *pstRoot)
{
  bf_mcp_sb_async_st *pstA = NULL;
  int iRc = DM_OK;

  if (0 == strcmp(pcToolName, "botflow_task_schedule_list"))
  {
    if (NULL == (pstA = bf_mcp__sb_async_new(pstCtx)))
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
      return DM_TRUE;
    }
    iRc = bf_task_schedule_list(pstCtx->i64ProjID,
                                dm_json_int(pstRoot, "/params/arguments/bot_id", 0),
                                bf_mcp__on_sched_list_done, pstA);
  }
  else if (0 == strcmp(pcToolName, "botflow_task_schedule_upsert"))
    return bf_mcp__tool_sched_upsert(pstCtx, pstRoot), DM_TRUE;
  else if (0 == strcmp(pcToolName, "botflow_task_schedule_delete"))
    return bf_mcp__tool_sched_delete(pstCtx, pstRoot), DM_TRUE;
  else if (0 == strcmp(pcToolName, "botflow_task_batch_create"))
    return bf_mcp__tool_task_batch_create(pstCtx, pstRoot), DM_TRUE;
  else if (0 == strcmp(pcToolName, "botflow_bot_list"))
  {
    if (NULL == (pstA = bf_mcp__sb_async_new(pstCtx)))
    {
      bf_mcp__reply_rpc_err(pstCtx->u64ConnID, 500, pstCtx->acRpcIDRaw, DM_ALLOC, "out of memory");
      return DM_TRUE;
    }
    pstA->bCompact = dm_json_bool(pstRoot, "/params/arguments/compact", DM_TRUE);
    iRc = bf_chat_bot_list(pstCtx->i64ProjID,
                           dm_json_bool(pstRoot, "/params/arguments/include_hidden", DM_FALSE),
                           bf_mcp__on_bot_list_done, pstA);
  }
  else if (0 == strcmp(pcToolName, "botflow_bot_create"))
    return bf_mcp__tool_bot_create(pstCtx, pstRoot), DM_TRUE;
  else if (0 == strcmp(pcToolName, "botflow_bot_update"))
    return bf_mcp__tool_bot_update(pstCtx, pstRoot), DM_TRUE;
  else
    return DM_FALSE;

  if (DM_OK != iRc)
  {
    dm_free_tag(pstA);
    bf_mcp__reply_rpc_err(pstCtx->u64ConnID, bf_mcp__http_status_for_err(iRc), pstCtx->acRpcIDRaw,
                          iRc, bf_errno_name(iRc));
  }
  return DM_TRUE;
}
