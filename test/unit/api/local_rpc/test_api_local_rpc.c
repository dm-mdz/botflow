/**
 ******************************************************************************
 * @file    test_api_local_rpc.c
 * @brief   L4 Local RPC 全量单元测试：
 *          - 171 项 RPC 契约表注册与废弃 6402 未注册校验；
 *          - 全部 10 项 SENSITIVE RPC 缺 0x04 拒收与带 0x04 正常路由；
 *          - MOBILE 角色 AUD-15(5665) / 远控开关 / extra_dirs(5925) 硬拦截及 6 项 UI 收窄；
 *          - B1~B5 + M4/M6 全链路路由（含 6427 切主与掉线不自动切、6428/6429 纳管、
 *            6417 安全关、6411 30天墓碑窗、P4-B/P4-C 扩展回调挂接）；
 *          - 退出前断言 dm_mem_leaked_bytes() == 0。
 ******************************************************************************
 */

#include "api/agent_acp/bf_api_acp.h"
#include "../../common/bf_test_rpc_sync.h"
#include "../../common/bf_test_vault_helper.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/proc/bf_svc_proc.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"
#include "svc/usage/bf_svc_usage_ext.h"

extern int bf_api_local_rpc_register_ext(dm_in uint32 u32ModID, dm_in bf_api_rpc_ext_fn pfHandler,
                                         dm_io void *pvUser);
extern int bf_api_local_rpc_dispatch_mutable(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                             dm_in uint32 u32LinkID, dm_io uint8 *pu8ReqJson,
                                             dm_in size_t uReqLen, dm_in bf_api_rpc_done_cb pfDone,
                                             dm_io void *pvUser);
extern int gate_vault_seal_envelope(dm_in const char *pcTicketID, dm_in const char *pcTargetPubHex,
                                    dm_in const char *pcSecretJson, dm_in size_t uSecretLen,
                                    dm_out char *pcEnvJsonOut, dm_in size_t uEnvCap);

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
  do                                                                                               \
  {                                                                                                \
    int64 _va = (int64)(a);                                                                        \
    int64 _vb = (int64)(b);                                                                        \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a,      \
                    (long long)_va, #b, (long long)_vb);                                           \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct test_cluster_bridge
{
  bf_cluster_bot_info_st stBot;
  int64 i64WallMs;
  uint64 u64MonoMs;
  uint32 u32ProxyCalls;
  uint32 u32McpCalls;
  uint32 u32TurnCancelCalls;
  int64 i64LastCancelTurnID;
  int64 i64LastCancelBotID;
  uint32 u32RemoteSteerCalls;
  int64 i64LastSteerTurnID;
  char acLastSteerOriginDev[64];
  char acLastSteerPrompt[128];
} test_cluster_bridge_st;

static test_cluster_bridge_st g_stBr;

static uint64 br__mono_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stBr.u64MonoMs;
}

static int64 br__wall_ms(dm_io void *pvUser)
{
  (void)pvUser;
  return g_stBr.i64WallMs;
}

static int br__bot_get(dm_in int64 i64BotID, dm_out bf_cluster_bot_info_st *pstOut,
                       dm_io void *pvUser)
{
  (void)pvUser;
  if (i64BotID != g_stBr.stBot.i64BotID)
  {
    return DM_NOT_FOUND;
  }
  *pstOut = g_stBr.stBot;
  return DM_OK;
}

static int br__bot_commit_switch(dm_in int64 i64BotID, dm_in const char *pcTargetDevID,
                                 dm_in bool_t bHasExpectedEpoch, dm_in int64 i64ExpectedEpoch,
                                 dm_out int64 *pi64NewEpoch, dm_io void *pvUser)
{
  (void)pvUser;
  if (i64BotID != g_stBr.stBot.i64BotID)
  {
    return DM_NOT_FOUND;
  }
  if ((DM_TRUE == bHasExpectedEpoch) && (i64ExpectedEpoch != g_stBr.stBot.i64BindEpoch))
  {
    return BF_CLUSTER_E_STALE_EPOCH;
  }
  (void)snprintf(g_stBr.stBot.acExecDeviceID, sizeof(g_stBr.stBot.acExecDeviceID), "%s",
                 pcTargetDevID);
  g_stBr.stBot.i64BindEpoch++;
  if (NULL != pi64NewEpoch)
  {
    *pi64NewEpoch = g_stBr.stBot.i64BindEpoch;
  }
  return DM_OK;
}

static int br__bot_wake_queued(dm_in int64 i64BotID, dm_out uint32 *pu32Dispatched,
                               dm_io void *pvUser)
{
  (void)pvUser;
  if (i64BotID == g_stBr.stBot.i64BotID)
  {
    *pu32Dispatched = g_stBr.stBot.u32QueuedCount;
    g_stBr.stBot.u32QueuedCount = 0u;
  }
  return DM_OK;
}

static int br__ext_proxy(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                         dm_in const char *pcReqJson, dm_in size_t uReqLen,
                         dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                         dm_io void *pvExtUser)
{
  (void)u32Role;
  (void)u8Flags;
  (void)u32LinkID;
  (void)pcReqJson;
  (void)uReqLen;
  (void)pvExtUser;
  g_stBr.u32ProxyCalls++;
  if (NULL != pfDone)
  {
    static const char s_acRes[] = "{\"ok\":true,\"mounted\":true}";
    pfDone(DM_OK, s_acRes, sizeof(s_acRes) - 1u, pvDoneUser);
  }
  return DM_OK;
}

static int br__ext_mcp(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                       dm_in const char *pcReqJson, dm_in size_t uReqLen,
                       dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvDoneUser,
                       dm_io void *pvExtUser)
{
  (void)u32Role;
  (void)u8Flags;
  (void)u32LinkID;
  (void)pcReqJson;
  (void)uReqLen;
  (void)pvExtUser;
  g_stBr.u32McpCalls++;
  if (NULL != pfDone)
  {
    static const char s_acRes[] = "{\"ok\":true,\"count\":24,\"ext\":true}";
    pfDone(DM_OK, s_acRes, sizeof(s_acRes) - 1u, pvDoneUser);
  }
  return DM_OK;
}

static int br__on_turn_cancel(dm_in int64 i64TurnID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)pvUser;
  g_stBr.u32TurnCancelCalls++;
  g_stBr.i64LastCancelTurnID = i64TurnID;
  g_stBr.i64LastCancelBotID = i64BotID;
  return DM_OK;
}

static int br__on_remote_turn_steer(dm_in const char *pcOriginDeviceID, dm_in const char *pcTurnUID,
                                    dm_in int64 i64OriginTurnID, dm_in const char *pcBotUid,
                                    dm_in const char *pcPrompt, dm_in const char *pcAttachJson,
                                    dm_io void *pvUser)
{
  (void)pcTurnUID;
  (void)pcBotUid;
  (void)pcAttachJson;
  (void)pvUser;
  g_stBr.u32RemoteSteerCalls++;
  g_stBr.i64LastSteerTurnID = i64OriginTurnID;
  (void)snprintf(g_stBr.acLastSteerOriginDev, sizeof(g_stBr.acLastSteerOriginDev), "%s",
                 (NULL != pcOriginDeviceID) ? pcOriginDeviceID : "");
  (void)snprintf(g_stBr.acLastSteerPrompt, sizeof(g_stBr.acLastSteerPrompt), "%s",
                 (NULL != pcPrompt) ? pcPrompt : "");
  return DM_OK;
}

static void make_temp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  size_t uI = 0u;
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  CHECK_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  /* Windows 路径反斜杠统一规范化为 '/'，避免直接拼入 JSON 字符串触发 DM_JSON_SYNTAX(-101032) */
  for (uI = 0u; '\0' != acTmp[uI]; uI++)
  {
    if ('\\' == acTmp[uI])
    {
      acTmp[uI] = '/';
    }
  }
  memset(au8Rand, 0, sizeof(au8Rand));
  CHECK_EQ(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf_p4a_rpc_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  (void)dm_fs_rm_rf(pcOut);
  CHECK_EQ(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

static void drain_loop(void)
{
  int i = 0;
  for (i = 0; i < 16; i++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
  }
}

static int dispatch_str(uint32 u32Role, uint8 u8Flags, uint32 u32LinkID, const char *pcJson,
                        bf_api_rpc_resp_st *pstResp)
{
  return bf_api_local_rpc_dispatch(u32Role, u8Flags, u32LinkID, pcJson, strlen(pcJson), pstResp);
}

static void test_sensitive_10_and_roles(void)
{
  static const struct
  {
    uint32 u32LinkID;
    uint32 u32Role;
    int iExpectMissing;
  } s_astSens[10] = {{BF_RPC_DM_HELLO, DM_ROLE_CLI, BF_SEC_E_SENSITIVE_REQUIRED},
                     {BF_RPC_SEC_VAULT_SUBMIT, DM_ROLE_CLI, BF_SEC_E_SENSITIVE_REQUIRED},
                     {BF_RPC_SEC_VAULT_UPSERT, DM_ROLE_CLI, BF_SEC_E_SENSITIVE_REQUIRED},
                     {BF_RPC_ACCT_PROVIDER_UPSERT, DM_ROLE_CLI, BF_SEC_E_SENSITIVE_REQUIRED},
                     {BF_RPC_ACCT_PROXY_SET, DM_ROLE_CLI, BF_SEC_E_SENSITIVE_REQUIRED},
                     {BF_RPC_TOOL_BROWSER_AUTOFILL, DM_ROLE_CLI, BF_SEC_E_SENSITIVE_REQUIRED},
                     {BF_RPC_VOICE_ASR_CONFIG_SET, DM_ROLE_CLI, BF_SEC_E_SENSITIVE_REQUIRED},
                     {BF_RPC_DEV_SEC_TICKET_FORWARD, DM_ROLE_CLI, BF_SEC_E_SENSITIVE_REQUIRED},
                     {BF_RPC_DEV_CLUSTER_ENROLL, DM_ROLE_CLI, BF_SEC_E_SENSITIVE_REQUIRED},
                     {BF_RPC_PROXY_UPSTREAM_UPSERT, DM_ROLE_CLI, BF_PROXY_E_SENSITIVE_REQUIRED}};
  static const uint32 s_au32UiNarrowed[5] = {
      BF_RPC_PROC_FIND, BF_RPC_SEC_VAULT_REQUEST_TICKET, BF_RPC_DEV_SEC_TICKET_FORWARD,
      BF_RPC_TOOL_BROWSER_EXTRACT, BF_RPC_TOOL_TAKEOVER_REQUEST};
  bf_api_rpc_resp_st stResp;
  uint32 u32I = 0u;

  /* 1. 218 RPCs registered (BF-762 5656/5657; BF-761 5714/5715; BF-660/683/701 4620..4623+6435;
   * BF-652 6436..6440; BF-836 4624+6441..6444; BF-868 5384; Wave-2 5724..5728+5938;
   * Train-3 W0 5939..5941+6445) */
  CHECK_EQ(bf_api_local_rpc_count(), BF_RPC_COUNT);
  CHECK_EQ(BF_RPC_COUNT, 222u);
  CHECK(0u == (bf_api_local_rpc_find(BF_RPC_TOOL_CUA_UPGRADE)->u32RolesMask & DM_ROLE_MOBILE));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_CHAT_MSG_PROMOTE));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_AGENT_RULES_GET));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_AGENT_RULES_SET));
  CHECK(0u == (bf_api_local_rpc_find(BF_RPC_AGENT_RULES_SET)->u32RolesMask & DM_ROLE_MOBILE));
  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_MOBILE, 0u, BF_RPC_AGENT_RULES_SET,
                                     "{\"content\":\"hi\"}", 16u, &stResp),
           DM_PERM);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_TOOL_PLUGIN_LIST));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_TOOL_PLUGIN_ENABLE));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_TOOL_PLUGIN_LAUNCH));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_TOOL_HOST_ASSETS_SCAN));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_CHAT_BOT_RETIRED_LIST));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_CHAT_BOT_WORKER_SPAWN));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_CHAT_BOT_WORKER_RETIRE));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_CHAT_BOT_WORKER_WAKE));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_CHAT_MSG_WITHDRAW));
  CHECK(NULL == bf_api_local_rpc_find(5922u));
  CHECK(NULL == bf_api_local_rpc_find(5927u));
  CHECK(NULL == bf_api_local_rpc_find(5928u));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_DEV_TURN_STEER));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_DEV_BOT_WORK_DIR_GET));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_DEV_BOT_WORK_DIR_SET));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_PROXY_UPSTREAM_TEST));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_VOICE_ASR_CONFIG_GET));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_VOICE_ASR_CONFIG_SET));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_VOICE_ASR_TEST));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_VOICE_ASR_TRANSCRIBE));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_CHAT_STREAM_RESUME));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_CHAT_HANDOFF_STATUS));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_CHAT_HANDOFF_TRIGGER));
  CHECK(NULL != bf_api_local_rpc_find(BF_RPC_CATALOG_HIDDEN_MODELS_SET));
  CHECK(NULL == bf_api_local_rpc_find(6402u));
  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, 6402u, "{}", 2u, &stResp),
           DM_LINK_ERR_NOT_FOUND);
  bf_api_local_rpc_resp_free(&stResp);

  /* 2. All 10 sensitive RPCs reject missing DM_FRAME_F_SENSITIVE (0x04) */
  for (u32I = 0u; u32I < 10u; u32I++)
  {
    int iRc = bf_api_local_rpc_dispatch(s_astSens[u32I].u32Role, 0u, s_astSens[u32I].u32LinkID,
                                        "{}", 2u, &stResp);
    CHECK_EQ(iRc, s_astSens[u32I].iExpectMissing);
    bf_api_local_rpc_resp_free(&stResp);
  }

  /* 3. Sensitive RPCs with 0x04 work & enforce rules */
  CHECK_EQ(dispatch_str(DM_ROLE_MOBILE, DM_FRAME_F_SENSITIVE, BF_RPC_DM_HELLO,
                        "{\"role\":\"mobile\",\"device_form_factor\":\"tablet\",\"role_tier\":20}",
                        &stResp),
           DM_INVALID);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_str(DM_ROLE_CLI, DM_FRAME_F_SENSITIVE, BF_RPC_DM_HELLO,
                        "{\"proto_ver\":3,\"role\":\"cli\",\"future_flag\":1}", &stResp),
           DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"boot_id\""));
  bf_api_local_rpc_resp_free(&stResp);

  /* acct.proxy.set + get (zero password echo) */
  CHECK_EQ(dispatch_str(
               DM_ROLE_CLI, DM_FRAME_F_SENSITIVE, BF_RPC_ACCT_PROXY_SET,
               "{\"url\":\"http://127.0.0.1:7890\",\"username\":\"u\",\"password\":\"TopSecret!\"}",
               &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_ACCT_PROXY_GET, "{}", &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"has_password\":true"));
  CHECK(NULL == strstr(stResp.pcJson, "TopSecret!"));
  bf_api_local_rpc_resp_free(&stResp);

  /* sec.vault.request_ticket -> X25519 seal -> sec.vault.submit */
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_SEC_VAULT_REQUEST_TICKET,
                        "{\"proj_id\":1,\"bot_id\":2,\"scope\":\"github.com\"}", &stResp),
           DM_OK);
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
    const char *pcTid = NULL;
    const char *pcPubHex = NULL;
    const char *pcInner = "{\"username\":\"alice\",\"secret\":\"VaultPass#1\"}";
    char acEnv[2048];
    CHECK(NULL != pstDoc);
    pcTid = dm_json_str(dm_json_doc_root(pstDoc), "/ticket_id", "");
    pcPubHex = dm_json_str(dm_json_doc_root(pstDoc), "/target_x25519_pub_hex", "");
    CHECK(('\0' != pcTid[0]) && ('\0' != pcPubHex[0]));
    memset(acEnv, 0, sizeof(acEnv));
    CHECK_EQ(
        gate_vault_seal_envelope(pcTid, pcPubHex, pcInner, strlen(pcInner), acEnv, sizeof(acEnv)),
        DM_OK);
    dm_json_doc_free(pstDoc);
    bf_api_local_rpc_resp_free(&stResp);

    CHECK_EQ(
        dispatch_str(DM_ROLE_CLI, DM_FRAME_F_SENSITIVE, BF_RPC_SEC_VAULT_SUBMIT, acEnv, &stResp),
        DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"ref_id\""));
    bf_api_local_rpc_resp_free(&stResp);
  }

  /* 4. AUD-15 MOBILE hard blocks + Phase 3 UI narrowing (TC-CLI-054) */
  CHECK_EQ(
      dispatch_str(DM_ROLE_MOBILE, 0u, BF_RPC_TOOL_CU_LEASE_RELEASE, "{\"force\":true}", &stResp),
      DM_PERM);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_str(DM_ROLE_MOBILE, 0u, BF_RPC_CHAT_BOT_EXTRA_DIRS_SET,
                        "{\"bot_id\":1,\"dirs\":[\"/tmp\"]}", &stResp),
           DM_PERM);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_str(DM_ROLE_MOBILE, 0u, BF_RPC_DEV_REMOTE_CONTROL_POLICY,
                        "{\"action\":\"set\",\"allow_desktop_takeover\":true}", &stResp),
           DM_PERM);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_str(DM_ROLE_MOBILE, 0u, BF_RPC_DEV_REMOTE_CONTROL_POLICY,
                        "{\"action\":\"get\"}", &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  /* BF-693: 9 updated + 4 new RPCs allow DM_ROLE_MOBILE; 5665/5925 stay strictly forbidden */
  {
    static const uint32 s_au32MobAllowed[13] = {
        BF_RPC_ACCT_ASSET_ASSIGN,     BF_RPC_ACCT_ASSET_UNASSIGN,    BF_RPC_ACCT_ASSET_DELETE,
        BF_RPC_MCP_TOOLS_LIST,        BF_RPC_ACCT_BUDGET_SET,        BF_RPC_TOOL_FILE_PREVIEW_TOKEN,
        BF_RPC_CHAT_BOT_WORKER_SPAWN, BF_RPC_CHAT_BOT_WORKER_RETIRE, BF_RPC_CHAT_BOT_WORKER_WAKE,
        BF_RPC_TOOL_PLUGIN_LIST,      BF_RPC_TOOL_PLUGIN_ENABLE,     BF_RPC_TOOL_PLUGIN_LAUNCH,
        BF_RPC_TOOL_HOST_ASSETS_SCAN};
    for (u32I = 0u; u32I < 13u; u32I++)
    {
      const bf_rpc_meta_st *pstM = bf_api_local_rpc_find(s_au32MobAllowed[u32I]);
      CHECK(NULL != pstM);
      CHECK(0u != (pstM->u32RolesMask & DM_ROLE_MOBILE));
    }
    CHECK(0u ==
          (bf_api_local_rpc_find(BF_RPC_TOOL_CU_LEASE_RELEASE)->u32RolesMask & DM_ROLE_MOBILE));
    CHECK(0u ==
          (bf_api_local_rpc_find(BF_RPC_CHAT_BOT_EXTRA_DIRS_SET)->u32RolesMask & DM_ROLE_MOBILE));
  }

  for (u32I = 0u; u32I < 5u; u32I++)
  {
    CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, s_au32UiNarrowed[u32I],
                                       "{}", 2u, &stResp),
             DM_PERM);
    bf_api_local_rpc_resp_free(&stResp);
  }
  /* P2-R3: DM_ROLE_UI is allowed on tool.browser.autofill (5652) when 0x04 is set, blocked without
   * 0x04 */
  CHECK_EQ(
      bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_TOOL_BROWSER_AUTOFILL, "{}", 2u, &stResp),
      BF_SEC_E_SENSITIVE_REQUIRED);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK_EQ(dispatch_str(
               DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_TOOL_BROWSER_AUTOFILL,
               "{\"proj_id\":1,\"ref_id\":\"vault_ui_test\","
               "\"expected_origin\":\"https://a.example\",\"target_url\":\"https://b.example\"}",
               &stResp),
           BF_TOOL_E_ACL_DENIED);
  bf_api_local_rpc_resp_free(&stResp);
}

static void on_test_shell_autofill_ws(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcFrame,
                                      dm_in size_t uLen, dm_in bool_t bClosed, dm_io void *pvUser)
{
  (void)bClosed;
  (void)pvUser;
  if ((NULL != pcFrame) && (uLen > 0u) && (NULL != strstr(pcFrame, "browser_autofill_req")))
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read(pcFrame, uLen, 65536u, &iErr);
    if (NULL != pstD)
    {
      const char *pcReqID = dm_json_str(dm_json_doc_root(pstD), "/payload/req_id", "");
      if ('\0' != pcReqID[0])
      {
        uint8 au8Ack[256];
        int iN = snprintf((char *)au8Ack, sizeof(au8Ack),
                          "{\"id\":99,\"link_id\":5652,\"params\":{\"bridge_reply\":true,"
                          "\"req_id\":\"%s\",\"ok\":true,\"filled\":1}}",
                          pcReqID);
        if ((iN > 0) && ((size_t)iN < sizeof(au8Ack)))
        {
          bf__rpc_handle_ws_msg(u64ConnID, DM_FALSE, au8Ack, (uint32)iN, NULL, NULL);
        }
      }
      dm_json_doc_free(pstD);
    }
  }
}

static void test_b1_to_b5_and_ext_routes(const char *pcWorkDir)
{
  bf_api_rpc_resp_st stResp;
  int64 i64ProjID = 0;
  int64 i64BotID = 0;
  int64 i64ConvID = 0;
  int64 i64TaskID = 0;
  char acReq[1024];
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;

  /* B1: proj create + list */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"name\":\"P4Demo\",\"work_dir\":\"%s\",\"stage\":\"dev\",\"vendor\":\"agy\"}",
                 pcWorkDir);
  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_CHAT_PROJ_CREATE, acReq, strlen(acReq),
                                     &stResp),
           DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  CHECK(NULL != pstDoc);
  i64ProjID = dm_json_int(dm_json_doc_root(pstDoc), "/id", 0);
  CHECK(i64ProjID > 0);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_CHAT_PROJ_LIST, "{}", 2u, &stResp),
           DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "P4Demo"));
  bf_api_local_rpc_resp_free(&stResp);

  /* B2: bot create + conv + msg send + history + mem */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":%lld,\"name\":\"Coder\",\"vendor\":\"claude\"}",
                 (long long)i64ProjID);
  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_CHAT_BOT_CREATE, acReq, strlen(acReq),
                                     &stResp),
           DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  CHECK(NULL != pstDoc);
  i64BotID = dm_json_int(dm_json_doc_root(pstDoc), "/id", 0);
  i64ConvID = dm_json_int(dm_json_doc_root(pstDoc), "/dm_conv_id", 0);
  CHECK((i64BotID > 0) && (i64ConvID > 0));
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":%lld,\"text\":\"hello local rpc\",\"client_msg_id\":\"m1\"}",
                 (long long)i64ConvID);
  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_CHAT_MSG_SEND, acReq, strlen(acReq),
                                     &stResp),
           DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"conv_seq\":1"));
  bf_api_local_rpc_resp_free(&stResp);

  /* B3: task create + submit + accept */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":%lld,\"bot_id\":%lld,\"title\":\"Implement LocalRPC\"}",
                 (long long)i64ProjID, (long long)i64BotID);
  CHECK_EQ(
      bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_TASK_CREATE, acReq, strlen(acReq), &stResp),
      DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  CHECK(NULL != pstDoc);
  i64TaskID = dm_json_int(dm_json_doc_root(pstDoc), "/id", 0);
  CHECK(i64TaskID > 0);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"note\":\"ready\"}", (long long)i64TaskID);
  CHECK_EQ(
      bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_TASK_SUBMIT, acReq, strlen(acReq), &stResp),
      DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld}", (long long)i64TaskID);
  CHECK_EQ(
      bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_TASK_ACCEPT, acReq, strlen(acReq), &stResp),
      DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  /* B4: browser ACL + BF-242 lock + attach policy + CUA status */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":%lld,\"mode\":\"blacklist\",\"pattern\":\"*evil.test*\"}",
                 (long long)i64ProjID);
  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_TOOL_BROWSER_ACL_SET, acReq,
                                     strlen(acReq), &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  /* BF-1023(c): DM_ROLE_MOBILE allowed on read-only 5649 tool.browser.acl.list; writes stay DM_PERM
   */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld}", (long long)i64ProjID);
  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_MOBILE, 0u, BF_RPC_TOOL_BROWSER_ACL_LIST, acReq,
                                     strlen(acReq), &stResp),
           DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
  CHECK(NULL != pstDoc);
  CHECK(NULL != strstr(stResp.pcJson, "*evil.test*"));
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":%lld,\"mode\":\"blacklist\",\"pattern\":\"*mob.test*\"}",
                 (long long)i64ProjID);
  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_MOBILE, 0u, BF_RPC_TOOL_BROWSER_ACL_SET, acReq,
                                     strlen(acReq), &stResp),
           DM_PERM);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_MOBILE, 0u, BF_RPC_TOOL_BROWSER_ACL_DELETE,
                                     "{\"id\":1}", 8u, &stResp),
           DM_PERM);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_MOBILE, 0u, BF_RPC_DEV_REMOTE_CONTROL_POLICY,
                                     "{\"action\":\"set\",\"allow_desktop_takeover\":false}", 47u,
                                     &stResp),
           DM_PERM);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_TOOL_ATTACHMENT_POLICY_SET,
                                     "{\"retention_days\":45}", 21u, &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_TOOL_ATTACHMENT_POLICY_GET, "{}", 2u,
                                     &stResp),
           DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"retention_days\":45"));
  bf_api_local_rpc_resp_free(&stResp);

  /* B5: 6427 exec switch + offline no-auto-switch + 6428/6429 managed + 6417 + 6411 */
  g_stBr.stBot.i64BotID = 2;
  (void)snprintf(g_stBr.stBot.acVendor, sizeof(g_stBr.stBot.acVendor), "claude");
  (void)snprintf(g_stBr.stBot.acExecDeviceID, sizeof(g_stBr.stBot.acExecDeviceID), "dev_mac");
  g_stBr.stBot.i64BindEpoch = 1;
  g_stBr.stBot.u32QueuedCount = 2u;

  /* Switch to Win11 (harness ready) with expected_bind_epoch=1 -> epoch=2 */
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                        "{\"bot_id\":2,\"target_device_id\":\"dev_win\",\"expected_bind_epoch\":1}",
                        &stResp),
           DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"bind_epoch\":2"));
  CHECK(NULL != strstr(stResp.pcJson, "\"dispatched_queued\":2"));
  bf_api_local_rpc_resp_free(&stResp);

  /* Stale expected_bind_epoch=1 -> -209004 */
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                        "{\"bot_id\":2,\"target_device_id\":\"dev_mac\",\"expected_bind_epoch\":1}",
                        &stResp),
           BF_CLUSTER_E_STALE_EPOCH);
  bf_api_local_rpc_resp_free(&stResp);

  /* Missing harness -> -209021 */
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                        "{\"bot_id\":2,\"target_device_id\":\"dev_office\"}", &stResp),
           BF_CLUSTER_E_HARNESS_NOT_ENABLED);
  bf_api_local_rpc_resp_free(&stResp);

  /* Target goes offline (>45s): system NEVER auto-switches exec_device_id */
  g_stBr.i64WallMs += 50000LL;
  g_stBr.u64MonoMs += 50000ULL;
  CHECK_EQ(bf_cluster_watchdog_tick(g_stBr.i64WallMs, g_stBr.u64MonoMs), DM_OK);
  CHECK(0 == strcmp(g_stBr.stBot.acExecDeviceID, "dev_win"));
  CHECK_EQ(g_stBr.stBot.i64BindEpoch, 2);

  /* Managed devices set/list allows harness-less dev_office */
  CHECK_EQ(
      dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_BOT_MANAGED_DEVICES_SET,
                   "{\"bot_id\":2,\"items\":[{\"target_device_id\":\"dev_office\",\"enabled\":true,"
                   "\"scope_mask\":7}]}",
                   &stResp),
      DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"managed_count\":1"));
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(
      dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_BOT_MANAGED_DEVICES_LIST, "{\"bot_id\":2}", &stResp),
      DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"dev_office\""));
  bf_api_local_rpc_resp_free(&stResp);

  /* 6417 dev.tool.exec Gate 1: offline -> -209007; after heartbeat online & unmanaged -> -209023 */
  CHECK_EQ(dispatch_str(
               DM_ROLE_PEER, 0u, BF_RPC_DEV_TOOL_EXEC,
               "{\"bot_id\":2,\"origin_device_id\":\"dev_mac\",\"target_device_id\":\"dev_win\","
               "\"op\":\"file.read\"}",
               &stResp),
           BF_CLUSTER_E_DEVICE_OFFLINE);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(bf_cluster_node_heartbeat("dev_win", 5u, 10u), DM_OK);
  CHECK_EQ(dispatch_str(
               DM_ROLE_PEER, 0u, BF_RPC_DEV_TOOL_EXEC,
               "{\"bot_id\":2,\"origin_device_id\":\"dev_mac\",\"target_device_id\":\"dev_win\","
               "\"op\":\"file.read\"}",
               &stResp),
           BF_CLUSTER_E_NOT_MANAGED);
  bf_api_local_rpc_resp_free(&stResp);

  /* 6411 dev.sync.oplog_pull >30d tombstone window -> BF_SYNC_E_SNAPSHOT_REQUIRED */
  CHECK_EQ(dispatch_str(DM_ROLE_PEER, 0u, BF_RPC_DEV_SYNC_OPLOG_PULL,
                        "{\"since_seq\":0,\"since_ms\":1000}", &stResp),
           BF_SYNC_E_SNAPSHOT_REQUIRED);
  bf_api_local_rpc_resp_free(&stResp);

  /* Pluggable P4-C proxy & P4-B MCP callbacks */
  CHECK_EQ(bf_api_local_rpc_register_ext(BF_MOD_ID_API_PROXY, br__ext_proxy, NULL), DM_OK);
  CHECK_EQ(bf_api_local_rpc_register_ext(BF_MOD_ID_API_MCP, br__ext_mcp, NULL), DM_OK);
  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_PROXY_STATUS, "{}", 2u, &stResp),
           DM_OK);
  CHECK_EQ(g_stBr.u32ProxyCalls, 1u);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_MCP_TOOLS_LIST, "{}", 2u, &stResp),
           DM_OK);
  CHECK_EQ(g_stBr.u32McpCalls, 1u);
  bf_api_local_rpc_resp_free(&stResp);
}

typedef struct cap_link_reply
{
  bool_t bCalled;
  int iRc;
  char acBody[512];
} cap_link_reply_st;

static void on_cap_link_reply(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                              dm_io void *pvUser)
{
  cap_link_reply_st *pstC = (cap_link_reply_st *)pvUser;
  size_t uCopy = (uLen < (sizeof(pstC->acBody) - 1u)) ? uLen : (sizeof(pstC->acBody) - 1u);
  pstC->bCalled = DM_TRUE;
  pstC->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
  {
    memcpy(pstC->acBody, pcJson, uCopy);
  }
  pstC->acBody[uCopy] = '\0';
}

typedef struct cap_http_reply
{
  bool_t bCalled;
  int iStatus;
  char acBody[512];
} cap_http_reply_st;

static void on_cap_http_reply(dm_in int iStatus, dm_in const char *pcBody, dm_in size_t uLen,
                              dm_io void *pvUser)
{
  cap_http_reply_st *pstC = (cap_http_reply_st *)pvUser;
  size_t uCopy = (uLen < (sizeof(pstC->acBody) - 1u)) ? uLen : (sizeof(pstC->acBody) - 1u);
  pstC->bCalled = DM_TRUE;
  pstC->iStatus = iStatus;
  if ((NULL != pcBody) && (uCopy > 0u))
  {
    memcpy(pstC->acBody, pcBody, uCopy);
  }
  pstC->acBody[uCopy] = '\0';
}

static bool_t is_all_zero(const uint8 *pu8Buf, size_t uLen)
{
  size_t uI = 0u;
  for (uI = 0u; uI < uLen; uI++)
  {
    if (0u != pu8Buf[uI])
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static int64 json_get_i64(const char *pcJson, size_t uLen, const char *pcPtr, int64 i64Def)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, uLen, 0u, &iErr);
  int64 i64V = i64Def;
  if (NULL != pstDoc)
  {
    i64V = dm_json_int(dm_json_doc_root(pstDoc), pcPtr, i64Def);
    dm_json_doc_free(pstDoc);
  }
  return i64V;
}

static void test_audit_p0_p1_p2_regressions(const char *pcWorkDir)
{
  bf_api_rpc_resp_st stResp;
  char acBuf[1024];

  /* ---- P1-4: AST top-level key detection (nested JSON strings must NOT overwrite top-level
   * fields) ---- */
  {
    int64 i64Pid = 0;
    int64 i64Tid = 0;
    char acDir2[600];
    (void)snprintf(acDir2, sizeof(acDir2), "%s/ast_proj", pcWorkDir);
    CHECK_EQ(dm_fs_mkdir_p(acDir2, 0700), DM_OK);
    (void)snprintf(acBuf, sizeof(acBuf), "{\"name\":\"OrigName\",\"work_dir\":\"%s\"}", acDir2);
    CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_CHAT_PROJ_CREATE, acBuf, &stResp), DM_OK);
    i64Pid = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
    CHECK(i64Pid > 0);
    bf_api_local_rpc_resp_free(&stResp);

    /* stages_json contains "\"name\"" inside string: must NOT trigger BF_PROJ_PATCH_NAME! */
    (void)snprintf(acBuf, sizeof(acBuf),
                   "{\"id\":%lld,\"stages_json\":\"[{\\\"name\\\":\\\"nested_stage\\\"}]\"}",
                   (long long)i64Pid);
    CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_CHAT_PROJ_UPDATE, acBuf, &stResp), DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"OrigName\""));
    bf_api_local_rpc_resp_free(&stResp);

    /* task.update: title containing "\"status\":\"done\"" must NOT overwrite task status! */
    (void)snprintf(acBuf, sizeof(acBuf),
                   "{\"proj_id\":%lld,\"bot_id\":%lld,\"title\":\"InitTask\"}", (long long)i64Pid,
                   (long long)g_stBr.stBot.i64BotID);
    CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_TASK_CREATE, acBuf, &stResp), DM_OK);
    i64Tid = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
    CHECK(i64Tid > 0);
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acBuf, sizeof(acBuf),
                   "{\"id\":%lld,\"title\":\"Has \\\"status\\\":\\\"done\\\" inside\"}",
                   (long long)i64Tid);
    CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_TASK_UPDATE, acBuf, &stResp), DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"status\":\"open\"") ||
          NULL != strstr(stResp.pcJson, "\"status\":\"todo\"") ||
          NULL == strstr(stResp.pcJson, "\"status\":\"done\""));
    bf_api_local_rpc_resp_free(&stResp);

    /* Non-NUL-terminated exact-length buffer for dev.node.update & bot.exec_device.switch */
    {
      const char acRaw[] = "{\"device_id\":\"dev_win\",\"is_metered\":true}EXTRA_GARBAGE";
      size_t uExactLen = (size_t)(strchr(acRaw, '}') - acRaw) + 1u;
      CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_DEV_NODE_UPDATE, acRaw, uExactLen,
                                         &stResp),
               DM_OK);
      bf_api_local_rpc_resp_free(&stResp);
    }

    /* tool.attachment.cleanup: /ids array parsing + >512 overflow guard */
    (void)snprintf(acBuf, sizeof(acBuf),
                   "{\"proj_id\":%lld,\"work_dir\":\"%s\",\"dry_run\":true,\"ids\":[901,902,903]}",
                   (long long)i64Pid, acDir2);
    CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_TOOL_ATTACHMENT_CLEANUP, acBuf, &stResp), DM_OK);
    bf_api_local_rpc_resp_free(&stResp);

    {
      bf_jbuf_st stBig;
      uint32 uI = 0u;
      bf__jbuf_init(&stBig, 4096u);
      bf__jbuf_append(&stBig, "{\"proj_id\":");
      bf__jbuf_append_i64(&stBig, i64Pid);
      bf__jbuf_append(&stBig, ",\"work_dir\":");
      bf__jbuf_append_jstr(&stBig, acDir2);
      bf__jbuf_append(&stBig, ",\"dry_run\":true,\"ids\":[");
      for (uI = 0u; uI < 513u; uI++)
      {
        if (uI > 0u)
        {
          bf__jbuf_append_n(&stBig, ",", 1u);
        }
        bf__jbuf_append_u64(&stBig, (uint64)(uI + 1u));
      }
      bf__jbuf_append(&stBig, "]}");
      CHECK_EQ(bf_api_local_rpc_dispatch(DM_ROLE_CLI, 0u, BF_RPC_TOOL_ATTACHMENT_CLEANUP,
                                         stBig.pcBuf, stBig.uLen, &stResp),
               DM_OVERFLOW);
      bf_api_local_rpc_resp_free(&stResp);
      bf__jbuf_fini(&stBig);
    }

    /* ---- P2-5: acct.proxy.set real M4 vault persistence + tool.browser.autofill origin check ----
     */
    {
      char acVaultVal[128];
      size_t uVaultLen = 0u;
      const char *pcProxyReq =
          "{\"url\":\"http://"
          "127.0.0.1:7890\",\"username\":\"puser\",\"password\":\"ProxyPass#42\"}";
      CHECK_EQ(dispatch_str(DM_ROLE_CLI, (uint8)DM_FRAME_F_SENSITIVE, BF_RPC_ACCT_PROXY_SET,
                            pcProxyReq, &stResp),
               DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "vault_outbound_proxy"));
      bf_api_local_rpc_resp_free(&stResp);

      memset(acVaultVal, 0, sizeof(acVaultVal));
      CHECK_EQ(gate_vault_fetch_for_fill("vault_outbound_proxy", acVaultVal, sizeof(acVaultVal),
                                         &uVaultLen),
               DM_OK);
      CHECK_EQ(strcmp(acVaultVal, "ProxyPass#42"), 0);
      dm_crypto_zero(acVaultVal, sizeof(acVaultVal));

      CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_ACCT_PROXY_GET, "{}", &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"has_password\":true"));
      CHECK(NULL != strstr(stResp.pcJson, "vault_outbound_proxy"));
      CHECK(NULL == strstr(stResp.pcJson, "ProxyPass#42"));
      bf_api_local_rpc_resp_free(&stResp);

      /* tool.browser.autofill: mismatched expected_origin vs target_url -> BF_TOOL_E_ACL_DENIED */
      (void)snprintf(acBuf, sizeof(acBuf),
                     "{\"proj_id\":%lld,\"ref_id\":\"vault_outbound_proxy\","
                     "\"expected_origin\":\"https://login.example.com\","
                     "\"target_url\":\"https://evil.example.com/phish\"}",
                     (long long)i64Pid);
      CHECK_EQ(dispatch_str(DM_ROLE_CLI, (uint8)DM_FRAME_F_SENSITIVE, BF_RPC_TOOL_BROWSER_AUTOFILL,
                            acBuf, &stResp),
               BF_TOOL_E_ACL_DENIED);
      bf_api_local_rpc_resp_free(&stResp);

      /* GAP-SEC-01: outbound_proxy vault item must be denied on web origin even when URLs match */
      (void)snprintf(acBuf, sizeof(acBuf),
                     "{\"proj_id\":%lld,\"ref_id\":\"vault_outbound_proxy\","
                     "\"expected_origin\":\"https://login.example.com\","
                     "\"target_url\":\"https://LOGIN.EXAMPLE.COM:443/signin\"}",
                     (long long)i64Pid);
      CHECK_EQ(dispatch_str(DM_ROLE_CLI, (uint8)DM_FRAME_F_SENSITIVE, BF_RPC_TOOL_BROWSER_AUTOFILL,
                            acBuf, &stResp),
               BF_TOOL_E_ACL_DENIED);
      bf_api_local_rpc_resp_free(&stResp);

      /* matching origin + matching vault scope (case + default :443 normalization) -> DM_OK via
       * authenticated Shell WS */
      {
        const char *pcLoginUpsert =
            "{\"ref_id\":\"vault_login_example\",\"scope\":\"https://login.example.com\","
            "\"kind\":\"password\",\"title\":\"Example Login\",\"username\":\"alice\","
            "\"secret\":\"LoginPass#99\"}";
        dm_conn_id_t u64ShConn = 0x5500001ULL;
        uint8 au8Hello[160];
        int iHN = snprintf((char *)au8Hello, sizeof(au8Hello),
                           "{\"id\":1,\"method\":\"dm.hello\",\"params\":{\"role\":\"shell\"}}");
        CHECK_EQ(dispatch_str(DM_ROLE_CLI, (uint8)DM_FRAME_F_SENSITIVE, BF_RPC_SEC_VAULT_UPSERT,
                              pcLoginUpsert, &stResp),
                 DM_OK);
        bf_api_local_rpc_resp_free(&stResp);
        bf__rpc_handle_ws_msg(u64ShConn, DM_FALSE, au8Hello, (uint32)iHN, on_test_shell_autofill_ws,
                              NULL);
        (void)snprintf(acBuf, sizeof(acBuf),
                       "{\"proj_id\":%lld,\"ref_id\":\"vault_login_example\","
                       "\"expected_origin\":\"https://login.example.com\","
                       "\"target_url\":\"https://LOGIN.EXAMPLE.COM:443/signin\"}",
                       (long long)i64Pid);
        CHECK_EQ(dispatch_str(DM_ROLE_CLI, (uint8)DM_FRAME_F_SENSITIVE,
                              BF_RPC_TOOL_BROWSER_AUTOFILL, acBuf, &stResp),
                 DM_OK);
        bf_api_local_rpc_resp_free(&stResp);
        bf__rpc_handle_ws_close(u64ShConn);
      }
    }
  }

  /* ---- P0-2: Sensitive buffer zeroing (mutable/link/http) + HTTP /params + Auth & Role Binding
   * ---- */
  {
    bf_api_local_rpc_opt_st stAuthOpt;
    uint8 au8Mut[128];
    cap_link_reply_st stLR;
    cap_http_reply_st stHR;
    dm_link_msg_st stMsg;
    dm_http_req_st stHttp;
    size_t uLen = 0u;

    /* 1. bf_api_local_rpc_dispatch_mutable wipes buffer BEFORE rejecting missing 0x04 */
    memcpy(au8Mut, "{\"secret\":\"TopSecretWipe1\"}", 27u);
    uLen = 27u;
    memset(&stLR, 0, sizeof(stLR));
    CHECK_EQ(bf_api_local_rpc_dispatch_mutable(DM_ROLE_CLI, 0u, BF_RPC_SEC_VAULT_UPSERT, au8Mut,
                                               uLen, on_cap_link_reply, &stLR),
             BF_SEC_E_SENSITIVE_REQUIRED);
    CHECK(DM_TRUE == is_all_zero(au8Mut, uLen));

    /* 2. Re-init with auth token enabled to verify dm_link & HTTP auth + role lock */
    bf_api_local_rpc_fini();
    memset(&stAuthOpt, 0, sizeof(stAuthOpt));
    stAuthOpt.pcLocalDeviceID = "dev_mac";
    stAuthOpt.pcAuthToken = "tok_secret_123";
    CHECK_EQ(bf_api_local_rpc_init(&stAuthOpt), DM_OK);

    /* NULL HTTP request safely ignored (no NULL deref) */
    bf__rpc_handle_http_req(NULL, on_cap_http_reply, &stHR);

    /* dm_link: unauthenticated conn allows dm.ping (2), blocks chat.proj.list (4097) with DM_PERM
     */
    memset(&stMsg, 0, sizeof(stMsg));
    stMsg.u64ConnID = 0x100000001ULL;
    stMsg.u16ID = (uint16)BF_RPC_DM_PING;
    stMsg.u16SubID = (uint16)DM_ROLE_CLI;
    stMsg.pu8Data = (const uint8 *)"{}";
    stMsg.u32Len = 2u;
    memset(&stLR, 0, sizeof(stLR));
    CHECK_EQ(bf__rpc_handle_link_msg(&stMsg, on_cap_link_reply, &stLR), DM_OK);
    CHECK(DM_TRUE == stLR.bCalled);
    CHECK_EQ(stLR.iRc, DM_OK);

    stMsg.u16ID = (uint16)BF_RPC_CHAT_PROJ_LIST;
    memset(&stLR, 0, sizeof(stLR));
    CHECK_EQ(bf__rpc_handle_link_msg(&stMsg, on_cap_link_reply, &stLR), DM_OK);
    CHECK_EQ(stLR.iRc, DM_PERM);

    /* dm_link: sensitive RPC missing 0x04 wipes inbound plaintext buffer FIRST */
    memcpy(au8Mut, "{\"secret\":\"LinkNoFlagSecret\"}", 29u);
    uLen = 29u;
    stMsg.u16ID = (uint16)BF_RPC_SEC_VAULT_UPSERT;
    stMsg.u8Flag = 0u;
    stMsg.pu8Data = au8Mut;
    stMsg.u32Len = (uint32)uLen;
    memset(&stLR, 0, sizeof(stLR));
    CHECK_EQ(bf__rpc_handle_link_msg(&stMsg, on_cap_link_reply, &stLR), DM_OK);
    CHECK_EQ(stLR.iRc, BF_SEC_E_SENSITIVE_REQUIRED);
    CHECK(DM_TRUE == is_all_zero(au8Mut, uLen));

    /* dm_link: dm.hello with valid token binds connection to DM_ROLE_MOBILE and wipes payload */
    memcpy(au8Mut, "{\"token\":\"tok_secret_123\",\"role\":\"mobile\"}", 42u);
    uLen = 42u;
    stMsg.u16ID = (uint16)BF_RPC_DM_HELLO;
    stMsg.u16SubID = (uint16)DM_ROLE_MOBILE;
    stMsg.u8Flag = (uint8)DM_FRAME_F_SENSITIVE;
    stMsg.pu8Data = au8Mut;
    stMsg.u32Len = (uint32)uLen;
    memset(&stLR, 0, sizeof(stLR));
    CHECK_EQ(bf__rpc_handle_link_msg(&stMsg, on_cap_link_reply, &stLR), DM_OK);
    CHECK_EQ(stLR.iRc, DM_OK);
    CHECK(DM_TRUE == is_all_zero(au8Mut, uLen));

    /* Forging u16SubID=DM_ROLE_CLI on MOBILE-bound conn -> DM_PERM! */
    stMsg.u16ID = (uint16)BF_RPC_TOOL_CU_LEASE_RELEASE;
    stMsg.u16SubID = (uint16)DM_ROLE_CLI;
    stMsg.u8Flag = 0u;
    stMsg.pu8Data = (const uint8 *)"{}";
    stMsg.u32Len = 2u;
    memset(&stLR, 0, sizeof(stLR));
    CHECK_EQ(bf__rpc_handle_link_msg(&stMsg, on_cap_link_reply, &stLR), DM_OK);
    CHECK_EQ(stLR.iRc, DM_PERM);

    /* Re-hello trying to escalate MOBILE -> CLI -> DM_PERM! */
    memcpy(au8Mut, "{\"token\":\"tok_secret_123\"}", 26u);
    uLen = 26u;
    stMsg.u16ID = (uint16)BF_RPC_DM_HELLO;
    stMsg.u16SubID = (uint16)DM_ROLE_CLI;
    stMsg.u8Flag = (uint8)DM_FRAME_F_SENSITIVE;
    stMsg.pu8Data = au8Mut;
    stMsg.u32Len = (uint32)uLen;
    memset(&stLR, 0, sizeof(stLR));
    CHECK_EQ(bf__rpc_handle_link_msg(&stMsg, on_cap_link_reply, &stLR), DM_OK);
    CHECK_EQ(stLR.iRc, DM_PERM);
    CHECK(DM_TRUE == is_all_zero(au8Mut, uLen));

    /* Connection close clears auth binding -> subsequent call rejected with DM_PERM */
    bf__rpc_conn_close_notify(stMsg.u64ConnID);
    stMsg.u16ID = (uint16)BF_RPC_CHAT_PROJ_LIST;
    stMsg.u16SubID = (uint16)DM_ROLE_MOBILE;
    stMsg.u8Flag = 0u;
    stMsg.pu8Data = (const uint8 *)"{}";
    stMsg.u32Len = 2u;
    memset(&stLR, 0, sizeof(stLR));
    CHECK_EQ(bf__rpc_handle_link_msg(&stMsg, on_cap_link_reply, &stLR), DM_OK);
    CHECK_EQ(stLR.iRc, DM_PERM);

    /* HTTP: unauthenticated /rpc rejects non-ping with 401 */
    {
      uint8 au8HttpBody[256];
      const char *pcBody = "{\"id\":1,\"method\":\"chat.proj.list\",\"params\":{}}";
      memcpy(au8HttpBody, pcBody, strlen(pcBody));
      memset(&stHttp, 0, sizeof(stHttp));
      stHttp.u64ConnID = 0x200000001ULL;
      stHttp.pcMethod = "POST";
      stHttp.pcPath = "/rpc";
      stHttp.pcContentType = "application/json";
      stHttp.pu8Body = au8HttpBody;
      stHttp.u32BodyLen = (uint32)strlen(pcBody);
      memset(&stHR, 0, sizeof(stHR));
      bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
      CHECK(DM_TRUE == stHR.bCalled);
      CHECK_EQ(stHR.iStatus, 401);

      /* HTTP with valid Bearer token extracts ONLY /params and succeeds */
      stHttp.pcAuthHeader = "Bearer tok_secret_123";
      memset(&stHR, 0, sizeof(stHR));
      bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
      drain_loop();
      CHECK(DM_TRUE == stHR.bCalled);
      CHECK_EQ(stHR.iStatus, 200);
      CHECK(NULL != strstr(stHR.acBody, "\"ok\":true"));

      /* HTTP JSON self-asserted /sensitive:true and /role:4 MUST be ignored & body wiped! */
      pcBody = "{\"id\":2,\"method\":\"sec.vault.upsert\",\"role\":4,\"sensitive\":true,"
               "\"params\":{\"secret\":\"HttpSneakSecret\"}}";
      uLen = strlen(pcBody);
      memcpy(au8HttpBody, pcBody, uLen);
      stHttp.pcPath = "/rpc";
      stHttp.pcContentType = "application/json";
      stHttp.pu8Body = au8HttpBody;
      stHttp.u32BodyLen = (uint32)uLen;
      memset(&stHR, 0, sizeof(stHR));
      bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
      CHECK_EQ(stHR.iStatus, 400);
      CHECK(NULL != strstr(stHR.acBody, "BF_SEC_E_SENSITIVE_REQUIRED"));
      CHECK(DM_TRUE == is_all_zero(au8HttpBody, uLen));

      /* Plain /rpc with Content-Type x-bf-frame-flags=sensitive MUST ALSO be rejected (only
       * /rpc/sensitive allowed) */
      memcpy(au8HttpBody, pcBody, uLen);
      stHttp.pcPath = "/rpc";
      stHttp.pcContentType = "application/json; x-bf-frame-flags=sensitive";
      memset(&stHR, 0, sizeof(stHR));
      bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
      CHECK_EQ(stHR.iStatus, 400);
      CHECK(NULL != strstr(stHR.acBody, "BF_SEC_E_SENSITIVE_REQUIRED"));
      CHECK(DM_TRUE == is_all_zero(au8HttpBody, uLen));

      /* Unauthenticated /rpc/sensitive MUST be rejected with 401 & body wiped */
      memcpy(au8HttpBody, pcBody, uLen);
      stHttp.pcPath = "/rpc/sensitive";
      stHttp.pcContentType = "application/json";
      stHttp.pcAuthHeader = NULL;
      memset(&stHR, 0, sizeof(stHR));
      bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
      CHECK_EQ(stHR.iStatus, 401);
      CHECK(DM_TRUE == is_all_zero(au8HttpBody, uLen));

      /* Authenticated /rpc/sensitive grants 0x04, succeeds & wipes body after dispatch */
      memcpy(au8HttpBody, pcBody, uLen);
      stHttp.pcPath = "/rpc/sensitive";
      stHttp.pcContentType = "application/json";
      stHttp.pcAuthHeader = "Bearer tok_secret_123";
      memset(&stHR, 0, sizeof(stHR));
      bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
      drain_loop();
      CHECK_EQ(stHR.iStatus, 200);
      CHECK(NULL != strstr(stHR.acBody, "\"ok\":true"));
      CHECK(DM_TRUE == is_all_zero(au8HttpBody, uLen));
    }
  }
}

typedef struct cap_ws_frame
{
  uint32 u32Count;
  dm_conn_id_t u64LastConn;
  bool_t bLastClosed;
  char acLastFrame[1024];
} cap_ws_frame_st;

static void on_cap_ws_frame(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcFrame,
                            dm_in size_t uLen, dm_in bool_t bClosed, dm_io void *pvUser)
{
  cap_ws_frame_st *pstW = (cap_ws_frame_st *)pvUser;
  size_t uCopy = uLen;
  if (NULL == pstW)
  {
    return;
  }
  pstW->u32Count++;
  pstW->u64LastConn = u64ConnID;
  pstW->bLastClosed = bClosed;
  if (uCopy >= sizeof(pstW->acLastFrame))
  {
    uCopy = sizeof(pstW->acLastFrame) - 1u;
  }
  if ((NULL != pcFrame) && (uCopy > 0u))
  {
    memcpy(pstW->acLastFrame, pcFrame, uCopy);
  }
  pstW->acLastFrame[uCopy] = '\0';
}

typedef struct test_ws_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  bool_t bConnected;
  bool_t bConnectDone;
  bool_t bEof;
  bool_t bClosed;
  int iErr;
  uint8 au8Rx[16384];
  size_t uRxLen;
} test_ws_cli_st;

typedef struct test_ws_wr
{
  dm_write_st stReq;
  uint8 au8Buf[];
} test_ws_wr_st;

static void ws_cli_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstBuf)
{
  size_t uAlloc = (uSug > 0u && uSug < 4096u) ? uSug : 4096u;
  (void)pstH;
  pstBuf->base = (char *)dm_malloc_tag(uAlloc, DM_MEM_TAG_SCENARIO);
  pstBuf->len = (NULL != pstBuf->base) ? (unsigned int)uAlloc : 0u;
}

static void ws_cli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                           dm_in const dm_buf_st *pstBuf)
{
  test_ws_cli_st *pstC = container_of((dm_tcp_st *)pstS, test_ws_cli_st, stTcp);
  if (nRead > 0)
  {
    size_t uSpace = sizeof(pstC->au8Rx) - pstC->uRxLen;
    size_t uCopy = ((size_t)nRead < uSpace) ? (size_t)nRead : uSpace;
    if (uCopy > 0u)
    {
      memcpy(pstC->au8Rx + pstC->uRxLen, pstBuf->base, uCopy);
      pstC->uRxLen += uCopy;
    }
  }
  else if (nRead < 0)
  {
    pstC->bEof = DM_TRUE;
  }
  if (NULL != pstBuf->base)
  {
    dm_free_tag(pstBuf->base);
  }
}

static void ws_cli_on_write(dm_io dm_write_st *pstW, dm_in int iStatus)
{
  test_ws_wr_st *pstWr = container_of(pstW, test_ws_wr_st, stReq);
  (void)iStatus;
  dm_free_tag(pstWr);
}

static void ws_cli_on_connect(dm_io dm_connect_st *pstConn, dm_in int iStatus)
{
  test_ws_cli_st *pstC = container_of(pstConn, test_ws_cli_st, stConn);
  pstC->bConnectDone = DM_TRUE;
  if (0 == iStatus)
  {
    pstC->bConnected = DM_TRUE;
    (void)dm_read_start((dm_stream_st *)&pstC->stTcp, ws_cli_on_alloc, ws_cli_on_read);
  }
  else
  {
    pstC->iErr = iStatus;
  }
}

static void ws_cli_on_close(dm_io dm_handle_st *pstH)
{
  test_ws_cli_st *pstC = container_of((dm_tcp_st *)pstH, test_ws_cli_st, stTcp);
  pstC->bClosed = DM_TRUE;
}

static void ws_cli_send_raw(test_ws_cli_st *pstC, const void *pvData, size_t uLen)
{
  test_ws_wr_st *pstWr = (test_ws_wr_st *)dm_malloc_tag(sizeof(*pstWr) + uLen, DM_MEM_TAG_SCENARIO);
  dm_buf_st stB;
  CHECK(NULL != pstWr);
  memset(&pstWr->stReq, 0, sizeof(pstWr->stReq));
  memcpy(pstWr->au8Buf, pvData, uLen);
  stB.base = (char *)pstWr->au8Buf;
  stB.len = (unsigned int)uLen;
  CHECK_EQ(dm_write(&pstWr->stReq, (dm_stream_st *)&pstC->stTcp, &stB, 1u, ws_cli_on_write), 0);
}

static void ws_cli_send_text(test_ws_cli_st *pstC, const char *pcText)
{
  static const uint8 s_au8Mask[4] = {0x37u, 0xFAu, 0x21u, 0x3Du};
  size_t uLen = strlen(pcText);
  uint8 au8Frame[1024];
  size_t uPos = 0u;
  size_t uI = 0u;
  CHECK(uLen < 900u);
  au8Frame[uPos++] = 0x81u; /* FIN=1, opcode=TEXT */
  if (uLen < 126u)
  {
    au8Frame[uPos++] = (uint8)(0x80u | uLen);
  }
  else
  {
    au8Frame[uPos++] = (uint8)(0x80u | 126u);
    au8Frame[uPos++] = (uint8)((uLen >> 8u) & 0xFFu);
    au8Frame[uPos++] = (uint8)(uLen & 0xFFu);
  }
  memcpy(au8Frame + uPos, s_au8Mask, 4u);
  uPos += 4u;
  for (uI = 0u; uI < uLen; uI++)
  {
    au8Frame[uPos++] = ((uint8)pcText[uI]) ^ s_au8Mask[uI & 3u];
  }
  ws_cli_send_raw(pstC, au8Frame, uPos);
}

static void ws_cli_open(test_ws_cli_st *pstC, uint16 u16Port)
{
  struct sockaddr_in stAddr;
  char acReq[256];
  int iN = 0;
  uint32 u32I = 0u;
  uint8 *pu8End = NULL;

  memset(pstC, 0, sizeof(*pstC));
  CHECK_EQ(dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr), 0);
  CHECK_EQ(dm_tcp_init(dm_default_loop(), &pstC->stTcp), 0);
  CHECK_EQ(dm_tcp_connect(&pstC->stConn, &pstC->stTcp, (const struct sockaddr *)&stAddr,
                          ws_cli_on_connect),
           0);
  for (u32I = 0u; (u32I < 400u) && (DM_FALSE == pstC->bConnectDone); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  CHECK(DM_TRUE == pstC->bConnected);

  iN = snprintf(acReq, sizeof(acReq),
                "GET /ws HTTP/1.1\r\n"
                "Host: 127.0.0.1:%u\r\n"
                "Upgrade: websocket\r\n"
                "Connection: Upgrade\r\n"
                "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                "Sec-WebSocket-Version: 13\r\n\r\n",
                (unsigned)u16Port);
  CHECK(iN > 0);
  ws_cli_send_raw(pstC, acReq, (size_t)iN);

  for (u32I = 0u; u32I < 400u; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    if (pstC->uRxLen >= 4u)
    {
      size_t uK = 0u;
      for (uK = 0u; (uK + 3u) < pstC->uRxLen; uK++)
      {
        if (('\r' == pstC->au8Rx[uK]) && ('\n' == pstC->au8Rx[uK + 1u]) &&
            ('\r' == pstC->au8Rx[uK + 2u]) && ('\n' == pstC->au8Rx[uK + 3u]))
        {
          pu8End = &pstC->au8Rx[uK + 4u];
          break;
        }
      }
      if (NULL != pu8End)
      {
        break;
      }
    }
    dm_sleep(2u);
  }
  CHECK(NULL != pu8End);
  {
    size_t uHdrLen = (size_t)(pu8End - pstC->au8Rx);
    size_t uRem = pstC->uRxLen - uHdrLen;
    char acHdr[512];
    size_t uCopy = (uHdrLen < (sizeof(acHdr) - 1u)) ? uHdrLen : (sizeof(acHdr) - 1u);
    memcpy(acHdr, pstC->au8Rx, uCopy);
    acHdr[uCopy] = '\0';
    CHECK(NULL != strstr(acHdr, "101"));
    if (uRem > 0u)
    {
      memmove(pstC->au8Rx, pu8End, uRem);
    }
    pstC->uRxLen = uRem;
  }
}

static bool_t ws_cli_recv_text(test_ws_cli_st *pstC, char *pcOut, size_t uCap, uint32 u32Loops)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < u32Loops; u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    while (pstC->uRxLen >= 2u)
    {
      uint8 u8Op = pstC->au8Rx[0] & 0x0Fu;
      uint8 u8Len7 = pstC->au8Rx[1] & 0x7Fu;
      size_t uHdr = 2u;
      size_t uPay = (size_t)u8Len7;
      if (126u == u8Len7)
      {
        if (pstC->uRxLen < 4u)
        {
          break;
        }
        uPay = ((size_t)pstC->au8Rx[2] << 8u) | (size_t)pstC->au8Rx[3];
        uHdr = 4u;
      }
      if (pstC->uRxLen < (uHdr + uPay))
      {
        break;
      }
      if (1u == u8Op)
      {
        size_t uCopy = (uPay < (uCap - 1u)) ? uPay : (uCap - 1u);
        if (uCopy > 0u)
        {
          memcpy(pcOut, pstC->au8Rx + uHdr, uCopy);
        }
        pcOut[uCopy] = '\0';
        {
          size_t uTotal = uHdr + uPay;
          size_t uRem = pstC->uRxLen - uTotal;
          if (uRem > 0u)
          {
            memmove(pstC->au8Rx, pstC->au8Rx + uTotal, uRem);
          }
          pstC->uRxLen = uRem;
        }
        return DM_TRUE;
      }
      {
        size_t uTotal = uHdr + uPay;
        size_t uRem = pstC->uRxLen - uTotal;
        if (uRem > 0u)
        {
          memmove(pstC->au8Rx, pstC->au8Rx + uTotal, uRem);
        }
        pstC->uRxLen = uRem;
      }
    }
    dm_sleep(2u);
  }
  return DM_FALSE;
}

static void ws_cli_close(test_ws_cli_st *pstC)
{
  uint32 u32I = 0u;
  if (DM_FALSE == pstC->bClosed)
  {
    (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
    dm_close((dm_handle_st *)&pstC->stTcp, ws_cli_on_close);
    for (u32I = 0u; (u32I < 200u) && (DM_FALSE == pstC->bClosed); u32I++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      dm_sleep(2u);
    }
  }
  CHECK(DM_TRUE == pstC->bClosed);
}

static void test_w3_p05_rpc_ws_snap_attach(dm_in const char *pcWork)
{
  cap_ws_frame_st stWsCap;
  uint8 au8WsBuf[256];
  size_t uLen = 0u;
  const dm_conn_id_t u64WsConn = 0x300000001ULL;
  bf_api_rpc_resp_st stResp;
  char acReq[1024];
  char acFile[640];
  int64 i64Pid = 0;
  uint16 u16WsPort = 0u;

  /* 1. /ws first-frame dm.hello auth buffer zeroization & single-layer error checks */
  /* Unauthenticated non-hello frame -> rejected with DM_PERM, closed, buffer zeroed */
  {
    const char *pcBad = "{\"id\":1,\"link_id\":4097,\"params\":{}}";
    uLen = strlen(pcBad);
    memcpy(au8WsBuf, pcBad, uLen);
    memset(&stWsCap, 0, sizeof(stWsCap));
    bf__rpc_handle_ws_msg(u64WsConn, DM_FALSE, au8WsBuf, (uint32)uLen, on_cap_ws_frame, &stWsCap);
    CHECK_EQ(stWsCap.u32Count, 1u);
    CHECK(DM_TRUE == stWsCap.bLastClosed);
    CHECK(NULL != strstr(stWsCap.acLastFrame, "DM_PERM"));
    CHECK(DM_TRUE == is_all_zero(au8WsBuf, uLen));
  }

  /* First-frame dm.hello with wrong token -> rejected, closed, single-layer error.code, buffer
   * zeroed */
  {
    const char *pcWrong = "{\"id\":2,\"link_id\":1,\"params\":{\"token\":\"wrong_tok\"}}";
    uLen = strlen(pcWrong);
    memcpy(au8WsBuf, pcWrong, uLen);
    memset(&stWsCap, 0, sizeof(stWsCap));
    bf__rpc_handle_ws_msg(u64WsConn, DM_FALSE, au8WsBuf, (uint32)uLen, on_cap_ws_frame, &stWsCap);
    drain_loop();
    CHECK_EQ(stWsCap.u32Count, 1u);
    CHECK(DM_TRUE == stWsCap.bLastClosed);
    CHECK(NULL != strstr(stWsCap.acLastFrame, "\"ok\":false"));
    CHECK(NULL == strstr(stWsCap.acLastFrame, "\"error\":{\"ok\""));
    {
      int iErr = DM_OK;
      dm_json_doc_t *pstD =
          dm_json_read(stWsCap.acLastFrame, strlen(stWsCap.acLastFrame), 4096u, &iErr);
      CHECK(NULL != pstD);
      CHECK_EQ(dm_json_int(dm_json_doc_root(pstD), "/error/code", 0), BF_SEC_E_BAD_TOKEN);
      dm_json_doc_free(pstD);
    }
    CHECK(DM_TRUE == is_all_zero(au8WsBuf, uLen));
  }

  /* BUG-E2-1: HTTP dispatch error returns single-layer {"id":...,"ok":false,"error":{"code":...}}
   */
  {
    uint8 au8ErrReq[256];
    const char *pcBadHttp = "{\"id\":77,\"method\":\"dm.shutdown\",\"params\":{}}";
    dm_http_req_st stHttpErr;
    cap_http_reply_st stHRErr;
    int iErr = DM_OK;
    dm_json_doc_t *pstD = NULL;
    memcpy(au8ErrReq, pcBadHttp, strlen(pcBadHttp));
    memset(&stHttpErr, 0, sizeof(stHttpErr));
    stHttpErr.u64ConnID = 0x200000099ULL;
    stHttpErr.pcMethod = "POST";
    stHttpErr.pcPath = "/rpc";
    stHttpErr.pcContentType = "application/json";
    stHttpErr.pcAuthHeader = "Bearer tok_secret_123";
    stHttpErr.pu8Body = au8ErrReq;
    stHttpErr.u32BodyLen = (uint32)strlen(pcBadHttp);
    memset(&stHRErr, 0, sizeof(stHRErr));
    bf__rpc_handle_http_req(&stHttpErr, on_cap_http_reply, &stHRErr);
    drain_loop();
    CHECK_EQ(stHRErr.iStatus, 200);
    CHECK(NULL == strstr(stHRErr.acBody, "\"error\":{\"ok\""));
    pstD = dm_json_read(stHRErr.acBody, strlen(stHRErr.acBody), 4096u, &iErr);
    CHECK(NULL != pstD);
    CHECK_EQ(dm_json_int(dm_json_doc_root(pstD), "/id", 0), 77);
    CHECK(DM_FALSE == dm_json_bool(dm_json_doc_root(pstD), "/ok", DM_TRUE));
    CHECK_EQ(dm_json_int(dm_json_doc_root(pstD), "/error/code", 0), DM_PERM);
    dm_json_doc_free(pstD);
  }

  /* Real loopback TCP/WS listener: handshake + dm.hello auth + real M2 push_emit + disconnect
   * unsubscribe */
  {
    bf_api_local_rpc_opt_st stWsOpt;
    uint16 u16Base = (uint16)(42100u + (uint16)((uint32)dm_os_getpid() % 10000u));
    uint16 u16Try = 0u;
    test_ws_cli_st stCli;
    char acWsFrame[1024];

    bf_api_local_rpc_fini();
    for (u16Try = 0u; u16Try < 32u; u16Try++)
    {
      memset(&stWsOpt, 0, sizeof(stWsOpt));
      stWsOpt.pcLocalHost = "127.0.0.1";
      stWsOpt.u16HttpPort = (uint16)(u16Base + u16Try);
      stWsOpt.pcLocalDeviceID = "dev_mac";
      stWsOpt.pcAuthToken = "tok_secret_123";
      if (DM_OK == bf_api_local_rpc_init(&stWsOpt))
      {
        u16WsPort = stWsOpt.u16HttpPort;
        break;
      }
    }
    CHECK(u16WsPort > 0u);

    /* Unauthenticated real WS client: receives NO M2 push and is rejected on non-hello frame */
    {
      uint64 u64SeqBase = push_get_global_seq();
      char acExpSeq[48];

      ws_cli_open(&stCli, u16WsPort);
      CHECK_EQ(push_emit(1u, "k0", "{\"ev\":\"nope\"}", 13u), DM_OK);
      CHECK_EQ(push_get_global_seq(), u64SeqBase + 1u);
      CHECK(DM_FALSE == ws_cli_recv_text(&stCli, acWsFrame, sizeof(acWsFrame), 20u));
      ws_cli_send_text(&stCli, "{\"id\":1,\"link_id\":4097,\"params\":{}}");
      CHECK(DM_TRUE == ws_cli_recv_text(&stCli, acWsFrame, sizeof(acWsFrame), 200u));
      CHECK(NULL != strstr(acWsFrame, "DM_PERM"));
      ws_cli_close(&stCli);
      drain_loop();

      /* Authenticated real WS client: dm.hello -> ok:true -> receives real M2 push WS frame */
      ws_cli_open(&stCli, u16WsPort);
      ws_cli_send_text(&stCli,
                       "{\"id\":3,\"link_id\":1,\"params\":{\"token\":\"tok_secret_123\"}}");
      CHECK(DM_TRUE == ws_cli_recv_text(&stCli, acWsFrame, sizeof(acWsFrame), 300u));
      CHECK(NULL != strstr(acWsFrame, "\"ok\":true"));

      /* BF-833: M2 push_emit allocates monotonic global_seq even w/ 0 subscribers ("k0"->+1), so
       * "k1" delivers real WS frame {"topic":1,"seq":base+2,"payload":{"ev":"hello_ws"}} */
      CHECK_EQ(push_emit(1u, "k1", "{\"ev\":\"hello_ws\"}", 17u), DM_OK);
      CHECK(DM_TRUE == ws_cli_recv_text(&stCli, acWsFrame, sizeof(acWsFrame), 300u));
      CHECK(NULL != strstr(acWsFrame, "\"topic\":1"));
      (void)snprintf(acExpSeq, sizeof(acExpSeq), "\"seq\":%llu,",
                     (unsigned long long)(u64SeqBase + 2u));
      CHECK(NULL != strstr(acWsFrame, acExpSeq));
      CHECK(NULL != strstr(acWsFrame, "\"payload\":{\"ev\":\"hello_ws\"}"));
      CHECK_EQ(push_get_global_seq(), u64SeqBase + 2u);

      /* Disconnect unsubscribes immediately -> subsequent push advances global_seq (for BF-833
       * reconnect replay) but does NOT deliver to closed WS or increment WS-delivered push_seq */
      ws_cli_close(&stCli);
      drain_loop();
      CHECK_EQ(push_emit(1u, "k2", "{\"ev\":\"after_close\"}", 20u), DM_OK);
      CHECK_EQ(push_get_global_seq(), u64SeqBase + 3u);
      drain_loop();
    }
  }

  /* 2. 5914 chat.snapshot returns real projects / groups / bots + boot_id + push_seq */
  (void)snprintf(acReq, sizeof(acReq), "{\"name\":\"SnapProj\",\"work_dir\":\"%s\"}", pcWork);
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_CHAT_PROJ_CREATE, acReq, &stResp), DM_OK);
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, stResp.uLen, 4096u, &iErr);
    CHECK(NULL != pstD);
    i64Pid = dm_json_int(dm_json_doc_root(pstD), "/id", 0);
    dm_json_doc_free(pstD);
  }
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(i64Pid > 0);

  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld,\"name\":\"SnapGroup\"}",
                 (long long)i64Pid);
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_CHAT_GROUP_UPSERT, acReq, &stResp), DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"proj_id\":%lld,\"name\":\"SnapBot\",\"vendor\":\"claude\",\"model\":\"sonnet\"}",
      (long long)i64Pid);
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_CHAT_BOT_CREATE, acReq, &stResp), DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_SNAPSHOT, "{}", &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"ok\":true"));
  CHECK(NULL != strstr(stResp.pcJson, "\"boot_id\":"));
  CHECK(NULL != strstr(stResp.pcJson, "\"push_seq\":1"));
  CHECK(NULL != strstr(stResp.pcJson, "\"projects\":["));
  CHECK(NULL != strstr(stResp.pcJson, "\"SnapProj\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"groups\":["));
  CHECK(NULL != strstr(stResp.pcJson, "\"SnapGroup\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"bots\":["));
  CHECK(NULL != strstr(stResp.pcJson, "\"SnapBot\""));
  bf_api_local_rpc_resp_free(&stResp);

  /* 3. 5700 tool.attachment.save -> <data_dir>/attachments/<sha256_prefix>_<name>, no work_dir
   * needed */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"file_name\":\"hello.txt\",\"mime_type\":\"text/"
                 "plain\",\"content_b64\":\"SGVsbG8gV29ybGQ=\"}");
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_TOOL_ATTACHMENT_SAVE, acReq, &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"ok\":true"));
  CHECK(NULL != strstr(stResp.pcJson, "\"attachment_id\":\"att_a591a6d40bf42040\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"name\":\"hello.txt\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"mime_type\":\"text/plain\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"size_bytes\":11"));
  CHECK(NULL !=
        strstr(stResp.pcJson,
               "\"sha256\":\"a591a6d40bf420404a011733cfb7b190d62c65bf0bcda32b57b277d9ad9f146e\""));
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, &iErr);
    const char *pcSavedPath = NULL;
    char *pcRd = NULL;
    size_t uRd = 0u;
    CHECK(NULL != pstDoc);
    pcSavedPath = dm_json_str(dm_json_doc_root(pstDoc), "/path", "");
    CHECK(NULL != strstr(pcSavedPath, "/attachments/a591a6d40bf42040_hello.txt"));
    CHECK_EQ(dm_fs_read_file(pcSavedPath, 1024u, &pcRd, &uRd), DM_OK);
    CHECK_EQ(uRd, 11u);
    CHECK(0 == memcmp(pcRd, "Hello World", 11u));
    dm_free(pcRd);
    dm_json_doc_free(pstDoc);
  }
  bf_api_local_rpc_resp_free(&stResp);

  /* Work dir MUST NOT be polluted */
  (void)snprintf(acFile, sizeof(acFile), "%s/hello.txt", pcWork);
  {
    char *pcRd = NULL;
    size_t uRd = 0u;
    CHECK(DM_OK != dm_fs_read_file(acFile, 1024u, &pcRd, &uRd));
  }

  /* Path traversal attempt MUST be rejected with BF_TOOL_E_PATH_ESCAPE */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"work_dir\":\"%s\",\"file_name\":\"../escape.txt\",\"content_b64\":\"SGk=\"}",
                 pcWork);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_TOOL_ATTACHMENT_SAVE, acReq, &stResp),
           BF_TOOL_E_PATH_ESCAPE);
  bf_api_local_rpc_resp_free(&stResp);

  /* Backward-compatible call without content_b64 still returns DM_OK */
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_TOOL_ATTACHMENT_SAVE, "{}", &stResp), DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
}

static void test_p3_real_usability_rescue_rpc(const char *pcWork)
{
  bf_api_rpc_resp_st stResp;
  int64 i64ProjID = 0;
  int64 i64BotID = 0;
  int64 i64ConvID = 0;
  int64 i64FirstMsgID = 0;
  char acReq[1024];

  /* 1. 16 MiB attachment limit: >1 MiB (e.g. 1.5 MiB) succeeds, >16 MiB returns DM_OVERFLOW */
  {
    const size_t uRawSz = 1500u * 1024u;
    uint8 *pu8Big = (uint8 *)dm_malloc_tag(uRawSz, DM_MEM_TAG_SCENARIO);
    bf_tool_attach_save_req_st stSaveReq;
    bf_tool_attach_save_res_st stSaveRes;
    CHECK(NULL != pu8Big);
    memset(pu8Big, 0x5A, uRawSz);
    memset(&stSaveReq, 0, sizeof(stSaveReq));
    memset(&stSaveRes, 0, sizeof(stSaveRes));
    stSaveReq.pcFileName = "big_image.png";
    stSaveReq.pcMimeType = "image/png";
    stSaveReq.pu8Raw = pu8Big;
    stSaveReq.uRawLen = uRawSz;
    CHECK_EQ(bf_biz_tool_save_attachment_blob(&stSaveReq, &stSaveRes), DM_OK);
    CHECK(NULL != strstr(stSaveRes.acPath, "/attachments/"));
    CHECK_EQ(stSaveRes.u64SizeBytes, (uint64)uRawSz);

    /* >16 MiB MUST fail with DM_OVERFLOW */
    stSaveReq.uRawLen = BF_ATTACH_SAVE_MAX_BYTES + 1u;
    CHECK_EQ(bf_biz_tool_save_attachment_blob(&stSaveReq, &stSaveRes), DM_OVERFLOW);
    dm_free_tag(pu8Big);
  }

  /* 2. Project ext_director / external_director + remote Bot device protection */
  (void)snprintf(acReq, sizeof(acReq), "{\"name\":\"RescueProj\",\"work_dir\":\"%s\"}", pcWork);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_CREATE, acReq, &stResp), DM_OK);
  i64ProjID = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
  CHECK(i64ProjID > 0);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"external_director\":true}",
                 (long long)i64ProjID);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_UPDATE, acReq, &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"ext_director\":true"));
  bf_api_local_rpc_resp_free(&stResp);

  /* Create Bot bound to remote exec_device_id = dev_win */
  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"proj_id\":%lld,\"name\":\"RemoteBot\",\"vendor\":\"agy\",\"model\":\"gemini-2.5-pro\","
      "\"effort\":\"medium\",\"exec_device_id\":\"dev_win\"}",
      (long long)i64ProjID);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_CREATE, acReq, &stResp), DM_OK);
  i64BotID = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
  CHECK(i64BotID > 0);
  bf_api_local_rpc_resp_free(&stResp);

  /* Update model + effort WITHOUT device_id: MUST preserve dev_win (NOT overwrite with dev_mac) */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"bot_id\":%lld,\"model\":\"gemini-4-neon\",\"effort\":\"xhigh\"}",
                 (long long)i64BotID);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_UPDATE, acReq, &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"exec_device_id\":\"dev_win\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"model\":\"gemini-4-neon\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"effort\":\"xhigh\""));
  bf_api_local_rpc_resp_free(&stResp);

  /* 3. chat.msg.send reply_to_msg_id + attachments_json path retention in chat.msg.history */
  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"proj_id\":%lld,\"kind\":\"named_group\",\"title\":\"AttachConv\",\"bots\":[%lld]}",
      (long long)i64ProjID, (long long)i64BotID);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_CONV_CREATE, acReq, &stResp), DM_OK);
  i64ConvID = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
  CHECK(i64ConvID > 0);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":%lld,\"bot_id\":%lld,\"text\":\"first msg\","
                 "\"attachments_json\":\"[{\\\"attachment_id\\\":\\\"att_1\\\",\\\"path\\\":\\\"/"
                 "abs/demo.pdf\\\","
                 "\\\"sha256\\\":\\\"1111\\\",\\\"name\\\":\\\"demo.pdf\\\",\\\"mime_type\\\":"
                 "\\\"application/pdf\\\","
                 "\\\"size_bytes\\\":4096}]\"}",
                 (long long)i64ConvID, (long long)i64BotID);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, acReq, &stResp), DM_OK);
  i64FirstMsgID = json_get_i64(stResp.pcJson, stResp.uLen, "/msg_id", 0);
  CHECK(i64FirstMsgID > 0);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"conv_id\":%lld,\"bot_id\":%lld,\"text\":\"reply msg\",\"reply_to_msg_id\":%lld}",
      (long long)i64ConvID, (long long)i64BotID, (long long)i64FirstMsgID);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, acReq, &stResp), DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":%lld,\"limit\":10}", (long long)i64ConvID);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_HISTORY, acReq, &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "/abs/demo.pdf"));
  CHECK(NULL != strstr(stResp.pcJson, "attachments_json"));
  CHECK(NULL != strstr(stResp.pcJson, "\"fed_turn_id\":"));
  {
    char acExpectReply[64];
    (void)snprintf(acExpectReply, sizeof(acExpectReply), "\"reply_to_msg_id\":%lld",
                   (long long)i64FirstMsgID);
    CHECK(NULL != strstr(stResp.pcJson, acExpectReply));
  }
  bf_api_local_rpc_resp_free(&stResp);

  /* 4. P0 回归：以 turn_id=0, bot_id=X 调 agent.turn.cancel 后，紧接着 chat.msg.send
   * 立即直派（turn_id > 0） */
  {
    bf_api_acp_hooks_st stAcpHooks;
    int64 i64TurnAfterCancel = 0;
    int64 i64BotLocalID = 0;
    int64 i64ConvLocalID = 0;

    memset(&stAcpHooks, 0, sizeof(stAcpHooks));
    CHECK_EQ(bf_api_acp_init(&stAcpHooks), DM_OK);
    CHECK_EQ(bf_api_local_rpc_register_ext(BF_MOD_ID_API_AGENT, bf_acp_rpc_dispatch, NULL), DM_OK);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_id\":%lld,\"name\":\"CancelBot\",\"vendor\":\"agy\","
                   "\"model\":\"gemini-2.5-pro\",\"exec_device_id\":\"dev_mac\"}",
                   (long long)i64ProjID);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_CREATE, acReq, &stResp), DM_OK);
    i64BotLocalID = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
    i64ConvLocalID = json_get_i64(stResp.pcJson, stResp.uLen, "/dm_conv_id", 0);
    CHECK(i64BotLocalID > 0);
    CHECK(i64ConvLocalID > 0);
    bf_api_local_rpc_resp_free(&stResp);

    /* 发首条消息激活 turn1 */
    (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":%lld,\"bot_id\":%lld,\"text\":\"turn 1\"}",
                   (long long)i64ConvLocalID, (long long)i64BotLocalID);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, acReq, &stResp), DM_OK);
    CHECK(json_get_i64(stResp.pcJson, stResp.uLen, "/turn_id", 0) > 0);
    bf_api_local_rpc_resp_free(&stResp);

    /* 模拟前端 stopActiveTurn：仅传 conv_id + bot_id（不传 turn_id / turn_id=0） */
    (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":%lld,\"bot_id\":%lld}",
                   (long long)i64ConvLocalID, (long long)i64BotLocalID);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_AGENT_TURN_CANCEL, acReq, &stResp), DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"ok\":true"));
    bf_api_local_rpc_resp_free(&stResp);

    /* 取消后紧接着发下一条消息（如发 PNG）：必须立即直派成功（turn_id > 0），绝不卡死在队列 */
    (void)snprintf(
        acReq, sizeof(acReq),
        "{\"conv_id\":%lld,\"bot_id\":%lld,\"text\":\"after cancel png\","
        "\"attachments_json\":\"[{\\\"attachment_id\\\":\\\"att_png\\\",\\\"path\\\":\\\"/abs/"
        "a.png\\\","
        "\\\"name\\\":\\\"a.png\\\",\\\"mime_type\\\":\\\"image/png\\\",\\\"size_bytes\\\":64}]\"}",
        (long long)i64ConvLocalID, (long long)i64BotLocalID);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, acReq, &stResp), DM_OK);
    i64TurnAfterCancel = json_get_i64(stResp.pcJson, stResp.uLen, "/turn_id", 0);
    CHECK(i64TurnAfterCancel > 0);
    bf_api_local_rpc_resp_free(&stResp);

    CHECK_EQ(bf_api_local_rpc_register_ext(BF_MOD_ID_API_AGENT, NULL, NULL), DM_OK);
    bf_api_acp_fini();
  }
}

static void test_bf850_mobile_webview_origin_cors(void)
{
  static const char *const s_apcGoodOrigins[4] = {
      "http://appassets.androidplatform.net",
      "https://appassets.androidplatform.net",
      "http://appassets.botflow.local",
      "https://appassets.botflow.local",
  };
  static const char *const s_apcBadOrigins[6] = {
      "https://appassets.androidplatform.net.evil.com",
      "https://evil.appassets.botflow.local",
      "http://appassets.androidplatform.net:8080",
      "https://appassets.botflow.local:443",
      "https://example.com",
      "https://appassets.androidplatform.net/",
  };
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < 4u; u32I++)
  {
    const char *pcOrig = s_apcGoodOrigins[u32I];
    dm_http_hdr_kv_st astHdrs[BF_RPC_CORS_HDR_CAP];
    uint32 u32HdrCnt = 0u;
    uint32 u32H = 0u;
    dm_http_req_st stHttp;
    cap_http_reply_st stHR;
    uint8 au8Post[128];
    const char *pcBody = "{\"id\":850,\"method\":\"dm.ping\",\"params\":{}}";

    CHECK(DM_TRUE == bf__rpc_http_origin_is_allowed(pcOrig));
    u32HdrCnt = bf__rpc_http_append_cors_hdrs(pcOrig, astHdrs, BF_RPC_CORS_HDR_CAP);
    CHECK_EQ(u32HdrCnt, BF_RPC_CORS_HDR_CAP);
    CHECK(0 == strcmp(astHdrs[0].pcName, "Access-Control-Allow-Origin"));
    CHECK(0 == strcmp(astHdrs[0].pcValue, pcOrig));
    CHECK(0 != strcmp(astHdrs[0].pcValue, "*"));
    CHECK(0 == strcmp(astHdrs[3].pcName, "Vary"));
    CHECK(0 == strcmp(astHdrs[3].pcValue, "Origin"));
    for (u32H = 0u; u32H < u32HdrCnt; u32H++)
    {
      CHECK(NULL == strchr(astHdrs[u32H].pcValue, '\r'));
      CHECK(NULL == strchr(astHdrs[u32H].pcValue, '\n'));
    }

    /* OPTIONS preflight on /rpc and /file/<tok> returns 204 */
    memset(&stHttp, 0, sizeof(stHttp));
    stHttp.u64ConnID = 0x400000100ULL + (uint64)u32I;
    stHttp.pcMethod = "OPTIONS";
    stHttp.pcPath = "/rpc";
    stHttp.pcOrigin = pcOrig;
    memset(&stHR, 0, sizeof(stHR));
    bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
    CHECK(DM_TRUE == stHR.bCalled);
    CHECK_EQ(stHR.iStatus, 204);

    stHttp.pcPath = "/file/tok_bf850_mob_cors";
    memset(&stHR, 0, sizeof(stHR));
    bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
    CHECK(DM_TRUE == stHR.bCalled);
    CHECK_EQ(stHR.iStatus, 204);

    /* Authenticated POST /rpc with exact Android/OHOS WebView Origin returns 200 */
    memcpy(au8Post, pcBody, strlen(pcBody));
    stHttp.pcMethod = "POST";
    stHttp.pcPath = "/rpc";
    stHttp.pcContentType = "application/json";
    stHttp.pcAuthHeader = "Bearer tok_lan_secret_999";
    stHttp.pu8Body = au8Post;
    stHttp.u32BodyLen = (uint32)strlen(pcBody);
    memset(&stHR, 0, sizeof(stHR));
    bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
    drain_loop();
    CHECK(DM_TRUE == stHR.bCalled);
    CHECK_EQ(stHR.iStatus, 200);
  }

  for (u32I = 0u; u32I < 6u; u32I++)
  {
    const char *pcBad = s_apcBadOrigins[u32I];
    dm_http_hdr_kv_st astHdrs[BF_RPC_CORS_HDR_CAP];
    dm_http_req_st stHttp;
    cap_http_reply_st stHR;

    CHECK(DM_FALSE == bf__rpc_http_origin_is_allowed(pcBad));
    CHECK_EQ(bf__rpc_http_append_cors_hdrs(pcBad, astHdrs, BF_RPC_CORS_HDR_CAP), 0u);

    memset(&stHttp, 0, sizeof(stHttp));
    stHttp.u64ConnID = 0x400000200ULL + (uint64)u32I;
    stHttp.pcMethod = "OPTIONS";
    stHttp.pcPath = "/rpc";
    stHttp.pcOrigin = pcBad;
    memset(&stHR, 0, sizeof(stHR));
    bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
    CHECK(DM_TRUE == stHR.bCalled);
    CHECK_EQ(stHR.iStatus, 403);

    stHttp.pcPath = "/file/tok_bf850_mob_cors";
    memset(&stHR, 0, sizeof(stHR));
    bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
    CHECK(DM_TRUE == stHR.bCalled);
    CHECK_EQ(stHR.iStatus, 403);

    stHttp.pcMethod = "GET";
    memset(&stHR, 0, sizeof(stHR));
    bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
    CHECK(DM_TRUE == stHR.bCalled);
    CHECK_EQ(stHR.iStatus, 403);
  }
}

static void test_w5_lan_bind_and_cors_options(void)
{
  dm_http_req_st stHttp;
  cap_http_reply_st stHR;
  dm_http_hdr_kv_st astHdrs[BF_RPC_CORS_HDR_CAP];
  bf_api_local_rpc_opt_st stOpt;

  /* 1. BF-P3-027: Loopback classifier & non-loopback bind requires auth token */
  CHECK(DM_TRUE == bf__rpc_host_is_loopback(NULL));
  CHECK(DM_TRUE == bf__rpc_host_is_loopback(""));
  CHECK(DM_TRUE == bf__rpc_host_is_loopback("127.0.0.1"));
  CHECK(DM_TRUE == bf__rpc_host_is_loopback("localhost"));
  CHECK(DM_TRUE == bf__rpc_host_is_loopback("::1"));
  CHECK(DM_FALSE == bf__rpc_host_is_loopback("0.0.0.0"));
  CHECK(DM_FALSE == bf__rpc_host_is_loopback("192.168.1.5"));

  bf_api_local_rpc_fini();
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_mac";
  stOpt.pcTcpHost = "0.0.0.0";
  stOpt.u16TcpPort = 39511u;
  CHECK_EQ(bf_api_local_rpc_init(&stOpt), DM_PERM);

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_mac";
  stOpt.pcLocalHost = "0.0.0.0";
  stOpt.u16HttpPort = 39512u;
  CHECK_EQ(bf_api_local_rpc_init(&stOpt), DM_PERM);

  /* Non-loopback bind WITH auth token succeeds on ephemeral port (re-init cleanly) */
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_mac";
  stOpt.pcAuthToken = "tok_lan_secret_999";
  CHECK_EQ(bf_api_local_rpc_init(&stOpt), DM_OK);

  /* 2. BF-P3-028: Safe local/Electron Origin whitelist vs public/spoofed Origins */
  CHECK(DM_TRUE == bf__rpc_http_origin_is_allowed("http://127.0.0.1:5173"));
  CHECK(DM_TRUE == bf__rpc_http_origin_is_allowed("http://localhost:3000"));
  CHECK(DM_TRUE == bf__rpc_http_origin_is_allowed("https://[::1]:8443"));
  CHECK(DM_TRUE == bf__rpc_http_origin_is_allowed("file://"));
  CHECK(DM_TRUE == bf__rpc_http_origin_is_allowed("file:///Applications/BotFlow.app/index.html"));
  CHECK(DM_TRUE == bf__rpc_http_origin_is_allowed("app://botflow"));
  CHECK(DM_TRUE == bf__rpc_http_origin_is_allowed("botflow://app"));
  CHECK(DM_TRUE == bf__rpc_http_origin_is_allowed("null"));
  CHECK(DM_FALSE == bf__rpc_http_origin_is_allowed("botflow://evil"));
  CHECK(DM_FALSE == bf__rpc_http_origin_is_allowed("botflow://app.evil"));
  CHECK(DM_FALSE == bf__rpc_http_origin_is_allowed("https://evil.example.com"));
  CHECK(DM_FALSE == bf__rpc_http_origin_is_allowed("http://localhost.evil.com"));
  CHECK(DM_FALSE == bf__rpc_http_origin_is_allowed("http://127.0.0.1.evil.com"));
  CHECK(DM_FALSE == bf__rpc_http_origin_is_allowed("http://127.0.0.1:5173\r\nX-Inject: 1"));

  /* CORS header builder echoes exact allowed Origin (never '*'), omits for disallowed, 0 CRLF */
  CHECK_EQ(bf__rpc_http_append_cors_hdrs("http://127.0.0.1:5173", astHdrs, BF_RPC_CORS_HDR_CAP),
           BF_RPC_CORS_HDR_CAP);
  CHECK(0 == strcmp(astHdrs[0].pcName, "Access-Control-Allow-Origin"));
  CHECK(0 == strcmp(astHdrs[0].pcValue, "http://127.0.0.1:5173"));
  CHECK(0 == strcmp(astHdrs[1].pcValue, "GET, POST, OPTIONS"));
  CHECK(NULL != strstr(astHdrs[2].pcValue, "X-BotFlow-Token"));
  CHECK(NULL != strstr(astHdrs[2].pcValue, "X-Sensitive-Frame"));
  CHECK(NULL != strstr(astHdrs[2].pcValue, "X-BF-Frame-Flags"));
  CHECK(0 == strcmp(astHdrs[3].pcName, "Vary"));
  CHECK(0 == strcmp(astHdrs[3].pcValue, "Origin"));
  /* iPad WKWebView custom scheme Origin: botflow://app + max-length origin never truncates Vary */
  CHECK_EQ(bf__rpc_http_append_cors_hdrs("botflow://app", astHdrs, BF_RPC_CORS_HDR_CAP),
           BF_RPC_CORS_HDR_CAP);
  CHECK(0 == strcmp(astHdrs[0].pcValue, "botflow://app"));
  CHECK(NULL != strstr(astHdrs[2].pcValue, "X-BF-Frame-Flags"));
  CHECK(0 == strcmp(astHdrs[3].pcValue, "Origin"));
  {
    char acLongOrigin[129];
    memset(acLongOrigin, 'a', 128u);
    memcpy(acLongOrigin, "file:///", 8u);
    acLongOrigin[128] = '\0';
    CHECK(DM_TRUE == bf__rpc_http_origin_is_allowed(acLongOrigin));
    CHECK_EQ(bf__rpc_http_append_cors_hdrs(acLongOrigin, astHdrs, BF_RPC_CORS_HDR_CAP),
             BF_RPC_CORS_HDR_CAP);
    CHECK(0 == strcmp(astHdrs[0].pcValue, acLongOrigin));
    CHECK(NULL != strstr(astHdrs[2].pcValue, "X-BF-Frame-Flags"));
    CHECK(0 == strcmp(astHdrs[3].pcValue, "Origin"));
  }
  CHECK_EQ(bf__rpc_http_append_cors_hdrs("https://evil.example.com", astHdrs, BF_RPC_CORS_HDR_CAP),
           0u);
  CHECK_EQ(bf__rpc_http_append_cors_hdrs("http://127.0.0.1:5173\r\nX-Inject: 1", astHdrs,
                                         BF_RPC_CORS_HDR_CAP),
           0u);

  /* OPTIONS preflight on /rpc and /rpc/sensitive without Authorization returns 204 */
  memset(&stHttp, 0, sizeof(stHttp));
  stHttp.u64ConnID = 0x400000001ULL;
  stHttp.pcMethod = "OPTIONS";
  stHttp.pcPath = "/rpc/sensitive";
  stHttp.pcOrigin = "http://127.0.0.1:5173";
  memset(&stHR, 0, sizeof(stHR));
  bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
  CHECK(DM_TRUE == stHR.bCalled);
  CHECK_EQ(stHR.iStatus, 204);

  /* OPTIONS with Electron opaque Origin: null and iPad Origin: botflow://app also return 204 */
  stHttp.pcOrigin = "null";
  memset(&stHR, 0, sizeof(stHR));
  bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
  CHECK_EQ(stHR.iStatus, 204);

  stHttp.pcOrigin = "botflow://app";
  memset(&stHR, 0, sizeof(stHR));
  bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
  CHECK_EQ(stHR.iStatus, 204);

  stHttp.pcOrigin = "botflow://evil";
  memset(&stHR, 0, sizeof(stHR));
  bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
  CHECK_EQ(stHR.iStatus, 403);

  /* OPTIONS or POST with untrusted public Origin returns 403 */
  stHttp.pcOrigin = "https://evil.example.com";
  memset(&stHR, 0, sizeof(stHR));
  bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
  CHECK_EQ(stHR.iStatus, 403);

  {
    uint8 au8Post[128];
    const char *pcBody = "{\"id\":9,\"method\":\"dm.ping\",\"params\":{}}";
    memcpy(au8Post, pcBody, strlen(pcBody));
    stHttp.pcMethod = "POST";
    stHttp.pcPath = "/rpc";
    stHttp.pcOrigin = "https://evil.example.com";
    stHttp.pu8Body = au8Post;
    stHttp.u32BodyLen = (uint32)strlen(pcBody);
    memset(&stHR, 0, sizeof(stHR));
    bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
    CHECK_EQ(stHR.iStatus, 403);
    CHECK(DM_TRUE == is_all_zero(au8Post, strlen(pcBody)));
  }

  test_bf850_mobile_webview_origin_cors();
}

static void test_parity_bot_avatar_sort_and_conv_members(const char *pcWork)
{
  bf_api_rpc_resp_st stResp;
  char acReq[1024];
  char acExpectMembers[128];
  int64 i64Pid = 0;
  int64 i64Bot1 = 0;
  int64 i64Bot2 = 0;
  int64 i64DmConv1 = 0;
  int64 i64GroupConv = 0;

  (void)snprintf(acReq, sizeof(acReq), "{\"name\":\"ParityProj\",\"work_dir\":\"%s\"}", pcWork);
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_CHAT_PROJ_CREATE, acReq, &stResp), DM_OK);
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, stResp.uLen, 4096u, &iErr);
    CHECK(NULL != pstD);
    i64Pid = dm_json_int(dm_json_doc_root(pstD), "/id", 0);
    dm_json_doc_free(pstD);
  }
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(i64Pid > 0);

  /* 1. Create bot with avatar_json -> verify chat.bot.list & chat.snapshot emit avatar_json,
   * sort_order, dm_conv_id */
  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"proj_id\":%lld,\"name\":\"PlushBot\",\"vendor\":\"claude\",\"model\":\"sonnet\","
      "\"avatar_json\":\"{\\\"base\\\":\\\"cat_cream\\\",\\\"hat\\\":\\\"beret\\\"}\"}",
      (long long)i64Pid);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_CREATE, acReq, &stResp), DM_OK);
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, stResp.uLen, 4096u, &iErr);
    CHECK(NULL != pstD);
    i64Bot1 = dm_json_int(dm_json_doc_root(pstD), "/id", 0);
    i64DmConv1 = dm_json_int(dm_json_doc_root(pstD), "/dm_conv_id", 0);
    dm_json_doc_free(pstD);
  }
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(i64Bot1 > 0);
  CHECK(i64DmConv1 > 0);

  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld}", (long long)i64Pid);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_LIST, acReq, &stResp), DM_OK);
  CHECK(NULL !=
        strstr(stResp.pcJson,
               "\"avatar_json\":\"{\\\"base\\\":\\\"cat_cream\\\",\\\"hat\\\":\\\"beret\\\"}\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"sort_order\":0"));
  (void)snprintf(acExpectMembers, sizeof(acExpectMembers), "\"dm_conv_id\":%lld",
                 (long long)i64DmConv1);
  CHECK(NULL != strstr(stResp.pcJson, acExpectMembers));
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_SNAPSHOT, acReq, &stResp), DM_OK);
  CHECK(NULL !=
        strstr(stResp.pcJson,
               "\"avatar_json\":\"{\\\"base\\\":\\\"cat_cream\\\",\\\"hat\\\":\\\"beret\\\"}\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"sort_order\":0"));
  CHECK(NULL != strstr(stResp.pcJson, acExpectMembers));
  bf_api_local_rpc_resp_free(&stResp);

  /* 2. chat.bot.update(avatar_json, sort_order) persists & echoes on subsequent chat.bot.list */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"id\":%lld,\"avatar_json\":\"{\\\"base\\\":\\\"fox_amber\\\",\\\"glasses\\\":"
                 "\\\"round\\\"}\","
                 "\"sort_order\":7}",
                 (long long)i64Bot1);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_UPDATE, acReq, &stResp), DM_OK);
  CHECK(
      NULL !=
      strstr(stResp.pcJson,
             "\"avatar_json\":\"{\\\"base\\\":\\\"fox_amber\\\",\\\"glasses\\\":\\\"round\\\"}\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"sort_order\":7"));
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld}", (long long)i64Pid);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_LIST, acReq, &stResp), DM_OK);
  CHECK(
      NULL !=
      strstr(stResp.pcJson,
             "\"avatar_json\":\"{\\\"base\\\":\\\"fox_amber\\\",\\\"glasses\\\":\\\"round\\\"}\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"sort_order\":7"));
  bf_api_local_rpc_resp_free(&stResp);

  /* 2b. chat.bot.update(role_id) binds and updates role_id on an existing bot */
  {
    int64 i64Role1 = 0;
    int64 i64Role2 = 0;
    char acExpectRole[64];
    (void)snprintf(
        acReq, sizeof(acReq),
        "{\"proj_id\":%lld,\"name\":\"Architect\",\"role_prompt\":\"Design clean modules\"}",
        (long long)i64Pid);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_ROLE_UPSERT, acReq, &stResp), DM_OK);
    {
      int iErr = DM_OK;
      dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, stResp.uLen, 4096u, &iErr);
      CHECK(NULL != pstD);
      i64Role1 = dm_json_int(dm_json_doc_root(pstD), "/id", 0);
      dm_json_doc_free(pstD);
    }
    bf_api_local_rpc_resp_free(&stResp);
    CHECK(i64Role1 > 0);

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_id\":%lld,\"name\":\"Reviewer\",\"role_prompt\":\"Audit regressions\"}",
                   (long long)i64Pid);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_ROLE_UPSERT, acReq, &stResp), DM_OK);
    {
      int iErr = DM_OK;
      dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, stResp.uLen, 4096u, &iErr);
      CHECK(NULL != pstD);
      i64Role2 = dm_json_int(dm_json_doc_root(pstD), "/id", 0);
      dm_json_doc_free(pstD);
    }
    bf_api_local_rpc_resp_free(&stResp);
    CHECK(i64Role2 > 0 && i64Role2 != i64Role1);

    (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"role_id\":%lld}", (long long)i64Bot1,
                   (long long)i64Role1);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_UPDATE, acReq, &stResp), DM_OK);
    (void)snprintf(acExpectRole, sizeof(acExpectRole), "\"role_id\":%lld", (long long)i64Role1);
    CHECK(NULL != strstr(stResp.pcJson, acExpectRole));
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"role_id\":%lld}", (long long)i64Bot1,
                   (long long)i64Role2);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_UPDATE, acReq, &stResp), DM_OK);
    (void)snprintf(acExpectRole, sizeof(acExpectRole), "\"role_id\":%lld", (long long)i64Role2);
    CHECK(NULL != strstr(stResp.pcJson, acExpectRole));
    bf_api_local_rpc_resp_free(&stResp);

    (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld}", (long long)i64Pid);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_LIST, acReq, &stResp), DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, acExpectRole));
    bf_api_local_rpc_resp_free(&stResp);
  }

  /* 3. Group chat.conv.create + chat.conv.list returns proj_id & member_bot_ids */
  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"proj_id\":%lld,\"name\":\"PlushPeer\",\"vendor\":\"claude\",\"model\":\"sonnet\"}",
      (long long)i64Pid);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_CREATE, acReq, &stResp), DM_OK);
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, stResp.uLen, 4096u, &iErr);
    CHECK(NULL != pstD);
    i64Bot2 = dm_json_int(dm_json_doc_root(pstD), "/id", 0);
    dm_json_doc_free(pstD);
  }
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(i64Bot2 > 0);

  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"proj_id\":%lld,\"kind\":\"named_group\",\"title\":\"PlushGroup\",\"bots\":[%lld,%lld]}",
      (long long)i64Pid, (long long)i64Bot1, (long long)i64Bot2);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_CONV_CREATE, acReq, &stResp), DM_OK);
  {
    int iErr = DM_OK;
    dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, stResp.uLen, 4096u, &iErr);
    CHECK(NULL != pstD);
    i64GroupConv = dm_json_int(dm_json_doc_root(pstD), "/id", 0);
    dm_json_doc_free(pstD);
  }
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(i64GroupConv > 0);

  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld}", (long long)i64Pid);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_CONV_LIST, acReq, &stResp), DM_OK);
  (void)snprintf(acExpectMembers, sizeof(acExpectMembers), "\"proj_id\":%lld", (long long)i64Pid);
  CHECK(NULL != strstr(stResp.pcJson, acExpectMembers));
  (void)snprintf(acExpectMembers, sizeof(acExpectMembers), "\"member_bot_ids\":[%lld,%lld]",
                 (long long)i64Bot1, (long long)i64Bot2);
  CHECK(NULL != strstr(stResp.pcJson, acExpectMembers));
  bf_api_local_rpc_resp_free(&stResp);
}

static void test_p3_real_rpcs_and_direct_peer(const char *pcDir)
{
  bf_api_rpc_resp_st stResp;
  bf_api_local_rpc_opt_st stOpt;
  int64 i64ProvID = 0;
  (void)pcDir;

  /* 1. Unmounted ext modules strictly return DM_UNSUPPORTED (0 fake fallback JSON) */
  bf_api_local_rpc_fini();
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcLocalDeviceID = "dev_mac";
  stOpt.pfOnTurnCancel = br__on_turn_cancel;
  stOpt.pfOnRemoteTurnSteer = br__on_remote_turn_steer;
  CHECK_EQ(bf_api_local_rpc_init(&stOpt), DM_OK);

  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_MCP_TOOLS_LIST, "{}", &stResp), DM_UNSUPPORTED);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_AGENT_POOL_LIST, "{}", &stResp), DM_UNSUPPORTED);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_AGENT_POOL_CONFIG, "{\"max_sessions\":2}", &stResp),
           DM_UNSUPPORTED);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_AGENT_ACP_TRACE, "{}", &stResp), DM_UNSUPPORTED);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_PROXY_STATUS, "{}", &stResp), DM_UNSUPPORTED);
  bf_api_local_rpc_resp_free(&stResp);

  /* 2. BF-579: removed 6413..6415 return DM_LINK_ERR_NOT_FOUND; add_peer rejected with DM_INVALID
   */
  CHECK(NULL == bf_api_local_rpc_find(6413u));
  CHECK(NULL == bf_api_local_rpc_find(6414u));
  CHECK(NULL == bf_api_local_rpc_find(6415u));
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, 6413u, "{}", &stResp), DM_LINK_ERR_NOT_FOUND);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, 6414u, "{}", &stResp), DM_LINK_ERR_NOT_FOUND);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, 6415u, "{}", &stResp), DM_LINK_ERR_NOT_FOUND);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_DEV_NODE_UPDATE,
                        "{\"action\":\"add_peer\",\"host\":\"100.64.2.9\",\"port\":41689,"
                        "\"name\":\"ManualVPN\"}",
                        &stResp),
           DM_INVALID);
  bf_api_local_rpc_resp_free(&stResp);

  /* 3. Real dev.diag.topology returns real B5 nodes with local/role/cap and no addr_tsnet */
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_DEV_DIAG_TOPOLOGY, "{}", &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"peers\":["));
  CHECK(NULL != strstr(stResp.pcJson, "\"dev_mac\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"dev_win\""));
  CHECK(NULL == strstr(stResp.pcJson, "\"100.64.2.9:41689\""));
  CHECK(NULL == strstr(stResp.pcJson, "\"addr_tsnet\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"is_local\":true"));
  bf_api_local_rpc_resp_free(&stResp);

  /* 4. Real acct.env.check & acct.quota.get (never hardcoded "unavailable") */
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_ACCT_ENV_CHECK, "{}", &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"conflicts\":["));
  CHECK(NULL != strstr(stResp.pcJson, "\"checked\":["));
  CHECK(NULL != strstr(stResp.pcJson, "\"proxy_detected\":"));
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_ACCT_QUOTA_GET, "{\"vendor\":\"claude\"}", &stResp),
           DM_OK);
  CHECK(NULL == strstr(stResp.pcJson, "\"unavailable\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"daily_spent_usd\":"));
  CHECK(NULL != strstr(stResp.pcJson, "\"monthly_spent_usd\":"));
  bf_api_local_rpc_resp_free(&stResp);

  /* 5. Real sec.todo.list returns real open todo */
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_TOOL_TAKEOVER_REQUEST,
                        "{\"proj_id\":1,\"bot_id\":2,\"title\":\"Need human confirm\"}", &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_SEC_TODO_LIST, "{\"proj_id\":1}", &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"Need human confirm\""));
  bf_api_local_rpc_resp_free(&stResp);

  /* 6. Real acct.provider.upsert -> list -> activate */
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_ACCT_PROVIDER_ACTIVATE, "{\"id\":0}", &stResp),
           DM_INVALID);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_str(
               DM_ROLE_CLI, (uint8)DM_FRAME_F_SENSITIVE, BF_RPC_ACCT_PROVIDER_UPSERT,
               "{\"vendor\":\"claude\",\"name\":\"AnthropicMain\",\"auth_kind\":\"api_key\","
               "\"base_url\":\"https://api.anthropic.com\",\"default_model\":\"claude-sonnet-4-6\","
               "\"secret_ref\":\"vault_ref_claude\"}",
               &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(
      dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_ACCT_PROVIDER_LIST, "{\"vendor\":\"claude\"}", &stResp),
      DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"AnthropicMain\""));
  i64ProvID = json_get_i64(stResp.pcJson, stResp.uLen, "/providers/0/id", 0);
  CHECK(i64ProvID > 0);
  bf_api_local_rpc_resp_free(&stResp);

  {
    char acAct[64];
    (void)snprintf(acAct, sizeof(acAct), "{\"id\":%lld}", (long long)i64ProvID);
    CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_ACCT_PROVIDER_ACTIVATE, acAct, &stResp), DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
  }

  /* 7. Real dev.turn.cancel invokes pfOnTurnCancel hook */
  CHECK_EQ(dispatch_str(DM_ROLE_PEER, 0u, BF_RPC_DEV_TURN_CANCEL, "{}", &stResp), DM_INVALID);
  bf_api_local_rpc_resp_free(&stResp);

  g_stBr.u32TurnCancelCalls = 0u;
  CHECK_EQ(dispatch_str(DM_ROLE_PEER, 0u, BF_RPC_DEV_TURN_CANCEL, "{\"bot_id\":9}", &stResp),
           DM_OK);
  CHECK_EQ(g_stBr.u32TurnCancelCalls, 1u);
  CHECK_EQ(g_stBr.i64LastCancelBotID, 9);
  bf_api_local_rpc_resp_free(&stResp);

  /* 7b. BF-475: dev.turn.steer (6432) invokes pfOnRemoteTurnSteer hook */
  CHECK_EQ(dispatch_str(DM_ROLE_PEER, 0u, BF_RPC_DEV_TURN_STEER, "{}", &stResp), DM_INVALID);
  bf_api_local_rpc_resp_free(&stResp);

  g_stBr.u32RemoteSteerCalls = 0u;
  CHECK_EQ(dispatch_str(DM_ROLE_PEER, 0u, BF_RPC_DEV_TURN_STEER,
                        "{\"origin_device_id\":\"dev_origin\",\"origin_turn_id\":88,"
                        "\"bot_uid\":\"b1\",\"prompt\":\"remote steer msg\",\"attachments\":[]}",
                        &stResp),
           DM_OK);
  CHECK_EQ(g_stBr.u32RemoteSteerCalls, 1u);
  CHECK_EQ(g_stBr.i64LastSteerTurnID, 88);
  CHECK(0 == strcmp(g_stBr.acLastSteerOriginDev, "dev_origin"));
  CHECK(0 == strcmp(g_stBr.acLastSteerPrompt, "remote steer msg"));
  CHECK(NULL != strstr(stResp.pcJson, "\"ok\":true"));
  bf_api_local_rpc_resp_free(&stResp);

  /* 8. Real tool.diag.harness & dev.probe.vendor async probes */
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_TOOL_DIAG_HARNESS, "{}", &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"harnesses\":[{"));
  CHECK(NULL != strstr(stResp.pcJson, "\"path\":"));
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(
      dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_DEV_PROBE_VENDOR, "{\"vendor\":\"claude\"}", &stResp),
      DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"results\":[{"));
  CHECK(NULL != strstr(stResp.pcJson, "\"vendor\":\"claude\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"timed_out\":"));
  CHECK(NULL != strstr(stResp.pcJson, "\"exit_code\":"));
  bf_api_local_rpc_resp_free(&stResp);
}

static const char *rpc_test_host_os(const char *pcSamplePath)
{
  if ((NULL != pcSamplePath) && ('\0' != pcSamplePath[0]) && (':' == pcSamplePath[1]) &&
      (((pcSamplePath[0] >= 'A') && (pcSamplePath[0] <= 'Z')) ||
       ((pcSamplePath[0] >= 'a') && (pcSamplePath[0] <= 'z'))))
  {
    return "win";
  }
  return "mac";
}

static void test_bf384_persistent_device_token_survives_restart(void)
{
  bf_api_rpc_resp_st stResp;
  dm_http_req_st stHttp;
  cap_http_reply_st stHR;
  bf_api_local_rpc_opt_st stNewOpt;
  char acAuthHdr[160];
  char acSessTok[96];
  char acDevID[64];
  char acReq[256];
  uint8 au8Body[512];
  const char *pcEnrollBody =
      "{\"id\":84,\"method\":\"dev.cluster.enroll\",\"params\":{\"action\":\"login\","
      "\"account_name\":\"bf384@botflow\",\"passphrase\":\"bf384-secret-pass\","
      "\"device_id\":\"iphone_bf384\",\"device_name\":\"iPhone 16\",\"role_tier\":1}}";
  const char *pcListBody = "{\"id\":85,\"method\":\"dev.cluster.status\",\"params\":{}}";
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;

  memset(acSessTok, 0, sizeof(acSessTok));
  memset(acDevID, 0, sizeof(acDevID));

  /* 确保处于真实启鉴权态（带有初始临时 acAuthToken），模拟生产 Electron 启动 */
  bf_api_local_rpc_fini();
  memset(&stNewOpt, 0, sizeof(stNewOpt));
  stNewOpt.pcLocalHost = "127.0.0.1";
  stNewOpt.u16HttpPort = 0u;
  stNewOpt.pcLocalDeviceID = "dev_mac";
  stNewOpt.pcAuthToken = "tok_before_restart_384";
  CHECK_EQ(bf_api_local_rpc_init(&stNewOpt), DM_OK);

  /* 1. 主机先登录同一账号 */
  CHECK_EQ(dispatch_str(DM_ROLE_UI, (uint8)DM_FRAME_F_SENSITIVE, BF_RPC_DEV_CLUSTER_ENROLL,
                        "{\"action\":\"login\",\"account_name\":\"bf384@botflow\","
                        "\"passphrase\":\"bf384-secret-pass\"}",
                        &stResp),
           DM_OK);
  bf_api_local_rpc_resp_free(&stResp);
  drain_loop();

  /* 2. 未鉴权便携端通过 /rpc/sensitive 换取持久化 session_token（绝非临时 acAuthToken） */
  memcpy(au8Body, pcEnrollBody, strlen(pcEnrollBody) + 1u);
  memset(&stHttp, 0, sizeof(stHttp));
  stHttp.u64ConnID = 0x840000001ULL;
  stHttp.pcMethod = "POST";
  stHttp.pcPath = "/rpc/sensitive";
  stHttp.pu8Body = au8Body;
  stHttp.u32BodyLen = (uint32)strlen(pcEnrollBody);
  memset(&stHR, 0, sizeof(stHR));
  bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
  CHECK(DM_TRUE == stHR.bCalled);
  CHECK_EQ(stHR.iStatus, 200);
  CHECK(DM_TRUE == is_all_zero(au8Body, strlen(pcEnrollBody)));
  pstDoc = dm_json_read(stHR.acBody, strlen(stHR.acBody), 4096u, &iErr);
  CHECK(NULL != pstDoc);
  (void)snprintf(acSessTok, sizeof(acSessTok), "%s",
                 dm_json_str(dm_json_doc_root(pstDoc), "/result/session_token", ""));
  (void)snprintf(acDevID, sizeof(acDevID), "%s",
                 dm_json_str(dm_json_doc_root(pstDoc), "/result/device_id", ""));
  dm_json_doc_free(pstDoc);
  CHECK_EQ(strlen(acSessTok), 64u);
  CHECK(0 != strcmp(acSessTok, "tok_before_restart_384"));
  CHECK(0 == strcmp(acDevID, "iphone_bf384"));
  drain_loop();

  /* 3. 模拟主电脑重启 BotFlow.app：使用全新随机临时 acAuthToken 重启 local_rpc */
  bf_api_local_rpc_fini();
  memset(&stNewOpt, 0, sizeof(stNewOpt));
  stNewOpt.pcLocalHost = "127.0.0.1";
  stNewOpt.u16HttpPort = 0u;
  stNewOpt.pcLocalDeviceID = "dev_mac";
  stNewOpt.pcAuthToken = "ephemeral_after_restart_999";
  CHECK_EQ(bf_api_local_rpc_init(&stNewOpt), DM_OK);

  /* 旧临时令牌必须 401 拒绝 */
  memcpy(au8Body, pcListBody, strlen(pcListBody) + 1u);
  memset(&stHttp, 0, sizeof(stHttp));
  stHttp.u64ConnID = 0x840000002ULL;
  stHttp.pcMethod = "POST";
  stHttp.pcPath = "/rpc";
  stHttp.pcAuthHeader = "Bearer tok_before_restart_384";
  stHttp.pu8Body = au8Body;
  stHttp.u32BodyLen = (uint32)strlen(pcListBody);
  memset(&stHR, 0, sizeof(stHR));
  bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
  CHECK_EQ(stHR.iStatus, 401);

  /* 持久化设备令牌在核心重启换口令后仍 200 通过 /rpc 与 dm.hello */
  (void)snprintf(acAuthHdr, sizeof(acAuthHdr), "Bearer %s", acSessTok);
  memcpy(au8Body, pcListBody, strlen(pcListBody) + 1u);
  memset(&stHttp, 0, sizeof(stHttp));
  stHttp.u64ConnID = 0x840000003ULL;
  stHttp.pcMethod = "POST";
  stHttp.pcPath = "/rpc";
  stHttp.pcAuthHeader = acAuthHdr;
  stHttp.pu8Body = au8Body;
  stHttp.u32BodyLen = (uint32)strlen(pcListBody);
  memset(&stHR, 0, sizeof(stHR));
  bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
  CHECK_EQ(stHR.iStatus, 200);
  CHECK(NULL != strstr(stHR.acBody, "\"ok\":true"));

  (void)snprintf(acReq, sizeof(acReq), "{\"role\":\"mobile\",\"token\":\"%s\"}", acSessTok);
  CHECK_EQ(
      dispatch_str(DM_ROLE_MOBILE, (uint8)DM_FRAME_F_SENSITIVE, BF_RPC_DM_HELLO, acReq, &stResp),
      DM_OK);
  bf_api_local_rpc_resp_free(&stResp);

  /* 4. 吊销后立即 401 拒绝（HTTP /rpc + WS dm.hello） */
  CHECK_EQ(bf_cluster_allowlist_revoke("iphone_bf384"), DM_OK);
  drain_loop();

  memcpy(au8Body, pcListBody, strlen(pcListBody) + 1u);
  memset(&stHttp, 0, sizeof(stHttp));
  stHttp.u64ConnID = 0x840000004ULL;
  stHttp.pcMethod = "POST";
  stHttp.pcPath = "/rpc";
  stHttp.pcAuthHeader = acAuthHdr;
  stHttp.pu8Body = au8Body;
  stHttp.u32BodyLen = (uint32)strlen(pcListBody);
  memset(&stHR, 0, sizeof(stHR));
  bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
  CHECK_EQ(stHR.iStatus, 401);

  CHECK_EQ(
      dispatch_str(DM_ROLE_MOBILE, (uint8)DM_FRAME_F_SENSITIVE, BF_RPC_DM_HELLO, acReq, &stResp),
      BF_SEC_E_BAD_TOKEN);
  bf_api_local_rpc_resp_free(&stResp);

  /* BF-391: 无鉴权 POST /rpc dm.ping 返回 pong:true 及等价公开节点发现字段（绝不带密钥/token） */
  {
    const char *pcPingBody = "{\"id\":91,\"method\":\"dm.ping\",\"params\":{}}";
    memcpy(au8Body, pcPingBody, strlen(pcPingBody) + 1u);
    memset(&stHttp, 0, sizeof(stHttp));
    stHttp.u64ConnID = 0x840000005ULL;
    stHttp.pcMethod = "POST";
    stHttp.pcPath = "/rpc";
    stHttp.pu8Body = au8Body;
    stHttp.u32BodyLen = (uint32)strlen(pcPingBody);
    memset(&stHR, 0, sizeof(stHR));
    bf__rpc_handle_http_req(&stHttp, on_cap_http_reply, &stHR);
    CHECK(DM_TRUE == stHR.bCalled);
    CHECK_EQ(stHR.iStatus, 200);
    CHECK(NULL != strstr(stHR.acBody, "\"pong\":true"));
    CHECK(NULL != strstr(stHR.acBody, "\"ts_ms\":"));
    CHECK(NULL != strstr(stHR.acBody, "\"rtt_ms\":0"));
    CHECK(NULL != strstr(stHR.acBody, "\"device_id\":\"dev_mac\""));
    CHECK(NULL != strstr(stHR.acBody, "\"device_name\":\"MacBook\""));
    CHECK(NULL != strstr(stHR.acBody, "\"role\":\"primary\""));
    CHECK(NULL != strstr(stHR.acBody, "\"role_tier\":20"));
    CHECK(NULL != strstr(stHR.acBody, "\"primary_device_id\":\"dev_mac\""));
    CHECK(NULL != strstr(stHR.acBody, "\"cluster_epoch\":"));
    CHECK(NULL != strstr(stHR.acBody, "\"spki_fingerprint\":\""));
    CHECK(NULL == strstr(stHR.acBody, "account_hint"));
    CHECK(NULL == strstr(stHR.acBody, "bf384@botflow"));
    CHECK(NULL == strstr(stHR.acBody, "token"));
    CHECK(NULL == strstr(stHR.acBody, "passphrase"));
  }

  dm_crypto_zero(acSessTok, sizeof(acSessTok));
  dm_crypto_zero(acAuthHdr, sizeof(acAuthHdr));
}

typedef struct bf389_seed_job
{
  const char *pcForeignPath;
  const char *pcRelCachedPath;
  const char *pcLocalSrcPath;
  const char *pcShaHex;
  int64 i64Size;
  int64 i64AttachID;
  bool_t bDone;
  int iRc;
  bool_t bSrcIndexed;
  char acResolvedCas[512];
} bf389_seed_job_st;

static int bf389_seed_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf389_seed_job_st *pstJ = (bf389_seed_job_st *)pvUser;
  bf_blob_index_rec_st stRec;
  char acSrcSha[65];
  int iRc = DM_OK;

  memset(&stRec, 0, sizeof(stRec));
  stRec.pcSha256Hex = pstJ->pcShaHex;
  stRec.pcOriginDeviceID = "dev_mac";
  stRec.i64SizeBytes = pstJ->i64Size;
  stRec.pcMimeType = "application/octet-stream";
  stRec.pcLocalCachedPath = pstJ->pcRelCachedPath;
  stRec.i64LastAccessMs = 1764820800000LL;
  iRc = blob_index_upsert(pstDb, &stRec);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc =
      bf_biz_tool_attach_upsert_meta_db(pstDb, 1, 1, 1, pstJ->pcForeignPath, pstJ->pcShaHex,
                                        "image/png", pstJ->i64Size, "managed", &pstJ->i64AttachID);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  /* 同时验证源端补登 blob_index + CAS：从本机源文件自动入 CAS 并建索引 */
  memset(acSrcSha, 0, sizeof(acSrcSha));
  iRc = blob_index_ensure_local_file_db(pstDb, pstJ->pcLocalSrcPath, NULL, "image/png", "dev_mac",
                                        acSrcSha, sizeof(acSrcSha));
  if ((DM_OK == iRc) && (64u == strlen(acSrcSha)))
  {
    pstJ->bSrcIndexed = blob_index_exists_db(pstDb, acSrcSha);
    (void)blob_index_resolve_local_path_db(pstDb, acSrcSha, pstJ->acResolvedCas,
                                           sizeof(pstJ->acResolvedCas), NULL, 0u);
  }
  return iRc;
}

static void bf389_seed_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf389_seed_job_st *pstJ = (bf389_seed_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->bDone = DM_TRUE;
}

static void test_bf389_cross_machine_preview_token_blob_fallback(const char *pcDataDir)
{
  static const uint8 s_au8Png[] = {0x89u, 'P',   'N',   'G',   0x0Du, 0x0Au, 0x1Au, 0x0Au, 0x00u,
                                   0x00u, 0x00u, 0x0Du, 'I',   'H',   'D',   'R',   0x00u, 0x00u,
                                   0x00u, 0x40u, 0x00u, 0x00u, 0x00u, 0x30u, 0x08u, 0x02u, 0x00u,
                                   0x00u, 0x00u, 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0x00u, 0x00u, 0x00u};
  static const uint8 s_au8SrcPng[] = {0x89u, 'P',   'N',   'G',   0x0Du, 0x0Au, 0x1Au, 0x0Au, 0x00u,
                                      0x00u, 0x00u, 0x0Du, 'I',   'H',   'D',   'R',   0x00u, 0x00u,
                                      0x00u, 0x20u, 0x00u, 0x00u, 0x00u, 0x20u, 0x08u, 0x06u, 0x00u,
                                      0x00u, 0x00u, 0x11u, 0x22u, 0x33u, 0x44u, 0x55u};
  char acProj0Dir[640];
  char acBinPath[704];
  char acSrcPath[704];
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  char acShaHex[DM_SHA256_HEX_SIZE];
  bf389_seed_job_st stSeed;
  bf_api_rpc_resp_st stResp;
  char acReq[1024];
  char acTok[80];
  char acConsumed[1024];
  uint32 u32Rem = 0u;
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;

  (void)snprintf(acProj0Dir, sizeof(acProj0Dir), "%s/files/attachments/proj_0", pcDataDir);
  CHECK_EQ(dm_fs_mkdir_p(acProj0Dir, 0700), DM_OK);
  (void)snprintf(acBinPath, sizeof(acBinPath), "%s/blob_bf389_sync.bin", acProj0Dir);
  CHECK_EQ(dm_fs_write_atomic(acBinPath, (const char *)s_au8Png, sizeof(s_au8Png), 0600), DM_OK);
  (void)snprintf(acSrcPath, sizeof(acSrcPath), "%s/src_bf389.png", acProj0Dir);
  CHECK_EQ(dm_fs_write_atomic(acSrcPath, (const char *)s_au8SrcPng, sizeof(s_au8SrcPng), 0600),
           DM_OK);

  memset(au8Dig, 0, sizeof(au8Dig));
  memset(acShaHex, 0, sizeof(acShaHex));
  CHECK_EQ(dm_sha256_buf(s_au8Png, sizeof(s_au8Png), au8Dig), DM_OK);
  CHECK_EQ(dm_sha256_to_hex(au8Dig, acShaHex, sizeof(acShaHex)), DM_OK);

  memset(&stSeed, 0, sizeof(stSeed));
  stSeed.pcForeignPath = "/foreign_host_nonexistent/BotFlow/attachments/shot_bf389.png";
  stSeed.pcRelCachedPath = "files/attachments/proj_0/blob_bf389_sync.bin";
  stSeed.pcLocalSrcPath = acSrcPath;
  stSeed.pcShaHex = acShaHex;
  stSeed.i64Size = (int64)sizeof(s_au8Png);
  CHECK_EQ(dm_db_submit(bf389_seed_db_job, bf389_seed_db_done, &stSeed), DM_OK);
  for (uint32 u32W = 0u; (DM_FALSE == stSeed.bDone) && (u32W < 200u); u32W++)
  {
    drain_loop();
    if (DM_FALSE == stSeed.bDone)
      dm_sleep(5u);
  }
  CHECK(DM_TRUE == stSeed.bDone);
  CHECK_EQ(stSeed.iRc, DM_OK);
  CHECK(stSeed.i64AttachID > 0);
  CHECK(DM_TRUE == stSeed.bSrcIndexed);
  CHECK(NULL != strstr(stSeed.acResolvedCas, "/files/blobs/sha256/"));

  /* 1. 按 attach_id 请求预览令牌：异机路径不存在时自动按 sha256 回退到本机 blob_index */
  (void)snprintf(acReq, sizeof(acReq), "{\"attach_id\":%lld}", (long long)stSeed.i64AttachID);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, acReq, &stResp), DM_OK);
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 4096u, &iErr);
  CHECK(NULL != pstDoc);
  (void)snprintf(acTok, sizeof(acTok), "%s", dm_json_str(dm_json_doc_root(pstDoc), "/token", ""));
  CHECK(NULL != strstr(dm_json_str(dm_json_doc_root(pstDoc), "/url", ""), "/file/"));
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK_EQ(strlen(acTok), 48u);

  memset(acConsumed, 0, sizeof(acConsumed));
  CHECK_EQ(
      bf_biz_tool_file_preview_token_consume(acTok, 0, acConsumed, sizeof(acConsumed), &u32Rem),
      DM_OK);
  CHECK(NULL != strstr(acConsumed, "files/attachments/proj_0/blob_bf389_sync.bin"));

  /* 2. 桌面 UI 同传 attach_id + 异机 file_path 时也必须回退成功 */
  (void)snprintf(acReq, sizeof(acReq), "{\"attach_id\":%lld,\"proj_id\":1,\"file_path\":\"%s\"}",
                 (long long)stSeed.i64AttachID, stSeed.pcForeignPath);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, acReq, &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"token\":\""));
  bf_api_local_rpc_resp_free(&stResp);

  /* 3. 仅传异机 file_path（无 attach_id / sha256）时通过 tool_attach_idx->sha256->blob_index 回退
   */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"file_path\":\"%s\"}",
                 stSeed.pcForeignPath);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, acReq, &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"token\":\""));
  bf_api_local_rpc_resp_free(&stResp);

  /* 4. 负向安全验证：未登记且不在受管目录内的异机路径仍严格拒绝 */
  CHECK(DM_OK !=
        dispatch_str(
            DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN,
            "{\"proj_id\":1,\"file_path\":\"/foreign_host_nonexistent/secret_unindexed.png\"}",
            &stResp));
  bf_api_local_rpc_resp_free(&stResp);
}

static void test_bf390_cua_platform_err_and_frame_encode(void)
{
  const char *pcPlat = dm_os_platform_tag();
  const char *pcWinPerm = bf__rpc_cua_capture_err_msg("windows", DM_PERM);
  const char *pcWinIo = bf__rpc_cua_capture_err_msg("windows", DM_IO);
  const char *pcLinErr = bf__rpc_cua_capture_err_msg("linux", DM_PERM);
  const char *pcLinUnsup = bf__rpc_cua_capture_err_msg("linux", DM_UNSUPPORTED);
  const char *pcMacErr = bf__rpc_cua_capture_err_msg("macos", DM_PERM);
  uint8 au8Bmp[54];
  uint8 au8Png[32];
  uint8 au8Jpg[24];
  uint32 u32W = 0u;
  uint32 u32H = 0u;
  char *pcUrl = NULL;

  CHECK((NULL != pcPlat) && ('\0' != pcPlat[0]));
  CHECK(NULL != strstr(pcWinPerm, "Windows"));
  CHECK(NULL == strstr(pcWinPerm, "屏幕录制"));
  CHECK(NULL == strstr(pcWinPerm, "系统设置"));
  CHECK(NULL != strstr(pcWinIo, "Windows"));
  CHECK(NULL == strstr(pcWinIo, "屏幕录制"));
  CHECK(NULL != strstr(pcLinErr, "Linux"));
  CHECK(NULL == strstr(pcLinErr, "系统设置"));
  CHECK(NULL != strstr(pcLinUnsup, "Linux"));
  CHECK(NULL != strstr(pcLinUnsup, "Wayland"));
  CHECK(NULL == strstr(pcLinUnsup, "系统设置"));
  CHECK(NULL != strstr(pcMacErr, "屏幕录制"));

  /* BMP 320x240 尺寸解析与 data:image/bmp;base64 编码 */
  memset(au8Bmp, 0, sizeof(au8Bmp));
  au8Bmp[0] = 'B';
  au8Bmp[1] = 'M';
  au8Bmp[18] = (uint8)(320u & 0xFFu);
  au8Bmp[19] = (uint8)((320u >> 8u) & 0xFFu);
  au8Bmp[22] = (uint8)(240u & 0xFFu);
  au8Bmp[23] = (uint8)((240u >> 8u) & 0xFFu);
  pcUrl = bf__rpc_cua_encode_frame_data_url(au8Bmp, sizeof(au8Bmp), NULL, &u32W, &u32H);
  CHECK(NULL != pcUrl);
  CHECK_EQ(u32W, 320u);
  CHECK_EQ(u32H, 240u);
  CHECK(0 == strncmp(pcUrl, "data:image/bmp;base64,", 22u));
  dm_free_tag(pcUrl);

  /* PNG 640x480 尺寸解析与 data:image/png;base64 编码 */
  memset(au8Png, 0, sizeof(au8Png));
  au8Png[0] = 0x89u;
  au8Png[1] = 'P';
  au8Png[2] = 'N';
  au8Png[3] = 'G';
  au8Png[18] = (uint8)((640u >> 8u) & 0xFFu);
  au8Png[19] = (uint8)(640u & 0xFFu);
  au8Png[22] = (uint8)((480u >> 8u) & 0xFFu);
  au8Png[23] = (uint8)(480u & 0xFFu);
  u32W = 0u;
  u32H = 0u;
  pcUrl = bf__rpc_cua_encode_frame_data_url(au8Png, sizeof(au8Png), NULL, &u32W, &u32H);
  CHECK(NULL != pcUrl);
  CHECK_EQ(u32W, 640u);
  CHECK_EQ(u32H, 480u);
  CHECK(0 == strncmp(pcUrl, "data:image/png;base64,", 22u));
  dm_free_tag(pcUrl);

  /* JPEG 1280x720 尺寸解析与 data:image/jpeg;base64 编码 */
  memset(au8Jpg, 0, sizeof(au8Jpg));
  au8Jpg[0] = 0xFFu;
  au8Jpg[1] = 0xD8u;
  au8Jpg[2] = 0xFFu;
  au8Jpg[3] = 0xC0u;
  au8Jpg[4] = 0x00u;
  au8Jpg[5] = 0x11u;
  au8Jpg[6] = 0x08u;
  au8Jpg[7] = (uint8)((720u >> 8u) & 0xFFu);
  au8Jpg[8] = (uint8)(720u & 0xFFu);
  au8Jpg[9] = (uint8)((1280u >> 8u) & 0xFFu);
  au8Jpg[10] = (uint8)(1280u & 0xFFu);
  u32W = 0u;
  u32H = 0u;
  pcUrl = bf__rpc_cua_encode_frame_data_url(au8Jpg, sizeof(au8Jpg), "image/jpeg", &u32W, &u32H);
  CHECK(NULL != pcUrl);
  CHECK_EQ(u32W, 1280u);
  CHECK_EQ(u32H, 720u);
  CHECK(0 == strncmp(pcUrl, "data:image/jpeg;base64,", 23u));
  dm_free_tag(pcUrl);

  /* BF-678: PNG 8 字节魔数遇调用方硬传 "image/jpeg" 必须自动覆盖为 data:image/png;base64, 防黑屏 */
  au8Png[4] = 0x0Du;
  au8Png[5] = 0x0Au;
  au8Png[6] = 0x1Au;
  au8Png[7] = 0x0Au;
  u32W = 0u;
  u32H = 0u;
  pcUrl = bf__rpc_cua_encode_frame_data_url(au8Png, sizeof(au8Png), "image/jpeg", &u32W, &u32H);
  CHECK(NULL != pcUrl);
  CHECK_EQ(u32W, 640u);
  CHECK_EQ(u32H, 480u);
  CHECK(0 == strncmp(pcUrl, "data:image/png;base64,", 22u));
  dm_free_tag(pcUrl);
}

extern void bf__cua_capture_emit_fail(dm_in int iRc, dm_in bool_t bPermDenied,
                                      dm_in const char *pcTargetDev, dm_in const char *pcErrMsgOpt,
                                      dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser);

typedef struct bf678_cap_ctx
{
  uint32 u32RpcDone;
  int iRpcRc;
  char acRpcJson[1024];
  uint32 u32PeerMediaFrames;
  char acLastPeerState[1024];
} bf678_cap_ctx_st;

static void bf678__on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                               dm_io void *pvUser)
{
  bf678_cap_ctx_st *pstC = (bf678_cap_ctx_st *)pvUser;
  size_t uCopy = (uLen < (sizeof(pstC->acRpcJson) - 1u)) ? uLen : (sizeof(pstC->acRpcJson) - 1u);
  pstC->u32RpcDone++;
  pstC->iRpcRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
  {
    memcpy(pstC->acRpcJson, pcJson, uCopy);
  }
  pstC->acRpcJson[uCopy] = '\0';
}

static int bf678__mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                               dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf678_cap_ctx_st *pstC = (bf678_cap_ctx_st *)pvUser;
  (void)pcPeerID;
  if ((BF_CHAN_ID_BLOB_MEDIA == u8ChanID) && (u32Len > (DM_FRAME_HEAD + 24u)))
  {
    const uint8 *pu8Pay = pu8Frame + DM_FRAME_HEAD;
    uint32 u32PayLen = u32Len - DM_FRAME_HEAD;
    if ((0x42u == pu8Pay[0]) && (0x43u == pu8Pay[1]) && (2u == pu8Pay[2]) && (u32PayLen > 24u))
    {
      size_t uJsonLen = u32PayLen - 24u;
      size_t uCopy = (uJsonLen < (sizeof(pstC->acLastPeerState) - 1u))
                         ? uJsonLen
                         : (sizeof(pstC->acLastPeerState) - 1u);
      memcpy(pstC->acLastPeerState, pu8Pay + 24u, uCopy);
      pstC->acLastPeerState[uCopy] = '\0';
      pstC->u32PeerMediaFrames++;
    }
  }
  return DM_OK;
}

static void test_tc_bf678_01_unsupported_perm_and_broadcast(void)
{
  bf678_cap_ctx_st stCap;
  memset(&stCap, 0, sizeof(stCap));

  CHECK_EQ(sync_peer_register("peer_bf678_ui", NULL, DM_TRUE, bf678__mock_peer_tx, &stCap), DM_OK);
  sync_peer_set_authed("peer_bf678_ui", DM_TRUE);
  CHECK_EQ(bf__rpc_peer_stream_cua_sub_add("peer_bf678_ui"), DM_OK);

  /* 1. DM_UNSUPPORTED: structured DM_OK JSON + remote cua_state broadcast with unsupported:true */
  bf__cua_capture_emit_fail(DM_UNSUPPORTED, DM_FALSE, "dev_ppc_678",
                            bf__rpc_cua_capture_err_msg("linux", DM_UNSUPPORTED),
                            bf678__on_rpc_done, &stCap);
  CHECK_EQ(stCap.u32RpcDone, 1u);
  CHECK_EQ(stCap.iRpcRc, DM_OK);
  CHECK(NULL != strstr(stCap.acRpcJson, "\"ok\":true"));
  CHECK(NULL != strstr(stCap.acRpcJson, "\"streaming\":false"));
  CHECK(NULL != strstr(stCap.acRpcJson, "\"permission_denied\":false"));
  CHECK(NULL != strstr(stCap.acRpcJson, "\"unsupported\":true"));
  CHECK(NULL != strstr(stCap.acRpcJson, "\"status\":\"unsupported\""));
  CHECK(NULL != strstr(stCap.acRpcJson, "\"error_code\":\"DM_UNSUPPORTED\""));
  CHECK(NULL != strstr(stCap.acRpcJson, "Wayland"));
  CHECK_EQ(stCap.u32PeerMediaFrames, 1u);
  CHECK(NULL != strstr(stCap.acLastPeerState, "\"kind\":\"cua_state\""));
  CHECK(NULL != strstr(stCap.acLastPeerState, "\"status\":\"unsupported\""));
  CHECK(NULL != strstr(stCap.acLastPeerState, "\"unsupported\":true"));
  CHECK(NULL != strstr(stCap.acLastPeerState, "\"permission_denied\":false"));
  CHECK(NULL != strstr(stCap.acLastPeerState, "\"error_code\":\"DM_UNSUPPORTED\""));
  CHECK(NULL != strstr(stCap.acLastPeerState, "\"target_device_id\":\"dev_ppc_678\""));

  /* 2. DM_PERM: structured DM_OK JSON + remote cua_state broadcast with permission_denied:true */
  stCap.acLastPeerState[0] = '\0';
  bf__cua_capture_emit_fail(DM_PERM, DM_TRUE, "dev_ppc_678",
                            bf__rpc_cua_capture_err_msg("linux", DM_PERM), bf678__on_rpc_done,
                            &stCap);
  CHECK_EQ(stCap.u32RpcDone, 2u);
  CHECK_EQ(stCap.iRpcRc, DM_OK);
  CHECK(NULL != strstr(stCap.acRpcJson, "\"permission_denied\":true"));
  CHECK(NULL != strstr(stCap.acRpcJson, "\"unsupported\":false"));
  CHECK(NULL != strstr(stCap.acRpcJson, "\"status\":\"permission_denied\""));
  CHECK(NULL != strstr(stCap.acRpcJson, "\"error_code\":\"DM_PERM\""));
  CHECK_EQ(stCap.u32PeerMediaFrames, 2u);
  CHECK(NULL != strstr(stCap.acLastPeerState, "\"status\":\"permission_denied\""));
  CHECK(NULL != strstr(stCap.acLastPeerState, "\"permission_denied\":true"));
  CHECK(NULL != strstr(stCap.acLastPeerState, "\"unsupported\":false"));

  bf__rpc_peer_stream_cua_sub_remove("peer_bf678_ui");
  sync_peer_remove("peer_bf678_ui");
}

static void check_w8_proj_sort_array(const char *pcJson, size_t uLen, const char *pcArrKey,
                                     const int64 ai64Ids[3], const int64 ai64MgrIds[3])
{
  int iErr = DM_OK;
  dm_json_doc_t *pstD = dm_json_read(pcJson, uLen, 65536u, &iErr);
  const dm_json_val_t *pstR = NULL;
  int iIdxP3 = -1;
  int iIdxP1 = -1;
  int iIdxP2 = -1;
  uint32 u32I = 0u;

  CHECK(NULL != pstD);
  pstR = dm_json_doc_root(pstD);
  for (u32I = 0u; u32I < 128u; u32I++)
  {
    char acPtr[96];
    int64 i64Id = 0;
    int64 i64Sort = -999;
    const char *pcName = NULL;
    const char *pcDesc = NULL;
    const char *pcWork = NULL;
    int64 i64Mgr = 0;

    (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/id", pcArrKey, (unsigned)u32I);
    i64Id = dm_json_int(pstR, acPtr, -1);
    if (i64Id < 0)
    {
      break;
    }
    (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/sort_order", pcArrKey, (unsigned)u32I);
    i64Sort = dm_json_int(pstR, acPtr, -999);
    (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/name", pcArrKey, (unsigned)u32I);
    pcName = dm_json_str(pstR, acPtr, "");
    (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/desc", pcArrKey, (unsigned)u32I);
    pcDesc = dm_json_str(pstR, acPtr, "");
    (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/local_work_dir", pcArrKey, (unsigned)u32I);
    pcWork = dm_json_str(pstR, acPtr, "");
    (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/manager_bot_id", pcArrKey, (unsigned)u32I);
    i64Mgr = dm_json_int(pstR, acPtr, 0);

    if (i64Id == ai64Ids[2])
    {
      iIdxP3 = (int)u32I;
      CHECK_EQ(i64Sort, 0);
      CHECK(0 == strcmp(pcName, "W8SortP3"));
      CHECK(0 == strcmp(pcDesc, "desc-p3"));
      CHECK('\0' != pcWork[0]);
      CHECK_EQ(i64Mgr, ai64MgrIds[2]);
    }
    else if (i64Id == ai64Ids[0])
    {
      iIdxP1 = (int)u32I;
      CHECK_EQ(i64Sort, 1);
      CHECK(0 == strcmp(pcName, "W8SortP1"));
      CHECK(0 == strcmp(pcDesc, "desc-p1"));
      CHECK('\0' != pcWork[0]);
      CHECK_EQ(i64Mgr, ai64MgrIds[0]);
    }
    else if (i64Id == ai64Ids[1])
    {
      iIdxP2 = (int)u32I;
      CHECK_EQ(i64Sort, 2);
      CHECK(0 == strcmp(pcName, "W8SortP2"));
      CHECK(0 == strcmp(pcDesc, "desc-p2"));
      CHECK('\0' != pcWork[0]);
      CHECK_EQ(i64Mgr, ai64MgrIds[1]);
    }
  }
  CHECK(iIdxP3 >= 0);
  CHECK(iIdxP1 > iIdxP3);
  CHECK(iIdxP2 > iIdxP1);
  dm_json_doc_free(pstD);
}

static void test_w8_bf589_proj_sort_order(const char *pcWorkDir)
{
  bf_api_rpc_resp_st stResp;
  char acReq[1024];
  int64 ai64Ids[3] = {0, 0, 0};
  int64 ai64MgrIds[3] = {0, 0, 0};
  int64 i64BotId = 0;
  int64 i64GroupId = 0;
  uint32 u32I = 0u;
  static const char *const apcNames[3] = {"W8SortP1", "W8SortP2", "W8SortP3"};
  static const char *const apcDescs[3] = {"desc-p1", "desc-p2", "desc-p3"};
  static const char *const apcStages[3] = {"stage-1", "stage-2", "stage-3"};

  for (u32I = 0u; u32I < 3u; u32I++)
  {
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"name\":\"%s\",\"stage\":\"%s\",\"desc\":\"%s\",\"work_dir\":\"%s\"}",
                   apcNames[u32I], apcStages[u32I], apcDescs[u32I], pcWorkDir);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_CREATE, acReq, &stResp), DM_OK);
    ai64Ids[u32I] = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
    bf_api_local_rpc_resp_free(&stResp);
    CHECK(ai64Ids[u32I] > 0);

    (void)snprintf(
        acReq, sizeof(acReq),
        "{\"proj_id\":%lld,\"name\":\"W8Mgr%u\",\"role\":\"director\",\"vendor\":\"agy\"}",
        (long long)ai64Ids[u32I], (unsigned)(u32I + 1u));
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_CREATE, acReq, &stResp), DM_OK);
    ai64MgrIds[u32I] = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
    bf_api_local_rpc_resp_free(&stResp);
    CHECK(ai64MgrIds[u32I] > 0);

    (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"manager_bot_id\":%lld}",
                   (long long)ai64Ids[u32I], (long long)ai64MgrIds[u32I]);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_UPDATE, acReq, &stResp), DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
  }

  /* 仅带 id + sort_order 更新项目顺序为 [P3(0), P1(1), P2(2)] 且不清空原字段 */
  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"sort_order\":0}", (long long)ai64Ids[2]);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_UPDATE, acReq, &stResp), DM_OK);
  CHECK_EQ(json_get_i64(stResp.pcJson, stResp.uLen, "/sort_order", -1), 0);
  CHECK(NULL != strstr(stResp.pcJson, "\"name\":\"W8SortP3\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"desc\":\"desc-p3\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"stage\":\"stage-3\""));
  CHECK_EQ(json_get_i64(stResp.pcJson, stResp.uLen, "/manager_bot_id", 0), ai64MgrIds[2]);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"sort_order\":1}", (long long)ai64Ids[0]);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_UPDATE, acReq, &stResp), DM_OK);
  CHECK_EQ(json_get_i64(stResp.pcJson, stResp.uLen, "/sort_order", -1), 1);
  CHECK(NULL != strstr(stResp.pcJson, "\"name\":\"W8SortP1\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"desc\":\"desc-p1\""));
  CHECK_EQ(json_get_i64(stResp.pcJson, stResp.uLen, "/manager_bot_id", 0), ai64MgrIds[0]);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"sort_order\":2}", (long long)ai64Ids[1]);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_UPDATE, acReq, &stResp), DM_OK);
  CHECK_EQ(json_get_i64(stResp.pcJson, stResp.uLen, "/sort_order", -1), 2);
  CHECK(NULL != strstr(stResp.pcJson, "\"name\":\"W8SortP2\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"desc\":\"desc-p2\""));
  CHECK_EQ(json_get_i64(stResp.pcJson, stResp.uLen, "/manager_bot_id", 0), ai64MgrIds[1]);
  bf_api_local_rpc_resp_free(&stResp);

  /* chat.proj.list 与 chat.snapshot 均按 sort_order ASC, id ASC 排序且携带整数 sort_order */
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_LIST, "{}", &stResp), DM_OK);
  check_w8_proj_sort_array(stResp.pcJson, stResp.uLen, "items", ai64Ids, ai64MgrIds);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_SNAPSHOT, "{}", &stResp), DM_OK);
  check_w8_proj_sort_array(stResp.pcJson, stResp.uLen, "projects", ai64Ids, ai64MgrIds);
  bf_api_local_rpc_resp_free(&stResp);

  /* chat.bot.update 仅改 sort_order 不改变 perm_mode / model / group_id */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":%lld,\"name\":\"W8SortBot\",\"role\":\"coder\",\"vendor\":\"agy\","
                 "\"model\":\"claude-sonnet-4-5\",\"perm_mode\":\"turbo\"}",
                 (long long)ai64Ids[0]);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_CREATE, acReq, &stResp), DM_OK);
  i64BotId = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(i64BotId > 0);

  (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"sort_order\":5}", (long long)i64BotId);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_UPDATE, acReq, &stResp), DM_OK);
  CHECK_EQ(json_get_i64(stResp.pcJson, stResp.uLen, "/sort_order", -1), 5);
  CHECK(NULL != strstr(stResp.pcJson, "\"perm_mode\":\"turbo\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"model\":\"claude-sonnet-4-5\""));
  i64GroupId = json_get_i64(stResp.pcJson, stResp.uLen, "/group_id", -1);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(i64GroupId >= 0);

  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld}", (long long)ai64Ids[0]);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_LIST, acReq, &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"name\":\"W8SortBot\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"sort_order\":5"));
  CHECK(NULL != strstr(stResp.pcJson, "\"perm_mode\":\"turbo\""));
  CHECK(NULL != strstr(stResp.pcJson, "\"model\":\"claude-sonnet-4-5\""));
  bf_api_local_rpc_resp_free(&stResp);
}

static int64 test_bf614_peer_bot_devices_by_uid(const char *pcWorkDir)
{
  bf_api_rpc_resp_st stResp;
  char acReq[1024];
  char acBotUid[BF_CHAT_UID_CAP];
  int64 i64ProjId = 0;
  int64 i64BotId = 0;

  (void)snprintf(acReq, sizeof(acReq), "{\"name\":\"BF614Proj\",\"work_dir\":\"%s\"}", pcWorkDir);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_CREATE, acReq, &stResp), DM_OK);
  i64ProjId = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(i64ProjId > 0);

  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"proj_id\":%lld,\"name\":\"BF614Bot\",\"role\":\"coder\",\"vendor\":\"claude\"}",
      (long long)i64ProjId);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_CREATE, acReq, &stResp), DM_OK);
  i64BotId = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(i64BotId > 0);

  memset(acBotUid, 0, sizeof(acBotUid));
  CHECK_EQ(bf_chat_bot_get_uid_cached(i64BotId, acBotUid, sizeof(acBotUid)), DM_OK);
  CHECK('\0' != acBotUid[0]);
  CHECK_EQ(bf_chat_bot_find_id_by_uid_cached(acBotUid), i64BotId);

  g_stBr.stBot.i64BotID = i64BotId;
  (void)snprintf(g_stBr.stBot.acVendor, sizeof(g_stBr.stBot.acVendor), "claude");
  (void)snprintf(g_stBr.stBot.acExecDeviceID, sizeof(g_stBr.stBot.acExecDeviceID), "dev_mac");
  g_stBr.stBot.i64BindEpoch = 1;
  g_stBr.stBot.u32QueuedCount = 0u;
  CHECK_EQ(bf_cluster_node_heartbeat("dev_win", 5u, 10u), DM_OK);

  /* 1. DM_ROLE_PEER 携 bot_uid 调 6427（忽略对端不一致的 bot_id），正确解析主节点本地 i64BotId */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"bot_id\":999999,\"bot_uid\":\"%s\",\"target_device_id\":\"dev_win\","
                 "\"expected_bind_epoch\":1}",
                 acBotUid);
  CHECK_EQ(dispatch_str(DM_ROLE_PEER, 0u, BF_RPC_BOT_EXEC_DEVICE_SWITCH, acReq, &stResp), DM_OK);
  CHECK_EQ(json_get_i64(stResp.pcJson, stResp.uLen, "/bot_id", 0), i64BotId);
  CHECK_EQ(json_get_i64(stResp.pcJson, stResp.uLen, "/bind_epoch", 0), 2);
  CHECK(NULL != strstr(stResp.pcJson, "\"exec_device_id\":\"dev_win\""));
  bf_api_local_rpc_resp_free(&stResp);

  /* 2. DM_ROLE_PEER 携 bot_uid 调 6429 设置纳管设备成功 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"bot_id\":999999,\"bot_uid\":\"%s\","
                 "\"items\":[{\"target_device_id\":\"dev_office\",\"enabled\":true,"
                 "\"scope_mask\":7}]}",
                 acBotUid);
  CHECK_EQ(dispatch_str(DM_ROLE_PEER, 0u, BF_RPC_BOT_MANAGED_DEVICES_SET, acReq, &stResp), DM_OK);
  CHECK_EQ(json_get_i64(stResp.pcJson, stResp.uLen, "/managed_count", 0), 1);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq), "{\"bot_id\":%lld}", (long long)i64BotId);
  CHECK_EQ(dispatch_str(DM_ROLE_CLI, 0u, BF_RPC_BOT_MANAGED_DEVICES_LIST, acReq, &stResp), DM_OK);
  CHECK(NULL != strstr(stResp.pcJson, "\"dev_office\""));
  bf_api_local_rpc_resp_free(&stResp);

  /* 未知 bot_uid 经 PEER 调 6427/6429 返 DM_NOT_FOUND */
  CHECK_EQ(dispatch_str(DM_ROLE_PEER, 0u, BF_RPC_BOT_EXEC_DEVICE_SWITCH,
                        "{\"bot_uid\":\"nonexistent-bf614-uid\",\"target_device_id\":\"dev_win\"}",
                        &stResp),
           DM_NOT_FOUND);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK_EQ(dispatch_str(DM_ROLE_PEER, 0u, BF_RPC_BOT_MANAGED_DEVICES_SET,
                        "{\"bot_uid\":\"nonexistent-bf614-uid\",\"items\":[]}", &stResp),
           DM_NOT_FOUND);
  bf_api_local_rpc_resp_free(&stResp);
  return i64BotId;
}

static void test_bf614_secondary_primary_offline_err(int64 i64BotId)
{
  bf_api_rpc_resp_st stResp;
  char acReq[512];
  uint64 u64Ep = 0u;

  /* 将当前节点切为 FOLLOWER（主节点 dev_win，但无已鉴权 Channel 2 连接） */
  CHECK_EQ(bf_cluster_primary_promote("dev_win", DM_TRUE, &u64Ep), DM_OK);

  /* 副节点调 6427 与 6429 在主节点离线时均返 BF_CLUSTER_E_DEVICE_OFFLINE（禁返 STALE_EPOCH） */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"bot_id\":%lld,\"target_device_id\":\"dev_mac\",\"expected_bind_epoch\":2}",
                 (long long)i64BotId);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_BOT_EXEC_DEVICE_SWITCH, acReq, &stResp),
           BF_CLUSTER_E_DEVICE_OFFLINE);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"bot_id\":%lld,\"items\":[{\"target_device_id\":\"dev_office\","
                 "\"enabled\":true,\"scope_mask\":7}]}",
                 (long long)i64BotId);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_BOT_MANAGED_DEVICES_SET, acReq, &stResp),
           BF_CLUSTER_E_DEVICE_OFFLINE);
  bf_api_local_rpc_resp_free(&stResp);

  /* 恢复主节点为 dev_mac，避免影响后续收尾测试 */
  CHECK_EQ(bf_cluster_primary_promote("dev_mac", DM_TRUE, &u64Ep), DM_OK);
}

typedef struct test_bf661_rpc_wire
{
  uint32 u32Calls;
  uint32 u32LastLinkID;
  char acLastPeer[64];
  char acLastBody[512];
  int iReplyRc;
  char acReplyJson[256];
} test_bf661_rpc_wire_st;

static int test__bf661_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                               dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  test_bf661_rpc_wire_st *pstW = (test_bf661_rpc_wire_st *)pvUser;
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;
  uint32 u32ReqID = 0u;
  uint32 u32LinkID = 0u;
  uint8 u8SrcL = 0u;
  uint8 u8DstL = 0u;
  size_t uBodyOff = 0u;
  size_t uBodyLen = 0u;
  uint8 au8Resp[512];
  size_t uSrcL = 0u;
  size_t uDstL = 0u;
  size_t uRLen = 0u;
  int32 i32Rc = 0;

  if ((NULL == pstW) || (BF_CHAN_ID_RPC != u8ChanID) || (NULL == pu8Frame) ||
      (u32Len < DM_FRAME_HEAD))
  {
    return DM_OK;
  }
  memset(&stHead, 0, sizeof(stHead));
  if (DM_OK != dm_frame_get(pu8Frame, &stHead))
  {
    return DM_OK;
  }
  if ((BF_SYNC_RPC_OP_REQ != stHead.u.stNotify.u16TopicID) || (stHead.u32Len < 10u))
  {
    return DM_OK;
  }
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32PayLen = stHead.u32Len;
  u32ReqID = ((uint32)pu8Pay[0] << 24) | ((uint32)pu8Pay[1] << 16) | ((uint32)pu8Pay[2] << 8) |
             (uint32)pu8Pay[3];
  u32LinkID = ((uint32)pu8Pay[4] << 24) | ((uint32)pu8Pay[5] << 16) | ((uint32)pu8Pay[6] << 8) |
              (uint32)pu8Pay[7];
  u8SrcL = pu8Pay[8];
  u8DstL = pu8Pay[9];
  uBodyOff = 10u + (size_t)u8SrcL + (size_t)u8DstL;
  if (uBodyOff > (size_t)u32PayLen)
  {
    return DM_OK;
  }
  uBodyLen = (size_t)u32PayLen - uBodyOff;
  if (uBodyLen >= sizeof(pstW->acLastBody))
  {
    uBodyLen = sizeof(pstW->acLastBody) - 1u;
  }
  pstW->u32Calls++;
  pstW->u32LastLinkID = u32LinkID;
  bf_str_copy(pstW->acLastPeer, sizeof(pstW->acLastPeer), pcPeerID);
  memcpy(pstW->acLastBody, pu8Pay + uBodyOff, uBodyLen);
  pstW->acLastBody[uBodyLen] = '\0';

  uSrcL = strlen(pcPeerID);
  uDstL = strlen(g_stSync.acLocalDevID);
  uRLen = strlen(pstW->acReplyJson);
  i32Rc = (int32)pstW->iReplyRc;
  au8Resp[0] = (uint8)((u32ReqID >> 24) & 0xFFu);
  au8Resp[1] = (uint8)((u32ReqID >> 16) & 0xFFu);
  au8Resp[2] = (uint8)((u32ReqID >> 8) & 0xFFu);
  au8Resp[3] = (uint8)(u32ReqID & 0xFFu);
  au8Resp[4] = (uint8)(((uint32)i32Rc >> 24) & 0xFFu);
  au8Resp[5] = (uint8)(((uint32)i32Rc >> 16) & 0xFFu);
  au8Resp[6] = (uint8)(((uint32)i32Rc >> 8) & 0xFFu);
  au8Resp[7] = (uint8)((uint32)i32Rc & 0xFFu);
  au8Resp[8] = (uint8)uSrcL;
  au8Resp[9] = (uint8)uDstL;
  memcpy(au8Resp + 10u, pcPeerID, uSrcL);
  memcpy(au8Resp + 10u + uSrcL, g_stSync.acLocalDevID, uDstL);
  memcpy(au8Resp + 10u + uSrcL + uDstL, pstW->acReplyJson, uRLen);
  sync__rpc_on_frame(pcPeerID, BF_SYNC_RPC_OP_RESP, 0u, au8Resp,
                     (uint32)(10u + uSrcL + uDstL + uRLen));
  return DM_OK;
}

typedef struct test_bf661_async_cap
{
  bool_t bDone;
  int iRc;
  char acJson[512];
} test_bf661_async_cap_st;

static void test__bf661_rpc_done(dm_in int iRc, dm_in const char *pcRespJson, dm_in size_t uRespLen,
                                 dm_io void *pvUser)
{
  test_bf661_async_cap_st *pstC = (test_bf661_async_cap_st *)pvUser;
  size_t uCopy = uRespLen;
  if (NULL == pstC)
  {
    return;
  }
  pstC->bDone = DM_TRUE;
  pstC->iRc = iRc;
  if ((NULL != pcRespJson) && (uCopy > 0u))
  {
    if (uCopy >= sizeof(pstC->acJson))
    {
      uCopy = sizeof(pstC->acJson) - 1u;
    }
    memcpy(pstC->acJson, pcRespJson, uCopy);
    pstC->acJson[uCopy] = '\0';
  }
  else
  {
    pstC->acJson[0] = '\0';
  }
}

static void test__bf661_dispatch(uint32 u32Role, uint32 u32LinkID, const char *pcReq,
                                 test_bf661_async_cap_st *pstCap)
{
  memset(pstCap, 0, sizeof(*pstCap));
  (void)bf_api_local_rpc_dispatch_async(u32Role, 0u, u32LinkID, pcReq, strlen(pcReq),
                                        test__bf661_rpc_done, pstCap);
  if (DM_FALSE == pstCap->bDone)
  {
    drain_loop();
  }
  CHECK(DM_TRUE == pstCap->bDone);
}

static void test_bf661_manual_primary_rpc_e2e(void)
{
  bf_cluster_node_st stN;
  bf_cluster_status_st stCl;
  test_bf661_rpc_wire_st stWireWin;
  test_bf661_rpc_wire_st stWireLin;
  test_bf661_async_cap_st stCap;
  uint64 u64Ep = 0u;

  /* 准备多角色节点：纯控制端 iPad/伪高 tier tablet/Android + 离线计算节点 + 在线 Linux 计算节点 */
  memset(&stN, 0, sizeof(stN));
  bf_str_copy(stN.acDeviceID, sizeof(stN.acDeviceID), "dev_ipad_661");
  bf_str_copy(stN.acFormFactor, sizeof(stN.acFormFactor), "tablet");
  bf_str_copy(stN.acOs, sizeof(stN.acOs), "ipados");
  stN.u32RoleTier = BF_ROLE_TIER_CONTROL_ONLY;
  stN.bOnline = DM_TRUE;
  CHECK_EQ(bf_cluster_node_upsert(&stN), DM_OK);

  memset(&stN, 0, sizeof(stN));
  bf_str_copy(stN.acDeviceID, sizeof(stN.acDeviceID), "dev_android_661");
  bf_str_copy(stN.acFormFactor, sizeof(stN.acFormFactor), "desktop");
  bf_str_copy(stN.acOs, sizeof(stN.acOs), "Android");
  stN.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stN.bOnline = DM_TRUE;
  CHECK_EQ(bf_cluster_node_upsert(&stN), DM_OK);

  memset(&stN, 0, sizeof(stN));
  bf_str_copy(stN.acDeviceID, sizeof(stN.acDeviceID), "dev_off_661");
  bf_str_copy(stN.acFormFactor, sizeof(stN.acFormFactor), "desktop");
  bf_str_copy(stN.acOs, sizeof(stN.acOs), "linux");
  stN.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stN.bOnline = DM_FALSE;
  CHECK_EQ(bf_cluster_node_upsert(&stN), DM_OK);

  memset(&stN, 0, sizeof(stN));
  bf_str_copy(stN.acDeviceID, sizeof(stN.acDeviceID), "dev_linux_661");
  bf_str_copy(stN.acFormFactor, sizeof(stN.acFormFactor), "desktop");
  bf_str_copy(stN.acOs, sizeof(stN.acOs), "linux");
  stN.u32RoleTier = BF_ROLE_TIER_SERVER;
  stN.bOnline = DM_TRUE;
  CHECK_EQ(bf_cluster_node_upsert(&stN), DM_OK);

  /* T3: 纯控制端（iPad 与伪高 tier Android）在 6406/6407 上一律拒返 CAP_UNSUPPORTED */
  test__bf661_dispatch(DM_ROLE_UI, BF_RPC_DEV_PRIMARY_PROMOTE,
                       "{\"target_device_id\":\"dev_ipad_661\",\"force\":true}", &stCap);
  CHECK_EQ(stCap.iRc, BF_CLUSTER_E_CAP_UNSUPPORTED);
  test__bf661_dispatch(DM_ROLE_MOBILE, BF_RPC_DEV_PRIMARY_HANDOVER,
                       "{\"target_device_id\":\"dev_android_661\",\"wait_idle\":true}", &stCap);
  CHECK_EQ(stCap.iRc, BF_CLUSTER_E_CAP_UNSUPPORTED);

  /* T6: 非 PEER 伪造 accept_promote / force_promote 拒返 DM_PERM；未知 action 返 DM_INVALID */
  test__bf661_dispatch(DM_ROLE_UI, BF_RPC_DEV_PRIMARY_HANDOVER,
                       "{\"action\":\"accept_promote\",\"target_device_id\":\"dev_mac\","
                       "\"expected_epoch\":5}",
                       &stCap);
  CHECK_EQ(stCap.iRc, DM_PERM);
  test__bf661_dispatch(DM_ROLE_MOBILE, BF_RPC_DEV_PRIMARY_HANDOVER,
                       "{\"action\":\"force_promote\",\"target_device_id\":\"dev_mac\","
                       "\"min_epoch\":99}",
                       &stCap);
  CHECK_EQ(stCap.iRc, DM_PERM);
  test__bf661_dispatch(DM_ROLE_CLI, BF_RPC_DEV_PRIMARY_HANDOVER,
                       "{\"action\":\"unknown_op\",\"target_device_id\":\"dev_mac\"}", &stCap);
  CHECK_EQ(stCap.iRc, DM_INVALID);

  /* T4 护栏：离线计算目标 force=true 拒返 DEVICE_OFFLINE；旧主在线 force=false 拒返 STALE_EPOCH */
  test__bf661_dispatch(DM_ROLE_UI, BF_RPC_DEV_PRIMARY_PROMOTE,
                       "{\"target_device_id\":\"dev_off_661\",\"force\":true}", &stCap);
  CHECK_EQ(stCap.iRc, BF_CLUSTER_E_DEVICE_OFFLINE);
  test__bf661_dispatch(DM_ROLE_UI, BF_RPC_DEV_PRIMARY_PROMOTE,
                       "{\"target_device_id\":\"dev_win\",\"force\":false}", &stCap);
  CHECK_EQ(stCap.iRc, BF_CLUSTER_E_STALE_EPOCH);

  /* T1: 主设备 UI/MOBILE 调 6407 指向自身返 committed */
  test__bf661_dispatch(DM_ROLE_MOBILE, BF_RPC_DEV_PRIMARY_HANDOVER,
                       "{\"target_device_id\":\"dev_mac\",\"wait_idle\":true}", &stCap);
  CHECK_EQ(stCap.iRc, DM_OK);
  CHECK(NULL != strstr(stCap.acJson, "\"committed\""));

  /* 切本机为 FOLLOWER（主=dev_win）以测 T2/T4/T5 */
  CHECK_EQ(bf_cluster_primary_promote("dev_win", DM_TRUE, &u64Ep), DM_OK);

  /* T2a: 主设备 dev_win 未认证 Channel 2 时，从机 6407 立即返 DEVICE_OFFLINE */
  test__bf661_dispatch(DM_ROLE_MOBILE, BF_RPC_DEV_PRIMARY_HANDOVER,
                       "{\"target_device_id\":\"dev_mac\",\"wait_idle\":true}", &stCap);
  CHECK_EQ(stCap.iRc, BF_CLUSTER_E_DEVICE_OFFLINE);

  /* T2b: 1-hop 防环：PEER 调 6407 落到非主节点必须立即拒返 STALE_EPOCH */
  test__bf661_dispatch(DM_ROLE_PEER, BF_RPC_DEV_PRIMARY_HANDOVER,
                       "{\"target_device_id\":\"dev_mac\",\"wait_idle\":true}", &stCap);
  CHECK_EQ(stCap.iRc, BF_CLUSTER_E_STALE_EPOCH);

  /* T2c: 启动真实 sync transport 并注册已认证主对端 dev_win -> 从机 6407 异步透传并回传真实
   * state/错误 */
  CHECK_EQ(bf_cluster_sync_transport_start(0u, NULL, NULL), DM_OK);
  memset(&stWireWin, 0, sizeof(stWireWin));
  stWireWin.iReplyRc = DM_OK;
  bf_str_copy(stWireWin.acReplyJson, sizeof(stWireWin.acReplyJson),
              "{\"ok\":true,\"state\":\"freezing\",\"cluster_epoch\":9}");
  CHECK_EQ(sync_peer_register("dev_win", NULL, DM_TRUE, test__bf661_peer_tx, &stWireWin), DM_OK);
  sync_peer_set_authed("dev_win", DM_TRUE);

  test__bf661_dispatch(DM_ROLE_UI, BF_RPC_DEV_PRIMARY_HANDOVER,
                       "{\"target_device_id\":\"dev_mac\",\"wait_idle\":true}", &stCap);
  CHECK_EQ(stCap.iRc, DM_OK);
  CHECK_EQ(stWireWin.u32Calls, 1u);
  CHECK_EQ(stWireWin.u32LastLinkID, BF_RPC_DEV_PRIMARY_HANDOVER);
  CHECK(NULL != strstr(stCap.acJson, "\"freezing\""));
  CHECK(NULL == strstr(stCap.acJson, "\"forwarded\""));

  /* 主节点返回 BOT_BUSY 错误时从机必须如实透传错误，绝不吞错 */
  stWireWin.iReplyRc = BF_CLUSTER_E_BOT_BUSY;
  bf_str_copy(stWireWin.acReplyJson, sizeof(stWireWin.acReplyJson),
              "{\"ok\":false,\"error\":\"bot_busy\"}");
  test__bf661_dispatch(DM_ROLE_MOBILE, BF_RPC_DEV_PRIMARY_HANDOVER,
                       "{\"target_device_id\":\"dev_mac\",\"wait_idle\":false}", &stCap);
  CHECK_EQ(stCap.iRc, BF_CLUSTER_E_BOT_BUSY);
  sync_peer_remove("dev_win");

  /* T5: 旧主离线时从机 6406 force=true 跨机升主 dev_linux_661 -> Ch2 6407 force_promote + 同步降备
   */
  memset(&stWireLin, 0, sizeof(stWireLin));
  stWireLin.iReplyRc = DM_OK;
  bf_str_copy(stWireLin.acReplyJson, sizeof(stWireLin.acReplyJson),
              "{\"ok\":true,\"state\":\"committed\",\"cluster_epoch\":25}");
  CHECK_EQ(sync_peer_register("dev_linux_661", NULL, DM_TRUE, test__bf661_peer_tx, &stWireLin),
           DM_OK);
  sync_peer_set_authed("dev_linux_661", DM_TRUE);

  test__bf661_dispatch(DM_ROLE_MOBILE, BF_RPC_DEV_PRIMARY_PROMOTE,
                       "{\"target_device_id\":\"dev_linux_661\",\"force\":true}", &stCap);
  CHECK_EQ(stCap.iRc, DM_OK);
  CHECK_EQ(stWireLin.u32Calls, 1u);
  CHECK_EQ(stWireLin.u32LastLinkID, BF_RPC_DEV_PRIMARY_HANDOVER);
  CHECK(NULL != strstr(stWireLin.acLastBody, "\"action\":\"force_promote\""));
  CHECK(NULL != strstr(stWireLin.acLastBody, "\"target_device_id\":\"dev_linux_661\""));
  CHECK(NULL != strstr(stCap.acJson, "\"cluster_epoch\":25"));
  CHECK_EQ(bf_cluster_status_get(&stCl), DM_OK);
  CHECK_EQ(stCl.eRole, BF_CROLE_FOLLOWER_SYNCED);
  CHECK_EQ(stCl.u64ClusterEpoch, 25u);
  CHECK_EQ(strcmp(stCl.acPrimaryDeviceID, "dev_linux_661"), 0);
  sync_peer_remove("dev_linux_661");

  /* T4: 旧主离线时本机 6406 force=true 本地接管 + PEER 6407 force_promote 合法接收 */
  test__bf661_dispatch(DM_ROLE_UI, BF_RPC_DEV_PRIMARY_PROMOTE,
                       "{\"target_device_id\":\"dev_mac\",\"force\":true}", &stCap);
  CHECK_EQ(stCap.iRc, DM_OK);
  CHECK_EQ(bf_cluster_status_get(&stCl), DM_OK);
  CHECK_EQ(stCl.eRole, BF_CROLE_PRIMARY);
  CHECK_EQ(stCl.u64ClusterEpoch, 26u);

  test__bf661_dispatch(DM_ROLE_PEER, BF_RPC_DEV_PRIMARY_HANDOVER,
                       "{\"action\":\"force_promote\",\"target_device_id\":\"dev_mac\","
                       "\"min_epoch\":30}",
                       &stCap);
  CHECK_EQ(stCap.iRc, DM_OK);
  CHECK(NULL != strstr(stCap.acJson, "\"cluster_epoch\":30"));
  CHECK_EQ(bf_cluster_status_get(&stCl), DM_OK);
  CHECK_EQ(stCl.eRole, BF_CROLE_PRIMARY);
  CHECK_EQ(stCl.u64ClusterEpoch, 30u);
  bf_svc_sync_transport_stop();
  drain_loop();
}

extern void bf_svc_push_sub_remove(dm_in dm_conn_id_t u64ConnID);

typedef struct test_bf685_cap
{
  uint32 u32OrderSeq;
  uint32 u32PushOrder;
  uint32 u32PushCount;
  uint32 u32AckOrder;
  bool_t bAckDone;
  int iAckRc;
  char acPushJson[4096];
  char acAckJson[4096];
} test_bf685_cap_st;

static int test__bf685_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                                 dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  test_bf685_cap_st *pstC = (test_bf685_cap_st *)pvUser;
  (void)u64ConnID;
  if ((NULL == pstC) || (BF_TOPIC_MSG != u16TopicID) || (NULL == pvJson) || (0u == u32Len))
  {
    return DM_OK;
  }
  {
    size_t uCopy = (u32Len < (sizeof(pstC->acPushJson) - 1u)) ? (size_t)u32Len
                                                              : (sizeof(pstC->acPushJson) - 1u);
    char acTmp[4096];
    memcpy(acTmp, pvJson, uCopy);
    acTmp[uCopy] = '\0';
    if (NULL != strstr(acTmp, "\"event\":\"msg_created\""))
    {
      pstC->u32PushCount++;
      pstC->u32PushOrder = ++pstC->u32OrderSeq;
      memcpy(pstC->acPushJson, acTmp, uCopy + 1u);
    }
  }
  return DM_OK;
}

static void test__bf685_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                                 dm_io void *pvUser)
{
  test_bf685_cap_st *pstC = (test_bf685_cap_st *)pvUser;
  size_t uCopy = 0u;
  if (NULL == pstC)
  {
    return;
  }
  pstC->iAckRc = iRc;
  pstC->u32AckOrder = ++pstC->u32OrderSeq;
  if ((NULL != pcJson) && (uLen > 0u))
  {
    uCopy = (uLen < (sizeof(pstC->acAckJson) - 1u)) ? uLen : (sizeof(pstC->acAckJson) - 1u);
    memcpy(pstC->acAckJson, pcJson, uCopy);
  }
  pstC->acAckJson[uCopy] = '\0';
  pstC->bAckDone = DM_TRUE;
}

static void test_bf685_msg_uid_and_client_msg_id(dm_in const char *pcWork)
{
  bf_api_rpc_resp_st stResp;
  bf_svc_push_hooks_st stPushH;
  bf_svc_push_hooks_st stClearH;
  test_bf685_cap_st stCap;
  char acReq[1024];
  char acMsgUid1[128];
  int64 i64ProjID = 0;
  int64 i64BotID = 0;
  int64 i64ConvID = 0;
  int64 i64MsgID1 = 0;
  int64 i64MsgID2 = 0;
  const dm_conn_id_t u64SubConn = 0xBF685001ULL;
  uint32 u32Spin = 0u;

  /* Seed isolated project + bot + conv via real local RPC (0 stubs) */
  (void)snprintf(acReq, sizeof(acReq), "{\"name\":\"BF685Proj\",\"work_dir\":\"%s\"}", pcWork);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_CREATE, acReq, &stResp), DM_OK);
  i64ProjID = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
  CHECK(i64ProjID > 0);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":%lld,\"name\":\"BF685Bot\",\"role\":\"worker\"}",
                 (long long)i64ProjID);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_CREATE, acReq, &stResp), DM_OK);
  i64BotID = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
  CHECK(i64BotID > 0);
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":%lld,\"kind\":\"named_group\",\"title\":\"BF685Conv\","
                 "\"bots\":[%lld]}",
                 (long long)i64ProjID, (long long)i64BotID);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_CONV_CREATE, acReq, &stResp), DM_OK);
  i64ConvID = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
  CHECK(i64ConvID > 0);
  bf_api_local_rpc_resp_free(&stResp);

  /* TC-BF685-01: 5910 ack + TOPIC_MSG msg_created ordering & both client_msg_id + msg_uid */
  memset(&stCap, 0, sizeof(stCap));
  memset(&stPushH, 0, sizeof(stPushH));
  stPushH.pfSend = test__bf685_push_send;
  stPushH.pvUser = &stCap;
  CHECK_EQ(bf_svc_push_register_hooks(&stPushH), DM_OK);
  CHECK_EQ(bf_svc_push_sub_add_local_only(u64SubConn, (1u << BF_TOPIC_MSG)), DM_OK);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":%lld,\"bot_id\":%lld,\"text\":\"bf685 first\","
                 "\"client_msg_id\":\"cmsg_bf685_rt_1\"}",
                 (long long)i64ConvID, (long long)i64BotID);
  CHECK_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, acReq,
                                           strlen(acReq), test__bf685_rpc_done, &stCap),
           DM_OK);
  while ((DM_FALSE == stCap.bAckDone) && (u32Spin < 2000u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    u32Spin++;
  }
  CHECK((DM_TRUE == stCap.bAckDone) && (DM_OK == stCap.iAckRc));
  CHECK((stCap.u32PushCount == 1u) && (stCap.u32PushOrder > 0u) &&
        (stCap.u32PushOrder < stCap.u32AckOrder));
  {
    dm_json_doc_t *pstAck = dm_json_read(stCap.acAckJson, strlen(stCap.acAckJson), 8192u, NULL);
    dm_json_doc_t *pstPush = dm_json_read(stCap.acPushJson, strlen(stCap.acPushJson), 8192u, NULL);
    const dm_json_val_t *pstAR = NULL;
    const dm_json_val_t *pstPR = NULL;
    const char *pcAckUid = NULL;
    CHECK((NULL != pstAck) && (NULL != pstPush));
    pstAR = dm_json_doc_root(pstAck);
    pstPR = dm_json_doc_root(pstPush);
    i64MsgID1 = dm_json_int(pstAR, "/msg_id", 0);
    pcAckUid = dm_json_str(pstAR, "/msg_uid", "");
    CHECK((i64MsgID1 > 0) && ('\0' != pcAckUid[0]));
    bf_str_copy(acMsgUid1, sizeof(acMsgUid1), pcAckUid);
    CHECK_EQ(strcmp(dm_json_str(pstAR, "/client_msg_id", ""), "cmsg_bf685_rt_1"), 0);
    CHECK_EQ(dm_json_bool(pstAR, "/dedup_hit", DM_TRUE), DM_FALSE);
    CHECK_EQ(strcmp(dm_json_str(pstPR, "/client_msg_id", ""), "cmsg_bf685_rt_1"), 0);
    CHECK_EQ(strcmp(dm_json_str(pstPR, "/msg_uid", ""), acMsgUid1), 0);
    dm_json_doc_free(pstAck);
    dm_json_doc_free(pstPush);
  }

  /* TC-BF685-02: sparse empty-cid + 5911 chat.msg.history + 5910 dedup_hit retry echo */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":%lld,\"bot_id\":%lld,\"text\":\"bf685 no cid\"}",
                 (long long)i64ConvID, (long long)i64BotID);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, acReq, &stResp), DM_OK);
  i64MsgID2 = json_get_i64(stResp.pcJson, stResp.uLen, "/msg_id", 0);
  CHECK(i64MsgID2 > i64MsgID1);
  CHECK(NULL == strstr(stResp.pcJson, "\"client_msg_id\""));
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":%lld,\"limit\":10}", (long long)i64ConvID);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_HISTORY, acReq, &stResp), DM_OK);
  {
    dm_json_doc_t *pstH = dm_json_read(stResp.pcJson, stResp.uLen, 16384u, NULL);
    const dm_json_val_t *pstRoot = NULL;
    uint32 u32I = 0u;
    bool_t bSaw1 = DM_FALSE;
    bool_t bSaw2 = DM_FALSE;
    CHECK(NULL != pstH);
    pstRoot = dm_json_doc_root(pstH);
    for (u32I = 0u; u32I < 10u; u32I++)
    {
      char acPtr[64];
      int64 i64ID = 0;
      (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/id", (unsigned)u32I);
      i64ID = dm_json_int(pstRoot, acPtr, 0);
      if (0 == i64ID)
      {
        break;
      }
      if (i64ID == i64MsgID1)
      {
        (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/msg_uid", (unsigned)u32I);
        CHECK_EQ(strcmp(dm_json_str(pstRoot, acPtr, ""), acMsgUid1), 0);
        (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/client_msg_id", (unsigned)u32I);
        CHECK_EQ(strcmp(dm_json_str(pstRoot, acPtr, ""), "cmsg_bf685_rt_1"), 0);
        bSaw1 = DM_TRUE;
      }
      else if (i64ID == i64MsgID2)
      {
        (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/client_msg_id", (unsigned)u32I);
        CHECK(NULL == dm_json_str(pstRoot, acPtr, NULL));
        bSaw2 = DM_TRUE;
      }
    }
    CHECK((DM_TRUE == bSaw1) && (DM_TRUE == bSaw2));
    dm_json_doc_free(pstH);
  }
  bf_api_local_rpc_resp_free(&stResp);

  /* Retry 5910 with same client_msg_id -> dedup_hit=true MUST echo client_msg_id + msg_uid */
  stCap.u32PushCount = 0u;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":%lld,\"bot_id\":%lld,\"text\":\"bf685 first\","
                 "\"client_msg_id\":\"cmsg_bf685_rt_1\"}",
                 (long long)i64ConvID, (long long)i64BotID);
  CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, acReq, &stResp), DM_OK);
  {
    dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, stResp.uLen, 8192u, NULL);
    const dm_json_val_t *pstR = NULL;
    CHECK(NULL != pstD);
    pstR = dm_json_doc_root(pstD);
    CHECK_EQ(dm_json_bool(pstR, "/dedup_hit", DM_FALSE), DM_TRUE);
    CHECK_EQ(dm_json_int(pstR, "/msg_id", 0), i64MsgID1);
    CHECK_EQ(strcmp(dm_json_str(pstR, "/msg_uid", ""), acMsgUid1), 0);
    CHECK_EQ(strcmp(dm_json_str(pstR, "/client_msg_id", ""), "cmsg_bf685_rt_1"), 0);
    CHECK_EQ(stCap.u32PushCount, 0u);
    dm_json_doc_free(pstD);
  }
  bf_api_local_rpc_resp_free(&stResp);

  bf_svc_push_sub_remove(u64SubConn);
  memset(&stClearH, 0, sizeof(stClearH));
  (void)bf_svc_push_register_hooks(&stClearH);
}

/* ======================== BF-4948 DM-T2 HTTP CRLF/HEAD/Accept/SSE Suite ========================
 */

static size_t bf4948_http_exchange(uint16 u16Port, const char *pcRawReq, char *pcOut, size_t uCap)
{
  test_ws_cli_st stC;
  struct sockaddr_in stAddr;
  uint32 u32I = 0u;
  size_t uCopy = 0u;

  memset(&stC, 0, sizeof(stC));
  CHECK_EQ(dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr), 0);
  CHECK_EQ(dm_tcp_init(dm_default_loop(), &stC.stTcp), 0);
  CHECK_EQ(
      dm_tcp_connect(&stC.stConn, &stC.stTcp, (const struct sockaddr *)&stAddr, ws_cli_on_connect),
      0);
  for (u32I = 0u; (u32I < 400u) && (DM_FALSE == stC.bConnectDone); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  CHECK(DM_TRUE == stC.bConnected);
  ws_cli_send_raw(&stC, pcRawReq, strlen(pcRawReq));
  for (u32I = 0u; (u32I < 500u) && (DM_FALSE == stC.bEof); u32I++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  uCopy = (stC.uRxLen < (uCap - 1u)) ? stC.uRxLen : (uCap - 1u);
  if (uCopy > 0u)
  {
    memcpy(pcOut, stC.au8Rx, uCopy);
  }
  pcOut[uCopy] = '\0';
  ws_cli_close(&stC);
  return uCopy;
}

static void bf4948_on_crlf(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  dm_http_hdr_kv_st stBad = {"X-Test", "ok\r\nX-Evil: 1"};
  dm_http_resp_st stResp = {200, "text/plain", &stBad, 1u, "no", 2u, DM_TRUE};
  (void)pvUser;
  CHECK_EQ(dm_http_reply(pstReq->u64ConnID, 200, "text/plain\r\nX-Injected: 1", "ok", 2u),
           DM_INVALID);
  CHECK_EQ(dm_http_reply_ex(pstReq->u64ConnID, &stResp), DM_INVALID);
  CHECK_EQ(dm_http_reply(pstReq->u64ConnID, 200, "text/plain", "clean", 5u), DM_OK);
}

static void bf4948_on_accept(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  const char *pcAcc = dm_http_req_header_get(pstReq, "Accept");
  char acBody[128];
  int iN = snprintf(acBody, sizeof(acBody), "accept=%s", (NULL != pcAcc) ? pcAcc : "NULL");
  (void)pvUser;
  CHECK(iN > 0);
  CHECK_EQ(dm_http_reply(pstReq->u64ConnID, 200, "text/plain", acBody, (uint32)iN), DM_OK);
}

static void bf4948_on_head64_and_302(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  (void)pvUser;
  if (0 == strcmp(pstReq->pcMethod, "HEAD"))
  {
    dm_http_hdr_kv_st astHdrs[2] = {{"X-Content-Type-Options", "nosniff"},
                                    {"Cache-Control", "no-store"}};
    dm_http_head_resp_st stH = {200,    "application/octet-stream", astHdrs, 2u, 5368709120ULL,
                                DM_TRUE};
    CHECK_EQ(dm_http_reply_head_ex(pstReq->u64ConnID, &stH), DM_OK);
    return;
  }
  {
    dm_http_hdr_kv_st astHdrs[2] = {{"Location", "/plugin/tik1/p1/"},
                                    {"Cache-Control", "no-store"}};
    dm_http_resp_st stR = {302, "text/plain", astHdrs, 2u, NULL, 0u, DM_TRUE};
    CHECK_EQ(dm_http_reply_ex(pstReq->u64ConnID, &stR), DM_OK);
  }
}

static void bf4948_on_sse_msg(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  (void)pvUser;
  CHECK_EQ(dm_http_sse_begin(pstReq->u64ConnID), DM_OK);
  CHECK_EQ(dm_http_sse_comment(pstReq->u64ConnID, "keepalive\r\ninj"), DM_OK);
  CHECK_EQ(dm_http_sse_end(pstReq->u64ConnID, "message", "{\"ok\":true}"), DM_OK);
}

static void bf4948_on_sse_pure(dm_in const dm_http_req_st *pstReq, dm_io void *pvUser)
{
  (void)pvUser;
  CHECK_EQ(dm_http_sse_begin(pstReq->u64ConnID), DM_OK);
  CHECK_EQ(dm_http_sse_end(pstReq->u64ConnID, "bad", NULL), DM_INVALID);
  CHECK_EQ(dm_http_sse_end(pstReq->u64ConnID, NULL, NULL), DM_OK);
}

static void bf4948_verify_file_and_plugin_wire(uint16 u16Port, const char *pcDir)
{
  char acAttachDir[512];
  char acSample[640];
  char acReq[1024];
  char acResp[4096];
  bf_tool_preview_token_st stTok;
  const char *pcBody = "hello_bf4948_file_body_1234";
  const char *pcSep = NULL;

  (void)snprintf(acAttachDir, sizeof(acAttachDir), "%s/files/attachments/proj_0", pcDir);
  CHECK_EQ(dm_fs_mkdir_p(acAttachDir, 0700), DM_OK);
  (void)snprintf(acSample, sizeof(acSample), "%s/bf4948_sample.txt", acAttachDir);
  CHECK_EQ(dm_fs_write_atomic(acSample, pcBody, strlen(pcBody), 0600), DM_OK);
  memset(&stTok, 0, sizeof(stTok));
  CHECK_EQ(bf_biz_tool_file_preview_token_issue_direct(0, acSample, bf_now_utc_ms(), &stTok),
           DM_OK);

  /* BF-DM-A012: HEAD /file/<tok> returns exact 27-byte Content-Length & 0 body bytes */
  (void)snprintf(acReq, sizeof(acReq),
                 "HEAD /file/%s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "Origin: http://127.0.0.1:5173\r\nConnection: close\r\n\r\n",
                 stTok.acToken, (unsigned)u16Port);
  CHECK(bf4948_http_exchange(u16Port, acReq, acResp, sizeof(acResp)) > 0u);
  CHECK(NULL != strstr(acResp, "200"));
  CHECK(NULL != strstr(acResp, "Content-Length: 27"));
  CHECK(NULL != strstr(acResp, "X-Content-Type-Options: nosniff"));
  CHECK(NULL != strstr(acResp, "Access-Control-Allow-Origin: http://127.0.0.1:5173"));
  pcSep = strstr(acResp, "\r\n\r\n");
  CHECK((NULL != pcSep) && ('\0' == pcSep[4]));

  /* BF-DM-A011: GET /file/<tok>?download=1 returns Content-Disposition + CSP + exact body */
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /file/%s?download=1 HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "Connection: close\r\n\r\n",
                 stTok.acToken, (unsigned)u16Port);
  CHECK(bf4948_http_exchange(u16Port, acReq, acResp, sizeof(acResp)) > 0u);
  CHECK(NULL != strstr(acResp, "200"));
  CHECK(NULL != strstr(acResp, "Content-Disposition: attachment;"));
  CHECK(NULL != strstr(acResp, "Content-Security-Policy: sandbox; default-src 'none'"));
  CHECK(NULL != strstr(acResp, pcBody));

  /* BF-DM-A013: /plugin/ OPTIONS 204 CORS + 302 Location + 64-bit >4GiB HEAD */
  (void)snprintf(acReq, sizeof(acReq),
                 "OPTIONS /plugin/direct/p1/api HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "Origin: http://127.0.0.1:5173\r\nConnection: close\r\n\r\n",
                 (unsigned)u16Port);
  CHECK(bf4948_http_exchange(u16Port, acReq, acResp, sizeof(acResp)) > 0u);
  CHECK(NULL != strstr(acResp, "204"));
  CHECK(NULL != strstr(acResp, "Access-Control-Allow-Origin: http://127.0.0.1:5173"));
  CHECK(NULL != strstr(acResp, "Vary: Origin"));

  (void)snprintf(acReq, sizeof(acReq),
                 "HEAD /test_bf4948_h302 HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "Connection: close\r\n\r\n",
                 (unsigned)u16Port);
  CHECK(bf4948_http_exchange(u16Port, acReq, acResp, sizeof(acResp)) > 0u);
  CHECK(NULL != strstr(acResp, "Content-Length: 5368709120"));
  pcSep = strstr(acResp, "\r\n\r\n");
  CHECK((NULL != pcSep) && ('\0' == pcSep[4]));

  (void)snprintf(acReq, sizeof(acReq),
                 "GET /test_bf4948_h302 HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "Connection: close\r\n\r\n",
                 (unsigned)u16Port);
  CHECK(bf4948_http_exchange(u16Port, acReq, acResp, sizeof(acResp)) > 0u);
  CHECK(NULL != strstr(acResp, "302"));
  CHECK(NULL != strstr(acResp, "Location: /plugin/tik1/p1/"));
  CHECK(NULL != strstr(acResp, "Cache-Control: no-store"));
}

static void test_bf4948_dm_t2_http_suite(const char *pcDir)
{
  bf_api_local_rpc_opt_st stOpt;
  uint16 u16Base = (uint16)(43200u + (uint16)((uint32)dm_os_getpid() % 9000u));
  uint16 u16Port = 0u;
  uint16 u16Try = 0u;
  char acReq[1536];
  char acResp[4096];

  bf_api_local_rpc_fini();
  dm_link_fini();
  CHECK_EQ(dm_link_init(), DM_OK);
  for (u16Try = 0u; u16Try < 32u; u16Try++)
  {
    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.pcLocalHost = "127.0.0.1";
    stOpt.u16HttpPort = (uint16)(u16Base + u16Try);
    stOpt.pcLocalDeviceID = "dev_mac";
    stOpt.pcAuthToken = "tok_bf4948";
    if (DM_OK == bf_api_local_rpc_init(&stOpt))
    {
      u16Port = stOpt.u16HttpPort;
      break;
    }
  }
  CHECK(u16Port > 0u);
  CHECK_EQ(dm_http_route("/test_bf4948_crlf", bf4948_on_crlf, NULL), DM_OK);
  CHECK_EQ(dm_http_route("/test_bf4948_accept", bf4948_on_accept, NULL), DM_OK);
  CHECK_EQ(dm_http_route("/test_bf4948_h302", bf4948_on_head64_and_302, NULL), DM_OK);
  CHECK_EQ(dm_http_route("/test_bf4948_sse_msg", bf4948_on_sse_msg, NULL), DM_OK);
  CHECK_EQ(dm_http_route("/test_bf4948_sse_pure", bf4948_on_sse_pure, NULL), DM_OK);

  /* BF-DM-A008: CRLF rejected with DM_INVALID, 0 injected headers on wire */
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /test_bf4948_crlf HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "Connection: close\r\n\r\n",
                 (unsigned)u16Port);
  CHECK(bf4948_http_exchange(u16Port, acReq, acResp, sizeof(acResp)) > 0u);
  CHECK(NULL != strstr(acResp, "clean"));
  CHECK(NULL == strstr(acResp, "X-Injected"));
  CHECK(NULL == strstr(acResp, "X-Evil"));

  /* BF-DM-A010: /rpc OPTIONS 204 + POST 200 with structured CORS headers */
  (void)snprintf(acReq, sizeof(acReq),
                 "OPTIONS /rpc HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "Origin: http://127.0.0.1:5173\r\nConnection: close\r\n\r\n",
                 (unsigned)u16Port);
  CHECK(bf4948_http_exchange(u16Port, acReq, acResp, sizeof(acResp)) > 0u);
  CHECK(NULL != strstr(acResp, "204"));
  CHECK(NULL != strstr(acResp, "Access-Control-Allow-Origin: http://127.0.0.1:5173"));
  CHECK(NULL != strstr(acResp, "Vary: Origin"));

  {
    const char *pcPing = "{\"id\":4948,\"method\":\"dm.ping\",\"params\":{}}";
    (void)snprintf(acReq, sizeof(acReq),
                   "POST /rpc HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                   "Origin: http://127.0.0.1:5173\r\nAuthorization: Bearer tok_bf4948\r\n"
                   "Content-Type: application/json\r\nContent-Length: %u\r\n"
                   "Connection: close\r\n\r\n%s",
                   (unsigned)u16Port, (unsigned)strlen(pcPing), pcPing);
    CHECK(bf4948_http_exchange(u16Port, acReq, acResp, sizeof(acResp)) > 0u);
    CHECK(NULL != strstr(acResp, "200"));
    CHECK(NULL != strstr(acResp, "Content-Type: application/json"));
    CHECK(NULL != strstr(acResp, "Access-Control-Allow-Origin: http://127.0.0.1:5173"));
    CHECK(NULL != strstr(acResp, "\"ok\":true"));
  }

  /* BF-DM-A011..A013 */
  bf4948_verify_file_and_plugin_wire(u16Port, pcDir);

  /* BF-DM-A014 (D4): Accept preserved even after 16 X-* custom headers */
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /test_bf4948_accept HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "X-Pad-01: 1\r\nX-Pad-02: 2\r\nX-Pad-03: 3\r\nX-Pad-04: 4\r\n"
                 "X-Pad-05: 5\r\nX-Pad-06: 6\r\nX-Pad-07: 7\r\nX-Pad-08: 8\r\n"
                 "X-Pad-09: 9\r\nX-Pad-10: 10\r\nX-Pad-11: 11\r\nX-Pad-12: 12\r\n"
                 "X-Pad-13: 13\r\nX-Pad-14: 14\r\nX-Pad-15: 15\r\nX-Pad-16: 16\r\n"
                 "Accept: text/event-stream\r\nConnection: close\r\n\r\n",
                 (unsigned)u16Port);
  CHECK(bf4948_http_exchange(u16Port, acReq, acResp, sizeof(acResp)) > 0u);
  CHECK(NULL != strstr(acResp, "accept=text/event-stream"));

  /* BF-DM-A015 (D5a + D5b): SSE comment sanitization + final event drain + pure (NULL,NULL) */
  (void)snprintf(acReq, sizeof(acReq),
                 "GET /test_bf4948_sse_msg HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n\r\n",
                 (unsigned)u16Port);
  CHECK(bf4948_http_exchange(u16Port, acReq, acResp, sizeof(acResp)) > 0u);
  CHECK(NULL != strstr(acResp, "text/event-stream"));
  CHECK(NULL != strstr(acResp, ": keepalive  inj\n\n"));
  CHECK(NULL != strstr(acResp, "event: message\ndata: {\"ok\":true}\n\n"));
  drain_loop();
  CHECK_EQ(dm_http_tx_inflight_bytes(DM_CONN_ID_INVALID), 0u);

  (void)snprintf(acReq, sizeof(acReq),
                 "GET /test_bf4948_sse_pure HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n\r\n",
                 (unsigned)u16Port);
  CHECK(bf4948_http_exchange(u16Port, acReq, acResp, sizeof(acResp)) > 0u);
  CHECK(NULL != strstr(acResp, "text/event-stream"));
  CHECK(NULL == strstr(acResp, "data:"));
  drain_loop();
  CHECK_EQ(dm_http_tx_inflight_bytes(DM_CONN_ID_INVALID), 0u);
}

typedef struct bf866_quota_all_wait
{
  uint32 u32Calls;
  int iRc;
  char acJson[8192];
} bf866_quota_all_wait_st;

static void bf866_on_quota_all_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                                        dm_io void *pvUser)
{
  bf866_quota_all_wait_st *pstW = (bf866_quota_all_wait_st *)pvUser;
  size_t uCopy = 0u;
  if (NULL == pstW)
    return;
  pstW->u32Calls++;
  pstW->iRc = iRc;
  if ((NULL != pcJson) && (uLen > 0u))
  {
    uCopy = (uLen < (sizeof(pstW->acJson) - 1u)) ? uLen : (sizeof(pstW->acJson) - 1u);
    memcpy(pstW->acJson, pcJson, uCopy);
    pstW->acJson[uCopy] = '\0';
  }
  else
  {
    pstW->acJson[0] = '\0';
  }
}

static void bf866_dispatch_quota_all_and_assert(dm_in uint32 u32LinkID, dm_in const char *pcReq)
{
  bf866_quota_all_wait_st stW;
  uint32 u32Guard = 0u;
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;

  memset(&stW, 0, sizeof(stW));
  CHECK_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_CLI, 0u, u32LinkID, pcReq, strlen(pcReq),
                                           bf866_on_quota_all_rpc_done, &stW),
           DM_OK);
  while ((0u == stW.u32Calls) && (u32Guard < 4096u))
  {
    int iAlive = dm_run(dm_default_loop(), DM_RUN_ONCE);
    u32Guard++;
    if ((0 == iAlive) && (0u == stW.u32Calls))
      break;
  }
  drain_loop();
  CHECK_EQ(stW.u32Calls, 1u);
  CHECK_EQ(stW.iRc, DM_OK);
  CHECK(NULL != strstr(stW.acJson, "\"items\":["));
  CHECK(NULL != strstr(stW.acJson, "\"agy\""));
  CHECK(NULL != strstr(stW.acJson, "\"codex\""));
  CHECK(NULL != strstr(stW.acJson, "\"claude\""));

  pstDoc = dm_json_read(stW.acJson, strlen(stW.acJson), 65536u, &iErr);
  CHECK(NULL != pstDoc);
  CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/items/0/vendor", ""), "agy"));
  CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/items/1/vendor", ""), "codex"));
  CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/items/2/vendor", ""), "claude"));
  dm_json_doc_free(pstDoc);
}

static void test_bf866_acct_quota_all_sync_cb_no_uaf(void)
{
  /* BF-866 P0-1 regression: sync callback on unready/cooldown vendors must NOT UAF or hang */
  bf866_dispatch_quota_all_and_assert(BF_RPC_ACCT_QUOTA_PROBE, "{\"vendor\":\"all\"}");
  bf866_dispatch_quota_all_and_assert(BF_RPC_ACCT_QUOTA_PROBE, "{\"vendor\":\"all\"}");
  bf866_dispatch_quota_all_and_assert(BF_RPC_ACCT_QUOTA_GET, "{\"vendor\":\"all\",\"force\":true}");
  bf866_dispatch_quota_all_and_assert(BF_RPC_ACCT_QUOTA_GET,
                                      "{\"vendor\":\"all\",\"force\":false}");
}

int main(void)
{
  char acDir[512];
  char acDb[576];
  char acWork[576];
  const char *pcHostOs = "mac";
  bf_svc_blob_opt_st stBlobOpt;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_cluster_node_st stNode;

  memset(&g_stBr, 0, sizeof(g_stBr));
  g_stBr.i64WallMs = 1764820800000LL;
  g_stBr.u64MonoMs = 100000ULL;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);

  make_temp_dir("all", acDir, sizeof(acDir));
  pcHostOs = rpc_test_host_os(acDir);
  (void)snprintf(acDb, sizeof(acDb), "%s/botflow.db", acDir);
  (void)snprintf(acWork, sizeof(acWork), "%s/work", acDir);
  CHECK_EQ(dm_fs_mkdir_p(acWork, 0700), DM_OK);

  CHECK_EQ(dm_link_init(), DM_OK);
  CHECK_EQ(dm_db_open(acDb), DM_OK);
  CHECK_EQ(bf_svc_proc_init(NULL), DM_OK);
  CHECK_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  CHECK_EQ(bf_svc_push_init(NULL), DM_OK);
  CHECK_EQ(bf_svc_sync_init(NULL), DM_OK);

  memset(&stBlobOpt, 0, sizeof(stBlobOpt));
  stBlobOpt.pcDataDir = acDir;
  CHECK_EQ(bf_svc_blob_init(&stBlobOpt), DM_OK);

  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = acDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  CHECK_EQ(bf_svc_sec_init(&stSecHooks), DM_OK);
  CHECK_EQ(bf_test_vault_unlock(acDir), DM_OK);
  CHECK_EQ(bf_svc_usage_init(NULL), DM_OK);

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_mac";
  stWsHooks.pcLocalOs = pcHostOs;
  stWsHooks.pcBackupDir = acDir;
  CHECK_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_mac";
  CHECK_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  CHECK_EQ(bf_biz_task_init(NULL), DM_OK);

  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDir;
  CHECK_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);
  CHECK_EQ(bf_biz_tool_migrate_db(dm_db_init_handle()), DM_OK);

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_mac";
  stClOpt.pcLocalName = "MacBook";
  stClOpt.pcLocalOs = pcHostOs;
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stClOpt.pcLocalHarnessesJson = "[{\"vendor\":\"claude\",\"enabled\":true,\"status\":\"ok\"}]";
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  stClOpt.pfBotGetInfo = br__bot_get;
  stClOpt.pfBotCommitSwitch = br__bot_commit_switch;
  stClOpt.pfBotWakeQueued = br__bot_wake_queued;
  stClOpt.pfNowMonoMs = br__mono_ms;
  stClOpt.pfNowWallMs = br__wall_ms;
  CHECK_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_mac";
  CHECK_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);

  dm_set_init_phase(DM_FALSE);

  /* Register Win11 (claude ready) and OfficeWin (no harness) */
  memset(&stNode, 0, sizeof(stNode));
  (void)snprintf(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev_win");
  (void)snprintf(stNode.acName, sizeof(stNode.acName), "Win11");
  (void)snprintf(stNode.acOs, sizeof(stNode.acOs), "win");
  (void)snprintf(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
  stNode.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stNode.bOnline = DM_TRUE;
  stNode.i64LastSeenMs = g_stBr.i64WallMs;
  (void)snprintf(stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson),
                 "[{\"vendor\":\"claude\",\"enabled\":true,\"status\":\"ok\"}]");
  CHECK_EQ(bf_cluster_node_upsert(&stNode), DM_OK);

  memset(&stNode, 0, sizeof(stNode));
  (void)snprintf(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev_office");
  (void)snprintf(stNode.acName, sizeof(stNode.acName), "OfficeWin");
  (void)snprintf(stNode.acOs, sizeof(stNode.acOs), "win");
  (void)snprintf(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
  stNode.u32RoleTier = 10u;
  stNode.bOnline = DM_TRUE;
  stNode.i64LastSeenMs = g_stBr.i64WallMs;
  (void)snprintf(stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson), "[]");
  CHECK_EQ(bf_cluster_node_upsert(&stNode), DM_OK);

  test_sensitive_10_and_roles();
  test_b1_to_b5_and_ext_routes(acWork);
  test_audit_p0_p1_p2_regressions(acWork);
  test_w3_p05_rpc_ws_snap_attach(acWork);
  test_p3_real_usability_rescue_rpc(acWork);
  test_w5_lan_bind_and_cors_options();
  test_parity_bot_avatar_sort_and_conv_members(acWork);
  test_p3_real_rpcs_and_direct_peer(acDir);
  test_bf384_persistent_device_token_survives_restart();
  test_bf389_cross_machine_preview_token_blob_fallback(acDir);
  test_bf390_cua_platform_err_and_frame_encode();
  test_tc_bf678_01_unsupported_perm_and_broadcast();

  /* P3 Wave 1 端到端 RPC 契约回归验证 */
  {
    bf_api_rpc_resp_st stResp;
    const char *pcProvReq = "{\"vendor\":\"claude\",\"label\":\"MyAnthropic\",\"base_url\":\"https:"
                            "//api.anthropic.com\","
                            "\"api_key\":\"sk-ant-test-w1-secret\",\"active\":true}";
    const char *pcBdgReq =
        "{\"scope_type\":\"daily_global\",\"scope_id\":0,\"period\":\"daily\","
        "\"warn_usd\":3.0,\"block_usd\":10.0,\"warn_tokens\":54321,\"enabled\":true}";
    const char *pcVaultDirect = "{\"todo_id\":\"todo_nonexistent_w1\",\"vault_key\":\"api_w1_key\","
                                "\"secret_value\":\"sv_123\"}";
    const char *pcGrantRevokeById = "{\"id\":999999}";

    /* P0-3: provider upsert with label + api_key -> list has label + has_secret:true */
    CHECK_EQ(dispatch_str(DM_ROLE_UI, (uint8)DM_FRAME_F_SENSITIVE, BF_RPC_ACCT_PROVIDER_UPSERT,
                          pcProvReq, &stResp),
             DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
    CHECK_EQ(
        dispatch_str(DM_ROLE_UI, 0u, BF_RPC_ACCT_PROVIDER_LIST, "{\"vendor\":\"claude\"}", &stResp),
        DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"label\":\"MyAnthropic\""));
    CHECK(NULL != strstr(stResp.pcJson, "\"has_secret\":true"));
    bf_api_local_rpc_resp_free(&stResp);

    /* P0-2 & P1-4 & BF-692: usage.query returns summary + turns[] + daily_buckets[] + by_vendor[]
     */
    {
      bf_usage_turn_in_st stU1;
      bf_usage_turn_in_st stU2;
      memset(&stU1, 0, sizeof(stU1));
      stU1.i64ProjID = 99692;
      stU1.i64TurnID = 101;
      stU1.pcVendor = "agy";
      stU1.pcModel = "gemini-3";
      stU1.i64RawInputTokens = 500;
      stU1.i64RawOutputTokens = 50;
      stU1.i64RawCacheCreateTokens = 25;
      stU1.pcDataSource = "acp";
      stU1.i64StartMs = 1797728400000LL;
      stU1.i64EndMs = 1797728401000LL;
      memset(&stU2, 0, sizeof(stU2));
      stU2.i64ProjID = 99692;
      stU2.i64TurnID = 102;
      stU2.pcVendor = "codex";
      stU2.pcModel = "gpt-5";
      stU2.i64RawInputTokens = 100;
      stU2.i64RawOutputTokens = 20;
      stU2.pcDataSource = "acp";
      stU2.i64StartMs = 1797728402000LL;
      stU2.i64EndMs = 1797728403000LL;
      CHECK_EQ(usage_record_turn_async(&stU1, NULL, NULL), DM_OK);
      CHECK_EQ(usage_record_turn_async(&stU2, NULL, NULL), DM_OK);
      for (int iP = 0; iP < 20; iP++)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
        dm_sleep(5u);
      }
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_ACCT_USAGE_QUERY,
                            "{\"proj_id\":99692,\"tz_offset_min\":480,\"limit\":1}", &stResp),
               DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"turns\":["));
      CHECK(NULL != strstr(stResp.pcJson, "\"summary\":{"));
      CHECK(NULL != strstr(stResp.pcJson, "\"cache_creation_tokens\":25"));
      CHECK(NULL != strstr(stResp.pcJson, "\"daily_buckets\":[{\"date\":\""));
      CHECK(NULL != strstr(stResp.pcJson, "\"turns\":2,\"input_tokens\":600"));
      CHECK(NULL != strstr(stResp.pcJson, "\"by_vendor\":[{\"vendor\":\"agy\""));
      CHECK(NULL != strstr(stResp.pcJson, "{\"vendor\":\"codex\""));
      bf_api_local_rpc_resp_free(&stResp);
    }

    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_ACCT_BUDGET_SET, pcBdgReq, &stResp), DM_OK);
    bf_api_local_rpc_resp_free(&stResp);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_ACCT_BUDGET_GET,
                          "{\"scope_type\":\"daily_global\",\"scope_id\":0,\"period\":\"daily\"}",
                          &stResp),
             DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"warn_tokens\":54321"));
    bf_api_local_rpc_resp_free(&stResp);

    /* P0-8: task.create + task.update with IN_PROGRESS -> normalized to DOING */
    {
      int64 i64TaskID = 0;
      char acUpd[256];
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_TASK_CREATE,
                            "{\"proj_id\":1,\"assignee_bot_id\":1,\"title\":\"W1Task\","
                            "\"desc\":\"DetailW1\",\"stage\":\"dev\"}",
                            &stResp),
               DM_OK);
      i64TaskID = json_get_i64(stResp.pcJson, stResp.uLen, "/id", 0);
      bf_api_local_rpc_resp_free(&stResp);
      CHECK(i64TaskID > 0);
      (void)snprintf(acUpd, sizeof(acUpd),
                     "{\"id\":%lld,\"status\":\"IN_PROGRESS\",\"desc\":\"UpdatedW1\"}",
                     (long long)i64TaskID);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_TASK_UPDATE, acUpd, &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"status\":\"DOING\""));
      CHECK(NULL != strstr(stResp.pcJson, "\"desc\":\"UpdatedW1\""));
      bf_api_local_rpc_resp_free(&stResp);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_TASK_LIST, "{\"proj_id\":1}", &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"desc\":\"UpdatedW1\""));
      bf_api_local_rpc_resp_free(&stResp);
    }

    /* P0-9: sec.vault.submit direct {todo_id, vault_key, secret_value} & sec.grant.revoke by {id}
     */
    CHECK_EQ(dispatch_str(DM_ROLE_UI, (uint8)DM_FRAME_F_SENSITIVE, BF_RPC_SEC_VAULT_SUBMIT,
                          pcVaultDirect, &stResp),
             DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"ok\":true"));
    bf_api_local_rpc_resp_free(&stResp);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_SEC_GRANT_REVOKE, pcGrantRevokeById, &stResp),
             DM_OK);
    bf_api_local_rpc_resp_free(&stResp);

    /* P0-7 & P1-2: chat.slash.list emits description/arg_hint; chat.session.new allows R_UI */
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_SLASH_LIST, "{\"proj_id\":1,\"bot_id\":1}",
                          &stResp),
             DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"description\":"));
    CHECK(NULL != strstr(stResp.pcJson, "\"arg_hint\":"));
    bf_api_local_rpc_resp_free(&stResp);
    {
      int iRcSess = dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_SESSION_NEW,
                                 "{\"conv_id\":1,\"bot_id\":1}", &stResp);
      CHECK(DM_PERM != iRcSess);
      bf_api_local_rpc_resp_free(&stResp);
    }

    /* P0-16 & P1-7: local harnesses update -> dev.node.list harnesses_json; dev.cluster.status */
    CHECK_EQ(
        bf_cluster_local_harnesses_update(
            "[{\"vendor\":\"claude\",\"enabled\":true,\"status\":\"ok\",\"version\":\"2.1\"}]"),
        DM_OK);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_DEV_NODE_LIST, "{}", &stResp), DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"harnesses_json\":"));
    bf_api_local_rpc_resp_free(&stResp);
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_DEV_CLUSTER_STATUS, "{}", &stResp), DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"account_name\":"));
    CHECK(NULL != strstr(stResp.pcJson, "\"enrolled\":"));
    CHECK(NULL != strstr(stResp.pcJson, "\"avatar_json\":"));
    bf_api_local_rpc_resp_free(&stResp);

    /* P1-6: dm.log.recent emits items & lines */
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_DM_LOG_RECENT, "{\"limit\":10}", &stResp), DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"items\":["));
    CHECK(NULL != strstr(stResp.pcJson, "\"lines\":["));
    bf_api_local_rpc_resp_free(&stResp);

    /* BF-401: acct.quota.get exposes supported:false for unsupported vendor */
    CHECK_EQ(
        dispatch_str(DM_ROLE_UI, 0u, BF_RPC_ACCT_QUOTA_GET, "{\"vendor\":\"deepseek\"}", &stResp),
        DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"supported\":false"));
    bf_api_local_rpc_resp_free(&stResp);

    /* BF-402: sec.interaction.request (takeover / secure_input / custom kind / invalid mode) */
    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_SEC_INTERACTION_REQUEST,
                          "{\"kind\":\"takeover\",\"device_id\":\"win11-pc\","
                          "\"display_mode\":\"inline_card\",\"title\":\"远程接管\","
                          "\"reason\":\"需要人工点击登录\",\"proj_id\":1}",
                          &stResp),
             DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"kind\":\"takeover\""));
    CHECK(NULL != strstr(stResp.pcJson, "\"display_mode\":\"inline_card\""));
    CHECK(NULL != strstr(stResp.pcJson, "\"todo_id\":\"todo_"));
    bf_api_local_rpc_resp_free(&stResp);

    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_SEC_INTERACTION_REQUEST,
                          "{\"kind\":\"secure_input\",\"scope\":\"github.com\","
                          "\"title\":\"输入密码\",\"proj_id\":1,\"bot_id\":1}",
                          &stResp),
             DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"kind\":\"secure_input\""));
    CHECK(NULL != strstr(stResp.pcJson, "\"display_mode\":\"modal\""));
    CHECK(NULL != strstr(stResp.pcJson, "\"ticket_id\":"));
    CHECK(NULL != strstr(stResp.pcJson, "\"target_x25519_pub_hex\":"));
    bf_api_local_rpc_resp_free(&stResp);

    CHECK_EQ(dispatch_str(
                 DM_ROLE_UI, 0u, BF_RPC_SEC_INTERACTION_REQUEST,
                 "{\"kind\":\"browser_login\",\"display_mode\":\"modal\","
                 "\"title\":\"扫码登录\",\"payload_json\":\"{\\\"url\\\":\\\"https://a.test\\\"}\","
                 "\"proj_id\":1}",
                 &stResp),
             DM_OK);
    CHECK(NULL != strstr(stResp.pcJson, "\"kind\":\"browser_login\""));
    bf_api_local_rpc_resp_free(&stResp);

    CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_SEC_INTERACTION_REQUEST,
                          "{\"kind\":\"takeover\",\"display_mode\":\"bad_mode\"}", &stResp),
             DM_INVALID);
    bf_api_local_rpc_resp_free(&stResp);

    /* Mac P0/P1 Closeout: proj desc+stage preserve stages_json; bot role/prompt/fork; import v3 */
    {
      int64 i64PId = 0;
      int64 i64RoleId = 0;
      int64 i64BotId = 0;
      int64 i64ForkId = 0;
      char acReq[512];

      CHECK_EQ(
          dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_CREATE,
                       "{\"name\":\"CloseoutProj\",\"stage\":\"初始化\",\"desc\":\"初版描述\"}",
                       &stResp),
          DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"id\":"));
      {
        int iJE = DM_OK;
        dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
        CHECK(NULL != pstD);
        i64PId = dm_json_int(dm_json_doc_root(pstD), "/id", 0);
        dm_json_doc_free(pstD);
      }
      bf_api_local_rpc_resp_free(&stResp);
      CHECK(i64PId > 0);

      (void)snprintf(acReq, sizeof(acReq),
                     "{\"id\":%lld,\"stages_json\":\"[{\\\"name\\\":\\\"需求\\\",\\\"done\\\":1,"
                     "\\\"total\\\":2,\\\"next_step\\\":\\\"评审\\\"},"
                     "{\\\"name\\\":\\\"编码\\\",\\\"done\\\":0,\\\"total\\\":3,\\\"next_step\\\":"
                     "\\\"联调\\\"}]\"}",
                     (long long)i64PId);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_UPDATE, acReq, &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "需求"));
      bf_api_local_rpc_resp_free(&stResp);

      /* 仅更新 desc 与 stage（不传 stages_json）-> stages_json 完好，snapshot/list 全量回传 */
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"id\":%lld,\"desc\":\"新项目描述\",\"stage\":\"封版验收\"}",
                     (long long)i64PId);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_UPDATE, acReq, &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"desc\":\"新项目描述\""));
      CHECK(NULL != strstr(stResp.pcJson, "\"description\":\"新项目描述\""));
      CHECK(NULL != strstr(stResp.pcJson, "\"stage\":\"封版验收\""));
      CHECK(NULL != strstr(stResp.pcJson, "\"home_modules_json\":"));
      CHECK(NULL != strstr(stResp.pcJson, "联调"));
      bf_api_local_rpc_resp_free(&stResp);

      (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld}", (long long)i64PId);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_SNAPSHOT, acReq, &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"desc\":\"新项目描述\""));
      CHECK(NULL != strstr(stResp.pcJson, "\"description\":\"新项目描述\""));
      CHECK(NULL != strstr(stResp.pcJson, "\"home_modules_json\":"));
      CHECK(NULL != strstr(stResp.pcJson, "\"roles\":["));
      CHECK(NULL != strstr(stResp.pcJson, "评审"));
      bf_api_local_rpc_resp_free(&stResp);

      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_LIST, "{}", &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"desc\":\"新项目描述\""));
      CHECK(NULL != strstr(stResp.pcJson, "\"stages_json\":"));
      bf_api_local_rpc_resp_free(&stResp);

      /* Role upsert 省略 role_prompt 保留原值 vs role_prompt="" 显式清空 */
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"proj_id\":%lld,\"name\":\"R1\",\"role_prompt\":\"旧提示\"}",
                     (long long)i64PId);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_ROLE_UPSERT, acReq, &stResp), DM_OK);
      {
        int iJE = DM_OK;
        dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
        CHECK(NULL != pstD);
        i64RoleId = dm_json_int(dm_json_doc_root(pstD), "/id", 0);
        dm_json_doc_free(pstD);
      }
      bf_api_local_rpc_resp_free(&stResp);
      CHECK(i64RoleId > 0);

      (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"proj_id\":%lld,\"name\":\"R1Renamed\"}",
                     (long long)i64RoleId, (long long)i64PId);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_ROLE_UPSERT, acReq, &stResp), DM_OK);
      bf_api_local_rpc_resp_free(&stResp);

      (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld}", (long long)i64PId);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_ROLE_LIST, acReq, &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"role_prompt\":\"旧提示\""));
      bf_api_local_rpc_resp_free(&stResp);

      (void)snprintf(acReq, sizeof(acReq),
                     "{\"id\":%lld,\"proj_id\":%lld,\"name\":\"R1Renamed\",\"role_prompt\":\"\"}",
                     (long long)i64RoleId, (long long)i64PId);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_ROLE_UPSERT, acReq, &stResp), DM_OK);
      bf_api_local_rpc_resp_free(&stResp);

      (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":%lld}", (long long)i64PId);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_ROLE_LIST, acReq, &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"role_prompt\":\"\""));
      bf_api_local_rpc_resp_free(&stResp);

      /* Bot create/update role + fork_from_bot_id */
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"proj_id\":%lld,\"name\":\"SrcBot\",\"role\":\"算法岗\","
                     "\"role_id\":%lld,\"vendor\":\"claude\"}",
                     (long long)i64PId, (long long)i64RoleId);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_CREATE, acReq, &stResp), DM_OK);
      {
        int iJE = DM_OK;
        dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
        CHECK(NULL != pstD);
        i64BotId = dm_json_int(dm_json_doc_root(pstD), "/id", 0);
        dm_json_doc_free(pstD);
      }
      bf_api_local_rpc_resp_free(&stResp);
      CHECK(i64BotId > 0);

      (void)snprintf(acReq, sizeof(acReq), "{\"id\":%lld,\"role\":\"系统内核\"}",
                     (long long)i64BotId);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_UPDATE, acReq, &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"role\":\"系统内核\""));
      bf_api_local_rpc_resp_free(&stResp);

      (void)snprintf(
          acReq, sizeof(acReq),
          "{\"scope\":\"bot\",\"bot_id\":%lld,\"proj_id\":%lld,\"content\":\"RPC分叉记忆\"}",
          (long long)i64BotId, (long long)i64PId);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MEM_SET, acReq, &stResp), DM_OK);
      bf_api_local_rpc_resp_free(&stResp);

      (void)snprintf(acReq, sizeof(acReq),
                     "{\"proj_id\":%lld,\"name\":\"ForkBot\",\"vendor\":\"claude\","
                     "\"fork_from_bot_id\":%lld}",
                     (long long)i64PId, (long long)i64BotId);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_CREATE, acReq, &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"role_id\":"));
      {
        int iJE = DM_OK;
        int64 i64ForkRoleId = 0;
        dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
        CHECK(NULL != pstD);
        i64ForkId = dm_json_int(dm_json_doc_root(pstD), "/id", 0);
        i64ForkRoleId = dm_json_int(dm_json_doc_root(pstD), "/role_id", 0);
        dm_json_doc_free(pstD);
        CHECK(i64ForkRoleId > 0);
        CHECK(i64ForkRoleId != i64RoleId);
      }
      bf_api_local_rpc_resp_free(&stResp);
      CHECK(i64ForkId > 0);

      (void)snprintf(acReq, sizeof(acReq), "{\"scope\":\"bot\",\"bot_id\":%lld}",
                     (long long)i64ForkId);
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MEM_GET, acReq, &stResp), DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "RPC分叉记忆"));
      bf_api_local_rpc_resp_free(&stResp);

      /* chat.import 返回含 tasks / schedules / attachments */
      CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_IMPORT,
                            "{\"source_tag\":\"rpc_v3_chk\",\"payload_json\":"
                            "\"{\\\"version\\\":3,\\\"projects\\\":[],\\\"extra\\\":{}}\"}",
                            &stResp),
               DM_OK);
      CHECK(NULL != strstr(stResp.pcJson, "\"tasks\":"));
      CHECK(NULL != strstr(stResp.pcJson, "\"schedules\":"));
      CHECK(NULL != strstr(stResp.pcJson, "\"attachments\":"));
      bf_api_local_rpc_resp_free(&stResp);

      /* BF-474 R2 & R6: chat.msg.history 返回 telemetry + dev.turn.reconcile acp.usage 透传 */
      {
        int64 i64ConvH = 0;
        int64 i64TurnH = 0;
        (void)snprintf(acReq, sizeof(acReq),
                       "{\"proj_id\":%lld,\"kind\":\"named_group\",\"title\":\"BF474Hist\","
                       "\"member_bot_ids\":[%lld]}",
                       (long long)i64PId, (long long)i64BotId);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_CONV_CREATE, acReq, &stResp), DM_OK);
        {
          int iJE = DM_OK;
          dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
          CHECK(NULL != pstD);
          i64ConvH = dm_json_int(dm_json_doc_root(pstD), "/id", 0);
          dm_json_doc_free(pstD);
        }
        bf_api_local_rpc_resp_free(&stResp);
        CHECK(i64ConvH > 0);

        (void)snprintf(acReq, sizeof(acReq),
                       "{\"conv_id\":%lld,\"bot_id\":%lld,\"text\":\"ping bf474\"}",
                       (long long)i64ConvH, (long long)i64BotId);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, acReq, &stResp), DM_OK);
        {
          int iJE = DM_OK;
          dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
          CHECK(NULL != pstD);
          i64TurnH = dm_json_int(dm_json_doc_root(pstD), "/turn_id", 0);
          dm_json_doc_free(pstD);
        }
        bf_api_local_rpc_resp_free(&stResp);
        CHECK(i64TurnH > 0);

        /* R6: stream_event + event_tag="acp.usage" 路由至 BF_TOPIC_TURN_METRIC */
        (void)snprintf(
            acReq, sizeof(acReq),
            "{\"stream_event\":true,\"bot_id\":%lld,\"conv_id\":%lld,\"turn_id\":%lld,"
            "\"event_tag\":\"acp.usage\","
            "\"payload_json\":\"{\\\"kind\\\":\\\"ACP_U_USAGE\\\",\\\"used_tokens\\\":32100,"
            "\\\"context_window\\\":200000,\\\"context_known\\\":true}\"}",
            (long long)i64BotId, (long long)i64ConvH, (long long)i64TurnH);
        CHECK_EQ(dispatch_str(DM_ROLE_PEER, 0u, BF_RPC_DEV_TURN_RECONCILE, acReq, &stResp), DM_OK);
        bf_api_local_rpc_resp_free(&stResp);

        /* R2: reconcile finish 写回 used_tokens，再查 chat.msg.history 必须返回 telemetry */
        (void)snprintf(acReq, sizeof(acReq),
                       "{\"turn_id\":%lld,\"conv_id\":%lld,\"bot_id\":%lld,\"status\":\"done\","
                       "\"reply_text\":\"pong\",\"usage_json\":"
                       "\"{\\\"used_tokens\\\":32100,\\\"context_window\\\":200000,"
                       "\\\"context_source\\\":\\\"authoritative\\\",\\\"ttft_ms\\\":210}\"}",
                       (long long)i64TurnH, (long long)i64ConvH, (long long)i64BotId);
        CHECK_EQ(dispatch_str(DM_ROLE_PEER, 0u, BF_RPC_DEV_TURN_RECONCILE, acReq, &stResp), DM_OK);
        bf_api_local_rpc_resp_free(&stResp);
        drain_loop();

        (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":%lld,\"limit\":20}",
                       (long long)i64ConvH);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_HISTORY, acReq, &stResp), DM_OK);
        CHECK(NULL != strstr(stResp.pcJson, "\"telemetry\":{"));
        CHECK(NULL != strstr(stResp.pcJson, "\"used_tokens\":32100"));
        CHECK(NULL != strstr(stResp.pcJson, "\"context_window\":200000"));
        CHECK(NULL != strstr(stResp.pcJson, "\"context_source\":\"authoritative\""));
        CHECK(NULL != strstr(stResp.pcJson, "\"context_known\":true"));
        bf_api_local_rpc_resp_free(&stResp);

        /* R4 + R2: /compact 后 chat.msg.history 返回 used_tokens:0 + compacted */
        (void)snprintf(acReq, sizeof(acReq),
                       "{\"proj_id\":%lld,\"conv_id\":%lld,\"bot_id\":%lld,\"cmd\":\"compact\"}",
                       (long long)i64PId, (long long)i64ConvH, (long long)i64BotId);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_SLASH_EXEC, acReq, &stResp), DM_OK);
        bf_api_local_rpc_resp_free(&stResp);

        (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":%lld,\"limit\":20}",
                       (long long)i64ConvH);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_HISTORY, acReq, &stResp), DM_OK);
        CHECK(NULL != strstr(stResp.pcJson, "\"telemetry\":{"));
        CHECK(NULL != strstr(stResp.pcJson, "\"used_tokens\":0"));
        CHECK(NULL != strstr(stResp.pcJson, "\"context_source\":\"compacted\""));
        CHECK(NULL != strstr(stResp.pcJson, "\"context_known\":true"));
        bf_api_local_rpc_resp_free(&stResp);

        /* R2 老数据兼容 + R4 /clear 归零：无 used_tokens 的老 usage_json 返 context_known:false */
        (void)snprintf(acReq, sizeof(acReq),
                       "{\"conv_id\":%lld,\"bot_id\":%lld,\"text\":\"legacy turn\"}",
                       (long long)i64ConvH, (long long)i64BotId);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, acReq, &stResp), DM_OK);
        {
          int iJE = DM_OK;
          dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
          CHECK(NULL != pstD);
          i64TurnH = dm_json_int(dm_json_doc_root(pstD), "/turn_id", 0);
          dm_json_doc_free(pstD);
        }
        bf_api_local_rpc_resp_free(&stResp);
        dm_sleep(2u);
        (void)snprintf(acReq, sizeof(acReq),
                       "{\"turn_id\":%lld,\"conv_id\":%lld,\"bot_id\":%lld,\"status\":\"done\","
                       "\"reply_text\":\"legacy pong\",\"usage_json\":"
                       "\"{\\\"input_tokens\\\":83636,\\\"cache_read_tokens\\\":1395478,"
                       "\\\"ttft_ms\\\":500,\\\"cache_hit_rate\\\":0.9435}\"}",
                       (long long)i64TurnH, (long long)i64ConvH, (long long)i64BotId);
        CHECK_EQ(dispatch_str(DM_ROLE_PEER, 0u, BF_RPC_DEV_TURN_RECONCILE, acReq, &stResp), DM_OK);
        bf_api_local_rpc_resp_free(&stResp);
        drain_loop();

        (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":%lld,\"limit\":20}",
                       (long long)i64ConvH);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_HISTORY, acReq, &stResp), DM_OK);
        CHECK(NULL != strstr(stResp.pcJson, "\"used_tokens\":0"));
        CHECK(NULL != strstr(stResp.pcJson, "\"context_known\":false"));
        CHECK(NULL != strstr(stResp.pcJson, "\"ttft_ms\":500"));
        bf_api_local_rpc_resp_free(&stResp);

        dm_sleep(2u);
        (void)snprintf(acReq, sizeof(acReq),
                       "{\"proj_id\":%lld,\"conv_id\":%lld,\"bot_id\":%lld,\"cmd\":\"clear\"}",
                       (long long)i64PId, (long long)i64ConvH, (long long)i64BotId);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_SLASH_EXEC, acReq, &stResp), DM_OK);
        bf_api_local_rpc_resp_free(&stResp);

        (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":%lld,\"limit\":20}",
                       (long long)i64ConvH);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_HISTORY, acReq, &stResp), DM_OK);
        CHECK(NULL != strstr(stResp.pcJson, "\"used_tokens\":0"));
        CHECK(NULL != strstr(stResp.pcJson, "\"context_source\":\"compacted\""));
        CHECK(NULL != strstr(stResp.pcJson, "\"context_known\":true"));
        bf_api_local_rpc_resp_free(&stResp);
      }

      /* BF-475: actual_delivery_mode / queue_update(CAS) / queue_dispatch / last_turn_status */
      {
        int64 i64ConvS = 0;
        int64 i64Turn1 = 0;
        int64 i64Turn2 = 0;
        int64 i64QMsg1 = 0;
        int64 i64QMsg2 = 0;

        (void)snprintf(acReq, sizeof(acReq),
                       "{\"proj_id\":%lld,\"kind\":\"named_group\",\"title\":\"BF475Rpc\","
                       "\"member_bot_ids\":[%lld]}",
                       (long long)i64PId, (long long)i64BotId);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_CONV_CREATE, acReq, &stResp), DM_OK);
        {
          int iJE = DM_OK;
          dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
          CHECK(NULL != pstD);
          i64ConvS = dm_json_int(dm_json_doc_root(pstD), "/id", 0);
          dm_json_doc_free(pstD);
        }
        bf_api_local_rpc_resp_free(&stResp);
        CHECK(i64ConvS > 0);

        /* 空会话首屏：顶层带 last_turn_status:""，且无历史 turn 时不伪造空 telemetry */
        (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":%lld,\"limit\":20}",
                       (long long)i64ConvS);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_HISTORY, acReq, &stResp), DM_OK);
        {
          int iJE = DM_OK;
          dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
          CHECK(NULL != pstD);
          CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstD), "/last_turn_status", "X"), ""));
          dm_json_doc_free(pstD);
        }
        bf_api_local_rpc_resp_free(&stResp);

        /* 发送首条消息 -> immediate */
        (void)snprintf(acReq, sizeof(acReq),
                       "{\"conv_id\":%lld,\"bot_id\":%lld,\"text\":\"bf475 turn1\","
                       "\"delivery_mode\":\"auto\"}",
                       (long long)i64ConvS, (long long)i64BotId);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, acReq, &stResp), DM_OK);
        CHECK(NULL != strstr(stResp.pcJson, "\"actual_delivery_mode\":\"immediate\""));
        {
          int iJE = DM_OK;
          dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
          CHECK(NULL != pstD);
          i64Turn1 = dm_json_int(dm_json_doc_root(pstD), "/turn_id", 0);
          dm_json_doc_free(pstD);
        }
        bf_api_local_rpc_resp_free(&stResp);
        CHECK(i64Turn1 > 0);

        /* BF-622 F-1b 纯透传：在线忙碌时人类发话直接走安全抢话/插队（steered），绝不假排队 */
        (void)snprintf(acReq, sizeof(acReq),
                       "{\"conv_id\":%lld,\"bot_id\":%lld,\"text\":\"bf475 busy passthrough 1\"}",
                       (long long)i64ConvS, (long long)i64BotId);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, acReq, &stResp), DM_OK);
        CHECK(NULL != strstr(stResp.pcJson, "\"actual_delivery_mode\":\"steered\""));
        {
          int iJE = DM_OK;
          dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
          CHECK(NULL != pstD);
          i64QMsg1 = dm_json_int(dm_json_doc_root(pstD), "/msg_id", 0);
          dm_json_doc_free(pstD);
        }
        bf_api_local_rpc_resp_free(&stResp);
        CHECK(i64QMsg1 > 0);

        (void)snprintf(acReq, sizeof(acReq),
                       "{\"conv_id\":%lld,\"bot_id\":%lld,\"text\":\"bf475 busy passthrough 2\"}",
                       (long long)i64ConvS, (long long)i64BotId);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, acReq, &stResp), DM_OK);
        {
          int iJE = DM_OK;
          dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
          CHECK(NULL != pstD);
          i64QMsg2 = dm_json_int(dm_json_doc_root(pstD), "/msg_id", 0);
          dm_json_doc_free(pstD);
        }
        bf_api_local_rpc_resp_free(&stResp);
        CHECK(i64QMsg2 > 0);

        /* BF-622 F-1b: 5922/5927/5928 已物理拆除，返回 DM_LINK_ERR_NOT_FOUND；5921 withdraw 保留 */
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, 5922u, "{}", &stResp), DM_LINK_ERR_NOT_FOUND);
        bf_api_local_rpc_resp_free(&stResp);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, 5927u, "{}", &stResp), DM_LINK_ERR_NOT_FOUND);
        bf_api_local_rpc_resp_free(&stResp);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, 5928u, "{}", &stResp), DM_LINK_ERR_NOT_FOUND);
        bf_api_local_rpc_resp_free(&stResp);

        /* dev.turn.reconcile status=error -> 安全暂停，history 吐 last_turn_status=error */
        (void)snprintf(acReq, sizeof(acReq),
                       "{\"turn_id\":%lld,\"conv_id\":%lld,\"bot_id\":%lld,"
                       "\"status\":\"error\",\"reply_text\":\"boom\"}",
                       (long long)i64Turn1, (long long)i64ConvS, (long long)i64BotId);
        CHECK_EQ(dispatch_str(DM_ROLE_PEER, 0u, BF_RPC_DEV_TURN_RECONCILE, acReq, &stResp), DM_OK);
        bf_api_local_rpc_resp_free(&stResp);
        drain_loop();

        (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":%lld,\"limit\":20}",
                       (long long)i64ConvS);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_HISTORY, acReq, &stResp), DM_OK);
        {
          int iJE = DM_OK;
          dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
          CHECK(NULL != pstD);
          CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstD), "/last_turn_status", ""), "error"));
          CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstD), "/telemetry/last_turn_status", ""),
                            "error"));
          dm_json_doc_free(pstD);
        }
        bf_api_local_rpc_resp_free(&stResp);

        /* 5921 chat.msg.withdraw 仍可正常撤回暂存消息 */
        (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":%lld,\"msg_id\":%lld}",
                       (long long)i64ConvS, (long long)i64QMsg1);
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_WITHDRAW, acReq, &stResp), DM_OK);
        bf_api_local_rpc_resp_free(&stResp);
        (void)i64Turn2;
        (void)i64QMsg2;

        /* BF-845: status=error 安全暂停不自动派发；显式发新消息唤醒队列启动新轮次 */
        {
          bf_chat_turn_finish_in_st stFinIn;
          int64 i64TurnBlocks = 0;

          (void)snprintf(acReq, sizeof(acReq),
                         "{\"conv_id\":%lld,\"bot_id\":%lld,\"text\":\"bf497 blocks turn\","
                         "\"delivery_mode\":\"auto\"}",
                         (long long)i64ConvS, (long long)i64BotId);
          CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_SEND, acReq, &stResp), DM_OK);
          bf_api_local_rpc_resp_free(&stResp);
          drain_loop();

          /* BF-497: chat.msg.history 必须序列化 blocks_json 与 finished_at_ms */
          (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":%lld,\"limit\":20}",
                         (long long)i64ConvS);
          CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_HISTORY, acReq, &stResp), DM_OK);
          {
            int iJE = DM_OK;
            dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
            const dm_json_val_t *pstR = NULL;
            uint32 u32Idx = 0u;
            CHECK(NULL != pstD);
            pstR = dm_json_doc_root(pstD);
            for (u32Idx = 0u; u32Idx < 20u; u32Idx++)
            {
              char acPtr[64];
              int64 i64Fed = 0;
              (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/fed_turn_id", (unsigned)u32Idx);
              i64Fed = dm_json_int(pstR, acPtr, -1);
              if (i64Fed < 0)
                break;
              if (i64Fed > i64TurnBlocks)
                i64TurnBlocks = i64Fed;
            }
            dm_json_doc_free(pstD);
          }
          bf_api_local_rpc_resp_free(&stResp);
          CHECK(i64TurnBlocks > i64Turn1);

          memset(&stFinIn, 0, sizeof(stFinIn));
          stFinIn.i64TurnID = i64TurnBlocks;
          stFinIn.i64ConvID = i64ConvS;
          stFinIn.i64BotID = i64BotId;
          stFinIn.pcReplyText = "final interleaved reply";
          stFinIn.pcThinkingText = "step1";
          stFinIn.i64ThinkingMs = 120;
          stFinIn.pcBlocksJson = "[{\"kind\":\"thinking\",\"text\":\"step1\",\"ms\":120},"
                                 "{\"kind\":\"text\",\"text\":\"final interleaved reply\"}]";
          stFinIn.pcUsageJson = "{}";
          stFinIn.pcStatus = "done";
          CHECK_EQ(bf_chat_turn_finish_v2(&stFinIn, NULL, NULL), DM_OK);
          drain_loop();

          (void)snprintf(acReq, sizeof(acReq), "{\"conv_id\":%lld,\"limit\":20}",
                         (long long)i64ConvS);
          CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CHAT_MSG_HISTORY, acReq, &stResp), DM_OK);
          {
            int iJE = DM_OK;
            dm_json_doc_t *pstD = dm_json_read(stResp.pcJson, strlen(stResp.pcJson), 65536u, &iJE);
            const dm_json_val_t *pstR = NULL;
            bool_t bFoundBlocks = DM_FALSE;
            bool_t bFoundFinished = DM_FALSE;
            uint32 u32Idx = 0u;
            CHECK(NULL != pstD);
            pstR = dm_json_doc_root(pstD);
            for (u32Idx = 0u; u32Idx < 20u; u32Idx++)
            {
              char acPtr[64];
              const char *pcBlk = NULL;
              int64 i64FinMs = 0;
              (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/blocks_json", (unsigned)u32Idx);
              pcBlk = dm_json_str(pstR, acPtr, NULL);
              if (NULL == pcBlk)
                break;
              (void)snprintf(acPtr, sizeof(acPtr), "/items/%u/finished_at_ms", (unsigned)u32Idx);
              i64FinMs = dm_json_int(pstR, acPtr, -1);
              CHECK(i64FinMs >= 0);
              if (NULL != strstr(pcBlk, "final interleaved reply"))
              {
                bFoundBlocks = DM_TRUE;
                if (i64FinMs > 0)
                  bFoundFinished = DM_TRUE;
              }
            }
            CHECK(DM_TRUE == bFoundBlocks);
            CHECK(DM_TRUE == bFoundFinished);
            dm_json_doc_free(pstD);
          }
          bf_api_local_rpc_resp_free(&stResp);
        }

        /* BF-483: catalog.hidden_models.set (7938) 校验 /keys 数组正本并拒绝缺失/非法类型 */
        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CATALOG_HIDDEN_MODELS_SET,
                              "{\"keys\":[\"claude:claude-haiku-4-5\",\"codex:gpt-5\"]}", &stResp),
                 DM_OK);
        CHECK(NULL != strstr(stResp.pcJson, "\"claude:claude-haiku-4-5\""));
        CHECK(NULL != strstr(stResp.pcJson, "\"codex:gpt-5\""));
        bf_api_local_rpc_resp_free(&stResp);

        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CATALOG_HIDDEN_MODELS_SET,
                              "{\"hidden_model_keys\":[\"claude:claude-haiku-4-5\"]}", &stResp),
                 DM_INVALID);
        bf_api_local_rpc_resp_free(&stResp);

        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CATALOG_HIDDEN_MODELS_SET,
                              "{\"keys\":\"not-an-array\"}", &stResp),
                 DM_INVALID);
        bf_api_local_rpc_resp_free(&stResp);

        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CATALOG_HIDDEN_MODELS_SET,
                              "{\"keys\":[\"ok:1\",123]}", &stResp),
                 DM_INVALID);
        bf_api_local_rpc_resp_free(&stResp);

        CHECK_EQ(dispatch_str(DM_ROLE_UI, 0u, BF_RPC_CATALOG_HIDDEN_MODELS_SET, "{\"keys\":[]}",
                              &stResp),
                 DM_OK);
        CHECK(NULL != strstr(stResp.pcJson, "\"hidden_model_keys\":[]"));
        bf_api_local_rpc_resp_free(&stResp);
      }
    }
  }

  /* W8-S1-A BF-589: chat.proj.update/list/snapshot sort_order 读写与 chat.bot.update 回归 */
  test_w8_bf589_proj_sort_order(acWork);

  /* BF-614: 6427/6429 主节点 PEER bot_uid 解析与副节点主离线返回 DEVICE_OFFLINE 回归 */
  {
    int64 i64Bf614Bot = test_bf614_peer_bot_devices_by_uid(acWork);
    test_bf614_secondary_primary_offline_err(i64Bf614Bot);
  }

  /* BF-661: 手动设主设备 6407/6406 跨机路由、纯控制端拦截与离线强切 T1..T6 闭环 */
  test_bf661_manual_primary_rpc_e2e();

  /* P0 BF-685: TC-BF685-01..03 msg_created msg_uid + 5910/5911 client_msg_id 全链路透传 */
  test_bf685_msg_uid_and_client_msg_id(acWork);

  /* BF-4948 DM-T2: BF-DM-A008..A015 real loopback CRLF/CORS/HEAD/Accept/SSE regression */
  test_bf4948_dm_t2_http_suite(acDir);

  /* BF-866 P0-1: vendor=="all" sync-cb sentinel refcount + pre-call init (0 UAF, 0 hang, 0 leak) */
  test_bf866_acct_quota_all_sync_cb_no_uaf();

  /* W7.5 BF-577: IPC 0600 监听与 .ipc_endpoint/.ipc_token 原子落盘及 fini 覆零清理 */
  {
    char acIpcDir[576];
    char acIpcSock[640];
    char acEpFile[640];
    char acTokFile[640];
    char *pcContent = NULL;
    size_t uCLen = 0u;
    bf_api_local_rpc_opt_st stIpcOpt;

    (void)snprintf(acIpcDir, sizeof(acIpcDir), "%s/ipc577", acDir);
#ifdef _WIN32
    (void)snprintf(acIpcSock, sizeof(acIpcSock), "\\\\.\\pipe\\bf-test-ipc577-%d",
                   (int)dm_os_getpid());
#else
    /* Keep AF_UNIX sun_path well under POSIX 104/108-byte limit on deep CI checkout paths. */
    (void)snprintf(acIpcSock, sizeof(acIpcSock), "/tmp/bf577-%d-bf.sock", (int)dm_os_getpid());
    (void)dm_fs_rm_rf(acIpcSock);
#endif
    (void)snprintf(acEpFile, sizeof(acEpFile), "%s/.ipc_endpoint", acIpcDir);
    (void)snprintf(acTokFile, sizeof(acTokFile), "%s/.ipc_token", acIpcDir);
    CHECK_EQ(dm_fs_mkdir_p(acIpcDir, 0755), DM_OK);

    bf_api_local_rpc_fini();
    dm_link_fini();
    CHECK_EQ(dm_link_init(), DM_OK);
    memset(&stIpcOpt, 0, sizeof(stIpcOpt));
    stIpcOpt.pcLocalDeviceID = "dev_mac";
    stIpcOpt.pcIpcPath = acIpcSock;
    stIpcOpt.pcDataDir = acIpcDir;
    stIpcOpt.pcAuthToken = "tok_ipc_577_secret_0123456789abcdef";
    CHECK_EQ(bf_api_local_rpc_init(&stIpcOpt), DM_OK);

    CHECK_EQ(dm_fs_read_file(acEpFile, 4096u, &pcContent, &uCLen), DM_OK);
    CHECK(NULL != pcContent);
#ifdef _WIN32
    CHECK(NULL != strstr(pcContent, "bf-test-ipc577-"));
#else
    CHECK(NULL != strstr(pcContent, "bf.sock"));
#endif
    dm_free(pcContent);
    pcContent = NULL;

    CHECK_EQ(dm_fs_read_file(acTokFile, 4096u, &pcContent, &uCLen), DM_OK);
    CHECK((NULL != pcContent) && (0 == strcmp(pcContent, "tok_ipc_577_secret_0123456789abcdef")));
    dm_free(pcContent);
    pcContent = NULL;

    bf_api_local_rpc_fini();
#ifndef _WIN32
    (void)dm_fs_rm_rf(acIpcSock);
#endif
    CHECK(DM_OK != dm_fs_read_file(acEpFile, 4096u, &pcContent, &uCLen));
    CHECK(DM_OK != dm_fs_read_file(acTokFile, 4096u, &pcContent, &uCLen));
  }

  drain_loop();
  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  bf_biz_tool_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_usage_fini();
  bf_svc_sec_fini();
  bf_test_vault_fini();
  bf_svc_blob_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  bf_svc_proc_fini();
  dm_db_close();
  dm_link_fini();
  drain_loop();
  (void)dm_fs_rm_rf(acDir);
  CHECK_EQ(dm_loop_close(dm_default_loop()), 0);

  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
  }
  CHECK_EQ(dm_mem_leaked_bytes(), 0u);
  (void)fprintf(stdout,
                "[PASS] test_api_local_rpc (182 RPCs, 11 sensitive, AUD-15, B1~B5, 0 leaks)\n");
  return 0;
}
