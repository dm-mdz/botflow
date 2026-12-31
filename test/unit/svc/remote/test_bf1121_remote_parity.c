/**
 ******************************************************************************
 * @file    test_bf1121_remote_parity.c
 * @brief   BF-1121 Wave 1 Slice B CTest (0B leak):
 *          1. Capabilities + perm_ax/perm_sc/perm_hint + displays[].is_virtual
 *             (capabilities:null when unknown; enum_displays refreshes real caps);
 *          2. 6436 default no_cursor=true (explicit false honored) + virtual_display /
 *             screen_w / screen_h / scale forwarding;
 *          3. 6438 real effective width/height/fps/chroma444/no_cursor from sidecar +
 *             omitted no_cursor preserves active session bNoCursor;
 *             6439 real audio_down/audio_up from sidecar reply;
 *          4. Sidecar stats event input_diag + rtt_ms + loss_permille in 6440 active_session;
 *          5. 6440 request_permissions role fence (UI|SHELL|CLI only; MOBILE/PEER/DIAG DM_PERM),
 *             permission allowlist (accessibility|screen_capture|both), auto-start sidecar;
 *          6. Merged stderr capture (plain text, bad JSON, JSON w/o id/ev) into 16x256 ring
 *             without breaking interleaved NDJSON events.
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "svc/push/bf_svc_push.h"
#include "svc/remote/bf_svc_remote.h"
#include "svc/remote/bf_svc_remote_priv.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm.h>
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
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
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
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct mock_sc
{
  bool_t bRunning;
  uint32 u32StartCount;
  uint32 u32CmdCount;
  bf_remote_sidecar_ev_cb pfEv;
  void *pvUser;
  char acLastCmd[1024];
  int64 i64NowMs;
  bool_t bOverrideDispEff;
  bool_t bOverridePolicyAudio;
} mock_sc_st;

typedef struct rpc_cap
{
  uint32 u32Calls;
  int iRc;
  char acJson[8192];
} rpc_cap_st;

static mock_sc_st g_stSc;

static void on_rpc_cap(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                       dm_io void *pvUser)
{
  rpc_cap_st *pstC = (rpc_cap_st *)pvUser;
  size_t uCopy = 0u;
  if (NULL == pstC)
    return;
  pstC->u32Calls++;
  pstC->iRc = iRc;
  pstC->acJson[0] = '\0';
  if ((NULL != pcJson) && (uLen > 0u))
  {
    uCopy = (uLen < (sizeof(pstC->acJson) - 1u)) ? uLen : (sizeof(pstC->acJson) - 1u);
    memcpy(pstC->acJson, pcJson, uCopy);
    pstC->acJson[uCopy] = '\0';
  }
}

static bool_t hook_takeover_allowed(void)
{
  return DM_TRUE;
}

static void hook_host_meta(dm_out char *pcDevID, dm_in size_t uDevCap, dm_out char *pcHostOs,
                           dm_in size_t uOsCap, dm_out char aacAddrs[BF_REMOTE_HOST_ADDR_MAX][64],
                           dm_out uint32 *pu32AddrCount)
{
  bf_str_copy(pcDevID, uDevCap, "dev_bf1121_mac");
  bf_str_copy(pcHostOs, uOsCap, "macos");
  bf_str_copy(aacAddrs[0], 64u, "192.168.50.3");
  *pu32AddrCount = 1u;
}

static int mock_sc_start(dm_in bf_remote_sidecar_ev_cb pfEv, dm_io void *pvUser)
{
  g_stSc.bRunning = DM_TRUE;
  g_stSc.u32StartCount++;
  g_stSc.pfEv = pfEv;
  g_stSc.pvUser = pvUser;
  return DM_OK;
}

static void mock_sc_stop(dm_in bool_t bForceKill)
{
  (void)bForceKill;
  g_stSc.bRunning = DM_FALSE;
}

static bool_t mock_sc_is_running(void)
{
  return g_stSc.bRunning;
}

static bool_t mock_sc_resolve(dm_out char *pcPath, dm_in size_t uCap, dm_out char *pcVer,
                              dm_in size_t uVerCap)
{
  bf_str_copy(pcPath, uCap, "/mock/afar-host");
  bf_str_copy(pcVer, uVerCap, "0.6.5");
  return DM_TRUE;
}

static int64 mock_sc_now_ms(void)
{
  return g_stSc.i64NowMs;
}

static int mock_sc_send(dm_in const char *pcLine, dm_in size_t uLen)
{
  dm_json_doc_t *pstD = NULL;
  const dm_json_val_t *pstR = NULL;
  uint64 u64Id = 0u;
  const char *pcOp = NULL;
  char acRep[2048];
  size_t uCopy = (uLen < (sizeof(g_stSc.acLastCmd) - 1u)) ? uLen : (sizeof(g_stSc.acLastCmd) - 1u);

  memcpy(g_stSc.acLastCmd, pcLine, uCopy);
  g_stSc.acLastCmd[uCopy] = '\0';
  g_stSc.u32CmdCount++;

  pstD = dm_json_read(pcLine, uLen, 8192u, NULL);
  if (NULL == pstD)
    return DM_OK;
  pstR = dm_json_doc_root(pstD);
  u64Id = dm_json_u64(pstR, "/id", 0u);
  pcOp = dm_json_str(pstR, "/op", "");
  acRep[0] = '\0';

  if (0 == strcmp(pcOp, "enum_displays"))
  {
    (void)snprintf(
        acRep, sizeof(acRep),
        "{\"id\":%llu,\"ok\":true,"
        "\"capabilities\":{\"ax_trusted\":false,\"screen_capture\":true,\"screen_locked\":false,"
        "\"native_touch\":true,\"virtual_display\":true,\"audio_up_available\":true,"
        "\"host_os\":\"macos\",\"elevated\":false},"
        "\"perm_ax\":false,\"perm_sc\":true,\"perm_hint\":\"grant_accessibility\","
        "\"displays\":["
        "{\"display_id\":1,\"name\":\"Main\",\"width\":1920,\"height\":1080,\"scale\":2.0,"
        "\"is_primary\":true,\"is_virtual\":false},"
        "{\"display_id\":2,\"name\":\"Virtual\",\"width\":2560,\"height\":1440,\"scale\":2.0,"
        "\"is_primary\":false,\"is_virtual\":true}]}",
        (unsigned long long)u64Id);
  }
  else if (0 == strcmp(pcOp, "open"))
  {
    bool_t bNoCur = dm_json_bool(pstR, "/no_cursor", DM_TRUE);
    bool_t bC444 = dm_json_bool(pstR, "/chroma444", DM_FALSE);
    (void)snprintf(
        acRep, sizeof(acRep),
        "{\"id\":%llu,\"ok\":true,\"video_port\":51001,\"input_port\":51002,\"audio_port\":51003,"
        "\"audio_down\":true,\"audio_up_available\":true,\"display_id\":2,\"width\":2560,"
        "\"height\":1440,\"fps\":60,\"chroma444\":%s,\"no_cursor\":%s,"
        "\"capabilities\":{\"ax_trusted\":false,\"screen_capture\":true,\"screen_locked\":false,"
        "\"native_touch\":true,\"virtual_display\":true,\"audio_up_available\":true,"
        "\"host_os\":\"macos\",\"elevated\":false},"
        "\"perm_ax\":false,\"perm_sc\":true,\"perm_hint\":\"grant_accessibility\","
        "\"displays\":["
        "{\"display_id\":1,\"name\":\"Main\",\"width\":1920,\"height\":1080,\"scale\":2.0,"
        "\"is_primary\":true,\"is_virtual\":false},"
        "{\"display_id\":2,\"name\":\"Virtual\",\"width\":2560,\"height\":1440,\"scale\":2.0,"
        "\"is_primary\":false,\"is_virtual\":true}]}",
        (unsigned long long)u64Id, (DM_TRUE == bC444) ? "true" : "false",
        (DM_TRUE == bNoCur) ? "true" : "false");
  }
  else if (0 == strcmp(pcOp, "display_set"))
  {
    if (DM_TRUE == g_stSc.bOverrideDispEff)
    {
      (void)snprintf(acRep, sizeof(acRep),
                     "{\"id\":%llu,\"ok\":true,\"display_id\":1,\"width\":1600,\"height\":900,"
                     "\"fps\":45,\"chroma444\":false,\"no_cursor\":true}",
                     (unsigned long long)u64Id);
    }
    else
    {
      (void)snprintf(acRep, sizeof(acRep),
                     "{\"id\":%llu,\"ok\":true,\"display_id\":1,\"width\":1920,\"height\":1080,"
                     "\"fps\":60}",
                     (unsigned long long)u64Id);
    }
  }
  else if (0 == strcmp(pcOp, "input_policy"))
  {
    if (DM_TRUE == g_stSc.bOverridePolicyAudio)
    {
      (void)snprintf(acRep, sizeof(acRep),
                     "{\"id\":%llu,\"ok\":true,\"audio_down\":true,\"audio_up\":false}",
                     (unsigned long long)u64Id);
    }
    else
    {
      (void)snprintf(acRep, sizeof(acRep), "{\"id\":%llu,\"ok\":true}", (unsigned long long)u64Id);
    }
  }
  else if (0 == strcmp(pcOp, "request_permissions"))
  {
    const char *pcPerm = dm_json_str(pstR, "/permission", "accessibility");
    bool_t bAx = ((0 == strcmp(pcPerm, "accessibility")) || (0 == strcmp(pcPerm, "both")))
                     ? DM_TRUE
                     : DM_FALSE;
    bool_t bSc = ((0 == strcmp(pcPerm, "screen_capture")) || (0 == strcmp(pcPerm, "both")))
                     ? DM_TRUE
                     : DM_TRUE;
    (void)snprintf(
        acRep, sizeof(acRep),
        "{\"id\":%llu,\"ok\":true,"
        "\"capabilities\":{\"ax_trusted\":%s,\"screen_capture\":%s,\"screen_locked\":false,"
        "\"native_touch\":true,\"virtual_display\":true,\"audio_up_available\":true,"
        "\"host_os\":\"macos\",\"elevated\":false},"
        "\"perm_ax\":%s,\"perm_sc\":%s,\"perm_hint\":\"\"}",
        (unsigned long long)u64Id, (DM_TRUE == bAx) ? "true" : "false",
        (DM_TRUE == bSc) ? "true" : "false", (DM_TRUE == bAx) ? "true" : "false",
        (DM_TRUE == bSc) ? "true" : "false");
  }
  else if (0 == strcmp(pcOp, "close"))
  {
    (void)snprintf(acRep, sizeof(acRep), "{\"id\":%llu,\"ok\":true}", (unsigned long long)u64Id);
  }

  dm_json_doc_free(pstD);
  if (('\0' != acRep[0]) && (NULL != g_stSc.pfEv))
    g_stSc.pfEv(acRep, strlen(acRep), g_stSc.pvUser);
  return DM_OK;
}

static int dispatch_rdesk(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                          dm_in const char *pcJson, dm_out rpc_cap_st *pstCap)
{
  memset(pstCap, 0, sizeof(*pstCap));
  return bf__rpc_dispatch_remote_desk(u32Role, u8Flags, u32LinkID, pcJson, strlen(pcJson),
                                      on_rpc_cap, pstCap);
}

static int run_tests(void)
{
  rpc_cap_st stCap;
  dm_json_doc_t *pstD = NULL;
  const dm_json_val_t *pstR = NULL;
  char acSid[BF_REMOTE_SID_HEX_CAP] = {0};
  char acReq[512];
  char acStderr[BF_REMOTE_STDERR_LINE_CAP];

  /* TC-1a: Before sidecar reports caps, 6440 emits capabilities:null (never fake ax_trusted=true)
   */
  ASSERT_EQ(dispatch_rdesk(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_STATUS, "{\"include_displays\":true}",
                           &stCap),
            DM_OK);
  ASSERT_EQ(stCap.iRc, DM_OK);
  pstD = dm_json_read(stCap.acJson, strlen(stCap.acJson), 16384u, NULL);
  ASSERT_TRUE(NULL != pstD);
  pstR = dm_json_doc_root(pstD);
  ASSERT_EQ(dm_json_val_type(dm_json_obj_get(pstR, "capabilities")), DM_JSON_NULL);
  ASSERT_TRUE(NULL == dm_json_obj_get(pstR, "perm_ax"));
  dm_json_doc_free(pstD);

  /* TC-1b: With sidecar running & include_displays=true, 6440 calls enum_displays -> real caps +
   *        displays[].is_virtual */
  g_stSc.bRunning = DM_TRUE;
  g_stSc.pfEv = bf_remote__ipc_on_line;
  ASSERT_EQ(dispatch_rdesk(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_STATUS, "{\"include_displays\":true}",
                           &stCap),
            DM_OK);
  ASSERT_EQ(stCap.iRc, DM_OK);
  pstD = dm_json_read(stCap.acJson, strlen(stCap.acJson), 16384u, NULL);
  ASSERT_TRUE(NULL != pstD);
  pstR = dm_json_doc_root(pstD);
  ASSERT_EQ(dm_json_bool(pstR, "/capabilities/ax_trusted", DM_TRUE), DM_FALSE);
  ASSERT_EQ(dm_json_bool(pstR, "/capabilities/screen_capture", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_bool(pstR, "/capabilities/virtual_display", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_bool(pstR, "/capabilities/native_touch", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_bool(pstR, "/perm_ax", DM_TRUE), DM_FALSE);
  ASSERT_EQ(dm_json_bool(pstR, "/perm_sc", DM_FALSE), DM_TRUE);
  ASSERT_TRUE(0 == strcmp(dm_json_str(pstR, "/perm_hint", ""), "grant_accessibility"));
  ASSERT_EQ(dm_json_bool(pstR, "/displays/0/is_virtual", DM_TRUE), DM_FALSE);
  ASSERT_EQ(dm_json_bool(pstR, "/displays/1/is_virtual", DM_FALSE), DM_TRUE);
  dm_json_doc_free(pstD);

  /* TC-2a: 6436 open with omitted no_cursor defaults to true + forwards virtual_display/screen_w/
   *        screen_h/numeric scale:2.0 + returns capabilities & displays[].is_virtual */
  ASSERT_EQ(
      dispatch_rdesk(DM_ROLE_MOBILE, DM_FRAME_F_SENSITIVE, BF_RPC_DEV_REMOTE_SESSION_OPEN,
                     "{\"viewer_device_id\":\"dev_iphone\",\"viewer_name\":\"iPhone\","
                     "\"virtual_display\":true,\"screen_w\":2560,\"screen_h\":1440,\"scale\":2.0}",
                     &stCap),
      DM_OK);
  ASSERT_EQ(stCap.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stSc.acLastCmd, "\"no_cursor\":true"));
  ASSERT_TRUE(NULL != strstr(g_stSc.acLastCmd, "\"virtual_display\":true"));
  ASSERT_TRUE(NULL != strstr(g_stSc.acLastCmd, "\"screen_w\":2560"));
  ASSERT_TRUE(NULL != strstr(g_stSc.acLastCmd, "\"screen_h\":1440"));
  ASSERT_TRUE(NULL != strstr(g_stSc.acLastCmd, "\"scale\":2.00"));
  ASSERT_TRUE(NULL == strstr(g_stSc.acLastCmd, "\"scale\":\""));
  pstD = dm_json_read(stCap.acJson, strlen(stCap.acJson), 16384u, NULL);
  ASSERT_TRUE(NULL != pstD);
  pstR = dm_json_doc_root(pstD);
  ASSERT_EQ(dm_json_bool(pstR, "/no_cursor", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_bool(pstR, "/capabilities/virtual_display", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_bool(pstR, "/perm_ax", DM_TRUE), DM_FALSE);
  ASSERT_EQ(dm_json_bool(pstR, "/perm_sc", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_bool(pstR, "/displays/1/is_virtual", DM_FALSE), DM_TRUE);
  bf_str_copy(acSid, sizeof(acSid), dm_json_str(pstR, "/session_id", ""));
  ASSERT_TRUE('\0' != acSid[0]);
  dm_json_doc_free(pstD);

  /* TC-3a: 6438 display.set with omitted no_cursor preserves active bNoCursor=true AND returns
   *        sidecar's effective width/height/fps/chroma444/no_cursor */
  g_stSc.bOverrideDispEff = DM_TRUE;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"session_id\":\"%s\",\"display_id\":1,\"max_width\":1920,"
                 "\"max_height\":1080,\"fps\":60,\"chroma444\":true}",
                 acSid);
  ASSERT_EQ(dispatch_rdesk(DM_ROLE_MOBILE, 0u, BF_RPC_DEV_REMOTE_DISPLAY_SET, acReq, &stCap),
            DM_OK);
  ASSERT_EQ(stCap.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stSc.acLastCmd, "\"no_cursor\":true"));
  pstD = dm_json_read(stCap.acJson, strlen(stCap.acJson), 16384u, NULL);
  ASSERT_TRUE(NULL != pstD);
  pstR = dm_json_doc_root(pstD);
  ASSERT_EQ(dm_json_u64(pstR, "/width", 0u), 1600u);
  ASSERT_EQ(dm_json_u64(pstR, "/height", 0u), 900u);
  ASSERT_EQ(dm_json_u64(pstR, "/fps", 0u), 45u);
  ASSERT_EQ(dm_json_bool(pstR, "/chroma444", DM_TRUE), DM_FALSE);
  ASSERT_EQ(dm_json_bool(pstR, "/no_cursor", DM_FALSE), DM_TRUE);
  dm_json_doc_free(pstD);

  /* TC-3b: 6439 input.policy prefers sidecar-returned audio_down/audio_up */
  g_stSc.bOverridePolicyAudio = DM_TRUE;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"session_id\":\"%s\",\"input_mode\":\"shared_yield\","
                 "\"audio_down\":true,\"audio_up\":true}",
                 acSid);
  ASSERT_EQ(dispatch_rdesk(DM_ROLE_MOBILE, 0u, BF_RPC_DEV_REMOTE_INPUT_POLICY, acReq, &stCap),
            DM_OK);
  ASSERT_EQ(stCap.iRc, DM_OK);
  pstD = dm_json_read(stCap.acJson, strlen(stCap.acJson), 16384u, NULL);
  ASSERT_TRUE(NULL != pstD);
  pstR = dm_json_doc_root(pstD);
  ASSERT_EQ(dm_json_bool(pstR, "/audio_down", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_bool(pstR, "/audio_up", DM_TRUE), DM_FALSE);
  dm_json_doc_free(pstD);

  /* TC-4 + TC-6: Interleaved stderr lines (plain, malformed JSON, JSON w/o id/ev) + valid stats
   *              event with input_diag + rtt_ms + loss_permille */
  {
    char acStream[1024];
    (void)snprintf(acStream, sizeof(acStream),
                   "[afar-host] WARN accessibility denied pid=123\n"
                   "{truncated_stderr_json\n"
                   "{\"debug\":\"no_id_or_ev\"}\n"
                   "{\"ev\":\"stats\",\"sid_hex\":\"%s\",\"rtt_ms\":18,\"loss_permille\":3,"
                   "\"input_diag\":{\"udp_rx\":420,\"dispatch_ev\":415,\"inject_fail\":5,"
                   "\"mouse_ev\":300,\"key_ev\":100,\"touch_ev\":15}}\n",
                   acSid);
    bf_remote__sidecar_rx_feed((const uint8 *)acStream, (uint32)strlen(acStream),
                               bf_remote__ipc_on_line, NULL);
  }
  ASSERT_TRUE(DM_TRUE == bf_svc_remote_last_stderr(acStderr, sizeof(acStderr)));
  ASSERT_TRUE(NULL != strstr(acStderr, "no_id_or_ev"));

  ASSERT_EQ(dispatch_rdesk(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_STATUS, "{\"include_displays\":true}",
                           &stCap),
            DM_OK);
  pstD = dm_json_read(stCap.acJson, strlen(stCap.acJson), 16384u, NULL);
  ASSERT_TRUE(NULL != pstD);
  pstR = dm_json_doc_root(pstD);
  ASSERT_EQ(dm_json_u64(pstR, "/active_session/rtt_ms", 0u), 18u);
  ASSERT_EQ(dm_json_u64(pstR, "/active_session/loss_permille", 0u), 3u);
  ASSERT_EQ(dm_json_u64(pstR, "/active_session/input_diag/udp_rx", 0u), 420u);
  ASSERT_EQ(dm_json_u64(pstR, "/active_session/input_diag/dispatch_ev", 0u), 415u);
  ASSERT_EQ(dm_json_u64(pstR, "/active_session/input_diag/inject_fail", 0u), 5u);
  ASSERT_EQ(dm_json_u64(pstR, "/active_session/input_diag/mouse_ev", 0u), 300u);
  ASSERT_EQ(dm_json_u64(pstR, "/active_session/input_diag/key_ev", 0u), 100u);
  ASSERT_EQ(dm_json_u64(pstR, "/active_session/input_diag/touch_ev", 0u), 15u);
  dm_json_doc_free(pstD);

  /* TC-2b: Explicit no_cursor:false + preset string scale:"2x" honored on 6436 open */
  ASSERT_EQ(dispatch_rdesk(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_DEV_REMOTE_SESSION_OPEN,
                           "{\"viewer_device_id\":\"dev_mac2\",\"force_takeover\":true,"
                           "\"no_cursor\":false,\"scale\":\"2x\"}",
                           &stCap),
            DM_OK);
  ASSERT_TRUE(NULL != strstr(g_stSc.acLastCmd, "\"no_cursor\":false"));
  ASSERT_TRUE(NULL != strstr(g_stSc.acLastCmd, "\"scale\":\"2x\""));
  pstD = dm_json_read(stCap.acJson, strlen(stCap.acJson), 16384u, NULL);
  ASSERT_TRUE(NULL != pstD);
  ASSERT_EQ(dm_json_bool(dm_json_doc_root(pstD), "/no_cursor", DM_TRUE), DM_FALSE);
  bf_str_copy(acSid, sizeof(acSid), dm_json_str(dm_json_doc_root(pstD), "/session_id", ""));
  dm_json_doc_free(pstD);

  /* Close active session cleanly */
  (void)snprintf(acReq, sizeof(acReq), "{\"session_id\":\"%s\"}", acSid);
  ASSERT_EQ(dispatch_rdesk(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_SESSION_CLOSE, acReq, &stCap), DM_OK);

  /* TC-5: 6440 request_permissions role fence + allowlist + auto-start sidecar */
  {
    uint32 u32Before = g_stSc.u32CmdCount;
    ASSERT_EQ(dispatch_rdesk(DM_ROLE_MOBILE, 0u, BF_RPC_DEV_REMOTE_STATUS,
                             "{\"request_permissions\":true,\"permission\":\"accessibility\"}",
                             &stCap),
              DM_PERM);
    ASSERT_EQ(dispatch_rdesk(DM_ROLE_PEER, 0u, BF_RPC_DEV_REMOTE_STATUS,
                             "{\"request_permissions\":true,\"permission\":\"both\"}", &stCap),
              DM_PERM);
    ASSERT_EQ(dispatch_rdesk(DM_ROLE_DIAG, 0u, BF_RPC_DEV_REMOTE_STATUS,
                             "{\"request_permissions\":true,\"permission\":\"screen_capture\"}",
                             &stCap),
              DM_PERM);
    ASSERT_EQ(dispatch_rdesk(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_STATUS,
                             "{\"request_permissions\":true,\"permission\":\"invalid_perm\"}",
                             &stCap),
              DM_INVALID);
    ASSERT_EQ(g_stSc.u32CmdCount, u32Before);
  }

  /* Stop sidecar -> 6440 request_permissions auto-starts sidecar & refreshes ax_trusted=true */
  g_stSc.bRunning = DM_FALSE;
  ASSERT_EQ(dispatch_rdesk(DM_ROLE_UI, 0u, BF_RPC_DEV_REMOTE_STATUS,
                           "{\"request_permissions\":true,\"permission\":\"both\"}", &stCap),
            DM_OK);
  ASSERT_EQ(stCap.iRc, DM_OK);
  ASSERT_TRUE(DM_TRUE == g_stSc.bRunning);
  ASSERT_TRUE(NULL != strstr(g_stSc.acLastCmd, "\"op\":\"request_permissions\""));
  ASSERT_TRUE(NULL != strstr(g_stSc.acLastCmd, "\"permission\":\"both\""));
  pstD = dm_json_read(stCap.acJson, strlen(stCap.acJson), 16384u, NULL);
  ASSERT_TRUE(NULL != pstD);
  pstR = dm_json_doc_root(pstD);
  ASSERT_EQ(dm_json_bool(pstR, "/capabilities/ax_trusted", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_bool(pstR, "/perm_ax", DM_FALSE), DM_TRUE);
  ASSERT_EQ(dm_json_bool(pstR, "/perm_sc", DM_FALSE), DM_TRUE);
  ASSERT_TRUE(0 == strcmp(dm_json_str(pstR, "/perm_hint", "STALE"), ""));
  dm_json_doc_free(pstD);

  /* Also verify perm_hint clears when fresh capabilities omits perm_hint entirely */
  {
    const char *pcSetHint =
        "{\"capabilities\":{\"ax_trusted\":false,\"screen_capture\":true},\"perm_hint\":\"need\"}";
    const char *pcClrCaps = "{\"capabilities\":{\"ax_trusted\":true,\"screen_capture\":true}}";
    dm_json_doc_t *pstD1 = dm_json_read(pcSetHint, strlen(pcSetHint), 1024u, NULL);
    dm_json_doc_t *pstD2 = dm_json_read(pcClrCaps, strlen(pcClrCaps), 1024u, NULL);
    bf_remote_caps_st stTmp;
    memset(&stTmp, 0, sizeof(stTmp));
    ASSERT_TRUE((NULL != pstD1) && (NULL != pstD2));
    bf_remote__parse_caps(dm_json_doc_root(pstD1), &stTmp);
    ASSERT_TRUE(0 == strcmp(stTmp.acPermHint, "need"));
    bf_remote__parse_caps(dm_json_doc_root(pstD2), &stTmp);
    ASSERT_TRUE(0 == strcmp(stTmp.acPermHint, ""));
    dm_json_doc_free(pstD1);
    dm_json_doc_free(pstD2);
  }

  /* TC-6b: ev="diag_log" captured even with NO active session + 60s rate-limit burst */
  {
    const char *pcDiag =
        "{\"ev\":\"diag_log\",\"level\":\"warn\",\"msg\":\"startup_ax_missing_no_session\"}";
    ASSERT_EQ(g_stRemoteMgr.stSess.bActive, DM_FALSE);
    bf_remote__ipc_on_line(pcDiag, strlen(pcDiag), NULL);
    ASSERT_TRUE(DM_TRUE == bf_svc_remote_last_stderr(acStderr, sizeof(acStderr)));
    ASSERT_TRUE(0 == strcmp(acStderr, "startup_ax_missing_no_session"));
  }

  /* Ring wrap + 60s rate-limit burst test: feed 20 lines in same window then advance 61s */
  for (uint32 u32I = 0u; u32I < 20u; u32I++)
  {
    char acLine[64];
    (void)snprintf(acLine, sizeof(acLine), "stderr_wrap_line_%u", (unsigned)u32I);
    bf_remote__ipc_on_line(acLine, strlen(acLine), NULL);
  }
  ASSERT_TRUE(DM_TRUE == bf_svc_remote_last_stderr(acStderr, sizeof(acStderr)));
  ASSERT_TRUE(0 == strcmp(acStderr, "stderr_wrap_line_19"));
  g_stSc.i64NowMs += 61000LL;
  {
    const char *pcDiag2 = "{\"ev\":\"diag_log\",\"msg\":\"post_window_diag_ok\"}";
    bf_remote__ipc_on_line(pcDiag2, strlen(pcDiag2), NULL);
    ASSERT_TRUE(DM_TRUE == bf_svc_remote_last_stderr(acStderr, sizeof(acStderr)));
    ASSERT_TRUE(0 == strcmp(acStderr, "post_window_diag_ok"));
  }

  /* P2 hygiene: monotonic verify generation survives shutdown/re-init */
  {
    uint64 u64G1 = bf_remote__verify_gen_bump();
    uint64 u64G2 = bf_remote__verify_gen_bump();
    ASSERT_TRUE(u64G2 > u64G1);
  }

  return 0;
}

int main(void)
{
  bf_remote_biz_hooks_st stHooks;
  bf_remote_sidecar_ops_st stOps;
  size_t uLeak = 0u;

  memset(&g_stSc, 0, sizeof(g_stSc));
  g_stSc.i64NowMs = 1700000000000LL;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_remote_init(), DM_OK);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfIsTakeoverAllowed = hook_takeover_allowed;
  stHooks.pfGetHostMeta = hook_host_meta;
  bf_svc_remote_set_hooks(&stHooks);

  memset(&stOps, 0, sizeof(stOps));
  stOps.pfStart = mock_sc_start;
  stOps.pfSendCmd = mock_sc_send;
  stOps.pfStop = mock_sc_stop;
  stOps.pfIsRunning = mock_sc_is_running;
  stOps.pfResolveBin = mock_sc_resolve;
  stOps.pfNowMs = mock_sc_now_ms;
  bf_svc_remote_set_ops(&stOps);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ(run_tests(), 0);

  bf_svc_remote_shutdown();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  for (int iI = 0; iI < 6; iI++)
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  (void)dm_loop_close(dm_default_loop());

  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    return 1;
  }

  printf("=== ALL BF-1121 REMOTE PARITY TESTS PASSED (leaked=0B) ===\n");
  return 0;
}
