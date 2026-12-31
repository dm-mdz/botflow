/**
 ******************************************************************************
 * @file    test_bf692_device_list.c
 * @brief   BF-692 + BF-795 (S1226-061923) real-core CTest:
 *          1. 6401 (bot_id=0 / codex / deepseek) returns identical can_run_bot=true set
 *             (compute && has_any_cli_harness);
 *          2. Offline CLI-harness compute node retained with can_run_bot=true, online=false &
 *             identical deterministic sort index regardless of online/offline state;
 *          3. Explicit managed_only desktop node (harnesses="[]") returns can_run_bot=false &
 *             bot_cap="managed_only" in 6401 & 6428; API-key-only desktop node (bin="") also
 *             returns can_run_bot=false while preserving per-bot vendor_ready;
 *          4. Tablet/phone returns can_run_bot=false, bot_cap="control_only";
 *          5. 6428 (bot.managed_devices.list) emits identical decoupled fields + 0B leak.
 ******************************************************************************
 */

#include "../../common/bf_test_db_fixture.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ(a, b)                                                                            \
  do                                                                                               \
  {                                                                                                \
    long long _va = (long long)(a);                                                                \
    long long _vb = (long long)(b);                                                                \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, \
                    #b, _vb);                                                                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct sql_job
{
  int iPending;
  int iRc;
  char acSql[2048];
} sql_job_st;

typedef struct wait_rpc
{
  int iPending;
  int iRc;
  char acJson[16384];
} wait_rpc_st;

typedef struct node_view
{
  int iIdx;
  bool_t bCanRunBot;
  bool_t bOnline;
  bool_t bIsLocal;
  bool_t bIsPrimary;
  bool_t bVendorReady;
  bool_t bIsExec;
  uint64 u64RoleTier;
  char acForm[32];
  char acCap[32];
} node_view_st;

static void pump_until(dm_in const int *piPending, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while (((NULL == piPending) || (0 != *piPending)) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int exec_sql_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  return dm_db_exec(pstDb, pstJ->acSql);
}

static void exec_sql_done(dm_in int iRc, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int exec_sql_sync(dm_in const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  bf_str_copy(stJ.acSql, sizeof(stJ.acSql), pcSql);
  if (DM_OK != dm_db_submit(exec_sql_fn, exec_sql_done, &stJ))
    return DM_IO;
  pump_until(&stJ.iPending, 4000u);
  return stJ.iRc;
}

static void on_rpc_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  wait_rpc_st *pstW = (wait_rpc_st *)pvU;
  size_t uCopy = (uLen < sizeof(pstW->acJson)) ? uLen : (sizeof(pstW->acJson) - 1u);
  pstW->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
    memcpy(pstW->acJson, pcJson, uCopy);
  pstW->acJson[uCopy] = '\0';
  pstW->iPending = 0;
}

static int rpc_call_sync(dm_in uint32 u32LinkID, dm_in const char *pcReq,
                         dm_out wait_rpc_st *pstOut)
{
  int iRc = DM_OK;
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->iPending = 1;
  iRc = bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, u32LinkID, pcReq, strlen(pcReq),
                                        on_rpc_done, pstOut);
  if (DM_OK != iRc)
    return iRc;
  pump_until(&pstOut->iPending, 4000u);
  return pstOut->iRc;
}

static int find_node_in_arr(dm_in const char *pcJson, dm_in const char *pcArrKey,
                            dm_in const char *pcDevID, dm_out node_view_st *pstOut)
{
  dm_json_doc_t *pstDoc = dm_json_read(pcJson, strlen(pcJson), 32768u, NULL);
  const dm_json_val_t *pstR = NULL;
  uint32 u32I = 0u;
  int iFound = 0;
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->iIdx = -1;
  if (NULL == pstDoc)
    return 0;
  pstR = dm_json_doc_root(pstDoc);
  for (u32I = 0u; u32I < 16u; u32I++)
  {
    char acPtr[96];
    const char *pcId = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/device_id", pcArrKey, (unsigned)u32I);
    pcId = dm_json_str(pstR, acPtr, NULL);
    if (NULL == pcId)
      break;
    if (0 == strcmp(pcId, pcDevID))
    {
      pstOut->iIdx = (int)u32I;
      (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/can_run_bot", pcArrKey, (unsigned)u32I);
      pstOut->bCanRunBot = dm_json_bool(pstR, acPtr, DM_FALSE);
      (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/online", pcArrKey, (unsigned)u32I);
      pstOut->bOnline = dm_json_bool(pstR, acPtr, DM_FALSE);
      (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/is_local", pcArrKey, (unsigned)u32I);
      pstOut->bIsLocal = dm_json_bool(pstR, acPtr, DM_FALSE);
      (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/is_primary", pcArrKey, (unsigned)u32I);
      pstOut->bIsPrimary = dm_json_bool(pstR, acPtr, DM_FALSE);
      (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/vendor_ready", pcArrKey, (unsigned)u32I);
      pstOut->bVendorReady = dm_json_bool(pstR, acPtr, DM_FALSE);
      (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/is_exec_device", pcArrKey, (unsigned)u32I);
      pstOut->bIsExec = dm_json_bool(pstR, acPtr, DM_FALSE);
      (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/role_tier", pcArrKey, (unsigned)u32I);
      pstOut->u64RoleTier = dm_json_u64(pstR, acPtr, 0u);
      (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/device_form_factor", pcArrKey, (unsigned)u32I);
      bf_str_copy(pstOut->acForm, sizeof(pstOut->acForm), dm_json_str(pstR, acPtr, ""));
      (void)snprintf(acPtr, sizeof(acPtr), "/%s/%u/bot_cap", pcArrKey, (unsigned)u32I);
      bf_str_copy(pstOut->acCap, sizeof(pstOut->acCap), dm_json_str(pstR, acPtr, ""));
      iFound = 1;
      break;
    }
  }
  dm_json_doc_free(pstDoc);
  return iFound;
}

static int run_bf692_cases(void)
{
  bf_cluster_node_st stNode;
  wait_rpc_st stRpc0, stRpc601, stRpc602, stRpc6428_601, stRpc6428_602;
  node_view_st stMac, stLin, stWinOff, stWinOn, stManaged, stTab;
  int64 i64Now = bf_now_utc_ms();
  char acSql[1024];

  /* Seed 2 CLI compute nodes (primary + offline), 1 API-key-only desktop, 1 managed_only desktop
   * (harnesses="[]") & 1 control_only tablet */
  memset(&stNode, 0, sizeof(stNode));
  bf_str_copy(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev-mac-primary");
  bf_str_copy(stNode.acName, sizeof(stNode.acName), "MacMini");
  bf_str_copy(stNode.acOs, sizeof(stNode.acOs), "macos");
  bf_str_copy(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
  stNode.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stNode.bOnline = DM_TRUE;
  bf_str_copy(
      stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson),
      "[{\"vendor\":\"codex\",\"enabled\":true,\"status\":\"ok\",\"bin\":\"/usr/bin/codex\"}]");
  ASSERT_EQ(bf_cluster_node_upsert(&stNode), DM_OK);

  memset(&stNode, 0, sizeof(stNode));
  bf_str_copy(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev-linux-ds");
  bf_str_copy(stNode.acName, sizeof(stNode.acName), "LinuxDS");
  bf_str_copy(stNode.acOs, sizeof(stNode.acOs), "linux");
  bf_str_copy(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
  stNode.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stNode.bOnline = DM_TRUE;
  bf_str_copy(
      stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson),
      "[{\"vendor\":\"deepseek\",\"enabled\":true,\"status\":\"ok\",\"version\":\"api_key\","
      "\"bin\":\"\"}]");
  ASSERT_EQ(bf_cluster_node_upsert(&stNode), DM_OK);

  memset(&stNode, 0, sizeof(stNode));
  bf_str_copy(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev-win-offline");
  bf_str_copy(stNode.acName, sizeof(stNode.acName), "WinOffline");
  bf_str_copy(stNode.acOs, sizeof(stNode.acOs), "windows");
  bf_str_copy(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
  stNode.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stNode.bOnline = DM_FALSE;
  bf_str_copy(stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson),
              "[{\"vendor\":\"codex\",\"enabled\":true,\"status\":\"ok\",\"bin\":\"codex.exe\"}]");
  ASSERT_EQ(bf_cluster_node_upsert(&stNode), DM_OK);

  memset(&stNode, 0, sizeof(stNode));
  bf_str_copy(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev-win-managed");
  bf_str_copy(stNode.acName, sizeof(stNode.acName), "WinManagedOnly");
  bf_str_copy(stNode.acOs, sizeof(stNode.acOs), "windows");
  bf_str_copy(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
  stNode.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stNode.bOnline = DM_TRUE;
  bf_str_copy(stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson), "[]");
  ASSERT_EQ(bf_cluster_node_upsert(&stNode), DM_OK);

  memset(&stNode, 0, sizeof(stNode));
  bf_str_copy(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev-ipad-ctrl");
  bf_str_copy(stNode.acName, sizeof(stNode.acName), "iPad");
  bf_str_copy(stNode.acOs, sizeof(stNode.acOs), "ios");
  bf_str_copy(stNode.acFormFactor, sizeof(stNode.acFormFactor), "tablet");
  stNode.u32RoleTier = BF_ROLE_TIER_CONTROL_ONLY;
  stNode.bOnline = DM_TRUE;
  bf_str_copy(stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson), "[]");
  ASSERT_EQ(bf_cluster_node_upsert(&stNode), DM_OK);

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) "
      "VALUES(601,'bot-codex-601',1,'CodexBot','dev-mac-primary',%lld,%lld),"
      "(602,'bot-ds-602',1,'DeepSeekBot','dev-linux-ds',%lld,%lld);"
      "INSERT INTO chat_bot_device_binding(bot_id,device_id,vendor,model,enabled,updated_ms) "
      "VALUES(601,'dev-mac-primary','codex','gpt-5',1,%lld),"
      "(602,'dev-linux-ds','deepseek','deepseek-chat',1,%lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  bf_chat__cache_upsert(601, "bot-codex-601", 1, "dev-mac-primary", 1, "codex");
  bf_chat__cache_upsert(602, "bot-ds-602", 1, "dev-linux-ds", 1, "deepseek");

  /* 1) 6401 with bot_id=0 vs 601 (codex) vs 602 (deepseek): identical can_run_bot=true set
   *    (BF-795: compute && has_any_cli_harness only!) */
  ASSERT_EQ(rpc_call_sync(BF_RPC_DEV_NODE_LIST, "{}", &stRpc0), DM_OK);
  ASSERT_EQ(rpc_call_sync(BF_RPC_DEV_NODE_LIST, "{\"bot_id\":601}", &stRpc601), DM_OK);
  ASSERT_EQ(rpc_call_sync(BF_RPC_DEV_NODE_LIST, "{\"bot_id\":602}", &stRpc602), DM_OK);

  ASSERT_EQ(find_node_in_arr(stRpc0.acJson, "nodes", "dev-mac-primary", &stMac), 1);
  ASSERT_EQ(find_node_in_arr(stRpc0.acJson, "nodes", "dev-win-offline", &stWinOff), 1);
  ASSERT_EQ(find_node_in_arr(stRpc0.acJson, "nodes", "dev-linux-ds", &stLin), 1);
  ASSERT_EQ(find_node_in_arr(stRpc0.acJson, "nodes", "dev-win-managed", &stManaged), 1);
  ASSERT_EQ(find_node_in_arr(stRpc0.acJson, "nodes", "dev-ipad-ctrl", &stTab), 1);

  ASSERT_EQ(stMac.bCanRunBot, DM_TRUE);
  ASSERT_EQ(stMac.bIsPrimary, DM_TRUE);
  ASSERT_EQ(stMac.bIsLocal, DM_TRUE);
  ASSERT_EQ(stMac.bOnline, DM_TRUE);
  ASSERT_EQ(stWinOff.bCanRunBot, DM_TRUE);
  ASSERT_EQ(stWinOff.bOnline, DM_FALSE);
  ASSERT_EQ(stLin.bCanRunBot, DM_FALSE);
  ASSERT_EQ(strcmp(stLin.acCap, "managed_only"), 0);
  ASSERT_EQ(stManaged.bCanRunBot, DM_FALSE);
  ASSERT_EQ(strcmp(stManaged.acCap, "managed_only"), 0);
  ASSERT_EQ(stManaged.bVendorReady, DM_FALSE);
  ASSERT_EQ(stTab.bCanRunBot, DM_FALSE);
  ASSERT_EQ(strcmp(stTab.acCap, "control_only"), 0);
  ASSERT_EQ(strcmp(stTab.acForm, "tablet"), 0);

  /* Deterministic non-online sort order:
   * primary+local CLI (0) -> dev-win-offline CLI (1) -> dev-linux-ds (2) -> dev-win-managed (3)
   * -> tablet (4) */
  ASSERT_EQ(stMac.iIdx, 0);
  ASSERT_EQ(stWinOff.iIdx, 1);
  ASSERT_EQ(stLin.iIdx, 2);
  ASSERT_EQ(stManaged.iIdx, 3);
  ASSERT_EQ(stTab.iIdx, 4);

  /* Per-bot vendor_ready accuracy without hiding nodes (bot_id=601 codex) */
  ASSERT_EQ(find_node_in_arr(stRpc601.acJson, "nodes", "dev-mac-primary", &stMac), 1);
  ASSERT_EQ(find_node_in_arr(stRpc601.acJson, "nodes", "dev-linux-ds", &stLin), 1);
  ASSERT_EQ(find_node_in_arr(stRpc601.acJson, "nodes", "dev-win-offline", &stWinOn), 1);
  ASSERT_EQ(find_node_in_arr(stRpc601.acJson, "nodes", "dev-win-managed", &stManaged), 1);
  ASSERT_EQ(stMac.bCanRunBot, DM_TRUE);
  ASSERT_EQ(stMac.bVendorReady, DM_TRUE);
  ASSERT_EQ(stMac.bIsExec, DM_TRUE);
  ASSERT_EQ(stLin.bCanRunBot, DM_FALSE);
  ASSERT_EQ(stLin.bVendorReady, DM_FALSE);
  ASSERT_EQ(stWinOn.bCanRunBot, DM_TRUE);
  ASSERT_EQ(stWinOn.bOnline, DM_FALSE);
  ASSERT_EQ(stWinOn.bVendorReady, DM_TRUE);
  ASSERT_EQ(stManaged.bCanRunBot, DM_FALSE);
  ASSERT_EQ(stManaged.bVendorReady, DM_FALSE);
  ASSERT_EQ(strcmp(stManaged.acCap, "managed_only"), 0);

  /* bot_id=602 deepseek (API-key vendor): vendor_ready=true on compute nodes, false on tablet,
   * while can_run_bot remains strictly compute && has_any_cli_harness */
  ASSERT_EQ(find_node_in_arr(stRpc602.acJson, "nodes", "dev-mac-primary", &stMac), 1);
  ASSERT_EQ(find_node_in_arr(stRpc602.acJson, "nodes", "dev-linux-ds", &stLin), 1);
  ASSERT_EQ(find_node_in_arr(stRpc602.acJson, "nodes", "dev-win-offline", &stWinOn), 1);
  ASSERT_EQ(find_node_in_arr(stRpc602.acJson, "nodes", "dev-win-managed", &stManaged), 1);
  ASSERT_EQ(find_node_in_arr(stRpc602.acJson, "nodes", "dev-ipad-ctrl", &stTab), 1);
  ASSERT_EQ(stMac.bCanRunBot, DM_TRUE);
  ASSERT_EQ(stMac.bVendorReady, DM_TRUE);
  ASSERT_EQ(stLin.bCanRunBot, DM_FALSE);
  ASSERT_EQ(stLin.bVendorReady, DM_TRUE);
  ASSERT_EQ(stLin.bIsExec, DM_TRUE);
  ASSERT_EQ(stWinOn.bCanRunBot, DM_TRUE);
  ASSERT_EQ(stWinOn.bVendorReady, DM_TRUE);
  ASSERT_EQ(stManaged.bCanRunBot, DM_FALSE);
  ASSERT_EQ(stTab.bCanRunBot, DM_FALSE);
  ASSERT_EQ(stTab.bVendorReady, DM_FALSE);

  /* 2) Flip dev-win-offline online -> sort slot MUST stay identical (index 1)! */
  memset(&stNode, 0, sizeof(stNode));
  bf_str_copy(stNode.acDeviceID, sizeof(stNode.acDeviceID), "dev-win-offline");
  bf_str_copy(stNode.acName, sizeof(stNode.acName), "WinOffline");
  bf_str_copy(stNode.acOs, sizeof(stNode.acOs), "windows");
  bf_str_copy(stNode.acFormFactor, sizeof(stNode.acFormFactor), "desktop");
  stNode.u32RoleTier = BF_ROLE_TIER_DESKTOP;
  stNode.bOnline = DM_TRUE;
  bf_str_copy(stNode.acHarnessesJson, sizeof(stNode.acHarnessesJson),
              "[{\"vendor\":\"codex\",\"enabled\":true,\"status\":\"ok\",\"bin\":\"codex.exe\"}]");
  ASSERT_EQ(bf_cluster_node_upsert(&stNode), DM_OK);
  ASSERT_EQ(rpc_call_sync(BF_RPC_DEV_NODE_LIST, "{}", &stRpc0), DM_OK);
  ASSERT_EQ(find_node_in_arr(stRpc0.acJson, "nodes", "dev-win-offline", &stWinOn), 1);
  ASSERT_EQ(stWinOn.iIdx, stWinOff.iIdx);
  ASSERT_EQ(stWinOn.bCanRunBot, DM_TRUE);
  ASSERT_EQ(stWinOn.bOnline, DM_TRUE);

  /* 3) 6401 top-level metadata & 6428 decoupled fields parity (incl. BF-795 managed_only!) */
  {
    dm_json_doc_t *pstD = dm_json_read(stRpc601.acJson, strlen(stRpc601.acJson), 32768u, NULL);
    const dm_json_val_t *pstR = dm_json_doc_root(pstD);
    ASSERT_TRUE(NULL != pstD);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/primary_device_id", ""), "dev-mac-primary"), 0);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/local_device_id", ""), "dev-mac-primary"), 0);
    ASSERT_EQ(dm_json_int(pstR, "/bot_id", 0), 601);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/exec_device_id", ""), "dev-mac-primary"), 0);
    dm_json_doc_free(pstD);
  }
  ASSERT_EQ(rpc_call_sync(BF_RPC_BOT_MANAGED_DEVICES_LIST, "{\"bot_id\":601}", &stRpc6428_601),
            DM_OK);
  ASSERT_EQ(find_node_in_arr(stRpc6428_601.acJson, "devices", "dev-win-managed", &stManaged), 1);
  ASSERT_EQ(stManaged.bCanRunBot, DM_FALSE);
  ASSERT_EQ(strcmp(stManaged.acCap, "managed_only"), 0);
  ASSERT_EQ(stManaged.bVendorReady, DM_FALSE);
  ASSERT_EQ(find_node_in_arr(stRpc6428_601.acJson, "devices", "dev-win-offline", &stWinOn), 1);
  ASSERT_EQ(stWinOn.bCanRunBot, DM_TRUE);
  ASSERT_EQ(stWinOn.bVendorReady, DM_TRUE);

  ASSERT_EQ(rpc_call_sync(BF_RPC_BOT_MANAGED_DEVICES_LIST, "{\"bot_id\":602}", &stRpc6428_602),
            DM_OK);
  ASSERT_EQ(find_node_in_arr(stRpc6428_602.acJson, "devices", "dev-linux-ds", &stLin), 1);
  ASSERT_EQ(stLin.bCanRunBot, DM_FALSE);
  ASSERT_EQ(stLin.bVendorReady, DM_TRUE);
  ASSERT_EQ(stLin.bIsExec, DM_TRUE);
  ASSERT_EQ(find_node_in_arr(stRpc6428_602.acJson, "devices", "dev-win-managed", &stManaged), 1);
  ASSERT_EQ(stManaged.bCanRunBot, DM_FALSE);
  ASSERT_EQ(find_node_in_arr(stRpc6428_602.acJson, "devices", "dev-ipad-ctrl", &stTab), 1);
  ASSERT_EQ(stTab.bCanRunBot, DM_FALSE);
  ASSERT_EQ(stTab.bVendorReady, DM_FALSE);

  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDb[BF_TEST_DB_PATH_CAP + 64u];
  char acSeed[512];
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stChat;
  bf_biz_cluster_opt_st stCl;
  bf_api_local_rpc_opt_st stRpc;
  int64 i64Now = 0;
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf692", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf692.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(
                &(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-mac-primary", .u32DebounceMs = 50u}),
            DM_OK);
  memset(&stWs, 0, sizeof(stWs));
  stWs.pcLocalDeviceID = "dev-mac-primary";
  stWs.pcLocalOs = dm_os_platform_tag();
  stWs.pcBackupDir = acDir;
  bf_ws_wire_default_hooks(&stWs);
  ASSERT_EQ(bf_biz_workspace_init(&stWs), DM_OK);
  memset(&stChat, 0, sizeof(stChat));
  stChat.pcLocalDeviceID = "dev-mac-primary";
  bf_chat_wire_default_hooks(&stChat);
  ASSERT_EQ(bf_biz_chat_init(&stChat), DM_OK);
  memset(&stCl, 0, sizeof(stCl));
  stCl.pcLocalDeviceID = "dev-mac-primary";
  stCl.pcLocalName = "MacMini";
  stCl.pcLocalOs = "macos";
  stCl.pcLocalFormFactor = "desktop";
  stCl.u32LocalRoleTier = BF_ROLE_TIER_DESKTOP;
  stCl.eInitialRole = BF_CROLE_PRIMARY;
  bf_cluster_wire_default_opt(&stCl);
  ASSERT_EQ(bf_biz_cluster_init(&stCl), DM_OK);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.pcLocalDeviceID = "dev-mac-primary";
  stRpc.pcDataDir = acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpc), DM_OK);
  dm_set_init_phase(DM_FALSE);

  i64Now = bf_now_utc_ms();
  (void)snprintf(acSeed, sizeof(acSeed),
                 "INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
                 "VALUES(1,'proj-692','Proj692',%lld,%lld);",
                 (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(exec_sql_sync(acSeed), DM_OK);

  ASSERT_EQ(run_bf692_cases(), 0);

  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
    dm_mem_dump();
  ASSERT_EQ(uLeaked, 0u);
  printf("ALL BF-692 DEVICE LIST TESTS PASSED (leaked=0B)\n");
  return 0;
}
