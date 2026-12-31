/**
 ******************************************************************************
 * @file    test_bf652_remote_desk_ctrl.c
 * @brief   BF-652 Afar_C 远程桌面控制面与 CUA 联锁单测（覆盖 TC-BF652-01..12，
 *          验证 0B 内存泄漏、<100ms 急停与抢占、60s 票据 TTL/防重放、0x04 敏感门禁
 *          与 BF_TOPIC_TOOL_STATE 自描述 kind="remote_desk_state"）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/tool/bf_biz_tool.h"
#include "svc/push/bf_svc_push.h"
#include "svc/remote/bf_svc_remote.h"
#include "svc/remote/bf_svc_remote_priv.h"
#include "svc/sched/bf_svc_sched.h"

#include <stdio.h>
#include <string.h>

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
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
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct fake_env
{
  bool_t bAllowTakeover;
  bool_t bSidecarRunning;
  bool_t bCuaTakeoverPaused;
  uint32 u32CuaPreemptCount;
  char acCuaBorder[24];
  int64 i64NowMs;
  bf_remote_sidecar_ev_cb pfEv;
  void *pvEvUser;
  char acLastCmd[1024];
  uint32 u32CmdCount;
  uint32 u32StopCount;
  bool_t bLastForceKill;
  bool_t bFailUnknownDisp;
  bool_t bFailNextSend;
  int iLastRealCuaRc;
  uint32 u32CuaOrderSeq;
  uint32 u32CuaInputOrder;
  uint32 u32CuaPauseOrder;
  char acLastPush[1024];
  uint16 u16LastPushTopic;
  uint32 u32PushCount;
} fake_env_st;

static fake_env_st g_stEnv;

static bool_t fake_is_allowed(void)
{
  return g_stEnv.bAllowTakeover;
}

static void fake_on_cua_input(dm_in int64 i64NowMs, dm_in const char *pcReason)
{
  (void)i64NowMs;
  (void)pcReason;
  g_stEnv.u32CuaInputOrder = ++g_stEnv.u32CuaOrderSeq;
  g_stEnv.u32CuaPreemptCount++;
  snprintf(g_stEnv.acCuaBorder, sizeof(g_stEnv.acCuaBorder), "%s",
           (g_stEnv.u32CuaPreemptCount > 3u) ? "none" : "paused_human");
  {
    char acBuf[192];
    int iN = snprintf(acBuf, sizeof(acBuf),
                      "{\"kind\":\"cua_border_state\",\"cua_border_state\":\"%s\","
                      "\"preempt_count\":%u}",
                      g_stEnv.acCuaBorder, (unsigned)g_stEnv.u32CuaPreemptCount);
    if (iN > 0)
    {
      (void)push_emit(BF_TOPIC_TOOL_STATE, "cua_border_state", acBuf, (uint32)iN);
    }
  }
}

static void fake_set_cua_paused(dm_in bool_t bPaused)
{
  if (DM_TRUE == bPaused)
    g_stEnv.u32CuaPauseOrder = ++g_stEnv.u32CuaOrderSeq;
  g_stEnv.bCuaTakeoverPaused = bPaused;
  snprintf(g_stEnv.acCuaBorder, sizeof(g_stEnv.acCuaBorder), "%s",
           (DM_TRUE == bPaused) ? "paused_human" : "none");
}

static void fake_get_cua_status(dm_out bool_t *pbLease, dm_out bool_t *pbPaused,
                                dm_out char *pcBorder, dm_in size_t uCap,
                                dm_out uint32 *pu32Preempt)
{
  *pbLease = DM_TRUE;
  *pbPaused = g_stEnv.bCuaTakeoverPaused;
  snprintf(pcBorder, uCap, "%s", g_stEnv.acCuaBorder);
  *pu32Preempt = g_stEnv.u32CuaPreemptCount;
}

static void fake_get_host_meta(dm_out char *pcDev, dm_in size_t uDevCap, dm_out char *pcOs,
                               dm_in size_t uOsCap,
                               dm_out char aacAddrs[BF_REMOTE_HOST_ADDR_MAX][64],
                               dm_out uint32 *pu32Cnt)
{
  snprintf(pcDev, uDevCap, "mac-mini-01");
  snprintf(pcOs, uOsCap, "darwin");
  snprintf(aacAddrs[0], 64u, "192.168.50.7");
  snprintf(aacAddrs[1], 64u, "100.64.0.12");
  *pu32Cnt = 2u;
}

static int fake_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                          dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  size_t uCopy = (u32Len < (sizeof(g_stEnv.acLastPush) - 1u)) ? (size_t)u32Len
                                                              : (sizeof(g_stEnv.acLastPush) - 1u);
  (void)u64ConnID;
  (void)pvUser;
  g_stEnv.u16LastPushTopic = u16TopicID;
  memcpy(g_stEnv.acLastPush, pvJson, uCopy);
  g_stEnv.acLastPush[uCopy] = '\0';
  g_stEnv.u32PushCount++;
  return DM_OK;
}

static int fake_sc_start(dm_in bf_remote_sidecar_ev_cb pfEv, dm_io void *pvUser)
{
  g_stEnv.pfEv = pfEv;
  g_stEnv.pvEvUser = pvUser;
  g_stEnv.bSidecarRunning = DM_TRUE;
  return DM_OK;
}

static int fake_sc_send(dm_in const char *pcLine, dm_in size_t uLen)
{
  int iErr = DM_OK;
  dm_json_doc_t *pstD = NULL;
  const dm_json_val_t *pstR = NULL;
  uint64 u64ID = 0u;
  const char *pcOp = "";
  char acResp[512];
  int iN = 0;
  size_t uCopy =
      (uLen < (sizeof(g_stEnv.acLastCmd) - 1u)) ? uLen : (sizeof(g_stEnv.acLastCmd) - 1u);

  if (DM_TRUE == g_stEnv.bFailNextSend)
  {
    g_stEnv.bFailNextSend = DM_FALSE;
    return DM_IO;
  }
  memcpy(g_stEnv.acLastCmd, pcLine, uCopy);
  g_stEnv.acLastCmd[uCopy] = '\0';
  g_stEnv.u32CmdCount++;
  pstD = dm_json_read(pcLine, uLen, 4096u, &iErr);
  if (NULL == pstD)
  {
    return DM_OK;
  }
  pstR = dm_json_doc_root(pstD);
  u64ID = dm_json_u64(pstR, "/id", 0u);
  pcOp = dm_json_str(pstR, "/op", "");
  if (u64ID > 0u)
  {
    if (0 == strcmp(pcOp, "open"))
    {
      iN = snprintf(acResp, sizeof(acResp),
                    "{\"id\":%llu,\"ok\":true,\"video_port\":51200,\"input_port\":51201,"
                    "\"audio_port\":51202,\"audio_down\":true,\"audio_up_available\":false,"
                    "\"display_id\":1,\"width\":1920,\"height\":1080,\"fps\":60,"
                    "\"displays\":[{\"display_id\":1,\"name\":\"Retina\",\"width\":2560,"
                    "\"height\":1600,\"scale\":2.0,\"is_primary\":true}]}",
                    (unsigned long long)u64ID);
    }
    else if (0 == strcmp(pcOp, "display_set"))
    {
      uint32 u32Did = (uint32)dm_json_u64(pstR, "/display_id", 1u);
      if ((DM_TRUE == g_stEnv.bFailUnknownDisp) || (u32Did > 2u))
      {
        iN = snprintf(acResp, sizeof(acResp), "{\"id\":%llu,\"ok\":false,\"error_code\":%d}",
                      (unsigned long long)u64ID, DM_NOT_FOUND);
      }
      else
      {
        iN = snprintf(acResp, sizeof(acResp),
                      "{\"id\":%llu,\"ok\":true,\"display_id\":%u,\"width\":%u,\"height\":%u,"
                      "\"fps\":%u}",
                      (unsigned long long)u64ID, (unsigned)u32Did,
                      (unsigned)dm_json_u64(pstR, "/max_w", 1920u),
                      (unsigned)dm_json_u64(pstR, "/max_h", 1080u),
                      (unsigned)dm_json_u64(pstR, "/fps", 60u));
      }
    }
    else
    {
      iN = snprintf(acResp, sizeof(acResp), "{\"id\":%llu,\"ok\":true}", (unsigned long long)u64ID);
    }
    if ((iN > 0) && (NULL != g_stEnv.pfEv))
    {
      g_stEnv.pfEv(acResp, (size_t)iN, g_stEnv.pvEvUser);
    }
  }
  dm_json_doc_free(pstD);
  return DM_OK;
}

static void fake_sc_stop(dm_in bool_t bForceKill)
{
  g_stEnv.bSidecarRunning = DM_FALSE;
  g_stEnv.u32StopCount++;
  g_stEnv.bLastForceKill = bForceKill;
}

static bool_t fake_sc_running(void)
{
  return g_stEnv.bSidecarRunning;
}

static bool_t fake_sc_resolve(dm_out char *pcPath, dm_in size_t uCap, dm_out char *pcVer,
                              dm_in size_t uVerCap)
{
  snprintf(pcPath, uCap, "/opt/afar-host");
  snprintf(pcVer, uVerCap, "0.6.0");
  return DM_TRUE;
}

static int64 fake_now_ms(void)
{
  return g_stEnv.i64NowMs;
}

typedef struct cb_capture
{
  bool_t bCalled;
  int iRc;
  bf_remote_open_res_st stOpen;
  bf_remote_session_view_st stView;
  bf_remote_status_st stStatus;
  int64 i64DurMs;
} cb_capture_st;

static void on_open_cap(dm_in int iRc, dm_in const bf_remote_open_res_st *pstR, dm_io void *pvUser)
{
  cb_capture_st *pstC = (cb_capture_st *)pvUser;
  pstC->bCalled = DM_TRUE;
  pstC->iRc = iRc;
  if (NULL != pstR)
    pstC->stOpen = *pstR;
}

static void on_close_cap(dm_in int iRc, dm_in const char *pcResolvedSid, dm_in int64 i64Dur,
                         dm_io void *pvUser)
{
  cb_capture_st *pstC = (cb_capture_st *)pvUser;
  (void)pcResolvedSid;
  pstC->bCalled = DM_TRUE;
  pstC->iRc = iRc;
  pstC->i64DurMs = i64Dur;
}

static void on_view_cap(dm_in int iRc, dm_in const bf_remote_session_view_st *pstV,
                        dm_io void *pvUser)
{
  cb_capture_st *pstC = (cb_capture_st *)pvUser;
  pstC->bCalled = DM_TRUE;
  pstC->iRc = iRc;
  if (NULL != pstV)
    pstC->stView = *pstV;
}

static void on_status_cap(dm_in int iRc, dm_in const bf_remote_status_st *pstS, dm_io void *pvUser)
{
  cb_capture_st *pstC = (cb_capture_st *)pvUser;
  pstC->bCalled = DM_TRUE;
  pstC->iRc = iRc;
  if (NULL != pstS)
    pstC->stStatus = *pstS;
}

static void setup_env(void)
{
  bf_remote_biz_hooks_st stH;
  bf_remote_sidecar_ops_st stO;
  bf_svc_push_hooks_st stPH;
  bf_biz_tool_opt_st stToolOpt;

  memset(&g_stEnv, 0, sizeof(g_stEnv));
  g_stEnv.bAllowTakeover = DM_TRUE;
  g_stEnv.i64NowMs = 1798180000000LL;
  snprintf(g_stEnv.acCuaBorder, sizeof(g_stEnv.acCuaBorder), "none");

  (void)bf_svc_sched_init(DM_TRUE, 1u);
  memset(&stPH, 0, sizeof(stPH));
  stPH.pfSend = fake_push_send;
  (void)bf_svc_push_init(&stPH);
  (void)bf_svc_push_sub_add_local_only(1u, 1u << BF_TOPIC_TOOL_STATE);
  memset(&stToolOpt, 0, sizeof(stToolOpt));
  (void)bf_biz_tool_init(&stToolOpt);

  (void)bf_svc_remote_init();
  memset(&stH, 0, sizeof(stH));
  stH.pfIsTakeoverAllowed = fake_is_allowed;
  stH.pfOnCuaHumanInput = fake_on_cua_input;
  stH.pfSetCuaTakeoverPaused = fake_set_cua_paused;
  stH.pfGetCuaStatus = fake_get_cua_status;
  stH.pfGetHostMeta = fake_get_host_meta;
  bf_svc_remote_set_hooks(&stH);

  memset(&stO, 0, sizeof(stO));
  stO.pfStart = fake_sc_start;
  stO.pfSendCmd = fake_sc_send;
  stO.pfStop = fake_sc_stop;
  stO.pfIsRunning = fake_sc_running;
  stO.pfResolveBin = fake_sc_resolve;
  stO.pfNowMs = fake_now_ms;
  bf_svc_remote_set_ops(&stO);
}

static void teardown_env(void)
{
  bf_svc_remote_shutdown();
  bf_biz_tool_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static bf_remote_open_req_st make_open_req(dm_in const char *pcViewer, dm_in bool_t bForce)
{
  bf_remote_open_req_st stR;
  memset(&stR, 0, sizeof(stR));
  stR.u32CallerRole = DM_ROLE_MOBILE;
  snprintf(stR.acViewerDevID, sizeof(stR.acViewerDevID), "%s", pcViewer);
  snprintf(stR.acViewerName, sizeof(stR.acViewerName), "Boss Device");
  snprintf(stR.acViewerForm, sizeof(stR.acViewerForm), "phone");
  stR.u16MaxWidth = 1920u;
  stR.u16MaxHeight = 1080u;
  stR.u16Fps = 60u;
  stR.bAudioDown = DM_TRUE;
  stR.eInputMode = BF_REMOTE_IN_SHARED_YIELD;
  stR.bForceTakeover = bForce;
  return stR;
}

static int run_tc_01_to_06(void)
{
  bf_remote_open_req_st stReq;
  cb_capture_st stCap;
  bf_remote_input_policy_req_st stPol;
  char acSid[BF_REMOTE_SID_HEX_CAP];

  /* TC-BF652-01: 6412 disabled -> DM_PERM, sidecar never started */
  g_stEnv.bAllowTakeover = DM_FALSE;
  stReq = make_open_req("iphone-1", DM_FALSE);
  CHECK_EQ(bf_svc_remote_open_async(&stReq, on_open_cap, &stCap), DM_PERM);
  CHECK_EQ(g_stEnv.bSidecarRunning, DM_FALSE);

  /* TC-BF652-02 & TC-BF652-10: valid open + 16-hex sid + 44B b64 key + kind=remote_desk_state */
  g_stEnv.bAllowTakeover = DM_TRUE;
  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf_svc_remote_open_async(&stReq, on_open_cap, &stCap), DM_OK);
  CHECK_EQ(stCap.bCalled, DM_TRUE);
  CHECK_EQ(stCap.iRc, DM_OK);
  CHECK_EQ(strlen(stCap.stOpen.acSessionHex), 16u);
  CHECK_EQ(strlen(stCap.stOpen.acMasterKeyB64), 44u);
  CHECK(stCap.stOpen.u16VideoPort > 0u);
  CHECK_EQ(g_stEnv.u16LastPushTopic, BF_TOPIC_TOOL_STATE);
  CHECK(NULL != strstr(g_stEnv.acLastPush, "\"kind\":\"remote_desk_state\""));
  snprintf(acSid, sizeof(acSid), "%s", stCap.stOpen.acSessionHex);
  dm_crypto_zero(stCap.stOpen.acMasterKeyB64, sizeof(stCap.stOpen.acMasterKeyB64));

  /* TC-BF652-03: 60s ticket expiry -> IDLE + replay ring populated */
  g_stEnv.i64NowMs += 60001LL;
  bf_svc_remote_on_tick(g_stEnv.i64NowMs);
  CHECK_EQ(bf_svc_remote_sid_is_replayed(acSid), DM_TRUE);
  CHECK(NULL != strstr(g_stEnv.acLastPush, "\"reason\":\"ticket_expired\""));

  /* TC-BF652-04: handshake_ok -> streaming + 4x input_active (<100ms CUA preemption) */
  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf_svc_remote_open_async(&stReq, on_open_cap, &stCap), DM_OK);
  snprintf(acSid, sizeof(acSid), "%s", stCap.stOpen.acSessionHex);
  dm_crypto_zero(stCap.stOpen.acMasterKeyB64, sizeof(stCap.stOpen.acMasterKeyB64));
  {
    char acEv[256];
    int iN = snprintf(acEv, sizeof(acEv), "{\"ev\":\"handshake_ok\",\"sid_hex\":\"%s\"}", acSid);
    g_stEnv.pfEv(acEv, (size_t)iN, g_stEnv.pvEvUser);
    CHECK(NULL != strstr(g_stEnv.acLastPush, "\"state\":\"streaming\""));
    for (uint32 uI = 0u; uI < 4u; uI++)
    {
      uint64 u64T0 = bf_now_mono_ms();
      iN = snprintf(acEv, sizeof(acEv),
                    "{\"ev\":\"input_active\",\"sid_hex\":\"%s\",\"ts_ms\":%lld}", acSid,
                    (long long)g_stEnv.i64NowMs);
      g_stEnv.pfEv(acEv, (size_t)iN, g_stEnv.pvEvUser);
      CHECK((bf_now_mono_ms() - u64T0) < 100u);
    }
    CHECK_EQ(g_stEnv.u32CuaPreemptCount, 4u);
    CHECK_EQ(strcmp(g_stEnv.acCuaBorder, "none"), 0);
  }

  /* TC-BF652-05: 6439 human_exclusive <-> view_only & release_modifiers */
  memset(&stPol, 0, sizeof(stPol));
  snprintf(stPol.acSessionHex, sizeof(stPol.acSessionHex), "%s", acSid);
  stPol.eInputMode = BF_REMOTE_IN_HUMAN_EXCLUSIVE;
  stPol.bAudioDown = DM_TRUE;
  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf_svc_remote_input_policy_set_async(&stPol, on_view_cap, &stCap), DM_OK);
  CHECK_EQ(g_stEnv.bCuaTakeoverPaused, DM_TRUE);

  stPol.eInputMode = BF_REMOTE_IN_VIEW_ONLY;
  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf_svc_remote_input_policy_set_async(&stPol, on_view_cap, &stCap), DM_OK);
  CHECK_EQ(g_stEnv.bCuaTakeoverPaused, DM_FALSE);
  CHECK(NULL != strstr(g_stEnv.acLastCmd, "\"release_modifiers\":true"));

  /* TC-BF652-06: 6412 disconnect_all <100ms */
  {
    uint64 u64T0 = bf_now_mono_ms();
    CHECK_EQ(bf_svc_remote_disconnect_all("policy_disconnect_all"), 1);
    CHECK((bf_now_mono_ms() - u64T0) < 100u);
    CHECK(NULL != strstr(g_stEnv.acLastCmd, "\"send_bye\":true"));
    CHECK(NULL != strstr(g_stEnv.acLastPush, "\"state\":\"disconnected_by_policy\""));
    CHECK_EQ(g_stEnv.bCuaTakeoverPaused, DM_FALSE);
  }
  return 0;
}

static int run_tc_07_to_12(void)
{
  bf_remote_open_req_st stReq1 = make_open_req("ipad-1", DM_FALSE);
  bf_remote_open_req_st stReq2 = make_open_req("mac-2", DM_FALSE);
  bf_remote_display_req_st stDisp;
  cb_capture_st stCap;
  char acSid1[BF_REMOTE_SID_HEX_CAP];
  char acSid2[BF_REMOTE_SID_HEX_CAP];

  /* TC-BF652-07: force_takeover=false -> DM_BUSY; force_takeover=true -> preempts cleanly */
  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf_svc_remote_open_async(&stReq1, on_open_cap, &stCap), DM_OK);
  snprintf(acSid1, sizeof(acSid1), "%s", stCap.stOpen.acSessionHex);
  dm_crypto_zero(stCap.stOpen.acMasterKeyB64, sizeof(stCap.stOpen.acMasterKeyB64));
  CHECK_EQ(bf_svc_remote_open_async(&stReq2, on_open_cap, &stCap), DM_BUSY);

  stReq2.bForceTakeover = DM_TRUE;
  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf_svc_remote_open_async(&stReq2, on_open_cap, &stCap), DM_OK);
  snprintf(acSid2, sizeof(acSid2), "%s", stCap.stOpen.acSessionHex);
  dm_crypto_zero(stCap.stOpen.acMasterKeyB64, sizeof(stCap.stOpen.acMasterKeyB64));
  CHECK(0 != strcmp(acSid1, acSid2));
  CHECK_EQ(bf_svc_remote_sid_is_replayed(acSid1), DM_TRUE);

  /* TC-BF652-08: 6438 display.set bounds & revision */
  memset(&stDisp, 0, sizeof(stDisp));
  snprintf(stDisp.acSessionHex, sizeof(stDisp.acSessionHex), "%s", acSid2);
  stDisp.u32DisplayID = 2u;
  stDisp.u16MaxWidth = 2560u;
  stDisp.u16MaxHeight = 1440u;
  stDisp.u16Fps = 60u;
  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf_svc_remote_display_set_async(&stDisp, on_view_cap, &stCap), DM_OK);
  CHECK_EQ(stCap.iRc, DM_OK);
  CHECK_EQ(stCap.stView.u32DisplayRevision, 1u);

  stDisp.u16MaxWidth = 100u;
  CHECK_EQ(bf_svc_remote_display_set_async(&stDisp, on_view_cap, &stCap), DM_INVALID);
  stDisp.u16MaxWidth = 1920u;
  stDisp.u32DisplayID = 9u;
  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf_svc_remote_display_set_async(&stDisp, on_view_cap, &stCap), DM_OK);
  CHECK_EQ(stCap.iRc, DM_NOT_FOUND);

  /* TC-BF652-09: sidecar crash self-heal (releases CUA lock & broadcasts crashed) */
  {
    bf_remote_input_policy_req_st stPol;
    memset(&stPol, 0, sizeof(stPol));
    snprintf(stPol.acSessionHex, sizeof(stPol.acSessionHex), "%s", acSid2);
    stPol.eInputMode = BF_REMOTE_IN_HUMAN_EXCLUSIVE;
    CHECK_EQ(bf_svc_remote_input_policy_set_async(&stPol, on_view_cap, &stCap), DM_OK);
    CHECK_EQ(g_stEnv.bCuaTakeoverPaused, DM_TRUE);
    bf_remote__mgr_on_sidecar_exit(139, 11);
    CHECK_EQ(g_stEnv.bCuaTakeoverPaused, DM_FALSE);
    CHECK(NULL != strstr(g_stEnv.acLastPush, "\"state\":\"crashed\""));
    memset(&stCap, 0, sizeof(stCap));
    CHECK_EQ(bf_svc_remote_status_get_async(DM_TRUE, on_status_cap, &stCap), DM_OK);
    CHECK_EQ(stCap.stStatus.stSession.bActive, DM_FALSE);
  }

  /* TC-BF652-11: DM_IFACE_SENSITIVE (0x04) red-team gate on 6436 */
  CHECK_EQ(bf_rpc_is_sensitive(BF_RPC_DEV_REMOTE_SESSION_OPEN), DM_TRUE);
  CHECK_EQ(bf__rpc_dispatch_remote_desk(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_SESSION_OPEN, "{}", 2u,
                                        NULL, NULL),
           BF_SEC_E_SENSITIVE_REQUIRED);

  /* TC-BF652-12: 20-cycle open/display/policy/close stress -> 0B leak */
  for (uint32 uI = 0u; uI < 20u; uI++)
  {
    bf_remote_open_req_st stO = make_open_req("stress-dev", DM_TRUE);
    memset(&stCap, 0, sizeof(stCap));
    CHECK_EQ(bf_svc_remote_open_async(&stO, on_open_cap, &stCap), DM_OK);
    CHECK_EQ(stCap.iRc, DM_OK);
    snprintf(acSid1, sizeof(acSid1), "%s", stCap.stOpen.acSessionHex);
    dm_crypto_zero(stCap.stOpen.acMasterKeyB64, sizeof(stCap.stOpen.acMasterKeyB64));
    memset(&stCap, 0, sizeof(stCap));
    CHECK_EQ(bf_svc_remote_close_async(DM_ROLE_MOBILE, acSid1, "stress-dev", "loop", on_close_cap,
                                       &stCap),
             DM_OK);
    CHECK_EQ(stCap.iRc, DM_OK);
  }
  return 0;
}

static void real_on_cua_input(dm_in int64 i64NowMs, dm_in const char *pcReason)
{
  g_stEnv.iLastRealCuaRc =
      bf_biz_tool_cua_on_human_input(i64NowMs, (NULL != pcReason) ? pcReason : "afar_remote");
}

static int run_tc_13_real_cua_and_policy_rollback(void)
{
  bf_remote_open_req_st stReq = make_open_req("cua-real-viewer", DM_TRUE);
  bf_remote_input_policy_req_st stPol;
  bf_remote_biz_hooks_st stRealH;
  bf_tool_cua_action_req_st stAct;
  bf_cua_lease_st stL;
  cb_capture_st stCap;
  char acSid[BF_REMOTE_SID_HEX_CAP];
  char acEv[256];
  int iN = 0;

  /* 1) Guard stSess mutation when bf_remote__ipc_send_input_policy fails */
  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf_svc_remote_open_async(&stReq, on_open_cap, &stCap), DM_OK);
  snprintf(acSid, sizeof(acSid), "%s", stCap.stOpen.acSessionHex);
  dm_crypto_zero(stCap.stOpen.acMasterKeyB64, sizeof(stCap.stOpen.acMasterKeyB64));
  memset(&stPol, 0, sizeof(stPol));
  snprintf(stPol.acSessionHex, sizeof(stPol.acSessionHex), "%s", acSid);
  stPol.eInputMode = BF_REMOTE_IN_HUMAN_EXCLUSIVE;
  stPol.bAudioDown = DM_FALSE;
  stPol.bAudioUp = DM_TRUE;
  g_stEnv.bFailNextSend = DM_TRUE;
  CHECK_EQ(bf_svc_remote_input_policy_set_async(&stPol, on_view_cap, &stCap), DM_IO);
  CHECK_EQ(g_stRemoteMgr.stSess.eInputMode, BF_REMOTE_IN_SHARED_YIELD);
  CHECK_EQ(g_stRemoteMgr.stSess.bAudioDown, DM_TRUE);
  CHECK_EQ(g_stRemoteMgr.stSess.bAudioUp, DM_FALSE);

  /* 2) Real bf_biz_tool_cua_on_human_input 3s -> 6s -> 12s -> >3 HUMAN_PREEMPTED_EXIT (-206006) */
  bf_biz_tool_cua_set_retry_base_sec(3u);
  (void)bf_biz_tool_cua_lease_release(DM_ROLE_UI, DM_TRUE, 0);
  memset(&stAct, 0, sizeof(stAct));
  stAct.i64ProjID = 42;
  stAct.i64BotID = 93688;
  stAct.i64TurnID = 652;
  stAct.pcAction = "shot";
  stAct.pcChannelKind = "local";
  stAct.pcControlMode = "foreground";
  stAct.i64NowMs = 500000LL;
  stAct.i64HumanIdleMs = 5000LL;
  CHECK_EQ(bf_biz_tool_cua_action_db(NULL, &stAct, NULL), DM_OK);
  CHECK_EQ(bf_biz_tool_cua_lease_status(500000LL, &stL), DM_OK);
  CHECK_EQ(strcmp(stL.acBorderState, "active"), 0);

  stRealH = g_stRemoteMgr.stHooks;
  stRealH.pfOnCuaHumanInput = real_on_cua_input;
  bf_svc_remote_set_hooks(&stRealH);

  g_stEnv.i64NowMs = 501000LL;
  iN = snprintf(acEv, sizeof(acEv), "{\"ev\":\"handshake_ok\",\"sid_hex\":\"%s\"}", acSid);
  g_stEnv.pfEv(acEv, (size_t)iN, g_stEnv.pvEvUser);

  /* #1 at 501000ms -> paused_human + 3000ms */
  iN = snprintf(acEv, sizeof(acEv), "{\"ev\":\"input_active\",\"sid_hex\":\"%s\",\"ts_ms\":501000}",
                acSid);
  g_stEnv.pfEv(acEv, (size_t)iN, g_stEnv.pvEvUser);
  CHECK_EQ(g_stEnv.iLastRealCuaRc, BF_TOOL_E_TAKEOVER_ACTIVE);
  CHECK_EQ(bf_biz_tool_cua_lease_status(501000LL, &stL), DM_OK);
  CHECK_EQ(strcmp(stL.acBorderState, "paused_human"), 0);
  CHECK_EQ(stL.u32PreemptCount, 1u);
  CHECK_EQ(stL.i64NextRetryAtMs, 504000LL);

  /* #2 at 504000ms -> +6000ms (510000ms) */
  g_stEnv.i64NowMs = 504000LL;
  iN = snprintf(acEv, sizeof(acEv), "{\"ev\":\"input_active\",\"sid_hex\":\"%s\",\"ts_ms\":504000}",
                acSid);
  g_stEnv.pfEv(acEv, (size_t)iN, g_stEnv.pvEvUser);
  CHECK_EQ(g_stEnv.iLastRealCuaRc, BF_TOOL_E_TAKEOVER_ACTIVE);
  CHECK_EQ(bf_biz_tool_cua_lease_status(504000LL, &stL), DM_OK);
  CHECK_EQ(stL.u32PreemptCount, 2u);
  CHECK_EQ(stL.i64NextRetryAtMs, 510000LL);

  /* #3 at 510000ms -> +12000ms (522000ms) */
  g_stEnv.i64NowMs = 510000LL;
  iN = snprintf(acEv, sizeof(acEv), "{\"ev\":\"input_active\",\"sid_hex\":\"%s\",\"ts_ms\":510000}",
                acSid);
  g_stEnv.pfEv(acEv, (size_t)iN, g_stEnv.pvEvUser);
  CHECK_EQ(g_stEnv.iLastRealCuaRc, BF_TOOL_E_TAKEOVER_ACTIVE);
  CHECK_EQ(bf_biz_tool_cua_lease_status(510000LL, &stL), DM_OK);
  CHECK_EQ(stL.u32PreemptCount, 3u);
  CHECK_EQ(stL.i64NextRetryAtMs, 522000LL);

  /* #4 at 522000ms (>3) -> HUMAN_PREEMPTED_EXIT (-206006), bHeld=false, border="none" */
  g_stEnv.i64NowMs = 522000LL;
  iN = snprintf(acEv, sizeof(acEv), "{\"ev\":\"input_active\",\"sid_hex\":\"%s\",\"ts_ms\":522000}",
                acSid);
  g_stEnv.pfEv(acEv, (size_t)iN, g_stEnv.pvEvUser);
  CHECK_EQ(g_stEnv.iLastRealCuaRc, BF_TOOL_E_HUMAN_PREEMPTED_EXIT);
  CHECK_EQ(bf_biz_tool_cua_lease_status(522000LL, &stL), DM_OK);
  CHECK_EQ(stL.bHeld, DM_FALSE);
  CHECK_EQ(stL.bAutoExited, DM_TRUE);
  CHECK_EQ(strcmp(stL.acBorderState, "none"), 0);

  memset(&stCap, 0, sizeof(stCap));
  CHECK_EQ(bf_svc_remote_close_async(DM_ROLE_UI, acSid, "", "done", on_close_cap, &stCap), DM_OK);
  (void)bf_biz_tool_cua_lease_release(DM_ROLE_UI, DM_TRUE, 0);
  return 0;
}

typedef struct rx_cap
{
  char acLine[6000];
  size_t uLen;
  uint32 u32Count;
} rx_cap_st;

static void on_rx_grow_cap(dm_in const char *pcLine, dm_in size_t uLen, dm_io void *pvUser)
{
  rx_cap_st *pstC = (rx_cap_st *)pvUser;
  size_t uCopy = (uLen < (sizeof(pstC->acLine) - 1u)) ? uLen : (sizeof(pstC->acLine) - 1u);
  memcpy(pstC->acLine, pcLine, uCopy);
  pstC->acLine[uCopy] = '\0';
  pstC->uLen = uLen;
  pstC->u32Count++;
}

static void on_rx_reentrant_stop(dm_in const char *pcLine, dm_in size_t uLen, dm_io void *pvUser)
{
  uint32 *pu32Hits = (uint32 *)pvUser;
  (void)pcLine;
  (void)uLen;
  (*pu32Hits)++;
  bf_remote__sidecar_reset_default_state();
}

typedef struct rpc_resp_cap
{
  int iRc;
  char acBody[1024];
} rpc_resp_cap_st;

static void on_rpc_resp(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                        dm_io void *pvUser)
{
  rpc_resp_cap_st *pstC = (rpc_resp_cap_st *)pvUser;
  size_t uCopy = (uLen < (sizeof(pstC->acBody) - 1u)) ? uLen : (sizeof(pstC->acBody) - 1u);
  pstC->iRc = iRc;
  if (NULL != pcJson)
    memcpy(pstC->acBody, pcJson, uCopy);
  pstC->acBody[uCopy] = '\0';
}

static int run_tc_14_qa_r1_to_r5_negatives(void)
{
  /* R-1a: >4096B RX line growth preserves prefix bytes across realloc */
  {
    uint8 auP1[2500];
    uint8 auP2[2501];
    rx_cap_st stRx;
    memset(&stRx, 0, sizeof(stRx));
    memset(auP1, 'A', sizeof(auP1));
    memset(auP2, 'B', 2500u);
    auP2[2500] = '\n';
    bf_remote__sidecar_reset_default_state();
    bf_remote__sidecar_rx_feed(auP1, (uint32)sizeof(auP1), on_rx_grow_cap, &stRx);
    CHECK_EQ(stRx.u32Count, 0u);
    bf_remote__sidecar_rx_feed(auP2, (uint32)sizeof(auP2), on_rx_grow_cap, &stRx);
    CHECK_EQ(stRx.u32Count, 1u);
    CHECK_EQ(stRx.uLen, 5000u);
    CHECK_EQ(stRx.acLine[0], 'A');
    CHECK_EQ(stRx.acLine[2499], 'A');
    CHECK_EQ(stRx.acLine[2500], 'B');
    CHECK_EQ(stRx.acLine[4999], 'B');
    bf_remote__sidecar_reset_default_state();
  }

  /* R-1b: re-entrant free/stop inside pfEv on multi-line chunk -> 0 crash / 0 underflow */
  {
    static const char s_acMulti[] = "{\"ev\":\"closed\"}\n{\"ev\":\"stats\"}\n";
    uint32 u32Hits = 0u;
    bf_remote__sidecar_rx_feed((const uint8 *)s_acMulti, (uint32)(sizeof(s_acMulti) - 1u),
                               on_rx_reentrant_stop, &u32Hits);
    CHECK_EQ(u32Hits, 1u);
  }

  /* R-2 & P2-b: tampered SHA-256 & unsigned macOS binary fail-closed BEFORE spawn/master_key */
  {
    char acTmp[256];
    char acCurDir[384];
    char acBin[448];
    char acShaPath[448];
    char acErr[128];
    char acGoodSha[DM_SHA256_HEX_SIZE];
    uint8 auDig[DM_SHA256_DIGEST_SIZE];
    bf_remote_open_req_st stReq = make_open_req("r2-viewer", DM_TRUE);
    cb_capture_st stCap;
    const char *pcPayload = "#!/bin/sh\necho fake\n";

    snprintf(acTmp, sizeof(acTmp), "bf_r2_sec_tmp_%llu", (unsigned long long)dm_os_getpid());
    snprintf(acCurDir, sizeof(acCurDir), "%s/sidecars/afar-host/current", acTmp);
    snprintf(acBin, sizeof(acBin), "%s/afar-host", acCurDir);
    snprintf(acShaPath, sizeof(acShaPath), "%s/sidecars/afar-host/current.sha256", acTmp);
    (void)dm_fs_rm_rf(acTmp);
    CHECK_EQ(dm_fs_mkdir_p(acCurDir, 0755), DM_OK);
    CHECK_EQ(dm_fs_write_atomic(acBin, pcPayload, strlen(pcPayload), 0755), DM_OK);
    CHECK_EQ(bf_remote__file_exists_reg(acCurDir), DM_FALSE); /* P2-b: directory rejected */
    CHECK_EQ(bf_remote__file_exists_reg(acBin), DM_TRUE);
    CHECK_EQ(
        bf_remote__verify_file_sha256(
            acBin, "0000000000000000000000000000000000000000000000000000000000000000", NULL, 0u),
        DM_FALSE);

    /* Tampered SHA-256 -> worker verify rejects DM_PERM before spawn & before master_key_b64 */
    CHECK_EQ(dm_fs_write_atomic(acShaPath,
                                "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff",
                                64u, 0644),
             DM_OK);
    CHECK_EQ(dm_os_setenv("BOTFLOW_DATA_DIR", acTmp), 0);
    (void)dm_os_unsetenv("BOTFLOW_AFAR_HOST_BIN");
    bf_remote__sidecar_register_default();
    memset(&stCap, 0, sizeof(stCap));
    CHECK_EQ(bf_svc_remote_open_async(&stReq, on_open_cap, &stCap), DM_OK);
    while (DM_FALSE == stCap.bCalled)
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    CHECK_EQ(stCap.iRc, DM_PERM);
    CHECK_EQ(g_stRemoteMgr.stSess.bActive, DM_FALSE);

    /* Matching SHA-256 on unsigned file on macOS -> worker codesign rejects fail-closed */
    CHECK_EQ(dm_sha256_file(acBin, auDig), DM_OK);
    CHECK_EQ(dm_sha256_to_hex(auDig, acGoodSha, sizeof(acGoodSha)), DM_OK);
    CHECK_EQ(dm_fs_write_atomic(acShaPath, acGoodSha, 64u, 0644), DM_OK);
    if (0 == strcmp(dm_os_platform_tag(), "macos"))
    {
      memset(&stCap, 0, sizeof(stCap));
      CHECK_EQ(bf_svc_remote_open_async(&stReq, on_open_cap, &stCap), DM_OK);
      while (DM_FALSE == stCap.bCalled)
        (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
      CHECK_EQ(stCap.iRc, DM_PERM);
      CHECK_EQ(g_stRemoteMgr.stSess.bActive, DM_FALSE);
    }
    (void)acErr;
    (void)dm_os_unsetenv("BOTFLOW_DATA_DIR");
    (void)dm_fs_rm_rf(acTmp);
    teardown_env();
    setup_env();
  }
  return 0;
}

static int run_tc_15_auth_and_cua_negatives(void)
{
  /* R-3 (PEER re-proxy loop, 6437 viewer mismatch, bounds before force_takeover) + R-5 + P2-a */
  {
    bf_remote_open_req_st stReq = make_open_req("owner-dev-1", DM_TRUE);
    bf_remote_open_req_st stBad = make_open_req("attacker-dev-2", DM_TRUE);
    cb_capture_st stCap;
    rpc_resp_cap_st stRpc;
    char acSid[BF_REMOTE_SID_HEX_CAP];
    char acJson[256];

    /* R-3a: DM_ROLE_PEER re-proxy loop rejected fail-closed */
    {
      const char *pcPeerReq = "{\"target_device_id\":\"remote-peer-b\"}";
      memset(&stRpc, 0, sizeof(stRpc));
      CHECK_EQ(bf__rpc_dispatch_remote_desk(DM_ROLE_PEER, 0u, BF_RPC_DEV_REMOTE_STATUS, pcPeerReq,
                                            strlen(pcPeerReq), on_rpc_resp, &stRpc),
               DM_PERM);
    }
    /* R-3b pre-proxy: MOBILE close with empty sid and empty viewer_device_id rejected */
    CHECK_EQ(bf__rpc_dispatch_remote_desk(DM_ROLE_MOBILE, 0u, BF_RPC_DEV_REMOTE_SESSION_CLOSE, "{}",
                                          2u, on_rpc_resp, &stRpc),
             DM_PERM);

    memset(&stCap, 0, sizeof(stCap));
    CHECK_EQ(bf_svc_remote_open_async(&stReq, on_open_cap, &stCap), DM_OK);
    snprintf(acSid, sizeof(acSid), "%s", stCap.stOpen.acSessionHex);
    dm_crypto_zero(stCap.stOpen.acMasterKeyB64, sizeof(stCap.stOpen.acMasterKeyB64));

    /* R-3c: invalid bounds + force_takeover=true -> DM_INVALID AND active session preserved */
    stBad.u16MaxWidth = 100u;
    CHECK_EQ(bf_svc_remote_open_async(&stBad, on_open_cap, &stCap), DM_INVALID);
    CHECK_EQ(g_stRemoteMgr.stSess.bActive, DM_TRUE);
    CHECK_EQ(strcmp(g_stRemoteMgr.stSess.acSessionHex, acSid), 0);

    /* R-3b target: mismatched non-empty viewer_device_id rejected DM_PERM even when sid matches */
    CHECK_EQ(bf_svc_remote_close_async(DM_ROLE_UI, acSid, "wrong-viewer", "hijack", on_close_cap,
                                       &stCap),
             DM_PERM);
    CHECK_EQ(g_stRemoteMgr.stSess.bActive, DM_TRUE);

    /* R-5: pfOnCuaHumanInput called BEFORE pfSetCuaTakeoverPaused(DM_TRUE) + live 6439 status */
    g_stEnv.u32CuaOrderSeq = 0u;
    g_stEnv.u32CuaInputOrder = 0u;
    g_stEnv.u32CuaPauseOrder = 0u;
    snprintf(acJson, sizeof(acJson),
             "{\"session_id\":\"%s\",\"input_mode\":\"human_exclusive\",\"audio_down\":true}",
             acSid);
    memset(&stRpc, 0, sizeof(stRpc));
    CHECK_EQ(bf__rpc_dispatch_remote_desk(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_INPUT_POLICY, acJson,
                                          strlen(acJson), on_rpc_resp, &stRpc),
             DM_OK);
    CHECK(g_stEnv.u32CuaInputOrder > 0u);
    CHECK(g_stEnv.u32CuaPauseOrder > g_stEnv.u32CuaInputOrder);
    CHECK(NULL != strstr(stRpc.acBody, "\"cua_border_state\":\"paused_human\""));

    /* P2-a: 6437 close-by-"" echoes resolved session_id */
    memset(&stRpc, 0, sizeof(stRpc));
    CHECK_EQ(bf__rpc_dispatch_remote_desk(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_SESSION_CLOSE,
                                          "{\"session_id\":\"\"}", 17u, on_rpc_resp, &stRpc),
             DM_OK);
    snprintf(acJson, sizeof(acJson), "\"session_id\":\"%s\"", acSid);
    CHECK(NULL != strstr(stRpc.acBody, acJson));
  }
  return 0;
}

static int run_tc_16_s5b_env_and_shutdown_drain(void)
{
  /* P0: safe session env allowlist preserves DISPLAY/WAYLAND_DISPLAY/XDG_RUNTIME_DIR & strips auth
   */
  {
    char *apcEnv[32];
    size_t uCnt = 0u;
    size_t uI = 0u;
    bool_t bGotDisplay = DM_FALSE;
    bool_t bGotWayland = DM_FALSE;
    bool_t bGotXdg = DM_FALSE;
    bool_t bGotSecret = DM_FALSE;

    (void)dm_os_setenv("DISPLAY", ":99");
    (void)dm_os_setenv("WAYLAND_DISPLAY", "wayland-s5b-test");
    (void)dm_os_setenv("XDG_RUNTIME_DIR", "/tmp/s5b_xdg_runtime_test");
    (void)dm_os_setenv("BOTFLOW_LOCAL_AUTH", "secret-token-must-never-leak");
    uCnt = bf_remote__env_build_safe(apcEnv, sizeof(apcEnv) / sizeof(apcEnv[0]));
    CHECK(uCnt >= 3u);
    CHECK(NULL == apcEnv[uCnt]);
    for (uI = 0u; uI < uCnt; uI++)
    {
      if (0 == strcmp(apcEnv[uI], "DISPLAY=:99"))
        bGotDisplay = DM_TRUE;
      if (0 == strcmp(apcEnv[uI], "WAYLAND_DISPLAY=wayland-s5b-test"))
        bGotWayland = DM_TRUE;
      if (0 == strcmp(apcEnv[uI], "XDG_RUNTIME_DIR=/tmp/s5b_xdg_runtime_test"))
        bGotXdg = DM_TRUE;
      if (0 == strncmp(apcEnv[uI], "BOTFLOW_LOCAL_AUTH=", 19u))
        bGotSecret = DM_TRUE;
    }
    bf_remote__env_free_safe(apcEnv, uCnt);
    (void)dm_os_unsetenv("BOTFLOW_LOCAL_AUTH");
    CHECK_EQ(bGotDisplay, DM_TRUE);
    CHECK_EQ(bGotWayland, DM_TRUE);
    CHECK_EQ(bGotXdg, DM_TRUE);
    CHECK_EQ(bGotSecret, DM_FALSE);
  }
  /* P1: warm real sidecar child drains cleanly in bf_svc_remote_shutdown -> pstProc==NULL, 0B leak
   */
  {
    char acSelf[512];
    size_t uSelfSz = sizeof(acSelf);

    CHECK_EQ(dm_exepath(acSelf, &uSelfSz), 0);
    bf_svc_remote_shutdown();
    CHECK_EQ(bf_svc_remote_init(), DM_OK);
    CHECK_EQ(bf_remote__sidecar_spawn_verified(acSelf, "0.6.0", NULL, NULL), DM_OK);
    CHECK_EQ(bf_remote__sidecar_has_proc(), DM_TRUE);
    bf_svc_remote_shutdown();
    CHECK_EQ(bf_remote__sidecar_has_proc(), DM_FALSE);
    CHECK_EQ(bf_svc_remote_init(), DM_OK);
  }
  return 0;
}

int main(int argc, char **argv)
{
  size_t uLeaked = 0u;
  int iRc = 0;

  /* Self-spawn dummy child mode for P1 warm-sidecar shutdown drain regression (zero OS macros) */
  if ((argc > 1) && (0 == strcmp(argv[1], "--botflow-stdio")))
  {
    while (EOF != getchar())
    {
    }
    return 0;
  }

  dm_mem_tag_init();
  dm_set_loop_thread();
  setup_env();
  iRc = run_tc_01_to_06();
  if (0 == iRc)
  {
    iRc = run_tc_07_to_12();
  }
  if (0 == iRc)
  {
    iRc = run_tc_13_real_cua_and_policy_rollback();
  }
  if (0 == iRc)
  {
    iRc = run_tc_14_qa_r1_to_r5_negatives();
  }
  if (0 == iRc)
  {
    iRc = run_tc_15_auth_and_cua_negatives();
  }
  if (0 == iRc)
  {
    iRc = run_tc_16_s5b_env_and_shutdown_drain();
  }
  teardown_env();
  (void)dm_loop_close(dm_default_loop());

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", uLeaked);
    return 1;
  }
  if (0 == iRc)
  {
    printf("[PASS] test_bf652_remote_desk_ctrl (TC-BF652-01..16 ALL PASS, 0B leaked)\n");
  }
  return iRc;
}
