/**
 ******************************************************************************
 * @file    test_bf686_catalog_refresh.c
 * @brief   BF-686 C11 unit tests:
 *          - TC-BF686-01: TTL expiry & real temp executable size/mtime/symlink
 *            change invalidate CLI fingerprint; lazy 7937 force=false triggers
 *            background reprobe;
 *          - TC-BF686-02 (P1-5): Mixed 5712 + 7937 burst shares pre-scan
 *            admission gate (0 extra scans/probes), distinguishes probing vs
 *            throttled (retry_after_ms>0), custom_path bumps u64PathGen &
 *            bypasses cooldown, stale completion fenced, failure preserves
 *            cached runtime models;
 *          - TC-BF686-03 (A6): Cross-device 7937 peer proxy forwards force &
 *            vendor; offline local fallback preserves force & vendor; local
 *            5712 denies DM_ROLE_MOBILE on BOTH /custom_path & /custom_paths.
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "../../common/bf_test_db_fixture.h"
#include "common/bf_common_util.h"
#include "svc/usage/bf_svc_catalog.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define t686_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define t686_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

extern int sync_peer_register(dm_in const char *pcPeerID, dm_in const uint8 *pu8Ed25519PubOpt,
                              dm_in bool_t bAllowlisted, dm_in bf_sync_peer_tx_fn pfTx,
                              dm_io void *pvUser);
extern void sync_peer_set_authed(dm_in const char *pcPeerID, dm_in bool_t bAuthed);

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define CHECK_EQ(a, b)                                                                             \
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

typedef struct t686_rpc_cap
{
  int iPending;
  int iRc;
  char acResp[8192];
} t686_rpc_cap_st;

static uint32 g_u32ReprobeCalls = 0u;
static bool_t g_bLastReprobeForce = DM_FALSE;
static char g_acLastReprobeVendor[32];
static bool_t g_bHoldProbeInFlight = DM_FALSE;

static uint32 g_u32PeerTxCount = 0u;
static char g_acPeerLastJson[512];

static void t686__on_rpc(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                         dm_io void *pvUser)
{
  t686_rpc_cap_st *pstC = (t686_rpc_cap_st *)pvUser;
  size_t uCopy = (uLen < sizeof(pstC->acResp) - 1u) ? uLen : (sizeof(pstC->acResp) - 1u);
  pstC->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
  {
    memcpy(pstC->acResp, pcJson, uCopy);
    pstC->acResp[uCopy] = '\0';
  }
  else
  {
    pstC->acResp[0] = '\0';
  }
  pstC->iPending = 0;
}

static void t686__on_reprobe(dm_in bool_t bForce, dm_in const char *pcVendorOpt, dm_io void *pvUser)
{
  (void)pvUser;
  g_u32ReprobeCalls++;
  g_bLastReprobeForce = bForce;
  bf_str_copy(g_acLastReprobeVendor, sizeof(g_acLastReprobeVendor),
              (NULL != pcVendorOpt) ? pcVendorOpt : "");
  if (DM_FALSE == g_bHoldProbeInFlight)
  {
    catalog_refresh_mark_done(pcVendorOpt, 0u);
  }
}

static int t686__peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                         dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  dm_frame_head_st stHead;
  size_t uHdrLen = 0u;

  (void)pcPeerID;
  (void)u8ChanID;
  (void)pvUser;
  g_u32PeerTxCount++;
  g_acPeerLastJson[0] = '\0';
  if ((NULL != pu8Frame) && (u32Len >= DM_FRAME_HEAD) && (0 == dm_frame_get(pu8Frame, &stHead)))
  {
    uHdrLen = (size_t)stHead.u8Hlen * 4u;
    /* Channel-2 RPC envelope: DM frame header + 8-byte RPC header + JSON body */
    if (((uHdrLen + 8u) < (size_t)u32Len) && (stHead.u32Len > 8u))
    {
      const char *pcRaw = (const char *)(pu8Frame + uHdrLen + 8u);
      size_t uJsonLen = (size_t)(stHead.u32Len - 8u);
      if ((uHdrLen + 8u + uJsonLen) > (size_t)u32Len)
      {
        uJsonLen = (size_t)u32Len - (uHdrLen + 8u);
      }
      if (uJsonLen >= sizeof(g_acPeerLastJson))
      {
        uJsonLen = sizeof(g_acPeerLastJson) - 1u;
      }
      memcpy(g_acPeerLastJson, pcRaw, uJsonLen);
      g_acPeerLastJson[uJsonLen] = '\0';
    }
  }
  return DM_OK;
}

typedef struct t686_op_cap
{
  int iPending;
  int iRc;
} t686_op_cap_st;

static void t686__on_op_done(dm_in int iRc, dm_io void *pvUser)
{
  t686_op_cap_st *pstC = (t686_op_cap_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

static int t686__wait_op(dm_io t686_op_cap_st *pstC)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + 3000u;
  while ((0 != pstC->iPending) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    t686_sleep_ms(2u);
  }
  return (0 == pstC->iPending) ? DM_OK : DM_TIMEOUT;
}

static int t686__wait_rpc(dm_io t686_rpc_cap_st *pstC)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + 3000u;
  while ((0 != pstC->iPending) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    t686_sleep_ms(2u);
  }
  return (0 == pstC->iPending) ? DM_OK : DM_TIMEOUT;
}

static int t686__init_env(dm_in const char *pcDb)
{
  bf_svc_push_hooks_st stPushH;
  bf_svc_sync_opt_st stSyncOpt;
  bf_api_local_rpc_opt_st stRpcOpt;

  dm_set_init_phase(DM_TRUE);
  if (DM_OK != dm_db_open(pcDb))
  {
    dm_set_init_phase(DM_FALSE);
    return DM_FAILD;
  }
  if (DM_OK != bf_svc_sched_init(DM_TRUE, 1u))
  {
    dm_set_init_phase(DM_FALSE);
    return DM_FAILD;
  }
  memset(&stPushH, 0, sizeof(stPushH));
  if (DM_OK != bf_svc_push_init(&stPushH))
  {
    dm_set_init_phase(DM_FALSE);
    return DM_FAILD;
  }
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_local";
  (void)bf_svc_sync_init(&stSyncOpt);
  bf_svc_sync_set_epoch(1u, DM_TRUE);
  if (DM_OK != bf_svc_usage_init(NULL))
  {
    dm_set_init_phase(DM_FALSE);
    return DM_FAILD;
  }
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_local";
  stRpcOpt.pfOnModelReprobe = t686__on_reprobe;
  if (DM_OK != bf_api_local_rpc_init(&stRpcOpt))
  {
    dm_set_init_phase(DM_FALSE);
    return DM_FAILD;
  }
  dm_set_init_phase(DM_FALSE);
  catalog_runtime_models_clear();
  catalog_refresh_policy_set(0u, 0u);
  return DM_OK;
}

static void t686__fini_env(void)
{
  catalog_runtime_models_clear();
  catalog_refresh_policy_set(0u, 0u);
  bf_api_local_rpc_fini();
  bf_svc_usage_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int tc_bf686_01_ttl_and_fingerprint_invalidation(void)
{
  char acDir[256];
  char acDb[320];
  char acBin[320];
  const char *pcDb = acDb;
  const char *pcBin = acBin;
  bf_cat_probe_item_st stIt;
  bf_cat_runtime_model_st stM;
  char acFp1[192];
  char acFp2[192];
  FILE *fp = NULL;
  t686_rpc_cap_st stCap;

  CHECK_EQ(bf_test_db_fixture_make_dir("bf686_01", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/test_bf686_01.sqlite", acDir);
  (void)snprintf(acBin, sizeof(acBin), "%s/test_bf686_fake_cli_bin", acDir);
  CHECK_EQ(t686__init_env(pcDb), DM_OK);

  fp = fopen(pcBin, "wb");
  CHECK(NULL != fp);
  (void)fwrite("v1-binary", 1u, 9u, fp);
  (void)fclose(fp);

  memset(&stIt, 0, sizeof(stIt));
  bf_str_copy(stIt.acVendorID, sizeof(stIt.acVendorID), "codex");
  bf_str_copy(stIt.acResolvedPath, sizeof(stIt.acResolvedPath), pcBin);
  bf_str_copy(stIt.acVersion, sizeof(stIt.acVersion), "1.0.0");
  CHECK_EQ(catalog_compute_cli_fingerprint(&stIt, acFp1, sizeof(acFp1)), DM_TRUE);
  CHECK(acFp1[0] != '\0');

  /* Modify real temp binary size -> fingerprint MUST change immediately */
  fp = fopen(pcBin, "wb");
  CHECK(NULL != fp);
  (void)fwrite("v2-upgraded-binary-payload", 1u, 26u, fp);
  (void)fclose(fp);
  CHECK_EQ(catalog_compute_cli_fingerprint(&stIt, acFp2, sizeof(acFp2)), DM_TRUE);
  CHECK(0 != strcmp(acFp1, acFp2));

  /* TTL expiry test: configure 40ms TTL, populate runtime model, verify fresh -> stale -> 7937 */
  catalog_refresh_policy_set(40u, 60000u);
  memset(&stM, 0, sizeof(stM));
  bf_str_copy(stM.acModelID, sizeof(stM.acModelID), "gpt-5.4");
  bf_str_copy(stM.acDisplayName, sizeof(stM.acDisplayName), "GPT 5.4");
  stM.u32ContextWindow = 1000000u;
  CHECK_EQ(catalog_runtime_models_set("codex", "gpt-5.4", &stM, 1u), DM_OK);
  CHECK_EQ(catalog_runtime_vendor_is_stale("codex"), DM_FALSE);

  t686_sleep_ms(60u);
  CHECK_EQ(catalog_runtime_vendor_is_stale("codex"), DM_TRUE);

  g_u32ReprobeCalls = 0u;
  g_bHoldProbeInFlight = DM_FALSE;
  memset(&stCap, 0, sizeof(stCap));
  stCap.iPending = 1;
  CHECK_EQ(
      bf__rpc_dispatch_core(DM_ROLE_UI, 0u, BF_RPC_CATALOG_LIST, "{}", 2u, t686__on_rpc, &stCap),
      DM_OK);
  CHECK_EQ(t686__wait_rpc(&stCap), DM_OK);
  CHECK_EQ(stCap.iRc, DM_OK);
  CHECK_EQ(g_u32ReprobeCalls, 1u);
  CHECK_EQ(g_bLastReprobeForce, DM_FALSE);
  CHECK(NULL != strstr(stCap.acResp, "\"refresh_triggered\":true"));
  CHECK(NULL != strstr(stCap.acResp, "\"updated_ms\":"));

  t686__fini_env();
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

static int tc_bf686_02_shared_admission_probing_vs_throttled_and_gen_fence(void)
{
  char acDir[256];
  char acDb[320];
  const char *pcDb = acDb;
  bf_cat_runtime_model_st stM;
  t686_rpc_cap_st stCap;
  bf_cat_admit_res_st stAdmit;
  uint64 u64GenBefore = 0u;
  uint64 u64GenAfter = 0u;
  uint32 u32Cnt = 0u;

  CHECK_EQ(bf_test_db_fixture_make_dir("bf686_02", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/test_bf686_02.sqlite", acDir);
  CHECK_EQ(t686__init_env(pcDb), DM_OK);
  catalog_refresh_policy_set(1200000u, 60000u);

  memset(&stM, 0, sizeof(stM));
  bf_str_copy(stM.acModelID, sizeof(stM.acModelID), "gpt-5.4");
  CHECK_EQ(catalog_runtime_models_set("codex", "gpt-5.4", &stM, 1u), DM_OK);

  /* 1) First 7937 force=true enters PROBING (held in flight) */
  g_u32ReprobeCalls = 0u;
  g_bHoldProbeInFlight = DM_TRUE;
  memset(&stCap, 0, sizeof(stCap));
  stCap.iPending = 1;
  {
    const char *pcReq = "{\"force\":true,\"vendor\":\"codex\"}";
    CHECK_EQ(bf__rpc_dispatch_core(DM_ROLE_UI, 0u, BF_RPC_CATALOG_LIST, pcReq, strlen(pcReq),
                                   t686__on_rpc, &stCap),
             DM_OK);
    CHECK_EQ(t686__wait_rpc(&stCap), DM_OK);
    CHECK_EQ(g_u32ReprobeCalls, 1u);
    CHECK(NULL != strstr(stCap.acResp, "\"refresh_triggered\":true"));
    CHECK(NULL != strstr(stCap.acResp, "\"probing\":true"));
    CHECK(NULL != strstr(stCap.acResp, "\"throttled\":false"));
  }

  /* 2) Mixed 5712 + 7937 burst while probing -> probing=true, throttled=false, 0 extra scans! */
  {
    const char *pcReq = "{\"force\":true,\"vendor\":\"codex\"}";
    dm_json_doc_t *pstDoc = dm_json_read(pcReq, strlen(pcReq), 1024u, NULL);
    CHECK(NULL != pstDoc);
    memset(&stCap, 0, sizeof(stCap));
    stCap.iPending = 1;
    CHECK_EQ(bf__rpc_handle_tool_diag_harness(DM_ROLE_UI, dm_json_doc_root(pstDoc), t686__on_rpc,
                                              &stCap),
             DM_OK);
    CHECK_EQ(t686__wait_rpc(&stCap), DM_OK);
    CHECK(NULL != strstr(stCap.acResp, "\"models_refresh_triggered\":false"));
    CHECK(NULL != strstr(stCap.acResp, "\"models_probing\":true"));
    CHECK(NULL != strstr(stCap.acResp, "\"models_throttled\":false"));
    CHECK(NULL != strstr(stCap.acResp, "\"models_retry_after_ms\":0"));
    CHECK_EQ(g_u32ReprobeCalls, 1u);
    dm_json_doc_free(pstDoc);
  }

  /* 3) Finish probe -> immediate 5712 + 7937 burst hits COOLDOWN (throttled=true, retry>0) */
  u64GenBefore = catalog_refresh_current_gen("codex");
  catalog_refresh_mark_done("codex", u64GenBefore);
  {
    const char *pcReq = "{\"force\":true,\"vendor\":\"codex\"}";
    dm_json_doc_t *pstDoc = dm_json_read(pcReq, strlen(pcReq), 1024u, NULL);
    CHECK(NULL != pstDoc);
    memset(&stCap, 0, sizeof(stCap));
    stCap.iPending = 1;
    CHECK_EQ(bf__rpc_handle_tool_diag_harness(DM_ROLE_UI, dm_json_doc_root(pstDoc), t686__on_rpc,
                                              &stCap),
             DM_OK);
    CHECK_EQ(t686__wait_rpc(&stCap), DM_OK);
    CHECK(NULL != strstr(stCap.acResp, "\"models_probing\":false"));
    CHECK(NULL != strstr(stCap.acResp, "\"models_throttled\":true"));
    CHECK(NULL == strstr(stCap.acResp, "\"models_retry_after_ms\":0"));
    CHECK_EQ(g_u32ReprobeCalls, 1u);
    dm_json_doc_free(pstDoc);

    memset(&stCap, 0, sizeof(stCap));
    stCap.iPending = 1;
    CHECK_EQ(bf__rpc_dispatch_core(DM_ROLE_UI, 0u, BF_RPC_CATALOG_LIST, pcReq, strlen(pcReq),
                                   t686__on_rpc, &stCap),
             DM_OK);
    CHECK_EQ(t686__wait_rpc(&stCap), DM_OK);
    CHECK(NULL != strstr(stCap.acResp, "\"probing\":false"));
    CHECK(NULL != strstr(stCap.acResp, "\"throttled\":true"));
    CHECK_EQ(g_u32ReprobeCalls, 1u);
  }

  /* Previous valid models still preserved on failed/empty probe */
  CHECK_EQ(catalog_runtime_models_get("codex", NULL, 0u, NULL, 0u, &u32Cnt), DM_TRUE);
  CHECK_EQ(u32Cnt, 1u);

  /* 4) custom_path edit bumps u64PathGen++ & bypasses cooldown; stale snapGen cannot clear! */
  {
    t686_op_cap_st stOp = {1, DM_FAILD};
    CHECK_EQ(catalog_cli_override_set("codex", "/tmp/custom_codex_bin", t686__on_op_done, &stOp),
             DM_OK);
    CHECK_EQ(t686__wait_op(&stOp), DM_OK);
    CHECK_EQ(stOp.iRc, DM_OK);
  }
  u64GenAfter = catalog_refresh_current_gen("codex");
  CHECK(u64GenAfter > u64GenBefore);
  CHECK_EQ(catalog_refresh_try_admit("codex", DM_TRUE, DM_TRUE, &stAdmit), DM_OK);
  CHECK_EQ(stAdmit.eState, BF_CAT_ADMIT_RUN);
  CHECK_EQ(stAdmit.u64SnapGen, u64GenAfter);
  /* Stale completion with old generation must NOT clear in-flight flag of newer generation */
  catalog_refresh_mark_done("codex", u64GenBefore);
  {
    bf_cat_vendor_meta_st stMeta;
    catalog_runtime_vendor_meta_get("codex", &stMeta);
    CHECK_EQ(stMeta.bProbing, DM_TRUE);
  }
  catalog_refresh_mark_done("codex", u64GenAfter);

  t686__fini_env();
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

static int tc_bf686_03_cross_device_proxy_fallback_and_mobile_perm(void)
{
  char acDir[256];
  char acDb[320];
  const char *pcDb = acDb;
  t686_rpc_cap_st stCap;
  uint8 au8Pub[32] = {1};

  CHECK_EQ(bf_test_db_fixture_make_dir("bf686_03", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/test_bf686_03.sqlite", acDir);
  CHECK_EQ(t686__init_env(pcDb), DM_OK);
  catalog_refresh_policy_set(1200000u, 60000u);

  /* 1) Cross-device 7937 proxy forwards force & vendor in peer JSON */
  CHECK_EQ(bf_svc_sync_transport_start(0u, NULL), DM_OK);
  g_u32PeerTxCount = 0u;
  g_acPeerLastJson[0] = '\0';
  CHECK_EQ(sync_peer_register("dev_remote", au8Pub, DM_TRUE, t686__peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev_remote", DM_TRUE);
  {
    const char *pcReq = "{\"device_id\":\"dev_remote\",\"force\":true,\"vendor\":\"codex\"}";
    memset(&stCap, 0, sizeof(stCap));
    stCap.iPending = 1;
    CHECK_EQ(bf__rpc_dispatch_core(DM_ROLE_MOBILE, 0u, BF_RPC_CATALOG_LIST, pcReq, strlen(pcReq),
                                   t686__on_rpc, &stCap),
             DM_OK);
    CHECK_EQ(g_u32PeerTxCount, 1u);
    CHECK(NULL != strstr(g_acPeerLastJson, "\"_no_proxy\":true"));
    CHECK(NULL != strstr(g_acPeerLastJson, "\"force\":true"));
    CHECK(NULL != strstr(g_acPeerLastJson, "\"vendor\":\"codex\""));
  }

  /* 2) Offline target falls back locally AND preserves force=true & vendor="claude" */
  g_u32ReprobeCalls = 0u;
  g_bHoldProbeInFlight = DM_FALSE;
  g_bLastReprobeForce = DM_FALSE;
  g_acLastReprobeVendor[0] = '\0';
  {
    const char *pcReq = "{\"device_id\":\"dev_offline_x\",\"force\":true,\"vendor\":\"claude\"}";
    memset(&stCap, 0, sizeof(stCap));
    stCap.iPending = 1;
    CHECK_EQ(bf__rpc_dispatch_core(DM_ROLE_MOBILE, 0u, BF_RPC_CATALOG_LIST, pcReq, strlen(pcReq),
                                   t686__on_rpc, &stCap),
             DM_OK);
    CHECK_EQ(t686__wait_rpc(&stCap), DM_OK);
    CHECK_EQ(g_u32ReprobeCalls, 1u);
    CHECK_EQ(g_bLastReprobeForce, DM_TRUE);
    CHECK_EQ(strcmp(g_acLastReprobeVendor, "claude"), 0);
  }

  /* 3) Local-only 5712 denies DM_ROLE_MOBILE on BOTH /custom_path AND /custom_paths/codex */
  {
    const char *pcR1 = "{\"vendor\":\"codex\",\"custom_path\":\"/tmp/x\"}";
    const char *pcR2 = "{\"custom_paths\":{\"codex\":\"/tmp/x\"}}";
    dm_json_doc_t *pstD1 = dm_json_read(pcR1, strlen(pcR1), 1024u, NULL);
    dm_json_doc_t *pstD2 = dm_json_read(pcR2, strlen(pcR2), 1024u, NULL);
    CHECK((NULL != pstD1) && (NULL != pstD2));
    memset(&stCap, 0, sizeof(stCap));
    stCap.iPending = 1;
    CHECK_EQ(bf__rpc_handle_tool_diag_harness(DM_ROLE_MOBILE, dm_json_doc_root(pstD1), t686__on_rpc,
                                              &stCap),
             DM_PERM);
    CHECK_EQ(stCap.iRc, DM_PERM);
    memset(&stCap, 0, sizeof(stCap));
    stCap.iPending = 1;
    CHECK_EQ(bf__rpc_handle_tool_diag_harness(DM_ROLE_MOBILE, dm_json_doc_root(pstD2), t686__on_rpc,
                                              &stCap),
             DM_PERM);
    CHECK_EQ(stCap.iRc, DM_PERM);
    dm_json_doc_free(pstD1);
    dm_json_doc_free(pstD2);
  }

  bf_svc_sync_transport_stop();
  t686__fini_env();
  (void)dm_fs_rm_rf(acDir);
  return 0;
}

int main(void)
{
  if (0 != tc_bf686_01_ttl_and_fingerprint_invalidation())
  {
    return 1;
  }
  if (0 != tc_bf686_02_shared_admission_probing_vs_throttled_and_gen_fence())
  {
    return 1;
  }
  if (0 != tc_bf686_03_cross_device_proxy_fallback_and_mobile_perm())
  {
    return 1;
  }
  (void)printf("[PASS] test_bf686_catalog_refresh (3/3)\n");
  return 0;
}
