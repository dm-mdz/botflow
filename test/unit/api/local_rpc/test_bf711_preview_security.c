/**
 ******************************************************************************
 * @file    test_bf711_preview_security.c
 * @brief   BF-711 T1 real-core CTest:
 *          1. Forged client work_dir="/tmp/outside" -> BF_TOOL_E_PATH_ESCAPE;
 *          2. Symlink inside workspace escaping outside -> BF_TOOL_E_PATH_ESCAPE;
 *          3. Authoritative project workdir, bot workdir, and bot extra_dirs allowed -> 200 OK;
 *          4. .html -> text/html + sandbox allow-scripts CSP + nosniff; .svg -> sandbox w/o
 * scripts;
 *          5. ?download=1&filename=report.png&thumb=1 -> attachment + image/png (precedes thumb);
 *          6. Clamped max_uses=6 allows 6 reads and denies 7th with 403;
 *          7. Non-peer _stage_blob rejected DM_PERM;
 *          8. Cross-device Stage-1/Stage-2 proxy + bf__rpc_on_blob_committed + on_peer_lost +
 *             u32Gen late-reply drain + fini cancel (0 UAF, 0 double-pfDone, 0B leak).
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
#include "../../common/bf_test_db_fixture.h"
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <unistd.h>
#endif

static int test__bf711_create_symlink(const char *pcTarget, const char *pcLink)
{
#ifdef _WIN32
  return CreateSymbolicLinkA(pcLink, pcTarget, 0x2u) ? 0 : -1;
#else
  return symlink(pcTarget, pcLink);
#endif
}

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
  int iCalls;
  int iRc;
  char acJson[8192];
} rpc_cap_st;

typedef struct http_cap
{
  int iCalled;
  int iStatus;
  char acCt[2048];
  char acBody[4096];
  size_t uBodyLen;
} http_cap_st;

typedef struct sql_job
{
  int iPending;
  int iRc;
  const char *pcSql;
} sql_job_st;

static http_cap_st g_stHttpCap;
static uint32 g_u32LastStageReqID = 0u;
static uint32 g_u32BlobReqSent = 0u;
static bool_t g_bAutoReplyStage = DM_FALSE;
static char g_acMockStageSha[65];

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
  pstC->iCalls++;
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

static void on_http_hook(dm_in dm_conn_id_t u64ConnID, dm_in int iStatus, dm_in const char *pcCt,
                         dm_in const void *pvBody, dm_in uint32 u32Len)
{
  size_t uCopy =
      (u32Len < sizeof(g_stHttpCap.acBody)) ? (size_t)u32Len : (sizeof(g_stHttpCap.acBody) - 1u);
  (void)u64ConnID;
  g_stHttpCap.iCalled++;
  g_stHttpCap.iStatus = iStatus;
  bf_str_copy(g_stHttpCap.acCt, sizeof(g_stHttpCap.acCt), (NULL != pcCt) ? pcCt : "");
  if ((NULL != pvBody) && (uCopy > 0u))
    memcpy(g_stHttpCap.acBody, pvBody, uCopy);
  g_stHttpCap.acBody[uCopy] = '\0';
  g_stHttpCap.uBodyLen = uCopy;
}

/* Override dm_http_reply via test hook? No — use real HTTP listener on ephemeral port or check
 * bf__on_http_file_preview via dm_http_start loopback! */
static void send_stage_reply(dm_in uint32 u32ReqID, dm_in const char *pcPeer,
                             dm_in const char *pcJson)
{
  uint8 au8Pay[512];
  size_t uLen = strlen(pcJson);
  memset(au8Pay, 0, sizeof(au8Pay));
  put_u32_be(au8Pay, u32ReqID);
  put_u32_be(au8Pay + 4u, 0u);
  au8Pay[8] = 0u;
  au8Pay[9] = 0u;
  memcpy(au8Pay + 10u, pcJson, uLen);
  sync__rpc_on_frame(pcPeer, BF_SYNC_RPC_OP_RESP, 0u, au8Pay, (uint32)(10u + uLen));
}

static int mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                        dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvU)
{
  dm_frame_head_st stHead;
  (void)pvU;
  if (u32Len < DM_FRAME_HEAD)
    return DM_OK;
  memset(&stHead, 0, sizeof(stHead));
  if (DM_OK != dm_frame_get(pu8Frame, &stHead))
    return DM_OK;
  if ((BF_CHAN_ID_RPC == u8ChanID) && (BF_SYNC_RPC_OP_REQ == stHead.u.stNotify.u16TopicID))
  {
    const uint8 *pu8Pay = pu8Frame + DM_FRAME_HEAD;
    g_u32LastStageReqID = get_u32_be(pu8Pay);
    if (DM_TRUE == g_bAutoReplyStage)
    {
      char acResp[256];
      (void)snprintf(acResp, sizeof(acResp),
                     "{\"staged\":true,\"sha256\":\"%s\",\"size_bytes\":12,"
                     "\"mime_type\":\"text/plain\",\"file_name\":\"remote.txt\"}",
                     g_acMockStageSha);
      send_stage_reply(g_u32LastStageReqID, pcPeerID, acResp);
    }
  }
  else if ((BF_CHAN_ID_BLOB_MEDIA == u8ChanID) &&
           (BF_BLOB_FRAME_ATTACH_REQ == stHead.u.stNotify.u16TopicID))
  {
    g_u32BlobReqSent++;
  }
  return DM_OK;
}

typedef struct http_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  char acReq[1024];
  char acResp[16384];
  size_t uRespLen;
  bool_t bHead;
  bool_t bDone;
} http_cli_st;

static void fmt_file_uri(dm_out char *pcOut, dm_in size_t uCap, dm_in const char *pcHost,
                         dm_in const char *pcPath, dm_in const char *pcSuffixOpt)
{
  const char *pcH = (NULL != pcHost) ? pcHost : "";
  const char *pcP = (NULL != pcPath) ? pcPath : "";
  const char *pcS = (NULL != pcSuffixOpt) ? pcSuffixOpt : "";
  const char *pcSlash = ('/' == pcP[0]) ? "" : "/";
  (void)snprintf(pcOut, uCap, "file://%s%s%s%s", pcH, pcSlash, pcP, pcS);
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
static bool_t hcli_resp_complete(dm_in const char *pcBuf, dm_in size_t uLen, dm_in bool_t bHead)
{
  const char *pcEnd = strstr(pcBuf, "\r\n\r\n");
  const char *pcCl = NULL;
  size_t uHdrLen = 0u, uNeed = 0u;
  if (NULL == pcEnd)
    return DM_FALSE;
  if (DM_TRUE == bHead)
    return DM_TRUE;
  uHdrLen = (size_t)(pcEnd - pcBuf) + 4u;
  pcCl = strstr(pcBuf, "Content-Length:");
  if (NULL == pcCl)
    pcCl = strstr(pcBuf, "content-length:");
  if ((NULL == pcCl) || (pcCl > pcEnd))
    return DM_TRUE;
  uNeed = (size_t)strtoull(pcCl + 15u, NULL, 10);
  return (uLen >= (uHdrLen + uNeed)) ? DM_TRUE : DM_FALSE;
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
    if (DM_TRUE == hcli_resp_complete(pstC->acResp, pstC->uRespLen, pstC->bHead))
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

static int http_req_local(dm_in uint16 u16Port, dm_in const char *pcMethod,
                          dm_in const char *pcPathAndQuery, dm_out int *piStatusOut,
                          dm_out char *pcRawOut, dm_in size_t uCap)
{
  http_cli_st stC;
  struct sockaddr_in stAddr;
  uint64 u64End = 0u;
  memset(&stC, 0, sizeof(stC));
  stC.bHead = (0 == strcmp(pcMethod, "HEAD")) ? DM_TRUE : DM_FALSE;
  (void)snprintf(stC.acReq, sizeof(stC.acReq),
                 "%s %s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nOrigin: botflow://app\r\n"
                 "Connection: close\r\n\r\n",
                 pcMethod, pcPathAndQuery, (unsigned)u16Port);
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

static int http_get_local(dm_in uint16 u16Port, dm_in const char *pcPathAndQuery,
                          dm_out int *piStatusOut, dm_out char *pcRawOut, dm_in size_t uCap)
{
  return http_req_local(u16Port, "GET", pcPathAndQuery, piStatusOut, pcRawOut, uCap);
}

static void extract_token(dm_in const char *pcJson, dm_out char *pcTok, dm_in size_t uCap)
{
  dm_json_doc_t *pstD = dm_json_read(pcJson, strlen(pcJson), 16384u, NULL);
  pcTok[0] = '\0';
  if (NULL != pstD)
  {
    bf_str_copy(pcTok, uCap, dm_json_str(dm_json_doc_root(pstD), "/token", ""));
    dm_json_doc_free(pstD);
  }
}

static int run_tests(dm_in const char *pcBaseDir, dm_in uint16 u16HttpPort)
{
  char acProjDir[320], acBotDir[320], acExtraDir[320], acOutDir[320];
  char acFProj[384], acFBot[384], acFExtra[384], acFHtml[384], acFSvg[384], acFPng[384];
  char acFOut[384], acFSym[384], acReq[1024], acTok[96], acUrl[256], acHttp[16384];
  rpc_cap_st stC, stC2;
  int iSt = 0, iI = 0;
  static const uint8 s_au8Png[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 1, 2, 3, 4};

  (void)on_http_hook;
  (void)snprintf(acProjDir, sizeof(acProjDir), "%s/ext_drive_proj", pcBaseDir);
  (void)snprintf(acBotDir, sizeof(acBotDir), "%s/bot_work", pcBaseDir);
  (void)snprintf(acExtraDir, sizeof(acExtraDir), "%s/extra_docs", pcBaseDir);
  (void)snprintf(acOutDir, sizeof(acOutDir), "%s/outside_secret", pcBaseDir);
  ASSERT_EQ(dm_fs_mkdir_p(acProjDir, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acBotDir, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acExtraDir, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acOutDir, 0755u), DM_OK);

  (void)snprintf(acFProj, sizeof(acFProj), "%s/proj.txt", acProjDir);
  (void)snprintf(acFBot, sizeof(acFBot), "%s/bot.txt", acBotDir);
  (void)snprintf(acFExtra, sizeof(acFExtra), "%s/extra.txt", acExtraDir);
  (void)snprintf(acFHtml, sizeof(acFHtml), "%s/report.html", acProjDir);
  (void)snprintf(acFSvg, sizeof(acFSvg), "%s/diagram.svg", acProjDir);
  (void)snprintf(acFPng, sizeof(acFPng), "%s/shot.png", acProjDir);
  (void)snprintf(acFOut, sizeof(acFOut), "%s/passwd.txt", acOutDir);
  (void)snprintf(acFSym, sizeof(acFSym), "%s/escape_link.txt", acProjDir);

  ASSERT_EQ(dm_fs_write_atomic(acFProj, "proj-data", 9u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFBot, "bot-data", 8u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFExtra, "extra-data", 10u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFHtml, "<h1>Hi</h1>", 11u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFSvg, "<svg></svg>", 11u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFPng, s_au8Png, sizeof(s_au8Png), 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFOut, "top-secret", 10u, 0600), DM_OK);
  bool_t bHaveSym = (0 == test__bf711_create_symlink(acFOut, acFSym)) ? DM_TRUE : DM_FALSE;
#ifndef _WIN32
  ASSERT_TRUE(DM_TRUE == bHaveSym);
#endif

  /* Register authoritative workspace roots (proj, bot work_dir, bot extra_dirs) */
  {
    int iPend = 1;
    (void)iPend;
    char acSql[2048];
    (void)snprintf(
        acSql, sizeof(acSql),
        "INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
        "VALUES(1,'proj-711','Proj711',1000,1000);"
        "INSERT INTO dev_proj_workspace(proj_uid,device_id,local_work_dir,updated_ms) "
        "VALUES('proj-711','dev-follower','%s',1000);"
        "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) "
        "VALUES(71,'bot-711',1,'PrevBot','dev-follower',1000,1000);"
        "INSERT INTO ws_bot_work_dir(bot_uid,device_id,local_work_dir,updated_ms) "
        "VALUES('bot-711','dev-follower','%s',1000);"
        "INSERT INTO bot_extra_dir(bot_id,device_id,dir_path,created_ms) "
        "VALUES(71,'dev-follower','%s',1000);",
        acProjDir, acBotDir, acExtraDir);
    ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
    bf_biz_workspace_fini();
    dm_set_init_phase(DM_TRUE);
    ASSERT_EQ(bf_biz_workspace_init(&(bf_biz_workspace_hooks_st){.pcLocalDeviceID = "dev-follower",
                                                                 .pcLocalOs = dm_os_platform_tag(),
                                                                 .pcBackupDir = pcBaseDir}),
              DM_OK);
    dm_set_init_phase(DM_FALSE);
  }

  /* (1) Client-forged work_dir pointing to outside dir MUST be blocked */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":1,\"bot_id\":71,\"work_dir\":\"%s\",\"file_path\":\"%s\"}", acOutDir,
                 acFOut);
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);

  /* (2) Symlink inside workspace escaping to outside dir MUST be blocked */
  if (DM_TRUE == bHaveSym)
  {
    (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"bot_id\":71,\"file_path\":\"%s\"}",
                   acFSym);
    ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);
  }

  /* (3) Authoritative project workdir, bot workdir, and bot extra_dirs ALL succeed -> 200 OK */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"file_path\":\"%s\"}", acFProj);
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), DM_OK);
  extract_token(stC.acJson, acTok, sizeof(acTok));
  ASSERT_EQ(strlen(acTok), 48u);
  (void)snprintf(acUrl, sizeof(acUrl), "/file/%s", acTok);
  ASSERT_EQ(http_get_local(u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL != strstr(acHttp, "proj-data"));

  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"bot_id\":71,\"file_path\":\"%s\"}",
                 acFBot);
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), DM_OK);
  extract_token(stC.acJson, acTok, sizeof(acTok));
  (void)snprintf(acUrl, sizeof(acUrl), "/file/%s", acTok);
  ASSERT_EQ(http_get_local(u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL != strstr(acHttp, "bot-data"));

  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"bot_id\":71,\"file_path\":\"%s\"}",
                 acFExtra);
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), DM_OK);
  extract_token(stC.acJson, acTok, sizeof(acTok));
  (void)snprintf(acUrl, sizeof(acUrl), "/file/%s", acTok);
  ASSERT_EQ(http_get_local(u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL != strstr(acHttp, "extra-data"));

  /* (4) .html sandbox allow-scripts CSP + nosniff; .svg scriptless sandbox CSP */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"file_path\":\"%s\"}", acFHtml);
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), DM_OK);
  extract_token(stC.acJson, acTok, sizeof(acTok));
  (void)snprintf(acUrl, sizeof(acUrl), "/file/%s", acTok);
  ASSERT_EQ(http_get_local(u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL != strstr(acHttp, "text/html; charset=utf-8"));
  ASSERT_TRUE(NULL != strstr(acHttp, "sandbox allow-scripts"));
  ASSERT_TRUE(NULL != strstr(acHttp, "X-Content-Type-Options: nosniff"));

  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"file_path\":\"%s\"}", acFSvg);
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), DM_OK);
  extract_token(stC.acJson, acTok, sizeof(acTok));
  (void)snprintf(acUrl, sizeof(acUrl), "/file/%s", acTok);
  ASSERT_EQ(http_get_local(u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL != strstr(acHttp, "image/svg+xml"));
  ASSERT_TRUE(NULL != strstr(acHttp, "sandbox; default-src 'none'"));
  ASSERT_TRUE(NULL == strstr(acHttp, "allow-scripts"));

  /* (5) ?download=1 precedes ?thumb=1 + Content-Disposition + image/png */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"file_path\":\"%s\",\"max_uses\":6}",
                 acFPng);
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), DM_OK);
  extract_token(stC.acJson, acTok, sizeof(acTok));
  (void)snprintf(acUrl, sizeof(acUrl), "/file/%s?download=1&thumb=1&filename=report.png", acTok);
  ASSERT_EQ(http_get_local(u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
  ASSERT_EQ(iSt, 200);
  ASSERT_TRUE(NULL != strstr(acHttp, "image/png"));
  ASSERT_TRUE(NULL != strstr(acHttp, "Content-Disposition: attachment; filename=\"report.png\""));
  ASSERT_TRUE(NULL != strstr(acHttp, "sandbox; default-src 'none'"));

  /* (6) max_uses=6: remaining 5 reads succeed (total 6), 7th returns 403 */
  (void)snprintf(acUrl, sizeof(acUrl), "/file/%s", acTok);
  for (iI = 0; iI < 5; iI++)
  {
    ASSERT_EQ(http_get_local(u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
    ASSERT_EQ(iSt, 200);
  }
  ASSERT_EQ(http_get_local(u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
  ASSERT_EQ(iSt, 403);

  /* (7) Non-peer caller passing _stage_blob=true rejected DM_PERM */
  ASSERT_EQ(
      call_5696(DM_ROLE_UI, "{\"_stage_blob\":true,\"proj_id\":1,\"file_path\":\"/a\"}", &stC),
      DM_PERM);

  /* (8) Cross-device Stage-1/Stage-2 proxy + bf__rpc_on_blob_committed + on_peer_lost + u32Gen */
  {
    bf_blob_cas_put_res_st stCas;
    memset(&stCas, 0, sizeof(stCas));
    ASSERT_EQ(blob_cas_put_buffer((const uint8 *)"remote-bytes", 12u, &stCas), DM_OK);
    bf_str_copy(g_acMockStageSha, sizeof(g_acMockStageSha), stCas.acSha256Hex);
    /* Remove CAS file temporarily so Stage-2 waiter arms & emits BF_BLOB_FRAME_ATTACH_REQ */
    {
      dm_fs_st stU;
      memset(&stU, 0, sizeof(stU));
      (void)dm_fs_unlink(NULL, &stU, stCas.acCasPath, NULL);
      dm_fs_req_cleanup(&stU);
    }
    g_u32BlobReqSent = 0u;
    g_bAutoReplyStage = DM_TRUE;
    memset(&stC, 0, sizeof(stC));
    stC.iPending = 1;
    ASSERT_EQ(
        bf_api_local_rpc_dispatch_async(
            DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN,
            "{\"proj_id\":1,\"device_id\":\"dev-primary\",\"file_path\":\"/mac/a.txt\"}",
            strlen("{\"proj_id\":1,\"device_id\":\"dev-primary\",\"file_path\":\"/mac/a.txt\"}"),
            on_rpc, &stC),
        DM_OK);
    ASSERT_EQ(g_u32BlobReqSent, 1u);
    ASSERT_EQ(stC.iPending, 1);

    /* Recreate CAS file and fire bf__rpc_on_blob_committed -> completes DM_OK */
    ASSERT_EQ(blob_cas_put_buffer((const uint8 *)"remote-bytes", 12u, &stCas), DM_OK);
    bf__rpc_on_blob_committed(stCas.acSha256Hex, stCas.acCasPath, NULL);
    ASSERT_EQ(stC.iPending, 0);
    ASSERT_EQ(stC.iCalls, 1);
    ASSERT_EQ(stC.iRc, DM_OK);
    extract_token(stC.acJson, acTok, sizeof(acTok));
    ASSERT_EQ(strlen(acTok), 48u);

    /* Peer-lost fast-fail + late Stage-1 reply drained by u32Gen (0 double-pfDone) */
    g_bAutoReplyStage = DM_FALSE;
    memset(&stC2, 0, sizeof(stC2));
    stC2.iPending = 1;
    ASSERT_EQ(
        bf_api_local_rpc_dispatch_async(
            DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN,
            "{\"proj_id\":1,\"device_id\":\"dev-primary\",\"file_path\":\"/mac/b.txt\"}",
            strlen("{\"proj_id\":1,\"device_id\":\"dev-primary\",\"file_path\":\"/mac/b.txt\"}"),
            on_rpc, &stC2),
        DM_OK);
    bf__rpc_peer_proxy_on_peer_lost("dev-primary");
    ASSERT_EQ(stC2.iPending, 0);
    ASSERT_EQ(stC2.iRc, BF_CLUSTER_E_DEVICE_OFFLINE);
    ASSERT_EQ(stC2.iCalls, 1);
    /* Late reply for already-failed slot MUST be ignored cleanly */
    send_stage_reply(g_u32LastStageReqID, "dev-primary",
                     "{\"staged\":true,\"sha256\":"
                     "\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\"}");
    ASSERT_EQ(stC2.iCalls, 1);
  }

  /* (9) BF-870: 5696 jailed file:/// & file://localhost/ URIs + authoritative media fields */
  {
    char acSubDir[384], acSpPng[448], acUri[512], acOutUri[512], acTravUri[512];
    dm_json_doc_t *pstD = NULL;
    const dm_json_val_t *pstR = NULL;
    const char *pcPrevUrl = NULL;
    const char *pcThumbUrl = NULL;

    (void)snprintf(acSubDir, sizeof(acSubDir), "%s/sub dir", acProjDir);
    (void)snprintf(acSpPng, sizeof(acSpPng), "%s/my photo.png", acSubDir);
    ASSERT_EQ(dm_fs_mkdir_p(acSubDir, 0755u), DM_OK);
    ASSERT_EQ(dm_fs_write_atomic(acSpPng, s_au8Png, sizeof(s_au8Png), 0600), DM_OK);

    /* 9a. file:/// with percent-encoded spaces inside workspace jail -> DM_OK + full media meta */
    fmt_file_uri(acUri, sizeof(acUri), "", acProjDir, "/sub%20dir/my%20photo.png");
    (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"file_path\":\"%s\"}", acUri);
    ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), DM_OK);
    pstD = dm_json_read(stC.acJson, strlen(stC.acJson), 16384u, NULL);
    ASSERT_TRUE(NULL != pstD);
    pstR = dm_json_doc_root(pstD);
    pcPrevUrl = dm_json_str(pstR, "/preview_url", "");
    pcThumbUrl = dm_json_str(pstR, "/thumb_url", "");
    ASSERT_EQ(strncmp(pcPrevUrl, "/file/", 6u), 0);
    ASSERT_EQ(strlen(pcPrevUrl), 54u);
    ASSERT_TRUE(NULL != strstr(pcThumbUrl, "?thumb=1"));
    ASSERT_TRUE(DM_TRUE == dm_json_bool(pstR, "/is_local", DM_FALSE));
    ASSERT_TRUE(DM_TRUE == dm_json_bool(pstR, "/can_inline_preview", DM_FALSE));
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/mime_type", ""), "image/png"), 0);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/file_ext", ""), "png"), 0);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/source_device_id", ""), "dev-follower"), 0);
    ASSERT_EQ(http_get_local(u16HttpPort, pcPrevUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
    ASSERT_EQ(iSt, 200);
    dm_json_doc_free(pstD);

    /* 9b. file://localhost/ non-image inside jail -> empty thumb_url + txt inline preview */
    fmt_file_uri(acUri, sizeof(acUri), "localhost", acFProj, NULL);
    (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"file_path\":\"%s\"}", acUri);
    ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), DM_OK);
    pstD = dm_json_read(stC.acJson, strlen(stC.acJson), 16384u, NULL);
    ASSERT_TRUE(NULL != pstD);
    pstR = dm_json_doc_root(pstD);
    ASSERT_EQ(strncmp(dm_json_str(pstR, "/preview_url", ""), "/file/", 6u), 0);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/thumb_url", "x"), ""), 0);
    ASSERT_TRUE(DM_TRUE == dm_json_bool(pstR, "/is_local", DM_FALSE));
    ASSERT_TRUE(DM_TRUE == dm_json_bool(pstR, "/can_inline_preview", DM_FALSE));
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/file_ext", ""), "txt"), 0);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/source_device_id", ""), "dev-follower"), 0);
    dm_json_doc_free(pstD);

    /* 9c. Outside-jail file:///, dotdot traversal, remote host, %00 -> -206002 */
    fmt_file_uri(acOutUri, sizeof(acOutUri), "", acFOut, NULL);
    (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"file_path\":\"%s\"}", acOutUri);
    ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);

    fmt_file_uri(acTravUri, sizeof(acTravUri), "", acProjDir, "/../outside_secret/passwd.txt");
    (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"file_path\":\"%s\"}", acTravUri);
    ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);

    ASSERT_EQ(call_5696(DM_ROLE_MOBILE,
                        "{\"proj_id\":1,\"file_path\":\"file://evil.com/etc/passwd\"}", &stC),
              BF_TOOL_E_PATH_ESCAPE);
    fmt_file_uri(acUri, sizeof(acUri), "", acFProj, "%00.png");
    (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"file_path\":\"%s\"}", acUri);
    ASSERT_EQ(call_5696(DM_ROLE_MOBILE, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);
  }

  /* (10) BF-870: 5698 tool.file.attach.list authoritative media fields */
  {
    rpc_cap_st stAdd, stList;
    dm_json_doc_t *pstD = NULL;
    const dm_json_val_t *pstR = NULL;
    const char *pcPrevUrl = NULL;

    (void)snprintf(acReq, sizeof(acReq),
                   "{\"proj_id\":1,\"bot_id\":71,\"work_dir\":\"%s\",\"file_path\":\"%s\","
                   "\"mime_type\":\"image/png\",\"storage_mode\":\"ref\"}",
                   acProjDir, acFPng);
    memset(&stAdd, 0, sizeof(stAdd));
    stAdd.iPending = 1;
    ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_ATTACH_ADD, acReq,
                                              strlen(acReq), on_rpc, &stAdd),
              DM_OK);
    while (stAdd.iPending > 0)
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    ASSERT_EQ(stAdd.iRc, DM_OK);

    memset(&stList, 0, sizeof(stList));
    stList.iPending = 1;
    ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_MOBILE, 0u, BF_RPC_TOOL_FILE_ATTACH_LIST,
                                              "{\"proj_id\":1}", 13u, on_rpc, &stList),
              DM_OK);
    while (stList.iPending > 0)
      (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    ASSERT_EQ(stList.iRc, DM_OK);
    pstD = dm_json_read(stList.acJson, strlen(stList.acJson), 16384u, NULL);
    ASSERT_TRUE(NULL != pstD);
    pstR = dm_json_doc_root(pstD);
    pcPrevUrl = dm_json_str(pstR, "/items/0/preview_url", "");
    ASSERT_EQ(strncmp(pcPrevUrl, "/file/", 6u), 0);
    ASSERT_TRUE(NULL != strstr(dm_json_str(pstR, "/items/0/thumb_url", ""), "?thumb=1"));
    ASSERT_TRUE(DM_TRUE == dm_json_bool(pstR, "/items/0/is_local", DM_FALSE));
    ASSERT_TRUE(DM_TRUE == dm_json_bool(pstR, "/items/0/can_inline_preview", DM_FALSE));
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/items/0/mime_type", ""), "image/png"), 0);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/items/0/file_ext", ""), "png"), 0);
    ASSERT_EQ(strcmp(dm_json_str(pstR, "/items/0/source_device_id", ""), "dev-follower"), 0);
    ASSERT_EQ(http_get_local(u16HttpPort, pcPrevUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
    ASSERT_EQ(iSt, 200);
    dm_json_doc_free(pstD);
  }

  /* (11) BF-1166: UTF-8 charset guard + SVG/HTML base-MIME CSP parity + CRLF neutralization */
  {
    char acOut[160], acFMd[384];
    const char *pcMdUtf8 = "# 中文标题\n独立全屏预览绝不能乱码。";
    bf_tool_attach_item_st stAtt;
    bf_tool_preview_token_st stTok;

    /* 11a. Direct unit matrix on bf__rpc_http_ensure_utf8_mime() */
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("text/markdown", acOut, sizeof(acOut)),
                     "text/markdown; charset=utf-8"),
              0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("text/plain", acOut, sizeof(acOut)),
                     "text/plain; charset=utf-8"),
              0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("text/csv", acOut, sizeof(acOut)),
                     "text/csv; charset=utf-8"),
              0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("application/json", acOut, sizeof(acOut)),
                     "application/json; charset=utf-8"),
              0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("application/xml", acOut, sizeof(acOut)),
                     "application/xml; charset=utf-8"),
              0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("application/javascript", acOut, sizeof(acOut)),
                     "application/javascript; charset=utf-8"),
              0);
    ASSERT_EQ(
        strcmp(bf__rpc_http_ensure_utf8_mime("application/x-javascript", acOut, sizeof(acOut)),
               "application/x-javascript; charset=utf-8"),
        0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("application/yaml", acOut, sizeof(acOut)),
                     "application/yaml; charset=utf-8"),
              0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("application/x-yaml", acOut, sizeof(acOut)),
                     "application/x-yaml; charset=utf-8"),
              0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("application/toml", acOut, sizeof(acOut)),
                     "application/toml; charset=utf-8"),
              0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("application/sql", acOut, sizeof(acOut)),
                     "application/sql; charset=utf-8"),
              0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("application/csv", acOut, sizeof(acOut)),
                     "application/csv; charset=utf-8"),
              0);
    ASSERT_EQ(
        strcmp(bf__rpc_http_ensure_utf8_mime("application/problem+json", acOut, sizeof(acOut)),
               "application/problem+json; charset=utf-8"),
        0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("application/atom+xml", acOut, sizeof(acOut)),
                     "application/atom+xml; charset=utf-8"),
              0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("image/svg+xml", acOut, sizeof(acOut)),
                     "image/svg+xml; charset=utf-8"),
              0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("TEXT/HTML", acOut, sizeof(acOut)),
                     "TEXT/HTML; charset=utf-8"),
              0);

    /* Existing charset parameter preserved untouched (no double charset) */
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("text/plain; charset=gbk", acOut, sizeof(acOut)),
                     "text/plain; charset=gbk"),
              0);
    ASSERT_EQ(
        strcmp(bf__rpc_http_ensure_utf8_mime("text/markdown; CHARSET=UTF-8", acOut, sizeof(acOut)),
               "text/markdown; CHARSET=UTF-8"),
        0);

    /* Binary types MUST NOT get charset=utf-8 */
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("image/png", acOut, sizeof(acOut)), "image/png"),
              0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("application/pdf", acOut, sizeof(acOut)),
                     "application/pdf"),
              0);
    ASSERT_EQ(
        strcmp(bf__rpc_http_ensure_utf8_mime("application/octet-stream", acOut, sizeof(acOut)),
               "application/octet-stream"),
        0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("video/mp4", acOut, sizeof(acOut)), "video/mp4"),
              0);
    ASSERT_EQ(
        strcmp(bf__rpc_http_ensure_utf8_mime("audio/mpeg", acOut, sizeof(acOut)), "audio/mpeg"), 0);
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime(NULL, acOut, sizeof(acOut)),
                     "application/octet-stream"),
              0);
    ASSERT_EQ(
        strcmp(bf__rpc_http_ensure_utf8_mime("", acOut, sizeof(acOut)), "application/octet-stream"),
        0);

    /* CRLF header injection neutralized safely */
    ASSERT_EQ(strcmp(bf__rpc_http_ensure_utf8_mime("text/markdown\r\nX-Injected: 1", acOut,
                                                   sizeof(acOut)),
                     "text/markdown; charset=utf-8"),
              0);
    ASSERT_TRUE(NULL == strchr(acOut, '\r'));
    ASSERT_TRUE(NULL == strchr(acOut, '\n'));
    ASSERT_TRUE(NULL == strstr(acOut, "X-Injected"));

    /* 11b. Live HTTP GET + HEAD /file/<token> with acMimeHint="text/markdown" (no charset) */
    (void)snprintf(acFMd, sizeof(acFMd), "%s/notes.md", acProjDir);
    ASSERT_EQ(dm_fs_write_atomic(acFMd, pcMdUtf8, strlen(pcMdUtf8), 0600), DM_OK);
    memset(&stAtt, 0, sizeof(stAtt));
    stAtt.i64ID = 11661;
    stAtt.i64ProjID = 1;
    bf_str_copy(stAtt.acFilePath, sizeof(stAtt.acFilePath), acFMd);
    bf_str_copy(stAtt.acMimeType, sizeof(stAtt.acMimeType), "text/markdown");
    ASSERT_EQ(bf_biz_tool_file_preview_token_issue_registered(&stAtt, bf_now_utc_ms(), &stTok),
              DM_OK);
    (void)snprintf(acUrl, sizeof(acUrl), "/file/%s", stTok.acToken);
    ASSERT_EQ(http_req_local(u16HttpPort, "HEAD", acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
    ASSERT_EQ(iSt, 200);
    ASSERT_TRUE(NULL != strstr(acHttp, "Content-Type: text/markdown; charset=utf-8"));
    ASSERT_EQ(http_get_local(u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
    ASSERT_EQ(iSt, 200);
    ASSERT_TRUE(NULL != strstr(acHttp, "Content-Type: text/markdown; charset=utf-8"));
    ASSERT_TRUE(NULL != strstr(acHttp, pcMdUtf8));

    /* 11c. Live HTTP /file/<token> with acMimeHint="image/svg+xml" -> charset=utf-8 AND SVG CSP */
    memset(&stAtt, 0, sizeof(stAtt));
    stAtt.i64ID = 11662;
    stAtt.i64ProjID = 1;
    bf_str_copy(stAtt.acFilePath, sizeof(stAtt.acFilePath), acFSvg);
    bf_str_copy(stAtt.acMimeType, sizeof(stAtt.acMimeType), "image/svg+xml");
    ASSERT_EQ(bf_biz_tool_file_preview_token_issue_registered(&stAtt, bf_now_utc_ms(), &stTok),
              DM_OK);
    (void)snprintf(acUrl, sizeof(acUrl), "/file/%s", stTok.acToken);
    ASSERT_EQ(http_get_local(u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
    ASSERT_EQ(iSt, 200);
    ASSERT_TRUE(NULL != strstr(acHttp, "Content-Type: image/svg+xml; charset=utf-8"));
    ASSERT_TRUE(NULL != strstr(acHttp, "Content-Security-Policy: sandbox; default-src 'none'"));
    ASSERT_TRUE(NULL == strstr(acHttp, "allow-scripts"));

    /* 11d. Live HTTP /file/<token> with mixed-case "TEXT/HTML" -> charset=utf-8 AND HTML CSP */
    memset(&stAtt, 0, sizeof(stAtt));
    stAtt.i64ID = 11663;
    stAtt.i64ProjID = 1;
    bf_str_copy(stAtt.acFilePath, sizeof(stAtt.acFilePath), acFHtml);
    bf_str_copy(stAtt.acMimeType, sizeof(stAtt.acMimeType), "TEXT/HTML");
    ASSERT_EQ(bf_biz_tool_file_preview_token_issue_registered(&stAtt, bf_now_utc_ms(), &stTok),
              DM_OK);
    (void)snprintf(acUrl, sizeof(acUrl), "/file/%s", stTok.acToken);
    ASSERT_EQ(http_get_local(u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
    ASSERT_EQ(iSt, 200);
    ASSERT_TRUE(NULL != strstr(acHttp, "Content-Type: TEXT/HTML; charset=utf-8"));
    ASSERT_TRUE(NULL != strstr(acHttp, "sandbox allow-scripts"));

    /* 11e. Live HTTP /file/<token> with binary "image/png" -> NO charset=utf-8 */
    memset(&stAtt, 0, sizeof(stAtt));
    stAtt.i64ID = 11664;
    stAtt.i64ProjID = 1;
    bf_str_copy(stAtt.acFilePath, sizeof(stAtt.acFilePath), acFPng);
    bf_str_copy(stAtt.acMimeType, sizeof(stAtt.acMimeType), "image/png");
    ASSERT_EQ(bf_biz_tool_file_preview_token_issue_registered(&stAtt, bf_now_utc_ms(), &stTok),
              DM_OK);
    (void)snprintf(acUrl, sizeof(acUrl), "/file/%s", stTok.acToken);
    ASSERT_EQ(http_get_local(u16HttpPort, acUrl, &iSt, acHttp, sizeof(acHttp)), DM_OK);
    ASSERT_EQ(iSt, 200);
    ASSERT_TRUE(NULL != strstr(acHttp, "Content-Type: image/png\r\n"));
    ASSERT_TRUE(NULL == strstr(acHttp, "charset="));
  }
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP], acDb[BF_TEST_DB_PATH_CAP + 64u];
  bf_svc_blob_opt_st stBlob;
  bf_svc_sync_opt_st stSync;
  bf_biz_cluster_opt_st stCl;
  bf_biz_tool_opt_st stTool;
  bf_api_local_rpc_opt_st stRpc;
  uint16 u16Port = (uint16)(39100u + ((unsigned)dm_os_getpid() % 1000u));
  size_t uLeaked = 0u;
  char *pcSlash = NULL;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf711_prev", acDir, sizeof(acDir)), DM_OK);
  for (pcSlash = acDir; '\0' != *pcSlash; pcSlash++)
  {
    if ('\\' == *pcSlash)
    {
      *pcSlash = '/';
    }
  }
  (void)snprintf(acDb, sizeof(acDb), "%s/bf711.db", acDir);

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
  printf("ALL BF-711 PREVIEW SECURITY TESTS PASSED (leaked=0B)\n");
  return 0;
}
