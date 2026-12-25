/**
 ******************************************************************************
 * @file    test_bf656_bf657_switch_perm_spawn_workdir.c
 * @brief   BF-656 (switch_exec_device 保留 perm_mode/effort/service_tier) +
 *          BF-657 (worker_spawn 本机 & 远端双入口 MCP+RPC5934 自动继承父 work_dir
 *          与 best-effort 不回滚) L1 回归单测（6 场景 + 0B 内存泄漏）。
 ******************************************************************************
 */

#include "../../common/bf_test_seams.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "api/mcp_server/bf_api_mcp.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/screen.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define bf656_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf656_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
#endif

typedef void (*bf_dfx_log_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                   dm_io void *pvUser);
extern void bf_dfx_log_set_sink(dm_in bf_dfx_log_sink_fn pfSink, dm_io void *pvUser);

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

static void pump_until(dm_in const int *piPending, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while ((0 != *piPending) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf656_sleep_ms(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf656_sleep_ms(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

/* ======================== DFX 捕获 ======================== */

typedef struct dfx_cap
{
  uint32 u32Cnt;
  char aacLines[24][512];
} dfx_cap_st;

static void on_dfx_line(dm_in dm_log_level_et eLevel, dm_in const char *pcLine, dm_io void *pvUser)
{
  dfx_cap_st *pstC = (dfx_cap_st *)pvUser;
  (void)eLevel;
  if ((NULL != pstC) && (NULL != pcLine) && (pstC->u32Cnt < 24u))
  {
    bf_str_copy(pstC->aacLines[pstC->u32Cnt], sizeof(pstC->aacLines[0]), pcLine);
    pstC->u32Cnt++;
  }
}

static bool_t dfx_has(dm_in const dfx_cap_st *pstC, dm_in const char *pcA, dm_in const char *pcB)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < pstC->u32Cnt; u32I++)
  {
    if ((NULL != strstr(pstC->aacLines[u32I], pcA)) &&
        ((NULL == pcB) || (NULL != strstr(pstC->aacLines[u32I], pcB))))
      return DM_TRUE;
  }
  return DM_FALSE;
}

/* ======================== 远端 Peer RPC 桩（模拟 6433/6434） ======================== */

typedef struct remote_peer_mock
{
  char acParentWorkDir[256];
  int iGetRc;
  int iSetRc;
  uint32 u32GetCnt;
  uint32 u32SetCnt;
  char acLastSetChildUid[BF_CHAT_UID_CAP];
  char acLastSetDir[256];
} remote_peer_mock_st;

static uint32 read_be32(dm_in const uint8 *pu8P)
{
  return ((uint32)pu8P[0] << 24) | ((uint32)pu8P[1] << 16) | ((uint32)pu8P[2] << 8) |
         (uint32)pu8P[3];
}

static void write_be32(dm_out uint8 *pu8Out, dm_in uint32 u32V)
{
  pu8Out[0] = (uint8)((u32V >> 24) & 0xFFu);
  pu8Out[1] = (uint8)((u32V >> 16) & 0xFFu);
  pu8Out[2] = (uint8)((u32V >> 8) & 0xFFu);
  pu8Out[3] = (uint8)(u32V & 0xFFu);
}

static void reply_mock_rpc(dm_in uint32 u32ReqID, dm_in int iRc, dm_in const char *pcJson)
{
  uint8 au8Pay[1024];
  const char *pcSrc = "dev-remote";
  const char *pcDst = "dev-local";
  uint8 u8SrcLen = (uint8)strlen(pcSrc);
  uint8 u8DstLen = (uint8)strlen(pcDst);
  size_t uJLen = strlen(pcJson);
  uint32 u32Total = 10u + (uint32)u8SrcLen + (uint32)u8DstLen + (uint32)uJLen;

  write_be32(au8Pay, u32ReqID);
  write_be32(au8Pay + 4u, (uint32)(int32)iRc);
  au8Pay[8u] = u8SrcLen;
  au8Pay[9u] = u8DstLen;
  memcpy(au8Pay + 10u, pcSrc, u8SrcLen);
  memcpy(au8Pay + 10u + u8SrcLen, pcDst, u8DstLen);
  memcpy(au8Pay + 10u + u8SrcLen + u8DstLen, pcJson, uJLen);
  sync__rpc_on_frame("dev-remote", BF_SYNC_RPC_OP_RESP, 0u, au8Pay, u32Total);
}

static int mock_remote_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                               dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  remote_peer_mock_st *pstM = (remote_peer_mock_st *)pvUser;
  uint8 u8Hlen = 0u;
  uint16 u16OpID = 0u;
  uint32 u32PayLen = 0u;
  const uint8 *pu8Pay = NULL;
  uint32 u32ReqID = 0u;
  uint32 u32LinkID = 0u;
  uint8 u8SrcLen = 0u;
  uint8 u8DstLen = 0u;
  const char *pcJson = NULL;
  size_t uJsonLen = 0u;

  (void)pcPeerID;
  (void)u8ChanID;
  if ((NULL == pstM) || (NULL == pu8Frame) || (u32Len < DM_FRAME_HEAD))
    return DM_OK;
  u8Hlen = (uint8)((pu8Frame[2u] & 0x0Fu) * 4u);
  u16OpID = (uint16)(((uint16)pu8Frame[4u] << 8) | (uint16)pu8Frame[5u]);
  u32PayLen = read_be32(pu8Frame + 12u);
  if ((u8Hlen < DM_FRAME_HEAD) || ((uint32)u8Hlen + u32PayLen > u32Len))
    return DM_OK;
  if (BF_SYNC_RPC_OP_REQ != u16OpID)
    return DM_OK;
  pu8Pay = pu8Frame + u8Hlen;
  if (u32PayLen < 10u)
    return DM_OK;
  u32ReqID = read_be32(pu8Pay);
  u32LinkID = read_be32(pu8Pay + 4u);
  u8SrcLen = pu8Pay[8u];
  u8DstLen = pu8Pay[9u];
  pcJson = (const char *)(pu8Pay + 10u + u8SrcLen + u8DstLen);
  uJsonLen = (size_t)u32PayLen - (size_t)(10u + u8SrcLen + u8DstLen);

  if (BF_RPC_DEV_BOT_WORK_DIR_GET == u32LinkID)
  {
    char acResp[512];
    pstM->u32GetCnt++;
    if (DM_OK != pstM->iGetRc)
    {
      reply_mock_rpc(u32ReqID, pstM->iGetRc, "{\"ok\":false}");
    }
    else
    {
      (void)snprintf(acResp, sizeof(acResp), "{\"ok\":true,\"local_work_dir\":\"%s\"}",
                     pstM->acParentWorkDir);
      reply_mock_rpc(u32ReqID, DM_OK, acResp);
    }
  }
  else if (BF_RPC_DEV_BOT_WORK_DIR_SET == u32LinkID)
  {
    dm_json_doc_t *pstD = dm_json_read(pcJson, uJsonLen, 0u, NULL);
    pstM->u32SetCnt++;
    if (NULL != pstD)
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstD);
      bf_str_copy(pstM->acLastSetChildUid, sizeof(pstM->acLastSetChildUid),
                  dm_json_str(pstR, "/bot_uid", ""));
      bf_str_copy(pstM->acLastSetDir, sizeof(pstM->acLastSetDir),
                  dm_json_str(pstR, "/local_work_dir", ""));
      dm_json_doc_free(pstD);
    }
    reply_mock_rpc(u32ReqID, pstM->iSetRc,
                   (DM_OK == pstM->iSetRc) ? "{\"ok\":true}" : "{\"ok\":false}");
  }
  return DM_OK;
}

/* ======================== 极简回环 MCP HTTP 客户端 ======================== */

typedef struct mcp_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  dm_timer_st stTimer;
  char *pcReq;
  size_t uReqLen;
  char acResp[32768];
  size_t uRespLen;
  int iHttpStatus;
  char acBody[30000];
  size_t uBodyLen;
  bool_t bDone;
  uint32 u32ClosePend;
  int iErr;
} mcp_cli_st;

static void cli_on_close(dm_io dm_handle_st *pstH)
{
  mcp_cli_st *pstC = (mcp_cli_st *)pstH->data;
  if (pstC->u32ClosePend > 0u)
    pstC->u32ClosePend--;
}

static void cli_finish(dm_io mcp_cli_st *pstC)
{
  if (DM_TRUE == pstC->bDone)
    return;
  pstC->bDone = DM_TRUE;
  (void)dm_timer_stop(&pstC->stTimer);
  if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
  {
    (void)dm_read_stop((dm_stream_st *)&pstC->stTcp);
    pstC->u32ClosePend++;
    dm_close((dm_handle_st *)&pstC->stTcp, cli_on_close);
  }
  if (!dm_is_closing((dm_handle_st *)&pstC->stTimer))
  {
    pstC->u32ClosePend++;
    dm_close((dm_handle_st *)&pstC->stTimer, cli_on_close);
  }
  dm_stop(dm_default_loop());
}

static void cli_on_tmo(dm_io dm_timer_st *pstT)
{
  mcp_cli_st *pstC = (mcp_cli_st *)pstT->data;
  pstC->iErr = DM_TIMEOUT;
  cli_finish(pstC);
}

static void cli_on_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstBuf)
{
  (void)pstH;
  (void)uSug;
  pstBuf->base = (char *)dm_malloc_tag(4096u, BF_MEM_TAG_HTTP);
  pstBuf->len = (NULL != pstBuf->base) ? 4096u : 0u;
}

static void cli_on_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                        dm_in const dm_buf_st *pstBuf)
{
  mcp_cli_st *pstC = (mcp_cli_st *)pstS->data;
  if (nRead > 0)
  {
    size_t uAdd = (size_t)nRead;
    if (pstC->uRespLen + uAdd >= sizeof(pstC->acResp))
      uAdd = sizeof(pstC->acResp) - 1u - pstC->uRespLen;
    if (uAdd > 0u)
    {
      memcpy(pstC->acResp + pstC->uRespLen, pstBuf->base, uAdd);
      pstC->uRespLen += uAdd;
      pstC->acResp[pstC->uRespLen] = '\0';
    }
  }
  if (NULL != pstBuf->base)
    dm_free_tag(pstBuf->base);
  if (nRead < 0)
    cli_finish(pstC);
}

static void cli_on_write(dm_io dm_write_st *pstW, dm_in int iSt)
{
  mcp_cli_st *pstC = (mcp_cli_st *)pstW->data;
  if (0 != iSt)
  {
    pstC->iErr = DM_IO;
    cli_finish(pstC);
  }
}

static void cli_on_conn(dm_io dm_connect_st *pstReq, dm_in int iSt)
{
  mcp_cli_st *pstC = (mcp_cli_st *)pstReq->data;
  dm_buf_st stB;
  if (0 != iSt)
  {
    pstC->iErr = DM_IO;
    cli_finish(pstC);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, cli_on_alloc, cli_on_read);
  stB.base = pstC->pcReq;
  stB.len = pstC->uReqLen;
  pstC->stWrite.data = pstC;
  (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stB, 1u, cli_on_write);
}

static int mcp_post_json(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in const char *pcBody,
                         dm_out int *piStatus, dm_out char *pcOut, dm_in size_t uOutCap)
{
  mcp_cli_st stC;
  struct sockaddr_in stAddr;
  char acReq[4096];
  const char *pcSep = NULL;

  memset(&stC, 0, sizeof(stC));
  (void)snprintf(acReq, sizeof(acReq),
                 "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "Authorization: Bearer %s\r\nContent-Type: application/json\r\n"
                 "Connection: close\r\nContent-Length: %zu\r\n\r\n%s",
                 (unsigned)u16Port, pcTok, strlen(pcBody), pcBody);
  stC.pcReq = acReq;
  stC.uReqLen = strlen(acReq);
  (void)dm_tcp_init(dm_default_loop(), &stC.stTcp);
  (void)dm_timer_init(dm_default_loop(), &stC.stTimer);
  stC.stTcp.data = &stC;
  stC.stTimer.data = &stC;
  stC.stConn.data = &stC;
  (void)dm_timer_start(&stC.stTimer, cli_on_tmo, 5000u, 0u);
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  (void)dm_tcp_connect(&stC.stConn, &stC.stTcp, (const struct sockaddr *)&stAddr, cli_on_conn);
  while (DM_FALSE == stC.bDone)
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  while (stC.u32ClosePend > 0u)
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  if (DM_OK != stC.iErr)
    return stC.iErr;
  if (NULL != piStatus)
  {
    int iSt = 0;
    (void)sscanf(stC.acResp, "HTTP/1.%*d %d", &iSt);
    *piStatus = iSt;
  }
  pcSep = strstr(stC.acResp, "\r\n\r\n");
  bf_str_copy(pcOut, uOutCap, (NULL != pcSep) ? (pcSep + 4) : stC.acResp);
  return DM_OK;
}

/* ======================== 异步等待辅助 ======================== */

typedef struct epoch_wait
{
  int iPending;
  int iRc;
  int64 i64Epoch;
} epoch_wait_st;

static void on_epoch_done(dm_in int iRc, dm_in int64 i64Epoch, dm_io void *pvUser)
{
  epoch_wait_st *pstW = (epoch_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->i64Epoch = i64Epoch;
  pstW->iPending = 0;
}

typedef struct bot_wait
{
  int iPending;
  int iRc;
  bf_chat_bot_st stBot;
} bot_wait_st;

static void on_bot_done(dm_in int iRc, dm_in const bf_chat_bot_st *pstBot, dm_io void *pvUser)
{
  bot_wait_st *pstW = (bot_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstBot)
    pstW->stBot = *pstBot;
  pstW->iPending = 0;
}

typedef struct spawn_wait
{
  int iPending;
  int iRc;
  bf_chat_worker_spawn_out_st stOut;
} spawn_wait_st;

static void on_spawn_done(dm_in int iRc, dm_in const bf_chat_worker_spawn_out_st *pstOut,
                          dm_io void *pvUser)
{
  spawn_wait_st *pstW = (spawn_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stOut = *pstOut;
  pstW->iPending = 0;
}

typedef struct simple_db_job
{
  int iPending;
  int iRc;
  const char *pcSql;
  char acOut[256];
} simple_db_job_st;

static int db_exec_sql(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  simple_db_job_st *pstJ = (simple_db_job_st *)pvUser;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static int db_get_wd_test(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  simple_db_job_st *pstJ = (simple_db_job_st *)pvUser;
  int iRc = bf_ws_bot_work_dir_get_db(pstDb, "bot-parent-local", pstJ->pcSql, pstJ->acOut,
                                      sizeof(pstJ->acOut));
  return iRc;
}

static void db_simple_done(dm_in int iRc, dm_io void *pvUser)
{
  simple_db_job_st *pstJ = (simple_db_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int run_sql(dm_in const char *pcSql)
{
  simple_db_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.pcSql = pcSql;
  if (DM_OK != dm_db_submit(db_exec_sql, db_simple_done, &stJ))
    return DM_FAILD;
  pump_until(&stJ.iPending, 2000u);
  return stJ.iRc;
}

static bool_t hook_always_allow_dev(dm_in const char *pcDev, dm_io void *pvUser)
{
  (void)pcDev;
  (void)pvUser;
  return DM_TRUE;
}

static bool_t hook_is_mgr_bot(dm_in int64 i64ProjID, dm_in int64 i64BotID, dm_io void *pvUser)
{
  (void)i64ProjID;
  (void)pvUser;
  return (20 == i64BotID) ? DM_TRUE : DM_FALSE;
}

int main(void)
{
  char acDir[256];
  char acDb[320];
  char acSql[4096];
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stHooks;
  bf_api_local_rpc_opt_st stRpc;
  dfx_cap_st stDfx;
  remote_peer_mock_st stRemote;
  bf_api_mcp_opt_st stMcpOpt;
  uint16 u16Port = 0u;
  char acTokMgr[128] = "";
  int64 i64Now = bf_now_utc_ms();
  int iRc = DM_OK;
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  (void)snprintf(acDir, sizeof(acDir), "/tmp/bf656_657_test_%d", (int)getpid());
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755u), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/chat.db", acDir);

  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(
      bf_svc_sec_init(&(bf_svc_sec_hooks_st){.pcDataDir = acDir, .bIsolatedSecrets = DM_TRUE}),
      DM_OK);
  ASSERT_EQ(
      bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-local", .u32DebounceMs = 50u}),
      DM_OK);
  bf_svc_sync_set_epoch(1u, DM_TRUE);
  bf_svc_sync_set_primary("dev-local");
  ASSERT_EQ(bf_svc_sync_transport_start(0u, NULL), DM_OK);
  memset(&stWs, 0, sizeof(stWs));
  stWs.pcLocalDeviceID = "dev-local";
  stWs.pcLocalOs = dm_os_platform_tag();
  stWs.pcBackupDir = acDir;
  bf_ws_wire_default_hooks(&stWs);
  ASSERT_EQ(bf_biz_workspace_init(&stWs), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "dev-local";
  bf_chat_wire_default_hooks(&stHooks);
  stHooks.pfIsExecDeviceAllowed = hook_always_allow_dev;
  ASSERT_EQ(bf_biz_chat_init(&stHooks), DM_OK);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.pcLocalDeviceID = "dev-local";
  stRpc.pcDataDir = acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpc), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stRemote, 0, sizeof(stRemote));
  bf_str_copy(stRemote.acParentWorkDir, sizeof(stRemote.acParentWorkDir), "C:/work/win_repo");
  ASSERT_EQ(sync_peer_register("dev-remote", NULL, DM_TRUE, mock_remote_peer_tx, &stRemote), DM_OK);
  sync_peer_set_authed("dev-remote", DM_TRUE);

  memset(&stDfx, 0, sizeof(stDfx));
  bf_dfx_log_set_sink(on_dfx_line, &stDfx);

  /* 构造项目、切换用 Bot、本机父 Bot（有/无 work_dir）、管理 Bot（MCP 调 worker_spawn） */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id, proj_uid, name, manager_bot_id, created_ms, updated_ms) "
      "VALUES(1, 'proj-bf656', 'BF656Proj', 20, %lld, %lld);"
      "INSERT INTO chat_bot(id, bot_uid, proj_id, name, exec_device_id, bind_epoch, org_role, "
      "created_ms, updated_ms) VALUES "
      "(20, 'bot-mgr-20', 1, 'Mgr', 'dev-local', 1, 'foreman', %lld, %lld),"
      "(21, 'bot-switch-21', 1, 'SwitchBot', 'dev-a', 1, 'worker', %lld, %lld),"
      "(22, 'bot-parent-local', 1, 'ParentLocal', 'dev-local', 1, 'worker', %lld, %lld),"
      "(23, 'bot-parent-empty', 1, 'ParentEmpty', 'dev-local', 1, 'worker', %lld, %lld),"
      "(24, 'bot-parent-remote', 1, 'ParentRemote', 'dev-remote', 1, 'worker', %lld, %lld);"
      "INSERT INTO chat_bot_device_binding "
      "(bot_id, device_id, vendor, model, effort, perm_mode, service_tier, enabled, extra_json, "
      "updated_ms) VALUES "
      "(21, 'dev-a', 'codex', 'o3', 'high', 'turbo', 'fast', 1, '{}', %lld),"
      "(21, 'dev-c', 'codex', 'old', 'medium', 'default', 'std', 0, '{}', %lld),"
      "(22, 'dev-local', 'codex', 'o3', 'high', 'turbo', 'fast', 1, '{}', %lld),"
      "(23, 'dev-local', 'codex', 'o3', 'high', 'turbo', 'fast', 1, '{}', %lld),"
      "(24, 'dev-remote', 'codex', 'o3', 'high', 'turbo', 'fast', 1, '{}', %lld);"
      "INSERT INTO ws_bot_work_dir(bot_uid, device_id, local_work_dir, path_exists, updated_ms) "
      "VALUES('bot-parent-local', 'dev-local', '/tmp/parent_local_repo', 1, %lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now);
  ASSERT_EQ(run_sql(acSql), DM_OK);

  /* TC-BF656-01: DevA(turbo, high, fast) -> DevB(无历史行) 完整保留 */
  {
    epoch_wait_st stEW = {1, DM_FAILD, 0};
    bot_wait_st stBW = {1, DM_FAILD, {0}};
    ASSERT_EQ(bf_chat_bot_commit_exec_switch(21, "dev-b", 1, on_epoch_done, &stEW), DM_OK);
    pump_until(&stEW.iPending, 2000u);
    ASSERT_EQ(stEW.iRc, DM_OK);
    ASSERT_EQ(stEW.i64Epoch, 2);

    ASSERT_EQ(bf_chat_bot_get(21, on_bot_done, &stBW), DM_OK);
    pump_until(&stBW.iPending, 2000u);
    ASSERT_EQ(stBW.iRc, DM_OK);
    ASSERT_EQ(strcmp(stBW.stBot.acExecDeviceID, "dev-b"), 0);
    ASSERT_EQ(strcmp(stBW.stBot.acPermMode, "turbo"), 0);
    ASSERT_EQ(strcmp(stBW.stBot.acEffort, "high"), 0);
    ASSERT_EQ(strcmp(stBW.stBot.acServiceTier, "fast"), 0);
    ASSERT_TRUE(DM_TRUE == dfx_has(&stDfx, "BOT_EXEC_SWITCH", "perm=turbo"));
  }

  /* TC-BF656-02: DevB(turbo, high, fast) -> DevC(已有历史禁用行 default/medium) 完整覆盖 */
  {
    epoch_wait_st stEW = {1, DM_FAILD, 0};
    bot_wait_st stBW = {1, DM_FAILD, {0}};
    ASSERT_EQ(bf_chat_bot_commit_exec_switch(21, "dev-c", 2, on_epoch_done, &stEW), DM_OK);
    pump_until(&stEW.iPending, 2000u);
    ASSERT_EQ(stEW.iRc, DM_OK);
    ASSERT_EQ(stEW.i64Epoch, 3);

    ASSERT_EQ(bf_chat_bot_get(21, on_bot_done, &stBW), DM_OK);
    pump_until(&stBW.iPending, 2000u);
    ASSERT_EQ(stBW.iRc, DM_OK);
    ASSERT_EQ(strcmp(stBW.stBot.acExecDeviceID, "dev-c"), 0);
    ASSERT_EQ(strcmp(stBW.stBot.acPermMode, "turbo"), 0);
    ASSERT_EQ(strcmp(stBW.stBot.acEffort, "high"), 0);
    ASSERT_EQ(strcmp(stBW.stBot.acServiceTier, "fast"), 0);
  }

  /* TC-BF657-01: 本机父 Bot 绑定 ws_bot_work_dir(""/"local"/显式ID 归一) + worker_spawn 自动继承 */
  {
    const char *apcDevs[3] = {"", "local", "dev-local"};
    uint32 u32I = 0u;
    bf_chat_worker_spawn_in_st stIn;
    spawn_wait_st stSW;

    for (u32I = 0u; u32I < 3u; u32I++)
    {
      simple_db_job_st stJ;
      memset(&stJ, 0, sizeof(stJ));
      stJ.iPending = 1;
      stJ.pcSql = apcDevs[u32I];
      ASSERT_EQ(dm_db_submit(db_get_wd_test, db_simple_done, &stJ), DM_OK);
      pump_until(&stJ.iPending, 2000u);
      ASSERT_EQ(stJ.iRc, DM_OK);
      ASSERT_EQ(strcmp(stJ.acOut, "/tmp/parent_local_repo"), 0);
    }

    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ParentBotID = 22;
    stIn.pcLabel = "inh-local";
    memset(&stSW, 0, sizeof(stSW));
    stSW.iPending = 1;
    ASSERT_EQ(bf_chat_worker_spawn(&stIn, on_spawn_done, &stSW), DM_OK);
    pump_until(&stSW.iPending, 3000u);
    ASSERT_EQ(stSW.iRc, DM_OK);
    ASSERT_EQ(stSW.stOut.bRemoteExec, DM_FALSE);
    ASSERT_EQ(stSW.stOut.bWorkDirInherited, DM_TRUE);
    ASSERT_EQ(strcmp(stSW.stOut.acWorkDir, "/tmp/parent_local_repo"), 0);
    ASSERT_TRUE(DM_TRUE == dfx_has(&stDfx, "WORKER_SPAWN", "workdir_inh=1"));
  }

  /* TC-BF657-02: 显式 work_dir 优先不覆盖；父无绑定保持 "" */
  {
    bf_chat_worker_spawn_in_st stIn;
    spawn_wait_st stSW;

    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ParentBotID = 22;
    stIn.pcLabel = "override-local";
    stIn.pcWorkDir = "/tmp/override";
    memset(&stSW, 0, sizeof(stSW));
    stSW.iPending = 1;
    ASSERT_EQ(bf_chat_worker_spawn(&stIn, on_spawn_done, &stSW), DM_OK);
    pump_until(&stSW.iPending, 3000u);
    ASSERT_EQ(stSW.iRc, DM_OK);
    ASSERT_EQ(stSW.stOut.bWorkDirInherited, DM_FALSE);
    ASSERT_EQ(strcmp(stSW.stOut.acWorkDir, "/tmp/override"), 0);

    memset(&stIn, 0, sizeof(stIn));
    stIn.i64ParentBotID = 23;
    stIn.pcLabel = "empty-parent";
    memset(&stSW, 0, sizeof(stSW));
    stSW.iPending = 1;
    ASSERT_EQ(bf_chat_worker_spawn(&stIn, on_spawn_done, &stSW), DM_OK);
    pump_until(&stSW.iPending, 3000u);
    ASSERT_EQ(stSW.iRc, DM_OK);
    ASSERT_EQ(stSW.stOut.acWorkDir[0], '\0');
  }

  /* 启动 MCP server 并签发管理 Bot token 供 TC-BF657-03/04 双入口验证 */
  memset(&stMcpOpt, 0, sizeof(stMcpOpt));
  stMcpOpt.u16Port = 0u;
  stMcpOpt.bPreserveHttpConfig = DM_TRUE;
  stMcpOpt.pfIsManagerBot = hook_is_mgr_bot;
  ASSERT_EQ(bf_api_mcp_start(&stMcpOpt), DM_OK);
  u16Port = bf_api_mcp_port();
  ASSERT_TRUE(u16Port > 0u);
  ASSERT_EQ(gate_token_issue(1, 20, acTokMgr, sizeof(acTokMgr)), DM_OK);

  /* TC-BF657-03: 远端执行机空 work_dir -> Local RPC 5934 与 MCP 双入口均触发 6433->6434 */
  {
    const char *pcReq1 = "{\"parent_bot_id\":24,\"label\":\"rem-rpc\"}";
    bf_api_rpc_resp_st stResp;
    dm_json_doc_t *pstDoc = NULL;
    char acMcpBody[512];
    char acMcpResp[16384];
    int iStatus = 0;

    stRemote.u32GetCnt = 0u;
    stRemote.u32SetCnt = 0u;
    stRemote.iGetRc = DM_OK;
    stRemote.iSetRc = DM_OK;
    ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_WORKER_SPAWN, pcReq1,
                                        strlen(pcReq1), &stResp),
              DM_OK);
    pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, NULL);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_EQ(strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/work_dir", ""), "C:/work/win_repo"),
              0);
    dm_json_doc_free(pstDoc);
    bf_api_local_rpc_resp_free(&stResp);
    ASSERT_EQ(stRemote.u32GetCnt, 1u);
    ASSERT_EQ(stRemote.u32SetCnt, 1u);
    ASSERT_EQ(strcmp(stRemote.acLastSetDir, "C:/work/win_repo"), 0);

    stRemote.u32GetCnt = 0u;
    stRemote.u32SetCnt = 0u;
    (void)snprintf(acMcpBody, sizeof(acMcpBody),
                   "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_worker_spawn\","
                   "\"arguments\":{\"parent_bot_uid\":\"bot-parent-remote\","
                   "\"label\":\"rem-mcp\"}}}");
    ASSERT_EQ(mcp_post_json(u16Port, acTokMgr, acMcpBody, &iStatus, acMcpResp, sizeof(acMcpResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acMcpResp, "C:/work/win_repo"));
    ASSERT_EQ(stRemote.u32GetCnt, 1u);
    ASSERT_EQ(stRemote.u32SetCnt, 1u);
  }

  /* TC-BF657-04: 隐式远端继承 6433/6434 失败 best-effort 返回 ok:true + work_dir=""；显式失败返错
   */
  {
    bf_api_rpc_resp_st stResp;
    dm_json_doc_t *pstDoc = NULL;
    char acMcpBody[512];
    char acMcpResp[16384];
    int iStatus = 0;

    /* 5934: 6433 GET 超时 -> best-effort OK, work_dir="" */
    {
      const char *pcReq2 = "{\"parent_bot_id\":24,\"label\":\"rem-rpc-fail\"}";
      stRemote.iGetRc = DM_TIMEOUT;
      stRemote.iSetRc = DM_OK;
      ASSERT_EQ(bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_WORKER_SPAWN, pcReq2,
                                          strlen(pcReq2), &stResp),
                DM_OK);
    }
    pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 0u, NULL);
    ASSERT_TRUE(NULL != pstDoc);
    ASSERT_EQ(strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/work_dir", "x"), ""), 0);
    dm_json_doc_free(pstDoc);
    bf_api_local_rpc_resp_free(&stResp);

    /* MCP: 6434 SET 失败 -> best-effort OK, work_dir="" */
    stRemote.iGetRc = DM_OK;
    stRemote.iSetRc = DM_IO;
    (void)snprintf(acMcpBody, sizeof(acMcpBody),
                   "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\","
                   "\"params\":{\"name\":\"botflow_worker_spawn\","
                   "\"arguments\":{\"parent_bot_uid\":\"bot-parent-remote\","
                   "\"label\":\"rem-mcp-fail\"}}}");
    ASSERT_EQ(mcp_post_json(u16Port, acTokMgr, acMcpBody, &iStatus, acMcpResp, sizeof(acMcpResp)),
              DM_OK);
    ASSERT_EQ(iStatus, 200);
    ASSERT_TRUE(NULL != strstr(acMcpResp, "\\\"ok\\\":true"));
    ASSERT_TRUE(NULL != strstr(acMcpResp, "\\\"work_dir\\\":\\\"\\\""));
    ASSERT_TRUE(DM_TRUE == dfx_has(&stDfx, "WORKER_WORKDIR_INH_FAIL", "step="));

    /* 显式 work_dir 远端 6434 SET 失败 -> 保持严格返错语义（先退役 1 个测试分身避免撞 7 配额） */
    ASSERT_EQ(run_sql("UPDATE chat_bot SET retired_ms=1 WHERE id=25;"), DM_OK);
    {
      const char *pcReq3 =
          "{\"parent_bot_id\":24,\"label\":\"rem-exp-fail\",\"work_dir\":\"C:/explicit\"}";
      stRemote.iSetRc = DM_IO;
      iRc = bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_BOT_WORKER_SPAWN, pcReq3,
                                      strlen(pcReq3), &stResp);
      ASSERT_EQ(iRc, DM_IO);
      bf_api_local_rpc_resp_free(&stResp);
    }
  }

  bf_api_mcp_stop();
  bf_dfx_log_set_sink(NULL, NULL);
  bf_api_local_rpc_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_link_fini();
  dm_db_close();
  pump_ms(30u);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
    dm_mem_dump();
  ASSERT_EQ(uLeaked, 0u);
  (void)printf("[PASS] test_bf656_bf657_switch_perm_spawn_workdir (6/6 TCs, leaked_bytes=%zu)\n",
               uLeaked);
  return 0;
}
