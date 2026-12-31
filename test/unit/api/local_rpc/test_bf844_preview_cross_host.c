/**
 ******************************************************************************
 * @file    test_bf844_preview_cross_host.c
 * @brief   BF-844 Car 2C-BE CTest (0B leak):
 *          1. Both _stage_blob producers emit proj_uid + bot_uid (direct & fallback);
 *          2. Peer UID->local resolution before root selection with distinct numeric IDs
 *             (sender 6/127 vs peer 43430/88404, decoy 6/127) for direct & nested links;
 *          3. Fail-closed refusals: unknown proj_uid, unknown bot_uid, cross-project UID
 *             mismatch, out-of-scope BF_TOOL_E_PATH_ESCAPE, unknown peer (0 broadcast);
 *          4. text/html CSP includes allow-forms + form-action 'none' and 0 allow-same-origin;
 *          5. HEAD preflight consumes 0 uses (x3), 3 GETs succeed at default limit (3),
 *             4th GET returns 403; exhausted & unknown HEAD return 403/404.
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"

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

typedef struct rpc_cap
{
  int iPending;
  int iRc;
  char acJson[8192];
} rpc_cap_st;

typedef struct sql_job
{
  int iPending;
  int iRc;
  const char *pcSql;
} sql_job_st;

typedef struct http_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  char acReq[1024];
  char acResp[16384];
  size_t uRespLen;
  bool_t bHeadOnly;
  bool_t bDone;
} http_cli_st;

static uint32 g_u32TxStageCount = 0u;
static char g_acLastStagePeer[64];
static char g_acLastStageReq[2048];
static uint32 g_u32LastStageReqID = 0u;

static uint32 get_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static void put_u32_be(dm_out uint8 au8[4], dm_in uint32 u32V)
{
  au8[0] = (uint8)((u32V >> 24u) & 0xFFu);
  au8[1] = (uint8)((u32V >> 16u) & 0xFFu);
  au8[2] = (uint8)((u32V >> 8u) & 0xFFu);
  au8[3] = (uint8)(u32V & 0xFFu);
}

static void inject_peer_rpc_resp(dm_in const char *pcPeer, dm_in uint32 u32ReqID, dm_in int iCode,
                                 dm_in const char *pcJson)
{
  size_t uSrcL = strlen(pcPeer);
  size_t uDstL = strlen(g_stSync.acLocalDevID);
  size_t uJsonL = strlen(pcJson);
  size_t uTotal = 10u + uSrcL + uDstL + uJsonL;
  uint8 *pu8Pay = (uint8 *)dm_malloc_tag(uTotal, DM_MEM_TAG_SCENARIO);
  if (NULL != pu8Pay)
  {
    put_u32_be(pu8Pay, u32ReqID);
    put_u32_be(pu8Pay + 4u, (uint32)(int32)iCode);
    pu8Pay[8u] = (uint8)uSrcL;
    pu8Pay[9u] = (uint8)uDstL;
    memcpy(pu8Pay + 10u, pcPeer, uSrcL);
    memcpy(pu8Pay + 10u + uSrcL, g_stSync.acLocalDevID, uDstL);
    memcpy(pu8Pay + 10u + uSrcL + uDstL, pcJson, uJsonL);
    sync__rpc_on_frame(pcPeer, BF_SYNC_RPC_OP_RESP, 0u, pu8Pay, (uint32)uTotal);
    dm_free_tag(pu8Pay);
  }
}

static void pump_until(dm_in const int *piPend, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while (((NULL == piPend) || (0 != *piPend)) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int sql_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  return dm_db_exec(pstDb, ((sql_job_st *)pvU)->pcSql);
}
static void sql_done(dm_in int iRc, dm_io void *pvU)
{
  ((sql_job_st *)pvU)->iRc = iRc;
  ((sql_job_st *)pvU)->iPending = 0;
}
static int exec_sql_sync(dm_in const char *pcSql)
{
  sql_job_st stJ = {1, DM_OK, pcSql};
  if (DM_OK != dm_db_submit(sql_fn, sql_done, &stJ))
    return DM_IO;
  pump_until(&stJ.iPending, 4000u);
  return stJ.iRc;
}

static void on_rpc(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  rpc_cap_st *pstC = (rpc_cap_st *)pvU;
  size_t uCopy = (uLen < sizeof(pstC->acJson)) ? uLen : (sizeof(pstC->acJson) - 1u);
  pstC->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
    memcpy(pstC->acJson, pcJson, uCopy);
  pstC->acJson[uCopy] = '\0';
  pstC->iPending = 0;
}

static int call_5696(dm_in uint32 u32Role, dm_in const char *pcJson, dm_out rpc_cap_st *pstC)
{
  int iRc = DM_OK;
  memset(pstC, 0, sizeof(*pstC));
  pstC->iPending = 1;
  iRc = bf_api_local_rpc_dispatch_async(u32Role, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, pcJson,
                                        strlen(pcJson), on_rpc, pstC);
  if (DM_OK != iRc)
    return iRc;
  pump_until(&pstC->iPending, 4000u);
  return pstC->iRc;
}

static int mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                        dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvU)
{
  dm_frame_head_st stHead;
  (void)pvU;
  if ((u32Len < DM_FRAME_HEAD) || (DM_OK != dm_frame_get(pu8Frame, &stHead)))
    return DM_OK;
  if ((BF_CHAN_ID_RPC == u8ChanID) && (BF_SYNC_RPC_OP_REQ == stHead.u.stNotify.u16TopicID))
  {
    const uint8 *pu8Pay = pu8Frame + DM_FRAME_HEAD;
    uint32 u32PayLen = u32Len - DM_FRAME_HEAD;
    const uint8 *pu8Json = (const uint8 *)memchr(pu8Pay, '{', u32PayLen);
    g_u32TxStageCount++;
    bf_str_copy(g_acLastStagePeer, sizeof(g_acLastStagePeer), pcPeerID);
    g_u32LastStageReqID = (u32PayLen >= 4u) ? get_u32_be(pu8Pay) : 0u;
    g_acLastStageReq[0] = '\0';
    if (NULL != pu8Json)
    {
      size_t uJsonLen = (size_t)((pu8Pay + u32PayLen) - pu8Json);
      if (uJsonLen >= sizeof(g_acLastStageReq))
        uJsonLen = sizeof(g_acLastStageReq) - 1u;
      memcpy(g_acLastStageReq, pu8Json, uJsonLen);
      g_acLastStageReq[uJsonLen] = '\0';
    }
  }
  return DM_OK;
}

static void hcli_alloc(dm_io dm_handle_st *pstH, dm_in size_t uS, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uS;
  pstB->base = (char *)dm_malloc_tag(4096u, DM_MEM_TAG_SCENARIO);
  pstB->len = (NULL != pstB->base) ? 4096u : 0u;
}
static void hcli_close(dm_io dm_handle_st *pstH)
{
  ((http_cli_st *)pstH->data)->bDone = DM_TRUE;
}
static bool_t hcli_resp_complete(dm_in const http_cli_st *pstC)
{
  const char *pcEnd = strstr(pstC->acResp, "\r\n\r\n");
  const char *pcCl = NULL;
  size_t uHdrLen = 0u, uNeed = 0u;
  if (NULL == pcEnd)
    return DM_FALSE;
  if (DM_TRUE == pstC->bHeadOnly)
    return DM_TRUE;
  uHdrLen = (size_t)(pcEnd - pstC->acResp) + 4u;
  pcCl = strstr(pstC->acResp, "Content-Length:");
  if (NULL == pcCl)
    pcCl = strstr(pstC->acResp, "content-length:");
  if ((NULL == pcCl) || (pcCl > pcEnd))
    return DM_TRUE;
  uNeed = (size_t)strtoull(pcCl + 15u, NULL, 10);
  return (pstC->uRespLen >= (uHdrLen + uNeed)) ? DM_TRUE : DM_FALSE;
}
static void hcli_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead, dm_in const dm_buf_st *pstB)
{
  http_cli_st *pstC = (http_cli_st *)pstS->data;
  if (nRead > 0)
  {
    size_t uAdd = (size_t)nRead;
    if (pstC->uRespLen + uAdd >= sizeof(pstC->acResp))
      uAdd = sizeof(pstC->acResp) - 1u - pstC->uRespLen;
    memcpy(pstC->acResp + pstC->uRespLen, pstB->base, uAdd);
    pstC->uRespLen += uAdd;
    pstC->acResp[pstC->uRespLen] = '\0';
    if (DM_TRUE == hcli_resp_complete(pstC))
    {
      (void)dm_read_stop(pstS);
      if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
        dm_close((dm_handle_st *)&pstC->stTcp, hcli_close);
    }
  }
  else
  {
    (void)dm_read_stop(pstS);
    if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
      dm_close((dm_handle_st *)&pstC->stTcp, hcli_close);
  }
  dm_free_tag(pstB->base);
}
static void hcli_write_cb(dm_io dm_write_st *pstW, dm_in int iSt)
{
  (void)pstW;
  (void)iSt;
}
static void hcli_conn_cb(dm_io dm_connect_st *pstReq, dm_in int iSt)
{
  http_cli_st *pstC = (http_cli_st *)pstReq->data;
  if (0 != iSt)
  {
    dm_close((dm_handle_st *)&pstC->stTcp, hcli_close);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, hcli_alloc, hcli_read);
  {
    dm_buf_st stB = dm_buf_init(pstC->acReq, (uint32)strlen(pstC->acReq));
    (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stB, 1u, hcli_write_cb);
  }
}

static int http_req_local(dm_in const char *pcMethod, dm_in uint16 u16Port,
                          dm_in const char *pcPath, dm_out int *piStatusOut, dm_out char *pcRawOut,
                          dm_in size_t uCap)
{
  http_cli_st stC;
  struct sockaddr_in stAddr;
  uint64 u64End = 0u;
  memset(&stC, 0, sizeof(stC));
  stC.bHeadOnly = (0 == strcmp(pcMethod, "HEAD")) ? DM_TRUE : DM_FALSE;
  (void)snprintf(stC.acReq, sizeof(stC.acReq),
                 "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nOrigin: botflow://app\r\n"
                 "Connection: close\r\n\r\n",
                 pcMethod, pcPath, (unsigned)u16Port);
  if (0 != dm_tcp_init(dm_default_loop(), &stC.stTcp))
    return DM_IO;
  stC.stTcp.data = &stC;
  stC.stConn.data = &stC;
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  if (0 != dm_tcp_connect(&stC.stConn, &stC.stTcp, (const struct sockaddr *)&stAddr, hcli_conn_cb))
    return DM_IO;
  u64End = (uint64)bf_now_mono_ms() + 4000u;
  while ((DM_FALSE == stC.bDone) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  if (NULL != piStatusOut)
  {
    const char *pcSp = strchr(stC.acResp, ' ');
    *piStatusOut = (NULL != pcSp) ? atoi(pcSp + 1) : 0;
  }
  bf_str_copy(pcRawOut, uCap, stC.acResp);
  return (stC.uRespLen > 0u) ? DM_OK : DM_TIMEOUT;
}

static void extract_str_field(dm_in const char *pcJson, dm_in const char *pcPtr, dm_out char *pcOut,
                              dm_in size_t uCap)
{
  dm_json_doc_t *pstD = dm_json_read(pcJson, strlen(pcJson), 16384u, NULL);
  pcOut[0] = '\0';
  if (NULL != pstD)
  {
    bf_str_copy(pcOut, uCap, dm_json_str(dm_json_doc_root(pstD), pcPtr, ""));
    dm_json_doc_free(pstD);
  }
}

static int run_tests(dm_in const char *pcBaseDir, dm_in uint16 u16HttpPort)
{
  char acPeerProjDir[320], acPeerNestedDir[360], acPeerExtraDir[320], acDecoyDir[320];
  char acSenderDir[320], acOutDir[320], acFDirect[384], acFNested[400], acFExtra[384];
  char acFHtml[384], acFOut[384];
  char acSql[4096], acReq[1024], acStageDirect[2048], acStageFallback[2048];
  char acTok[96], acUrl[256], acHttp[16384], acSha[80];
  rpc_cap_st stC;
  int iSt = 0, iI = 0;

  (void)snprintf(acPeerProjDir, sizeof(acPeerProjDir), "%s/peer_proj_43430", pcBaseDir);
  (void)snprintf(acPeerNestedDir, sizeof(acPeerNestedDir), "%s/reports/nested", acPeerProjDir);
  (void)snprintf(acPeerExtraDir, sizeof(acPeerExtraDir), "%s/peer_extra_88404", pcBaseDir);
  (void)snprintf(acDecoyDir, sizeof(acDecoyDir), "%s/decoy_proj_6", pcBaseDir);
  (void)snprintf(acSenderDir, sizeof(acSenderDir), "%s/sender_proj_6", pcBaseDir);
  (void)snprintf(acOutDir, sizeof(acOutDir), "%s/outside_secret", pcBaseDir);
  ASSERT_EQ(dm_fs_mkdir_p(acPeerNestedDir, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acPeerExtraDir, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acDecoyDir, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acSenderDir, 0755u), DM_OK);
  {
    char acSenderNested[512];
    (void)snprintf(acSenderNested, sizeof(acSenderNested), "%s/reports/nested", acSenderDir);
    ASSERT_EQ(dm_fs_mkdir_p(acSenderNested, 0755u), DM_OK);
  }
  ASSERT_EQ(dm_fs_mkdir_p(acOutDir, 0755u), DM_OK);

  (void)snprintf(acFDirect, sizeof(acFDirect), "%s/summary.md", acPeerProjDir);
  (void)snprintf(acFNested, sizeof(acFNested), "%s/child_link.md", acPeerNestedDir);
  (void)snprintf(acFExtra, sizeof(acFExtra), "%s/extra_doc.md", acPeerExtraDir);
  (void)snprintf(acFHtml, sizeof(acFHtml), "%s/master_report.html", acPeerProjDir);
  (void)snprintf(acFOut, sizeof(acFOut), "%s/leak.txt", acOutDir);

  ASSERT_EQ(dm_fs_write_atomic(acFDirect, "# Direct Report\n", 16u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFNested, "# Nested Link Doc\n", 18u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFExtra, "# Extra Root Doc\n", 17u, 0600), DM_OK);
  ASSERT_EQ(
      dm_fs_write_atomic(acFHtml, "<form action='http://127.0.0.1:9'><input/></form>", 49u, 0600),
      DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFOut, "secret-outside", 14u, 0600), DM_OK);

  /* Seed sender-side cache (proj_id=6 -> proj-844, bot_id=127 -> bot-844) + empty sender root */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
      "VALUES(6,'proj-844','SenderProj6',1000,1000);"
      "INSERT INTO dev_proj_workspace(proj_uid,device_id,local_work_dir,updated_ms) "
      "VALUES('proj-844','dev-follower','%s',1000);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) "
      "VALUES(127,'bot-844',6,'SenderBot127','dev-primary',1000,1000);",
      acSenderDir);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  bf_biz_workspace_fini();
  bf_biz_chat_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(bf_biz_workspace_init(&(bf_biz_workspace_hooks_st){.pcLocalDeviceID = "dev-follower",
                                                               .pcLocalOs = dm_os_platform_tag(),
                                                               .pcBackupDir = pcBaseDir}),
            DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* (1a) Producer 1 (bf__rpc_try_proxy_tool_preview_token) emits proj_uid + bot_uid */
  g_u32TxStageCount = 0u;
  g_acLastStageReq[0] = '\0';
  memset(&stC, 0, sizeof(stC));
  stC.iPending = 1;
  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"proj_id\":6,\"bot_id\":127,\"device_id\":\"dev-primary\",\"file_path\":\"%s\"}",
      acFDirect);
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, acReq,
                                            strlen(acReq), on_rpc, &stC),
            DM_OK);
  ASSERT_EQ(g_u32TxStageCount, 1u);
  ASSERT_TRUE(NULL != strstr(g_acLastStageReq, "\"_stage_blob\":true"));
  ASSERT_TRUE(NULL != strstr(g_acLastStageReq, "\"proj_uid\":\"proj-844\""));
  ASSERT_TRUE(NULL != strstr(g_acLastStageReq, "\"bot_uid\":\"bot-844\""));
  bf_str_copy(acStageDirect, sizeof(acStageDirect), g_acLastStageReq);
  bf__rpc_peer_proxy_on_peer_lost("dev-primary");
  ASSERT_EQ(stC.iPending, 0);

  /* (1b) Producer 2 (bf__prev_build_stage_req_json fallback on local miss) emits proj_uid + bot_uid
   */
  g_u32TxStageCount = 0u;
  g_acLastStageReq[0] = '\0';
  memset(&stC, 0, sizeof(stC));
  stC.iPending = 1;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":6,\"bot_id\":127,\"file_path\":\"reports/nested/child_link.md\"}");
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, acReq,
                                            strlen(acReq), on_rpc, &stC),
            DM_OK);
  /* Wait for local DB job miss -> fallback proxy tx */
  {
    uint64 u64End = (uint64)bf_now_mono_ms() + 3000u;
    while ((0u == g_u32TxStageCount) && ((uint64)bf_now_mono_ms() < u64End))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      dm_sleep(2u);
    }
  }
  ASSERT_EQ(g_u32TxStageCount, 1u);
  ASSERT_TRUE(NULL != strstr(g_acLastStageReq, "\"_stage_blob\":true"));
  ASSERT_TRUE(NULL != strstr(g_acLastStageReq, "\"proj_uid\":\"proj-844\""));
  ASSERT_TRUE(NULL != strstr(g_acLastStageReq, "\"bot_uid\":\"bot-844\""));
  bf_str_copy(acStageFallback, sizeof(acStageFallback), g_acLastStageReq);
  bf__rpc_peer_proxy_on_peer_lost("dev-primary");
  ASSERT_EQ(stC.iPending, 0);

  /* (1c) Unknown peer device_id fails closed with ZERO blind broadcast to online dev-primary */
  g_u32TxStageCount = 0u;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":6,\"bot_id\":127,\"device_id\":\"dev-ghost\",\"file_path\":\"%s\"}",
                 acFDirect);
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);
  ASSERT_EQ(g_u32TxStageCount, 0u);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":6,\"bot_id\":127,\"device_id\":\"dev-ghost\",\"file_path\":"
                 "\"reports/nested/child_link.md\"}");
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), DM_NOT_FOUND);
  ASSERT_EQ(g_u32TxStageCount, 0u);

  /* (2) Re-seed DB as Peer with DISTINCT numeric IDs: proj-844=43430, bot-844=88404,
   *     while decoy proj-decoy=6, bot-decoy=127 occupy sender's old numeric IDs! */
  (void)snprintf(
      acSql, sizeof(acSql),
      "DELETE FROM dev_proj_workspace; DELETE FROM chat_bot; DELETE FROM chat_proj;"
      "INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
      "VALUES(6,'proj-decoy','DecoyProj',1000,1000),(43430,'proj-844','PeerProj',1000,1000);"
      "INSERT INTO dev_proj_workspace(proj_uid,device_id,local_work_dir,updated_ms) "
      "VALUES('proj-decoy','dev-follower','%s',1000),('proj-844','dev-follower','%s',1000);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) "
      "VALUES(127,'bot-decoy',6,'DecoyBot','dev-follower',1000,1000),"
      "(88404,'bot-844',43430,'PeerBot','dev-follower',1000,1000);"
      "INSERT INTO bot_extra_dir(bot_id,device_id,dir_path,created_ms) "
      "VALUES(88404,'dev-follower','%s',1000);",
      acDecoyDir, acPeerProjDir, acPeerExtraDir);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  bf_biz_workspace_fini();
  bf_biz_chat_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(bf_biz_workspace_init(&(bf_biz_workspace_hooks_st){.pcLocalDeviceID = "dev-follower",
                                                               .pcLocalOs = dm_os_platform_tag(),
                                                               .pcBackupDir = pcBaseDir}),
            DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Direct stage payload (sender numeric 6/127 + proj-844/bot-844) resolves peer 43430/88404 */
  ASSERT_EQ(call_5696(DM_ROLE_PEER, acStageDirect, &stC), DM_OK);
  extract_str_field(stC.acJson, "/sha256", acSha, sizeof(acSha));
  ASSERT_EQ(strlen(acSha), 64u);

  /* Fallback stage payload for nested link also resolves peer 43430/88404 */
  ASSERT_EQ(call_5696(DM_ROLE_PEER, acStageFallback, &stC), DM_OK);
  extract_str_field(stC.acJson, "/sha256", acSha, sizeof(acSha));
  ASSERT_EQ(strlen(acSha), 64u);

  /* Peer bot_extra_dir keyed on peer-local bot_id=88404 resolves via bot_uid despite sender
   * bot_id=127 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"_stage_blob\":true,\"proj_id\":6,\"bot_id\":127,"
                 "\"proj_uid\":\"proj-844\",\"bot_uid\":\"bot-844\",\"file_path\":\"%s\"}",
                 acFExtra);
  ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), DM_OK);

  /* (3) Fail-closed refusals: unknown proj_uid, unknown bot_uid, cross-proj mismatch, path escape
   */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"_stage_blob\":true,\"proj_id\":6,\"proj_uid\":\"proj-unknown\","
                 "\"file_path\":\"%s\"}",
                 acFDirect);
  ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), DM_NOT_FOUND);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"_stage_blob\":true,\"proj_id\":6,\"proj_uid\":\"proj-844\","
                 "\"bot_uid\":\"bot-unknown\",\"file_path\":\"%s\"}",
                 acFDirect);
  ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), DM_NOT_FOUND);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"_stage_blob\":true,\"proj_id\":6,\"proj_uid\":\"proj-844\","
                 "\"bot_uid\":\"bot-decoy\",\"file_path\":\"%s\"}",
                 acFDirect);
  ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), DM_PERM);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"_stage_blob\":true,\"proj_id\":6,\"proj_uid\":\"proj-844\","
                 "\"bot_uid\":\"bot-844\",\"file_path\":\"%s\"}",
                 acFOut);
  ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);

  /* (4) & (5) text/html CSP + non-consuming HEAD x3 + 3 GETs + 4th GET 403 exhaustion */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":43430,\"file_path\":\"%s\"}", acFHtml);
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), DM_OK);
  extract_str_field(stC.acJson, "/token", acTok, sizeof(acTok));
  ASSERT_EQ(strlen(acTok), 48u);
  (void)snprintf(acUrl, sizeof(acUrl), "/file/%s", acTok);

  for (iI = 0; iI < 3; iI++)
  {
    ASSERT_EQ(http_req_local("HEAD", u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
    ASSERT_EQ(iSt, 200);
    ASSERT_TRUE(NULL != strstr(acHttp, "sandbox allow-scripts allow-forms"));
    ASSERT_TRUE(NULL != strstr(acHttp, "form-action 'none'"));
    ASSERT_TRUE(NULL == strstr(acHttp, "allow-same-origin"));
  }
  for (iI = 0; iI < 3; iI++)
  {
    ASSERT_EQ(http_req_local("GET", u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
    ASSERT_EQ(iSt, 200);
    ASSERT_TRUE(NULL != strstr(acHttp, "sandbox allow-scripts allow-forms; default-src 'none'; "
                                       "form-action 'none'"));
    ASSERT_TRUE(NULL == strstr(acHttp, "allow-same-origin"));
  }
  /* 4th GET MUST fail closed with 403 (default max_uses=3 genuinely exhausted) */
  ASSERT_EQ(http_req_local("GET", u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
  ASSERT_EQ(iSt, 403);

  /* Exhausted token HEAD returns 403; unknown token HEAD returns 404 */
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), DM_OK);
  extract_str_field(stC.acJson, "/token", acTok, sizeof(acTok));
  (void)snprintf(acUrl, sizeof(acUrl), "/file/%s", acTok);
  for (iI = 0; iI < 3; iI++)
  {
    ASSERT_EQ(http_req_local("GET", u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
    ASSERT_EQ(iSt, 200);
  }
  ASSERT_EQ(http_req_local("HEAD", u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
  ASSERT_EQ(iSt, 403);
  ASSERT_EQ(http_req_local("HEAD", u16HttpPort,
                           "/file/000000000000000000000000000000000000000000000000", &iSt, acHttp,
                           sizeof(acHttp)),
            DM_OK);
  ASSERT_EQ(iSt, 404);

  /* (6) Cold-CAS first-call regression: relative "files/..." path via bf__rpc_on_blob_committed
   *     and bf__prev_mint_local_and_emit succeeds on FIRST call + exact HTTP bytes, while ".."
   *     traversal fails closed with BF_TOOL_E_PATH_ESCAPE (-206002). */
  {
    static const char s_acColdBody[] = "cold-cas-first-call-body";
    static const char s_acAttBody[] = "managed-rel-attach-body";
    uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
    char acColdSha[DM_SHA256_HEX_SIZE];
    char acCasDir[384], acCasAbs[512], acCasRel[256], acStageResp[512];
    char acAttDir[384], acAttAbs[512];

    ASSERT_EQ(dm_sha256_buf(s_acColdBody, sizeof(s_acColdBody) - 1u, au8Dig), DM_OK);
    ASSERT_EQ(dm_sha256_to_hex(au8Dig, acColdSha, sizeof(acColdSha)), DM_OK);
    (void)snprintf(acCasDir, sizeof(acCasDir), "%s/files/blobs/sha256/%.2s/%.2s", pcBaseDir,
                   acColdSha, acColdSha + 2u);
    (void)snprintf(acCasAbs, sizeof(acCasAbs), "%s/%s", acCasDir, acColdSha);
    (void)snprintf(acCasRel, sizeof(acCasRel), "files/blobs/sha256/%.2s/%.2s/%s", acColdSha,
                   acColdSha + 2u, acColdSha);
    (void)dm_fs_rm_rf(acCasAbs);

    /* (6a) First-call cold-CAS via remote proxy -> _stage_blob resp -> bf__rpc_on_blob_committed */
    g_u32TxStageCount = 0u;
    g_u32LastStageReqID = 0u;
    memset(&stC, 0, sizeof(stC));
    stC.iPending = 1;
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_id\":43430,\"device_id\":\"dev-primary\","
                   "\"file_path\":\"/remote/cold_cas.txt\"}");
    ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, acReq,
                                              strlen(acReq), on_rpc, &stC),
              DM_OK);
    ASSERT_EQ(g_u32TxStageCount, 1u);
    ASSERT_TRUE(0u != g_u32LastStageReqID);
    (void)snprintf(acStageResp, sizeof(acStageResp),
                   "{\"staged\":true,\"sha256\":\"%s\",\"size_bytes\":%u,"
                   "\"mime_type\":\"text/plain; charset=utf-8\",\"file_name\":\"cold_cas.txt\"}",
                   acColdSha, (unsigned)(sizeof(s_acColdBody) - 1u));
    inject_peer_rpc_resp("dev-primary", g_u32LastStageReqID, DM_OK, acStageResp);
    ASSERT_EQ(stC.iPending, 1);

    /* Materialize blob on disk and deliver RELATIVE path from M7 commit callback */
    ASSERT_EQ(dm_fs_mkdir_p(acCasDir, 0755u), DM_OK);
    ASSERT_EQ(dm_fs_write_atomic(acCasAbs, s_acColdBody, sizeof(s_acColdBody) - 1u, 0600), DM_OK);
    bf__rpc_on_blob_committed(acColdSha, acCasRel, NULL);
    ASSERT_EQ(stC.iPending, 0);
    ASSERT_EQ(stC.iRc, DM_OK);
    extract_str_field(stC.acJson, "/token", acTok, sizeof(acTok));
    ASSERT_EQ(strlen(acTok), 48u);
    (void)snprintf(acUrl, sizeof(acUrl), "/file/%s", acTok);
    ASSERT_EQ(http_req_local("GET", u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
    ASSERT_EQ(iSt, 200);
    ASSERT_TRUE(NULL != strstr(acHttp, s_acColdBody));

    /* (6b) Direct bf__prev_mint_local_and_emit with relative files/attachments path (no sha) */
    (void)snprintf(acAttDir, sizeof(acAttDir), "%s/files/attachments", pcBaseDir);
    (void)snprintf(acAttAbs, sizeof(acAttAbs), "%s/rel_doc.txt", acAttDir);
    ASSERT_EQ(dm_fs_mkdir_p(acAttDir, 0755u), DM_OK);
    ASSERT_EQ(dm_fs_write_atomic(acAttAbs, s_acAttBody, sizeof(s_acAttBody) - 1u, 0600), DM_OK);
    memset(&stC, 0, sizeof(stC));
    stC.iPending = 1;
    bf__prev_mint_local_and_emit(43430, "files/attachments/rel_doc.txt", NULL,
                                 "text/plain; charset=utf-8", "rel_doc.txt",
                                 (int64)(sizeof(s_acAttBody) - 1u), 0, 0u, on_rpc, &stC);
    ASSERT_EQ(stC.iPending, 0);
    ASSERT_EQ(stC.iRc, DM_OK);
    extract_str_field(stC.acJson, "/token", acTok, sizeof(acTok));
    ASSERT_EQ(strlen(acTok), 48u);
    (void)snprintf(acUrl, sizeof(acUrl), "/file/%s", acTok);
    ASSERT_EQ(http_req_local("GET", u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
    ASSERT_EQ(iSt, 200);
    ASSERT_TRUE(NULL != strstr(acHttp, s_acAttBody));

    /* (6c) Fail-closed relative path with ".." traversal (both without & with valid 64-hex sha) */
    memset(&stC, 0, sizeof(stC));
    stC.iPending = 1;
    bf__prev_mint_local_and_emit(43430, "files/blobs/../../outside_secret/leak.txt", NULL,
                                 "text/plain; charset=utf-8", "leak.txt", 14, 0, 0u, on_rpc, &stC);
    ASSERT_EQ(stC.iPending, 0);
    ASSERT_EQ(stC.iRc, BF_TOOL_E_PATH_ESCAPE);

    memset(&stC, 0, sizeof(stC));
    stC.iPending = 1;
    bf__prev_mint_local_and_emit(43430, "../outside_secret/leak.txt", acColdSha,
                                 "text/plain; charset=utf-8", "leak.txt", 14, 0, 0u, on_rpc, &stC);
    ASSERT_EQ(stC.iPending, 0);
    ASSERT_EQ(stC.iRc, BF_TOOL_E_PATH_ESCAPE);
  }
  return 0;
}

int main(void)
{
  char acTmp[192], acDir[256], acDb[320];
  size_t uTmpLen = sizeof(acTmp);
  bf_svc_blob_opt_st stBlob;
  bf_svc_sync_opt_st stSync;
  bf_biz_cluster_opt_st stCl;
  bf_biz_tool_opt_st stTool;
  bf_api_local_rpc_opt_st stRpc;
  uint16 u16Port = (uint16)(39200u + ((unsigned)dm_os_getpid() % 1000u));
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(dm_link_init(), DM_OK);
  memset(acTmp, 0, sizeof(acTmp));
  if ((0 != dm_os_tmpdir(acTmp, &uTmpLen)) || ('\0' == acTmp[0]))
    bf_str_copy(acTmp, sizeof(acTmp), ".");
  for (size_t uK = 0u; '\0' != acTmp[uK]; uK++)
  {
    if ('\\' == acTmp[uK])
      acTmp[uK] = '/';
  }
  (void)snprintf(acDir, sizeof(acDir), "%s/bf844_prev_%u", acTmp, (unsigned)dm_os_getpid());
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755u), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf844.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sec_init(NULL), DM_OK);
  memset(&stBlob, 0, sizeof(stBlob));
  stBlob.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_blob_init(&stBlob), DM_OK);
  memset(&stSync, 0, sizeof(stSync));
  stSync.pcLocalDeviceID = "dev-follower";
  ASSERT_EQ(bf_svc_sync_init(&stSync), DM_OK);
  bf_svc_sync_set_epoch(1u, DM_FALSE);
  bf_svc_sync_set_primary("dev-primary");
  ASSERT_EQ(bf_svc_sync_transport_start(0u, NULL), DM_OK);
  memset(&stCl, 0, sizeof(stCl));
  stCl.pcLocalDeviceID = "dev-follower";
  stCl.pcLocalName = "Follower";
  ASSERT_EQ(bf_biz_cluster_init(&stCl), DM_OK);
  g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), "dev-primary");
  ASSERT_EQ(bf_biz_workspace_init(&(bf_biz_workspace_hooks_st){.pcLocalDeviceID = "dev-follower",
                                                               .pcLocalOs = dm_os_platform_tag(),
                                                               .pcBackupDir = acDir}),
            DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  memset(&stTool, 0, sizeof(stTool));
  stTool.pcDataDir = acDir;
  ASSERT_EQ(bf_biz_tool_init(&stTool), DM_OK);

  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.pcLocalDeviceID = "dev-follower";
  stRpc.pcDataDir = acDir;
  stRpc.u16HttpPort = u16Port;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpc), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ(sync_peer_register("dev-primary", NULL, DM_TRUE, mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-primary", DM_TRUE);

  ASSERT_EQ(run_tests(acDir, u16Port), 0);

  bf_api_local_rpc_fini();
  dm_link_fini();
  bf_biz_tool_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_biz_cluster_fini();
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_blob_fini();
  bf_svc_sec_fini();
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
  printf("ALL BF-844 CROSS-HOST PREVIEW TESTS PASSED (leaked=0B)\n");
  return 0;
}
