/**
 * @file test_bf836_rpc_session_iso.c
 * @brief BF-836 T3-B2b real-core security tests: 0x04 negative (-202004),
 *        MOBILE enum fence (6441) & DM_PERM (6442..6444), SWITCHING rejection,
 *        0s-grace MCP & WS 4401 kick, push REPLAY_GAP, exit-42 hook,
 *        and pending_cleanup_account_ids[] emission & ack_cleanup (0B leak).
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "api/mcp_server/bf_api_mcp.h"
#include "biz/cluster/bf_biz_account_reg.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_rturn_priv.h"
#include "biz/tool/bf_biz_tool.h"
#include "common/bf_common_util.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/http.h>
#include <dm/json.h>
#include <dm/link.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern int gate_acct_vault_init(const char *pcRootDir);
extern void gate_acct_vault_fini(void);
extern void gate_acct_vault_lock(void);
extern int gate_acct_vault_begin_remove(const char *pcAcct);
extern int gate_acct_vault_remove(const char *pcAcct, const char *pcDirOpt);
extern int gate_acct_vault_get_active_dek(char *pcOut, size_t uCap, uint8 au8Dek[32]);
extern int gate_acct_vault_activate(const char *pcAcct, const char *pcDirOpt, uint8 au8Dek[32],
                                    char *pcRef, size_t uCap);
extern int gate_acct_vault_activate_or_provision(const char *pcAcct, const char *pcDirOpt);
extern void bf_rpc_session_set_root_dir(const char *pcRootDir);
extern void bf_rpc_session_set_exit_hook(bf_rpc_acct_exit_cb pfHook, void *pvUser);
extern int bf_api_local_rpc_dispatch(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                     dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                     dm_in size_t uReqLen, dm_out bf_api_rpc_resp_st *pstRespOut);
extern void bf_api_local_rpc_resp_free(dm_io bf_api_rpc_resp_st *pstResp);

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct env_backup
{
  bool_t bHome, bUser, bData;
  char acHome[512], acUser[512], acData[512];
} env_backup_st;

static void env_iso_enter(const char *pcDir, env_backup_st *pstB)
{
  size_t uSz = 0u;
  memset(pstB, 0, sizeof(*pstB));
  uSz = sizeof(pstB->acHome);
  if (DM_OK == dm_os_getenv("HOME", pstB->acHome, &uSz))
    pstB->bHome = DM_TRUE;
  uSz = sizeof(pstB->acUser);
  if (DM_OK == dm_os_getenv("USERPROFILE", pstB->acUser, &uSz))
    pstB->bUser = DM_TRUE;
  uSz = sizeof(pstB->acData);
  if (DM_OK == dm_os_getenv("BOTFLOW_DATA_DIR", pstB->acData, &uSz))
    pstB->bData = DM_TRUE;
  (void)dm_os_setenv("HOME", pcDir);
  (void)dm_os_setenv("USERPROFILE", pcDir);
  (void)dm_os_setenv("BOTFLOW_DATA_DIR", pcDir);
}

static void env_iso_leave(const env_backup_st *pstB)
{
  if (DM_TRUE == pstB->bHome)
    (void)dm_os_setenv("HOME", pstB->acHome);
  else
    (void)dm_os_unsetenv("HOME");
  if (DM_TRUE == pstB->bUser)
    (void)dm_os_setenv("USERPROFILE", pstB->acUser);
  else
    (void)dm_os_unsetenv("USERPROFILE");
  if (DM_TRUE == pstB->bData)
    (void)dm_os_setenv("BOTFLOW_DATA_DIR", pstB->acData);
  else
    (void)dm_os_unsetenv("BOTFLOW_DATA_DIR");
}

typedef struct http_cap
{
  int iStatus;
  char acBody[4096];
} http_cap_st;

static void on_http_cap(dm_in int iStatus, dm_in const char *pcBody, dm_in size_t uLen,
                        dm_io void *pvUser)
{
  http_cap_st *pstC = (http_cap_st *)pvUser;
  size_t uCopy = (uLen < (sizeof(pstC->acBody) - 1u)) ? uLen : (sizeof(pstC->acBody) - 1u);
  pstC->iStatus = iStatus;
  if ((NULL != pcBody) && (uCopy > 0u))
    memcpy(pstC->acBody, pcBody, uCopy);
  pstC->acBody[uCopy] = '\0';
}

typedef struct ws_cap
{
  uint32 u32Count;
  bool_t bSaw4401Closed;
  char acLast[512];
} ws_cap_st;

static void on_ws_cap(dm_in dm_conn_id_t u64ConnID, dm_in const char *pcFrame, dm_in size_t uLen,
                      dm_in bool_t bClosed, dm_io void *pvUser)
{
  ws_cap_st *pstC = (ws_cap_st *)pvUser;
  size_t uCopy = (uLen < (sizeof(pstC->acLast) - 1u)) ? uLen : (sizeof(pstC->acLast) - 1u);
  (void)u64ConnID;
  pstC->u32Count++;
  if ((NULL != pcFrame) && (uCopy > 0u))
    memcpy(pstC->acLast, pcFrame, uCopy);
  pstC->acLast[uCopy] = '\0';
  if ((DM_TRUE == bClosed) && (NULL != strstr(pstC->acLast, "4401")))
    pstC->bSaw4401Closed = DM_TRUE;
}

static int g_iExitCodeCap = 0;
static int g_iShutdownCap = 0;

static void on_exit_cap(dm_in int iExitCode, dm_io void *pvUser)
{
  int *piOut = (int *)pvUser;
  *piOut = iExitCode;
}

static void on_shutdown_cap(dm_io void *pvUser)
{
  int *piOut = (int *)pvUser;
  (*piOut)++;
}

static void bytes_to_hex(const uint8 *pu8, size_t uN, char *pcOut)
{
  static const char s_acH[] = "0123456789abcdef";
  size_t uI = 0u;
  for (uI = 0u; uI < uN; uI++)
  {
    pcOut[uI * 2u] = s_acH[(pu8[uI] >> 4u) & 0x0Fu];
    pcOut[uI * 2u + 1u] = s_acH[pu8[uI] & 0x0Fu];
  }
  pcOut[uN * 2u] = '\0';
}

static int extract_str(const char *pcJson, const char *pcPtr, char *pcOut, size_t uCap)
{
  dm_json_doc_t *pstD = dm_json_read(pcJson, strlen(pcJson), 16384u, NULL);
  const char *pcV = NULL;
  if (NULL == pstD)
    return DM_JSON_SYNTAX;
  pcV = dm_json_str(dm_json_doc_root(pstD), pcPtr, NULL);
  if ((NULL == pcV) || ('\0' == pcV[0]))
  {
    dm_json_doc_free(pstD);
    return DM_NOT_FOUND;
  }
  bf_str_copy(pcOut, uCap, pcV);
  dm_json_doc_free(pstD);
  return DM_OK;
}

typedef struct upl_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWr1;
  dm_write_st stWr2;
  char acPart1[1024];
  char acPart2[256];
  size_t uPart1Len;
  size_t uPart2Len;
  bool_t bPart1Sent;
  bool_t bPart2Queued;
  bool_t bConnected;
  bool_t bDone;
  char acResp[4096];
  size_t uRespLen;
} upl_cli_st;

static void upl__on_close(dm_in dm_handle_st *pstH)
{
  ((upl_cli_st *)pstH->data)->bDone = DM_TRUE;
}
static void upl__on_alloc(dm_in dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uSug;
  pstB->base = (char *)dm_malloc_tag(2048u, DM_MEM_TAG_SCENARIO);
  pstB->len = (NULL != pstB->base) ? 2048u : 0u;
}
static void upl__on_read(dm_in dm_stream_st *pstS, dm_in ssize_t nRead, dm_in const dm_buf_st *pstB)
{
  upl_cli_st *pstC = (upl_cli_st *)pstS->data;
  if (nRead > 0)
  {
    size_t uAdd = (size_t)nRead;
    if (pstC->uRespLen + uAdd >= sizeof(pstC->acResp))
      uAdd = sizeof(pstC->acResp) - 1u - pstC->uRespLen;
    memcpy(pstC->acResp + pstC->uRespLen, pstB->base, uAdd);
    pstC->uRespLen += uAdd;
    pstC->acResp[pstC->uRespLen] = '\0';
  }
  else
  {
    (void)dm_read_stop(pstS);
    if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
      dm_close((dm_handle_st *)&pstC->stTcp, upl__on_close);
  }
  if (NULL != pstB->base)
    dm_free_tag(pstB->base);
}
static void upl__on_wr1(dm_io dm_write_st *pstW, dm_in int iSt)
{
  upl_cli_st *pstC = (upl_cli_st *)pstW->data;
  (void)iSt;
  pstC->bPart1Sent = DM_TRUE;
}
static void upl__on_wr2(dm_io dm_write_st *pstW, dm_in int iSt)
{
  (void)pstW;
  (void)iSt;
}
static void upl__on_conn(dm_io dm_connect_st *pstReq, dm_in int iSt)
{
  upl_cli_st *pstC = (upl_cli_st *)pstReq->data;
  dm_buf_st stB;
  if (0 != iSt)
  {
    dm_close((dm_handle_st *)&pstC->stTcp, upl__on_close);
    return;
  }
  pstC->bConnected = DM_TRUE;
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, upl__on_alloc, upl__on_read);
  stB = dm_buf_init(pstC->acPart1, (uint32)pstC->uPart1Len);
  pstC->stWr1.data = pstC;
  (void)dm_write(&pstC->stWr1, (dm_stream_st *)&pstC->stTcp, &stB, 1u, upl__on_wr1);
}

static uint32 count_dir_entries(const char *pcDir)
{
  dm_fs_st stSc;
  dm_dirent_st stEnt;
  uint32 uCnt = 0u;
  memset(&stSc, 0, sizeof(stSc));
  if (dm_fs_scandir(NULL, &stSc, pcDir, 0, NULL) < 0)
  {
    dm_fs_req_cleanup(&stSc);
    return 0u;
  }
  while (0 == dm_fs_scandir_next(&stSc, &stEnt))
  {
    if ((NULL != stEnt.name) && (0 != strcmp(stEnt.name, ".")) && (0 != strcmp(stEnt.name, "..")))
      uCnt++;
  }
  dm_fs_req_cleanup(&stSc);
  return uCnt;
}

typedef struct cnt_job
{
  int iPending;
  int iRc;
  const char *pcSql;
  int64 i64Cnt;
} cnt_job_st;

static int cnt__db_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  cnt_job_st *pstJ = (cnt_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    pstJ->i64Cnt = dm_db_col_int64(pstS, 0);
  dm_db_finalize(pstS);
  return DM_OK;
}
static void cnt__db_done(dm_in int iRc, dm_io void *pvU)
{
  cnt_job_st *pstJ = (cnt_job_st *)pvU;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}
static int64 query_count_sync(const char *pcSql)
{
  cnt_job_st stJ;
  uint64 uEnd = (uint64)bf_now_mono_ms() + 3000u;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.pcSql = pcSql;
  if (DM_OK != dm_db_submit(cnt__db_fn, cnt__db_done, &stJ))
    return -1;
  while ((0 != stJ.iPending) && ((uint64)bf_now_mono_ms() < uEnd))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  return (DM_OK == stJ.iRc) ? stJ.i64Cnt : -1;
}

static int run_wire_upload_req(uint16 u16Port, const char *pcPart1, const char *pcPart2Opt,
                               bool_t bTriggerSwitchMid, int *piStatusOut, char *pcRespOut,
                               size_t uCap)
{
  upl_cli_st stC;
  struct sockaddr_in stAddr;
  uint64 uEnd = 0u;
  memset(&stC, 0, sizeof(stC));
  bf_str_copy(stC.acPart1, sizeof(stC.acPart1), pcPart1);
  stC.uPart1Len = strlen(stC.acPart1);
  if (NULL != pcPart2Opt)
  {
    bf_str_copy(stC.acPart2, sizeof(stC.acPart2), pcPart2Opt);
    stC.uPart2Len = strlen(stC.acPart2);
  }
  if (0 != dm_tcp_init(dm_default_loop(), &stC.stTcp))
    return DM_IO;
  stC.stTcp.data = &stC;
  stC.stConn.data = &stC;
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  if (0 != dm_tcp_connect(&stC.stConn, &stC.stTcp, (const struct sockaddr *)&stAddr, upl__on_conn))
    return DM_IO;
  uEnd = (uint64)bf_now_mono_ms() + 4000u;
  while ((DM_FALSE == stC.bDone) && ((uint64)bf_now_mono_ms() < uEnd))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    if ((DM_TRUE == stC.bPart1Sent) && (stC.uPart2Len > 0u) && (DM_FALSE == stC.bPart2Queued))
    {
      uint64 uPump = (uint64)bf_now_mono_ms() + 30u;
      while ((uint64)bf_now_mono_ms() < uPump)
      {
        (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
        dm_sleep(2u);
      }
      if (DM_TRUE == bTriggerSwitchMid)
        bf_rpc_session_set_switch_state(DM_TRUE);
      {
        dm_buf_st stB2 = dm_buf_init(stC.acPart2, (uint32)stC.uPart2Len);
        (void)dm_write(&stC.stWr2, (dm_stream_st *)&stC.stTcp, &stB2, 1u, upl__on_wr2);
      }
      stC.bPart2Queued = DM_TRUE;
    }
    dm_sleep(2u);
  }
  if (NULL != piStatusOut)
  {
    const char *pcSp = strchr(stC.acResp, ' ');
    *piStatusOut = (NULL != pcSp) ? atoi(pcSp + 1) : 0;
  }
  bf_str_copy(pcRespOut, uCap, stC.acResp);
  return (stC.uRespLen > 0u) ? DM_OK : DM_TIMEOUT;
}

static int case9_r2f_upload_stream_fence(const bf_api_local_rpc_opt_st *pstBaseOpt,
                                         const char *pcDataDir)
{
  bf_api_local_rpc_opt_st stOpt = *pstBaseOpt;
  bf_svc_blob_opt_st stBlobOpt;
  char acAttachDir[512] = {0}, acCasRoot[512] = {0};
  char acPart1[1024], acResp[4096];
  uint16 u16Port = 0u;
  int iSt = 0;

  bf_api_local_rpc_fini();
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_link_init());
  memset(&stBlobOpt, 0, sizeof(stBlobOpt));
  stBlobOpt.pcDataDir = pcDataDir;
  CHECK(DM_OK == bf_svc_blob_init(&stBlobOpt));
  CHECK(DM_OK == bf_biz_tool_migrate_db(dm_db_init_handle()));
  stOpt.pcLocalHost = "127.0.0.1";
  for (uint16 uTry = 0u; uTry < 32u; uTry++)
  {
    u16Port = (uint16)(23400u + ((unsigned)dm_os_getpid() % 10000u) + uTry);
    stOpt.u16HttpPort = u16Port;
    if (DM_OK == bf_api_local_rpc_init(&stOpt))
      break;
    u16Port = 0u;
  }
  CHECK(0u != u16Port);
  dm_set_init_phase(DM_FALSE);

  CHECK(DM_TRUE == bf_biz_tool_get_managed_attach_dir(acAttachDir, sizeof(acAttachDir)));
  (void)snprintf(acCasRoot, sizeof(acCasRoot), "%s/files/blobs/sha256", pcDataDir);

  /* 9a: Wire POST /file/upload started during switch -> HTTP 503 + -202019 (NOT plain 400) */
  bf_rpc_session_set_switch_state(DM_TRUE);
  (void)snprintf(acPart1, sizeof(acPart1),
                 "POST /file/upload HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "X-BotFlow-Token: desk_secret_tok_bf836\r\n"
                 "X-BotFlow-Filename: sw_start.txt\r\nX-BotFlow-Proj-Id: 1\r\n"
                 "Content-Length: 12\r\nConnection: close\r\n\r\nhello-switch",
                 (unsigned)u16Port);
  CHECK(DM_OK ==
        run_wire_upload_req(u16Port, acPart1, NULL, DM_FALSE, &iSt, acResp, sizeof(acResp)));
  CHECK((503 == iSt) && (NULL != strstr(acResp, "-202019")));
  CHECK(0u == count_dir_entries(acAttachDir));
  CHECK(0 == query_count_sync("SELECT COUNT(*) FROM blob_index;"));
  CHECK(0 == query_count_sync("SELECT COUNT(*) FROM tool_attach_idx;"));
  bf_rpc_session_set_switch_state(DM_FALSE);

  /* 9b: Open wire stream split across 2 TCP sends -> mid-stream switch cancels in chunk -> 503 */
  (void)snprintf(acPart1, sizeof(acPart1),
                 "POST /file/upload HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "X-BotFlow-Token: desk_secret_tok_bf836\r\n"
                 "X-BotFlow-Filename: mid_chunk.txt\r\nX-BotFlow-Proj-Id: 1\r\n"
                 "Content-Length: 24\r\nConnection: close\r\n\r\nfirst-half!!",
                 (unsigned)u16Port);
  CHECK(DM_OK == run_wire_upload_req(u16Port, acPart1, "second-half!", DM_TRUE, &iSt, acResp,
                                     sizeof(acResp)));
  CHECK((503 == iSt) && (NULL != strstr(acResp, "-202019")));
  CHECK(0u == count_dir_entries(acAttachDir));
  CHECK(0u == count_dir_entries(acCasRoot));
  CHECK(0 == query_count_sync("SELECT COUNT(*) FROM blob_index;"));
  CHECK(0 == query_count_sync("SELECT COUNT(*) FROM tool_attach_idx;"));
  bf_rpc_session_set_switch_state(DM_FALSE);

  /* 9c: Deterministic auth_epoch bump AFTER last chunk, BEFORE upload_end -> unlinks & 0 CAS/DB */
  {
    dm_http_req_st stReq;
    void *pvCtx = NULL;
    static const uint8 s_au8Body[] = "chunk-before-epoch-bump";
    memset(&stReq, 0, sizeof(stReq));
    stReq.u64ConnID = 0u;
    stReq.pcMethod = "POST";
    stReq.pcPath = "/file/upload";
    stReq.pcQuery = "filename=end_fence.txt&proj_id=1";
    stReq.pcAuthHeader = "Bearer desk_secret_tok_bf836";
    CHECK(DM_OK == bf__on_http_upload_head(&stReq, NULL, &pvCtx));
    CHECK(NULL != pvCtx);
    CHECK(DM_OK == bf__on_http_upload_chunk(pvCtx, s_au8Body, (uint32)(sizeof(s_au8Body) - 1u)));
    CHECK(1u == count_dir_entries(acAttachDir));
    bf__rpc_iso_on_logout(); /* bumps u64AuthEpoch without setting switching latch */
    bf__on_http_upload_end(pvCtx, DM_OK);
    CHECK(0u == count_dir_entries(acAttachDir));
    CHECK(0u == count_dir_entries(acCasRoot));
    CHECK(0 == query_count_sync("SELECT COUNT(*) FROM blob_index;"));
    CHECK(0 == query_count_sync("SELECT COUNT(*) FROM tool_attach_idx;"));
  }

  /* 9d: Positive control: healthy wire upload succeeds with HTTP 200 */
  (void)snprintf(acPart1, sizeof(acPart1),
                 "POST /file/upload HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n"
                 "X-BotFlow-Token: desk_secret_tok_bf836\r\n"
                 "X-BotFlow-Filename: healthy.txt\r\nX-BotFlow-Proj-Id: 1\r\n"
                 "Content-Length: 10\r\nConnection: close\r\n\r\nhealthy-ok",
                 (unsigned)u16Port);
  CHECK(DM_OK ==
        run_wire_upload_req(u16Port, acPart1, NULL, DM_FALSE, &iSt, acResp, sizeof(acResp)));
  CHECK((200 == iSt) && (NULL != strstr(acResp, "\"ok\":true")));
  CHECK(1 == query_count_sync("SELECT COUNT(*) FROM blob_index;"));
  CHECK(1 == query_count_sync("SELECT COUNT(*) FROM tool_attach_idx;"));

  bf_api_local_rpc_fini();
  bf_svc_blob_fini();
  dm_link_fini();
  for (uint32 uD = 0u; (uD < 64u) && (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT)); uD++)
    continue;
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == bf_api_local_rpc_init(pstBaseOpt));
  dm_set_init_phase(DM_FALSE);
  printf("  [PASS] Case 9 (R2-F): wire 503/-202019 on switch, mid-chunk & pre-end epoch fence "
         "(0 temp/CAS/DB), healthy 200 OK\n");
  return 0;
}

static int case10_r2d_vault_remove_errors(const char *pcRoot, const char *pcAcctA,
                                          const char *pcKekHex)
{
  bf_api_rpc_resp_st stResp;
  bf_acct_reg_snapshot_st stReg;
  char acAcctD[40] = {0}, acAcctE[40] = {0}, acReq[512];
  char acKeyring[512], acBlocker[576], acActiveOut[40] = {0};
  char *pcSavedKr = NULL;
  size_t uSavedKrLen = 0u;
  uint64 u64EpochBefore = 0u;

  /* Add Delta & Echo while unlocked, then switch active to Delta (in-proc L1) */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"account_name\":\"Delta\",\"passphrase\":\"DeltaPass!2026\"}");
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_DEV_ACCOUNT_ADD,
                                           acReq, strlen(acReq), &stResp));
  CHECK(DM_OK == extract_str(stResp.pcJson, "/account_id", acAcctD, sizeof(acAcctD)));
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"account_name\":\"Echo\",\"passphrase\":\"EchoPass!2026\"}");
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_DEV_ACCOUNT_ADD,
                                           acReq, strlen(acReq), &stResp));
  CHECK(DM_OK == extract_str(stResp.pcJson, "/account_id", acAcctE, sizeof(acAcctE)));
  bf_api_local_rpc_resp_free(&stResp);

  bf_rpc_session_set_rebind_supported(DM_FALSE);
  (void)snprintf(acReq, sizeof(acReq), "{\"target_account_id\":\"%s\",\"mode\":\"force\"}",
                 acAcctD);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_DEV_ACCOUNT_SWITCH, acReq, strlen(acReq),
                                           &stResp));
  bf_api_local_rpc_resp_free(&stResp);

  /* 10a: Locked vault rejects BOTH non-active Echo & active Delta with -202006 (0 mutation) */
  gate_acct_vault_lock();
  u64EpochBefore = bf__rpc_session_auth_epoch();
  g_iShutdownCap = 0;
  (void)snprintf(acReq, sizeof(acReq), "{\"account_id\":\"%s\",\"confirm_account_name\":\"Echo\"}",
                 acAcctE);
  CHECK(BF_SEC_E_VAULT_LOCKED == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                                           BF_RPC_DEV_ACCOUNT_REMOVE, acReq,
                                                           strlen(acReq), &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_OK == bf_acct_reg_load(pcRoot, &stReg));
  {
    bool_t bFoundE = DM_FALSE;
    for (uint32 uI = 0u; uI < stReg.u32AccountCount; uI++)
      if ((0 == strcmp(stReg.astAccounts[uI].acAccountID, acAcctE)) &&
          (BF_ACCT_ST_ACTIVE == stReg.astAccounts[uI].eState))
        bFoundE = DM_TRUE;
    CHECK(DM_TRUE == bFoundE);
  }
  (void)snprintf(acReq, sizeof(acReq), "{\"account_id\":\"%s\",\"confirm_account_name\":\"Delta\"}",
                 acAcctD);
  CHECK(BF_SEC_E_VAULT_LOCKED == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                                           BF_RPC_DEV_ACCOUNT_REMOVE, acReq,
                                                           strlen(acReq), &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK((0 == g_iShutdownCap) && (u64EpochBefore == bf__rpc_session_auth_epoch()));

  /* Unlock vault again & mount active Delta */
  (void)snprintf(acReq, sizeof(acReq), "{\"kek_hex\":\"%s\"}", pcKekHex);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_SEC_VAULT_UNLOCK, acReq, strlen(acReq), &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_OK == gate_acct_vault_get_active_dek(acActiveOut, sizeof(acActiveOut), NULL));
  CHECK(0 == strcmp(acActiveOut, acAcctD));

  /* 10b: Keyring persistence failure -> explicit DM_IO, 0 registry/active-DEK split, retry OK */
  (void)snprintf(acKeyring, sizeof(acKeyring), "%s/accounts/keyring.bfva", pcRoot);
  (void)snprintf(acBlocker, sizeof(acBlocker), "%s/blocker", acKeyring);
  CHECK(DM_OK == dm_fs_read_file(acKeyring, 0u, &pcSavedKr, &uSavedKrLen));
  CHECK(DM_OK == dm_fs_rm_rf(acKeyring));
  CHECK(DM_OK == dm_fs_mkdir_p(acBlocker, 0700));

  /* Non-active Echo fails persistence error (DM_IO/DM_PERM) without mutating registry */
  (void)snprintf(acReq, sizeof(acReq), "{\"account_id\":\"%s\",\"confirm_account_name\":\"Echo\"}",
                 acAcctE);
  {
    int iRmRc = bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                          BF_RPC_DEV_ACCOUNT_REMOVE, acReq, strlen(acReq), &stResp);
    CHECK(((DM_IO == iRmRc) || (DM_PERM == iRmRc)) && (NULL != stResp.pcJson) &&
          (NULL != strstr(stResp.pcJson, "account vault remove failed")));
  }
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_OK == bf_acct_reg_load(pcRoot, &stReg));
  {
    bool_t bFoundE = DM_FALSE;
    for (uint32 uI = 0u; uI < stReg.u32AccountCount; uI++)
      if ((0 == strcmp(stReg.astAccounts[uI].acAccountID, acAcctE)) &&
          (BF_ACCT_ST_ACTIVE == stReg.astAccounts[uI].eState))
        bFoundE = DM_TRUE;
    CHECK(DM_TRUE == bFoundE);
  }

  /* Active Delta fails persistence error (DM_IO/DM_PERM) without teardown or unmounting DEK */
  g_iShutdownCap = 0;
  u64EpochBefore = bf__rpc_session_auth_epoch();
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"account_id\":\"%s\",\"confirm_account_name\":\"Delta\","
                 "\"fallback_account_id\":\"%s\"}",
                 acAcctD, pcAcctA);
  {
    int iRmRc = bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                          BF_RPC_DEV_ACCOUNT_REMOVE, acReq, strlen(acReq), &stResp);
    CHECK(((DM_IO == iRmRc) || (DM_PERM == iRmRc)) && (NULL != stResp.pcJson) &&
          (NULL != strstr(stResp.pcJson, "account vault remove failed")));
  }
  bf_api_local_rpc_resp_free(&stResp);
  CHECK((0 == g_iShutdownCap) && (u64EpochBefore == bf__rpc_session_auth_epoch()));
  CHECK(DM_OK == gate_acct_vault_get_active_dek(acActiveOut, sizeof(acActiveOut), NULL));
  CHECK(0 == strcmp(acActiveOut, acAcctD));

  /* Restore writable keyring path -> recoverable retry succeeds for Echo & Delta */
  CHECK(DM_OK == dm_fs_rm_rf(acKeyring));
  CHECK(DM_OK == dm_fs_write_atomic(acKeyring, pcSavedKr, uSavedKrLen, 0600));
  dm_free(pcSavedKr);
  pcSavedKr = NULL;

  (void)snprintf(acReq, sizeof(acReq), "{\"account_id\":\"%s\",\"confirm_account_name\":\"Echo\"}",
                 acAcctE);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_DEV_ACCOUNT_REMOVE, acReq, strlen(acReq),
                                           &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_NOT_FOUND == gate_acct_vault_remove(acAcctE, NULL));

  bf_rpc_session_set_rebind_supported(DM_TRUE);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"account_id\":\"%s\",\"confirm_account_name\":\"Delta\","
                 "\"fallback_account_id\":\"%s\"}",
                 acAcctD, pcAcctA);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_DEV_ACCOUNT_REMOVE, acReq, strlen(acReq),
                                           &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_NOT_FOUND == gate_acct_vault_remove(acAcctD, NULL));
  CHECK(1u == bf_acct_reg_sweep_deleting(pcRoot));
  CHECK(DM_OK == bf_acct_reg_load(pcRoot, &stReg));
  CHECK(0 == strcmp(stReg.acActiveAccountID, pcAcctA));
  bf_rpc_session_set_rebind_supported(DM_FALSE);
  bf_rpc_session_set_switch_state(DM_FALSE);
  printf("  [PASS] Case 10 (R2-D): locked vault (-202006) & keyring DM_IO fail-closed + "
         "recoverable retry + normal delete\n");
  return 0;
}

static void iso_test__set_reg_readonly(const char *pcRoot, const char *pcReg, bool_t bReadOnly)
{
  dm_fs_st stReq;
  if (DM_TRUE == bReadOnly)
  {
    memset(&stReq, 0, sizeof(stReq));
    (void)dm_fs_chmod(NULL, &stReq, pcReg, 0444, NULL);
    dm_fs_req_cleanup(&stReq);
    memset(&stReq, 0, sizeof(stReq));
    (void)dm_fs_chmod(NULL, &stReq, pcRoot, 0500, NULL);
    dm_fs_req_cleanup(&stReq);
  }
  else
  {
    memset(&stReq, 0, sizeof(stReq));
    (void)dm_fs_chmod(NULL, &stReq, pcRoot, 0700, NULL);
    dm_fs_req_cleanup(&stReq);
    memset(&stReq, 0, sizeof(stReq));
    (void)dm_fs_chmod(NULL, &stReq, pcReg, 0600, NULL);
    dm_fs_req_cleanup(&stReq);
  }
}

static bool_t iso_test__path_exists(const char *pcPath)
{
  dm_fs_st stFs;
  bool_t bEx = DM_FALSE;
  memset(&stFs, 0, sizeof(stFs));
  bEx = (0 == dm_fs_stat(NULL, &stFs, pcPath, NULL)) ? DM_TRUE : DM_FALSE;
  dm_fs_req_cleanup(&stFs);
  return bEx;
}

static bool_t iso_test__reg_has_state(const char *pcRoot, const char *pcAcct,
                                      bf_acct_state_et eState)
{
  bf_acct_reg_snapshot_st stReg;
  uint32 uI = 0u;
  if (DM_OK != bf_acct_reg_load(pcRoot, &stReg))
    return DM_FALSE;
  for (uI = 0u; uI < stReg.u32AccountCount; uI++)
    if ((0 == strcmp(stReg.astAccounts[uI].acAccountID, pcAcct)) &&
        (eState == stReg.astAccounts[uI].eState))
      return DM_TRUE;
  return DM_FALSE;
}

static int iso_test__case11_unlock_unavailable_recovery(const char *pcRoot, const char *pcReg,
                                                        const char *pcKekHex, const char *pcAcctF,
                                                        const char *pcDirF, const char *pcVaultF,
                                                        const char *pcRefF)
{
  char acReq[256], acAct[40] = {0}, acPlain[256] = {0};
  char *pcSavedReg = NULL;
  size_t uSavedRegLen = 0u, uPlainLen = 0u;
  bf_api_rpc_resp_st stResp;
  int iUnlockRc = DM_OK;

  /* 11b-2 (QA R4): pre-commit DELETING + corrupt/empty registry -> 4624 fails retryably,
   * preserves DELETING & vault.bfvs, blocks activate_or_provision; restore registry -> recovers */
  CHECK(DM_OK == gate_acct_vault_begin_remove(pcAcctF));
  CHECK(DM_OK == dm_fs_read_file(pcReg, 0u, &pcSavedReg, &uSavedRegLen));
  gate_acct_vault_fini();
  CHECK(DM_OK == gate_acct_vault_init(pcRoot));

  CHECK(DM_OK == dm_fs_write_atomic(pcReg, "{corrupt_registry_json", 22u, 0600));
  (void)snprintf(acReq, sizeof(acReq), "{\"kek_hex\":\"%s\"}", pcKekHex);
  iUnlockRc = bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_SEC_VAULT_UNLOCK,
                                        acReq, strlen(acReq), &stResp);
  CHECK(DM_OK != iUnlockRc);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_TRUE == iso_test__path_exists(pcVaultF));
  CHECK(BF_SEC_E_VAULT_LOCKED == gate_acct_vault_get_active_dek(acAct, sizeof(acAct), NULL));
  CHECK(DM_BUSY == gate_acct_vault_activate_or_provision(pcAcctF, pcDirF));

  /* Empty {} registry must also be treated as UNAVAILABLE (never confirmed-absent wipe) */
  CHECK(DM_OK == dm_fs_write_atomic(pcReg, "{}", 2u, 0600));
  iUnlockRc = bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_SEC_VAULT_UNLOCK,
                                        acReq, strlen(acReq), &stResp);
  CHECK(DM_OK != iUnlockRc);
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_TRUE == iso_test__path_exists(pcVaultF));

  /* Restore readable registry -> retry 4624 reconciles DELETING->ACTIVE & recovers original DEK */
  CHECK(DM_OK == dm_fs_write_atomic(pcReg, pcSavedReg, uSavedRegLen, 0600));
  dm_free(pcSavedReg);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_SEC_VAULT_UNLOCK, acReq, strlen(acReq), &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_TRUE == iso_test__path_exists(pcVaultF));
  CHECK(DM_OK == gate_acct_vault_get_active_dek(acAct, sizeof(acAct), NULL));
  CHECK(0 == strcmp(acAct, pcAcctF));
  CHECK(DM_OK == gate_vault_fetch_for_fill(pcRefF, acPlain, sizeof(acPlain), &uPlainLen));
  CHECK(0 == strcmp(acPlain, "FoxtrotSecret#836"));
  return 0;
}

static int case11_r2d_two_phase_boundaries(const char *pcRoot, const char *pcAcctA,
                                           const char *pcKekHex)
{
  bf_api_rpc_resp_st stResp;
  char acAcctF[40] = {0}, acAcctG[40] = {0}, acDirF[512] = {0}, acDirG[512] = {0};
  char acVaultF[576], acVaultG[576], acReg[576], acKr[576], acBlocker[600];
  char acReq[512], acRefF[65] = {0}, acRefG[65] = {0}, acAct[40], acPlain[256];
  char *pcSavedKr = NULL;
  size_t uSavedLen = 0u, uPlainLen = 0u;
  uint8 au8Pay[128];
  uint64 u64EpochBefore = 0u;
  int iRmRc = DM_OK;
  const char *pcSecF = "{\"secret\":\"FoxtrotSecret#836\",\"scope\":\"r2d.fox\"}";
  const char *pcSecG = "{\"secret\":\"GolfSecret#836\",\"scope\":\"r2d.golf\"}";

  (void)snprintf(acReg, sizeof(acReg), "%s/accounts_registry.json", pcRoot);
  (void)snprintf(acKr, sizeof(acKr), "%s/accounts/keyring.bfva", pcRoot);
  (void)snprintf(acBlocker, sizeof(acBlocker), "%s/blocker", acKr);

  /* Provision Foxtrot (active) & Golf (inactive), both with real encrypted secrets */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"account_name\":\"Foxtrot\",\"passphrase\":\"FoxPass!2026\"}");
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_DEV_ACCOUNT_ADD,
                                           acReq, strlen(acReq), &stResp));
  CHECK(DM_OK == extract_str(stResp.pcJson, "/account_id", acAcctF, sizeof(acAcctF)));
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"account_name\":\"Golf\",\"passphrase\":\"GolfPass!2026\"}");
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_DEV_ACCOUNT_ADD,
                                           acReq, strlen(acReq), &stResp));
  CHECK(DM_OK == extract_str(stResp.pcJson, "/account_id", acAcctG, sizeof(acAcctG)));
  bf_api_local_rpc_resp_free(&stResp);

  CHECK(DM_OK == bf_acct_reg_resolve_account_dir(pcRoot, acAcctF, acDirF, sizeof(acDirF)));
  CHECK(DM_OK == bf_acct_reg_resolve_account_dir(pcRoot, acAcctG, acDirG, sizeof(acDirG)));
  (void)snprintf(acVaultF, sizeof(acVaultF), "%s/vault.bfvs", acDirF);
  (void)snprintf(acVaultG, sizeof(acVaultG), "%s/vault.bfvs", acDirG);

  CHECK(DM_OK == gate_acct_vault_activate(acAcctG, acDirG, NULL, NULL, 0u));
  memcpy(au8Pay, pcSecG, strlen(pcSecG));
  CHECK(DM_OK == gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8Pay, strlen(pcSecG), acRefG,
                                         sizeof(acRefG)));
  CHECK(DM_TRUE == iso_test__path_exists(acVaultG));

  bf_rpc_session_set_rebind_supported(DM_FALSE);
  (void)snprintf(acReq, sizeof(acReq), "{\"target_account_id\":\"%s\",\"mode\":\"force\"}",
                 acAcctF);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_DEV_ACCOUNT_SWITCH, acReq, strlen(acReq),
                                           &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_OK == gate_acct_vault_activate(acAcctF, acDirF, NULL, NULL, 0u));
  memcpy(au8Pay, pcSecF, strlen(pcSecF));
  CHECK(DM_OK == gate_vault_upsert_frame(DM_FRAME_F_SENSITIVE, au8Pay, strlen(pcSecF), acRefF,
                                         sizeof(acRefF)));
  CHECK(DM_TRUE == iso_test__path_exists(acVaultF));

  /* 11a: Registry publish failure AFTER Step 1 keyring write succeeds -> abort restores ACTIVE */
  iso_test__set_reg_readonly(pcRoot, acReg, DM_TRUE);
  (void)snprintf(acReq, sizeof(acReq), "{\"account_id\":\"%s\",\"confirm_account_name\":\"Golf\"}",
                 acAcctG);
  iRmRc = bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_DEV_ACCOUNT_REMOVE,
                                    acReq, strlen(acReq), &stResp);
  CHECK(((DM_PERM == iRmRc) || (DM_IO == iRmRc)) && (NULL != stResp.pcJson) &&
        (NULL != strstr(stResp.pcJson, "account mark deleting failed")));
  bf_api_local_rpc_resp_free(&stResp);

  u64EpochBefore = bf__rpc_session_auth_epoch();
  g_iShutdownCap = 0;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"account_id\":\"%s\",\"confirm_account_name\":\"Foxtrot\","
                 "\"fallback_account_id\":\"%s\"}",
                 acAcctF, pcAcctA);
  iRmRc = bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_DEV_ACCOUNT_REMOVE,
                                    acReq, strlen(acReq), &stResp);
  CHECK(((DM_PERM == iRmRc) || (DM_IO == iRmRc)) && (NULL != stResp.pcJson) &&
        (NULL != strstr(stResp.pcJson, "account mark deleting failed")));
  bf_api_local_rpc_resp_free(&stResp);
  iso_test__set_reg_readonly(pcRoot, acReg, DM_FALSE);

  CHECK((0 == g_iShutdownCap) && (u64EpochBefore == bf__rpc_session_auth_epoch()));
  CHECK(DM_TRUE == iso_test__reg_has_state(pcRoot, acAcctG, BF_ACCT_ST_ACTIVE));
  CHECK(DM_TRUE == iso_test__reg_has_state(pcRoot, acAcctF, BF_ACCT_ST_ACTIVE));
  CHECK(DM_TRUE == iso_test__path_exists(acVaultF));
  CHECK(DM_TRUE == iso_test__path_exists(acVaultG));
  CHECK(DM_OK == gate_acct_vault_get_active_dek(acAct, sizeof(acAct), NULL));
  CHECK(0 == strcmp(acAct, acAcctF));
  CHECK(DM_OK == gate_vault_fetch_for_fill(acRefF, acPlain, sizeof(acPlain), &uPlainLen));
  CHECK(0 == strcmp(acPlain, "FoxtrotSecret#836"));
  CHECK(DM_OK == gate_acct_vault_activate(acAcctG, acDirG, NULL, NULL, 0u));
  CHECK(DM_OK == gate_vault_fetch_for_fill(acRefG, acPlain, sizeof(acPlain), &uPlainLen));
  CHECK(0 == strcmp(acPlain, "GolfSecret#836"));
  CHECK(DM_OK == gate_acct_vault_activate(acAcctF, acDirF, NULL, NULL, 0u));

  /* 11b: Pre-commit crash (Step 1 persisted, Step 2 absent) -> 4624 unlock reconciles ACTIVE */
  CHECK(DM_OK == gate_acct_vault_begin_remove(acAcctF));
  gate_acct_vault_fini();
  CHECK(DM_OK == gate_acct_vault_init(pcRoot));
  (void)snprintf(acReq, sizeof(acReq), "{\"kek_hex\":\"%s\"}", pcKekHex);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_SEC_VAULT_UNLOCK, acReq, strlen(acReq), &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_TRUE == iso_test__path_exists(acVaultF));
  CHECK(DM_OK == gate_acct_vault_get_active_dek(acAct, sizeof(acAct), NULL));
  CHECK(0 == strcmp(acAct, acAcctF));
  CHECK(DM_OK == gate_vault_fetch_for_fill(acRefF, acPlain, sizeof(acPlain), &uPlainLen));
  CHECK(0 == strcmp(acPlain, "FoxtrotSecret#836"));
  CHECK(0 == iso_test__case11_unlock_unavailable_recovery(pcRoot, acReg, pcKekHex, acAcctF, acDirF,
                                                          acVaultF, acRefF));

  /* 11c: 2nd keyring write failure AFTER BOTH stores hold DELETING -> retry finishes cleanly */
  CHECK(DM_OK == gate_acct_vault_begin_remove(acAcctG));
  CHECK(DM_OK == bf_acct_reg_mark_deleting(pcRoot, acAcctG, "Golf"));
  CHECK(DM_OK == dm_fs_read_file(acKr, 0u, &pcSavedKr, &uSavedLen));
  CHECK(DM_OK == dm_fs_rm_rf(acKr));
  CHECK(DM_OK == dm_fs_mkdir_p(acBlocker, 0700));
  (void)snprintf(acReq, sizeof(acReq), "{\"account_id\":\"%s\",\"confirm_account_name\":\"Golf\"}",
                 acAcctG);
  iRmRc = bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_DEV_ACCOUNT_REMOVE,
                                    acReq, strlen(acReq), &stResp);
  CHECK(((DM_IO == iRmRc) || (DM_PERM == iRmRc)) && (NULL != stResp.pcJson) &&
        (NULL != strstr(stResp.pcJson, "account vault remove failed")));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_TRUE == iso_test__reg_has_state(pcRoot, acAcctG, BF_ACCT_ST_DELETING));
  CHECK(DM_TRUE == iso_test__path_exists(acVaultG));
  CHECK(DM_OK == dm_fs_rm_rf(acKr));
  CHECK(DM_OK == dm_fs_write_atomic(acKr, pcSavedKr, uSavedLen, 0600));
  dm_free(pcSavedKr);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_DEV_ACCOUNT_REMOVE, acReq, strlen(acReq),
                                           &stResp));
  CHECK((NULL != stResp.pcJson) && (NULL != strstr(stResp.pcJson, acAcctG)));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_FALSE == iso_test__path_exists(acVaultG));
  CHECK(DM_NOT_FOUND == gate_acct_vault_remove(acAcctG, NULL));

  /* Clean up Foxtrot back to Account A */
  bf_rpc_session_set_rebind_supported(DM_TRUE);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"account_id\":\"%s\",\"confirm_account_name\":\"Foxtrot\","
                 "\"fallback_account_id\":\"%s\"}",
                 acAcctF, pcAcctA);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_DEV_ACCOUNT_REMOVE, acReq, strlen(acReq),
                                           &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(1u == bf_acct_reg_sweep_deleting(pcRoot));
  bf_rpc_session_set_rebind_supported(DM_FALSE);
  bf_rpc_session_set_switch_state(DM_FALSE);
  printf("  [PASS] Case 11 (R2-D): reg-publish-fail abort, pre-commit unlock reconcile & "
         "2nd-write-fail retry\n");
  return 0;
}

int main(void)
{
  char acTmpBase[256], acRoot[384], acDbPath[512];
  env_backup_st stEnv;
  bf_acct_boot_res_st stBoot;
  bf_svc_sec_hooks_st stSecH;
  bf_biz_tool_opt_st stToolOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_api_rpc_resp_st stResp;
  uint8 au8Kek[32], au8BadKek[32];
  char acKekHex[65], acBadHex[65], acReq[512];
  char acAcctA[40] = {0}, acAcctB[40] = {0}, acVaultRef[64] = {0}, acGrantID[64] = {0};
  uint64 u64EpochBefore = 0u, u64OldBootEpoch = 0u, u64OldPushSeq = 0u;
  ws_cap_st stWsCap, stUiWsCap;
  http_cap_st stHttpCap;
  bf_acct_reg_snapshot_st stRegSnap;
  char acMcpTok[128] = {0};
  bf_sec_token_info_st stTokInfo;
  bf_tool_diag_snapshot_st stToolDiag;
  bf_browser_lock_state_st stBrLock;
  bf_tool_preview_token_st stPrevTok;
  bool_t bNeedSnap = DM_FALSE;
  uint32 u32Pend = 0u, u32Replayed = 0u;
  int iRc = 0;

  size_t uTmpSz = sizeof(acTmpBase);
  if (DM_OK != dm_os_getenv("TEMP", acTmpBase, &uTmpSz))
  {
    uTmpSz = sizeof(acTmpBase);
    if (DM_OK != dm_os_getenv("TMP", acTmpBase, &uTmpSz))
      bf_str_copy(acTmpBase, sizeof(acTmpBase), "/tmp");
  }
  (void)snprintf(acRoot, sizeof(acRoot), "%s/bf836_rpc_iso_%llu", acTmpBase,
                 (unsigned long long)bf_now_utc_ms());
  CHECK(DM_OK == dm_fs_mkdir_p(acRoot, 0700));
  env_iso_enter(acRoot, &stEnv);

  CHECK(DM_OK == bf_acct_reg_boot_resolve(acRoot, &stBoot));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/botflow.db", stBoot.acAccountDataDir);
  CHECK(DM_OK == dm_crypto_random(au8Kek, sizeof(au8Kek)));
  CHECK(DM_OK == dm_crypto_random(au8BadKek, sizeof(au8BadKek)));
  bytes_to_hex(au8Kek, sizeof(au8Kek), acKekHex);
  bytes_to_hex(au8BadKek, sizeof(au8BadKek), acBadHex);

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == bf_svc_push_init(NULL));
  CHECK(DM_OK == gate_acct_vault_init(acRoot));
  memset(&stSecH, 0, sizeof(stSecH));
  stSecH.pcDataDir = stBoot.acAccountDataDir;
  CHECK(DM_OK == bf_svc_sec_init(&stSecH));
  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = stBoot.acAccountDataDir;
  CHECK(DM_OK == bf_biz_tool_init(&stToolOpt));
  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev_bf836_iso";
  stClOpt.pcLocalName = "IsoHost";
  stClOpt.pcLocalOs = "linux";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = 20u;
  stClOpt.pcLocalHarnessesJson = "[]";
  stClOpt.eInitialRole = BF_CROLE_PRIMARY;
  CHECK(DM_OK == bf_biz_cluster_init(&stClOpt));
  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcLocalDeviceID = "dev_bf836_iso";
  stRpcOpt.pcDataDir = stBoot.acAccountDataDir;
  stRpcOpt.pcRootDataDir = acRoot;
  stRpcOpt.pcAuthToken = "desk_secret_tok_bf836";
  stRpcOpt.pfOnShutdown = on_shutdown_cap;
  stRpcOpt.pvShutdownUser = &g_iShutdownCap;
  CHECK(DM_OK == bf_api_local_rpc_init(&stRpcOpt));
  dm_set_init_phase(DM_FALSE);

  /* Case 1: 0x04 negative (-202004) on 4624, 6442, 6443, 6444 */
  {
    const uint32 au32Sens[] = {BF_RPC_SEC_VAULT_UNLOCK, BF_RPC_DEV_ACCOUNT_ADD,
                               BF_RPC_DEV_ACCOUNT_SWITCH, BF_RPC_DEV_ACCOUNT_REMOVE};
    size_t uI = 0u;
    for (uI = 0u; uI < 4u; uI++)
    {
      CHECK(BF_SEC_E_SENSITIVE_REQUIRED ==
            bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, au32Sens[uI], "{}", 2u, &stResp));
      bf_api_local_rpc_resp_free(&stResp);
    }
    /* Also verify authenticated HTTP /rpc rejects 4624 without 0x04 with -202004 */
    dm_http_req_st stH;
    char acBody[] = "{\"id\":1,\"linkId\":4624,\"params\":{\"kek_hex\":\"00\"}}";
    memset(&stH, 0, sizeof(stH));
    memset(&stHttpCap, 0, sizeof(stHttpCap));
    stH.u64ConnID = 9001u;
    stH.pcMethod = "POST";
    stH.pcPath = "/rpc";
    stH.pcAuthHeader = "Bearer desk_secret_tok_bf836";
    stH.pu8Body = (const uint8 *)acBody;
    stH.u32BodyLen = (uint32)strlen(acBody);
    bf__rpc_handle_http_req(&stH, on_http_cap, &stHttpCap);
    CHECK(NULL != strstr(stHttpCap.acBody, "-202004"));
  }
  printf("  [PASS] Case 1: 0x04 negative (-202004) on 4624/6442..6444 (direct + HTTP /rpc)\n");

  /* Case 1b (S5A-T3-BE-01 #4): 6442 on locked vault fails atomically with 0 orphan account */
  CHECK(BF_SEC_E_VAULT_LOCKED ==
        bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_DEV_ACCOUNT_ADD,
                                  "{\"account_name\":\"OrphanLocked\"}", 31u, &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_OK == bf_acct_reg_load(acRoot, &stRegSnap));
  CHECK(1u == stRegSnap.u32AccountCount);
  printf("  [PASS] Case 1b: 6442 locked-vault atomic precheck leaves 0 orphan registry entry\n");

  /* Case 2: 4624 unlock (auto-mounts active DEK -> immediate 4613 OK) + 6442 add A & B */
  (void)snprintf(acReq, sizeof(acReq), "{\"kek_hex\":\"%s\"}", acKekHex);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_SEC_VAULT_UNLOCK, acReq, strlen(acReq), &stResp));
  CHECK((NULL != stResp.pcJson) && (NULL != strstr(stResp.pcJson, "\"unlocked\":true")));
  bf_api_local_rpc_resp_free(&stResp);

  /* Case 2b (S5A-T3-BE-01 #5): immediate 4613 vault upsert works right after 4624 unlock */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"scope\":\"https://post-unlock.test\",\"username\":\"u1\","
                 "\"secret\":\"S3cr3tPostUnlock\"}");
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_SEC_VAULT_UPSERT, acReq, strlen(acReq), &stResp));
  CHECK(DM_OK == extract_str(stResp.pcJson, "/ref_id", acVaultRef, sizeof(acVaultRef)));
  bf_api_local_rpc_resp_free(&stResp);
  printf("  [PASS] Case 2b: 4624 unlock auto-mounts active account DEK for immediate 4613\n");

  /* Add Account A & B via 6442 (0x04) */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"account_name\":\"Alice\",\"passphrase\":\"AlicePass!2026\","
                 "\"refresh_key\":\"REF_SECRET_ALICE\"}");
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_DEV_ACCOUNT_ADD,
                                           acReq, strlen(acReq), &stResp));
  CHECK((NULL != stResp.pcJson) && (NULL == strstr(stResp.pcJson, "AlicePass")) &&
        (NULL == strstr(stResp.pcJson, "REF_SECRET_ALICE")));
  CHECK(DM_OK == extract_str(stResp.pcJson, "/account_id", acAcctA, sizeof(acAcctA)));
  bf_api_local_rpc_resp_free(&stResp);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"account_name\":\"Bob\",\"passphrase\":\"BobPass!2026\","
                 "\"refresh_key\":\"REF_SECRET_BOB\"}");
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE, BF_RPC_DEV_ACCOUNT_ADD,
                                           acReq, strlen(acReq), &stResp));
  CHECK(DM_OK == extract_str(stResp.pcJson, "/account_id", acAcctB, sizeof(acAcctB)));
  bf_api_local_rpc_resp_free(&stResp);

  /* 6441 as UI lists all accounts (default + Alice + Bob) */
  CHECK(DM_OK ==
        bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_DEV_ACCOUNT_LIST, "{}", 2u, &stResp));
  CHECK((NULL != strstr(stResp.pcJson, acAcctA)) && (NULL != strstr(stResp.pcJson, acAcctB)));
  bf_api_local_rpc_resp_free(&stResp);

  /* 6441 as MOBILE enum fence: ONLY active account visible, Alice & Bob hidden! */
  CHECK(DM_OK ==
        bf_api_local_rpc_dispatch(DM_ROLE_MOBILE, 0u, BF_RPC_DEV_ACCOUNT_LIST, "{}", 2u, &stResp));
  CHECK((NULL != strstr(stResp.pcJson, stBoot.acActiveAccountID)) &&
        (NULL == strstr(stResp.pcJson, acAcctA)) && (NULL == strstr(stResp.pcJson, acAcctB)));
  bf_api_local_rpc_resp_free(&stResp);

  /* 6442, 6443, 6444 as MOBILE -> DM_PERM */
  CHECK(DM_PERM == bf_api_local_rpc_dispatch(DM_ROLE_MOBILE, DM_FRAME_F_SENSITIVE,
                                             BF_RPC_DEV_ACCOUNT_ADD, "{}", 2u, &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_PERM == bf_api_local_rpc_dispatch(DM_ROLE_MOBILE, DM_FRAME_F_SENSITIVE,
                                             BF_RPC_DEV_ACCOUNT_SWITCH, "{}", 2u, &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_PERM == bf_api_local_rpc_dispatch(DM_ROLE_MOBILE, DM_FRAME_F_SENSITIVE,
                                             BF_RPC_DEV_ACCOUNT_REMOVE, "{}", 2u, &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  printf("  [PASS] Case 2: 4624 unlock, 6442 add, 6441 MOBILE fence & 6442..6444 MOBILE DM_PERM\n");

  /* Case 3: SWITCHING barrier rejects new RPCs w/ -202019 (BF_SEC_E_ACCOUNT_SWITCHING) */
  bf_rpc_session_set_switch_state(DM_TRUE);
  CHECK(BF_SEC_E_ACCOUNT_SWITCHING == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                                                BF_RPC_SEC_VAULT_UNLOCK, "{}", 2u,
                                                                &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_OK ==
        bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_DEV_ACCOUNT_LIST, "{}", 2u, &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  bf_rpc_session_set_switch_state(DM_FALSE);
  printf("  [PASS] Case 3: SWITCHING barrier rejects RPCs with BF_SEC_E_ACCOUNT_SWITCHING\n");

  /* Case 4: 6443 mode/reject guard + switch -> 0s-grace MCP, WS 4401 kick, Tool reset, Push gap */
  (void)snprintf(acReq, sizeof(acReq), "{\"target_account_id\":\"%s\",\"mode\":\"bogus\"}",
                 acAcctB);
  CHECK(DM_INVALID == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                                BF_RPC_DEV_ACCOUNT_SWITCH, acReq, strlen(acReq),
                                                &stResp));
  bf_api_local_rpc_resp_free(&stResp);

  memset(&g_astOutRTurns[0], 0, sizeof(g_astOutRTurns[0]));
  g_astOutRTurns[0].bUsed = DM_TRUE;
  g_astOutRTurns[0].i64TurnID = 9001;
  CHECK(DM_TRUE == bf_cluster_rturn_has_active());
  (void)snprintf(acReq, sizeof(acReq), "{\"target_account_id\":\"%s\",\"mode\":\"reject\"}",
                 acAcctB);
  CHECK(BF_CLUSTER_E_BOT_BUSY == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                                           BF_RPC_DEV_ACCOUNT_SWITCH, acReq,
                                                           strlen(acReq), &stResp));
  CHECK((NULL != stResp.pcJson) && (NULL != strstr(stResp.pcJson, "\"active_turn_count\":1")));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_OK == bf_acct_reg_load(acRoot, &stRegSnap));
  CHECK(BF_ACCT_TXN_COMMITTED == stRegSnap.eSwitchTxnState);
  bf_cluster_rturn_on_reconciled(9001);
  CHECK(DM_FALSE == bf_cluster_rturn_has_active());
  printf("  [PASS] Case 4a: 6443 mode validation + reject w/ active turn -> -209022 & count=1\n");

  memset(&stWsCap, 0, sizeof(stWsCap));
  memset(&stUiWsCap, 0, sizeof(stUiWsCap));
  {
    /* Register external MOBILE WS (id=777), caller UI WS (id=778), & HTTP conn (id=888) */
    bf__rpc_ws_conn_st *pstW = &g_stLocalRpc.astWsConns[0];
    bf__rpc_ws_conn_st *pstUi = &g_stLocalRpc.astWsConns[1];
    memset(pstW, 0, sizeof(*pstW));
    pstW->bUsed = DM_TRUE;
    pstW->u64ConnID = 777u;
    pstW->bAuthed = DM_TRUE;
    pstW->u32Role = DM_ROLE_MOBILE;
    pstW->u64AuthEpoch = bf__rpc_session_auth_epoch();
    pstW->pfSend = on_ws_cap;
    pstW->pvSendUser = &stWsCap;
    memset(pstUi, 0, sizeof(*pstUi));
    pstUi->bUsed = DM_TRUE;
    pstUi->u64ConnID = 778u;
    pstUi->bAuthed = DM_TRUE;
    pstUi->u32Role = DM_ROLE_UI;
    pstUi->u64AuthEpoch = bf__rpc_session_auth_epoch();
    pstUi->pfSend = on_ws_cap;
    pstUi->pvSendUser = &stUiWsCap;
    CHECK(DM_TRUE == bf__rpc_conn_bind(888u, DM_ROLE_UI));
    CHECK(NULL != bf__rpc_conn_find(888u));
  }
  CHECK(DM_OK == gate_token_issue(1, 101, acMcpTok, sizeof(acMcpTok)));
  CHECK(DM_OK == gate_token_verify(acMcpTok, &stTokInfo));
  CHECK(DM_OK ==
        bf_biz_tool_browser_lock(1, BF_TOOL_LOCK_AUTOFILL, DM_TRUE, "https://a.test", &stBrLock));
  {
    char acSample[544];
    (void)snprintf(acSample, sizeof(acSample), "%s/sample.txt", stBoot.acAccountDataDir);
    CHECK(DM_OK == dm_fs_write_atomic(acSample, "hello", 5u, 0600));
    CHECK(DM_OK == bf_biz_tool_file_preview_token_issue(stBoot.acAccountDataDir, 1, "sample.txt",
                                                        bf_now_utc_ms(), &stPrevTok));
  }
  CHECK(DM_OK == push_emit(2u, "k1", "{\"a\":1}", 7u));
  CHECK(DM_OK == push_emit(2u, "k2", "{\"a\":2}", 7u));
  u64EpochBefore = bf__rpc_session_auth_epoch();
  u64OldBootEpoch = push_get_boot_epoch();
  u64OldPushSeq = push_get_global_seq();

  /* Switch to Account B (in-process mode) */
  (void)snprintf(acReq, sizeof(acReq), "{\"target_account_id\":\"%s\",\"mode\":\"force\"}",
                 acAcctB);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_DEV_ACCOUNT_SWITCH, acReq, strlen(acReq),
                                           &stResp));
  CHECK((NULL != stResp.pcJson) && (NULL != strstr(stResp.pcJson, "\"state\":\"committed\"")));
  bf_api_local_rpc_resp_free(&stResp);

  CHECK(bf__rpc_session_auth_epoch() > u64EpochBefore);
  CHECK(DM_TRUE == stWsCap.bSaw4401Closed);
  CHECK(DM_TRUE == stUiWsCap.bSaw4401Closed);
  CHECK(NULL == bf__rpc_conn_find(888u));
  CHECK(BF_SEC_E_BAD_TOKEN == gate_token_verify(acMcpTok, &stTokInfo));
  CHECK(0u == bf_api_mcp_sse_active_count());
  CHECK(DM_OK == bf_biz_tool_diag_snapshot(0, &stToolDiag));
  CHECK((0u == stToolDiag.u32ActivePreviewTokens) && (DM_FALSE == stToolDiag.bCuaHeld));
  CHECK(DM_OK == bf_biz_tool_browser_lock_get(1, &stBrLock));
  CHECK(DM_FALSE == stBrLock.bAutofillLocked);
  CHECK(push_get_boot_epoch() > u64OldBootEpoch);
  CHECK(push_get_global_seq() >= (u64OldPushSeq + 4096u));
  CHECK(DM_OK == push_check_replay_range(u64OldPushSeq, &bNeedSnap, &u32Pend));
  CHECK(DM_TRUE == bNeedSnap);
  CHECK(BF_PUSH_E_REPLAY_GAP == push_replay_since(10u, u64OldPushSeq, &u32Replayed));
  printf(
      "  [PASS] Case 4: 6443 switch -> WS 4401 kick, HTTP clear, 0s MCP, Tool reset, Push gap\n");

  /* Case 5: Supervised exit-42 hook + 6444 remove + pending_cleanup_account_ids[] & ack_cleanup */
  g_iExitCodeCap = 0;
  bf_rpc_session_set_exit_hook(on_exit_cap, &g_iExitCodeCap);
  (void)snprintf(acReq, sizeof(acReq), "{\"target_account_id\":\"%s\",\"mode\":\"force\"}",
                 acAcctA);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_DEV_ACCOUNT_SWITCH, acReq, strlen(acReq),
                                           &stResp));
  CHECK((NULL != stResp.pcJson) && (NULL != strstr(stResp.pcJson, "\"restart_required\":true")));
  CHECK(BF_CLI_EXIT_ACCOUNT_SWITCH == g_iExitCodeCap);
  bf_api_local_rpc_resp_free(&stResp);
  bf_rpc_session_set_exit_hook(NULL, NULL);
  bf_rpc_session_set_switch_state(DM_FALSE);
  CHECK(DM_OK == bf_acct_reg_commit_switch(acRoot));

  /* Case 5b (S5A-T3-BE-01 #2): stock BOTFLOW_SUPERVISED=1 fallback calls pfOnShutdown */
  g_iShutdownCap = 0;
  CHECK(DM_OK == dm_os_setenv("BOTFLOW_SUPERVISED", "1"));
  (void)snprintf(acReq, sizeof(acReq), "{\"target_account_id\":\"%s\",\"mode\":\"force\"}",
                 acAcctB);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_DEV_ACCOUNT_SWITCH, acReq, strlen(acReq),
                                           &stResp));
  CHECK((NULL != stResp.pcJson) && (NULL != strstr(stResp.pcJson, "\"restart_required\":true")));
  CHECK(1 == g_iShutdownCap);
  bf_api_local_rpc_resp_free(&stResp);
  (void)dm_os_unsetenv("BOTFLOW_SUPERVISED");
  CHECK(DM_OK == bf_acct_reg_load(acRoot, &stRegSnap));
  CHECK(BF_ACCT_TXN_SWITCHING == stRegSnap.eSwitchTxnState);
  bf_rpc_session_set_switch_state(DM_FALSE);
  CHECK(DM_OK == bf_acct_reg_rollback_switch(acRoot, DM_OK, "test_reset", "reset", NULL, 0u));
  printf("  [PASS] Case 5b: supervised BOTFLOW_SUPERVISED=1 invokes pfOnShutdown w/ SWITCHING\n");

  /* Case 6 (S5A-T3-BE-02): 6421 full logout revokes 4621 vault grants & bumps auth_epoch +1 */
  (void)snprintf(acReq, sizeof(acReq), "{\"kek_hex\":\"%s\"}", acKekHex);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_SEC_VAULT_UNLOCK, acReq, strlen(acReq), &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"scope\":\"https://logout-revoke.test\",\"username\":\"u2\","
                 "\"secret\":\"S3cr3tLogoutRevoke\"}");
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_SEC_VAULT_UPSERT, acReq, strlen(acReq), &stResp));
  CHECK(DM_OK == extract_str(stResp.pcJson, "/ref_id", acVaultRef, sizeof(acVaultRef)));
  bf_api_local_rpc_resp_free(&stResp);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"action\":\"login\",\"account_name\":\"Alice\","
                 "\"passphrase\":\"AlicePass!2026\"}");
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_DEV_CLUSTER_ENROLL, acReq, strlen(acReq),
                                           &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"ref_id\":\"%s\",\"bot_id\":1,\"mode\":\"lease\",\"ttl_sec\":1800}",
                 acVaultRef);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_SEC_VAULT_GRANT_SET, acReq,
                                           strlen(acReq), &stResp));
  CHECK(DM_OK == extract_str(stResp.pcJson, "/grant_id", acGrantID, sizeof(acGrantID)));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_OK ==
        bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_SEC_VAULT_GRANT_LIST, "{}", 2u, &stResp));
  CHECK(NULL != strstr(stResp.pcJson, acGrantID));
  bf_api_local_rpc_resp_free(&stResp);
  u64EpochBefore = bf__rpc_session_auth_epoch();
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_DEV_CLUSTER_ENROLL, "{\"action\":\"logout\"}",
                                           19u, &stResp));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_OK ==
        bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_SEC_VAULT_GRANT_LIST, "{}", 2u, &stResp));
  CHECK((NULL != strstr(stResp.pcJson, "\"grants\":[]")) &&
        (NULL == strstr(stResp.pcJson, acGrantID)));
  bf_api_local_rpc_resp_free(&stResp);
  CHECK(DM_OK ==
        bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_DEV_ACCOUNT_LIST, "{}", 2u, &stResp));
  {
    char acWantEpoch[48];
    (void)snprintf(acWantEpoch, sizeof(acWantEpoch), "\"auth_epoch\":%llu",
                   (unsigned long long)(u64EpochBefore + 1u));
    CHECK(NULL != strstr(stResp.pcJson, acWantEpoch));
  }
  bf_api_local_rpc_resp_free(&stResp);
  printf("  [PASS] Case 6: 6421 full logout revokes 4621 vault grants (0 active) & bumps "
         "auth_epoch\n");

  /* 6444 remove Account B -> emits pending_cleanup_account_ids[] in 6444 & 6441 */
  (void)snprintf(acReq, sizeof(acReq), "{\"account_id\":\"%s\",\"confirm_account_name\":\"Bob\"}",
                 acAcctB);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_DEV_ACCOUNT_REMOVE, acReq, strlen(acReq),
                                           &stResp));
  CHECK((NULL != stResp.pcJson) && (NULL != strstr(stResp.pcJson, acAcctB)) &&
        (NULL != strstr(stResp.pcJson, "pending_cleanup_account_ids")));
  bf_api_local_rpc_resp_free(&stResp);

  CHECK(DM_OK ==
        bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_DEV_ACCOUNT_LIST, "{}", 2u, &stResp));
  CHECK(NULL != strstr(stResp.pcJson, acAcctB));
  bf_api_local_rpc_resp_free(&stResp);

  /* ack_cleanup clears pending_cleanup_account_ids[] */
  (void)snprintf(acReq, sizeof(acReq), "{\"action\":\"ack_cleanup\",\"account_id\":\"%s\"}",
                 acAcctB);
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                           BF_RPC_DEV_ACCOUNT_REMOVE, acReq, strlen(acReq),
                                           &stResp));
  CHECK((NULL != stResp.pcJson) &&
        (NULL == strstr(stResp.pcJson, "\"pending_cleanup_account_ids\":[\"")));
  bf_api_local_rpc_resp_free(&stResp);
  printf(
      "  [PASS] Case 5: exit-42 hook + 6444 remove + pending_cleanup_account_ids & ack_cleanup\n");

  /* Case 7 (BE1): Unsupervised same-PID rebind flag keeps SWITCHING on disk & triggers shutdown */
  {
    char acAcctC[40] = {0};
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"account_name\":\"Charlie\",\"passphrase\":\"CharliePass!2026\"}");
    CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                             BF_RPC_DEV_ACCOUNT_ADD, acReq, strlen(acReq),
                                             &stResp));
    CHECK(DM_OK == extract_str(stResp.pcJson, "/account_id", acAcctC, sizeof(acAcctC)));
    bf_api_local_rpc_resp_free(&stResp);

    g_iShutdownCap = 0;
    bf_rpc_session_set_rebind_supported(DM_TRUE);
    (void)snprintf(acReq, sizeof(acReq), "{\"target_account_id\":\"%s\",\"mode\":\"force\"}",
                   acAcctC);
    CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                             BF_RPC_DEV_ACCOUNT_SWITCH, acReq, strlen(acReq),
                                             &stResp));
    CHECK((NULL != stResp.pcJson) && (NULL != strstr(stResp.pcJson, "\"state\":\"rebinding\"")) &&
          (NULL != strstr(stResp.pcJson, "\"restart_required\":false")));
    bf_api_local_rpc_resp_free(&stResp);
    CHECK(1 == g_iShutdownCap);
    CHECK(DM_TRUE == bf_rpc_session_take_rebind_req());
    CHECK(DM_FALSE == bf_rpc_session_take_rebind_req());
    CHECK(DM_OK == bf_acct_reg_load(acRoot, &stRegSnap));
    CHECK(BF_ACCT_TXN_SWITCHING == stRegSnap.eSwitchTxnState);
    CHECK(0 == strcmp(stRegSnap.acActiveAccountID, acAcctC));

    /* Case 7a: 6441 during uncommitted SWITCHING truthfully reports previous A, not target C */
    {
      char acEffAct[40] = {0}, acPend[40] = {0};
      CHECK(DM_OK ==
            bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_DEV_ACCOUNT_LIST, "{}", 2u, &stResp));
      CHECK(
          (NULL != stResp.pcJson) &&
          (DM_OK == extract_str(stResp.pcJson, "/active_account_id", acEffAct, sizeof(acEffAct))) &&
          (0 == strcmp(acEffAct, acAcctA)) &&
          (NULL != strstr(stResp.pcJson, "\"switching\":true")) &&
          (DM_OK ==
           extract_str(stResp.pcJson, "/pending_target_account_id", acPend, sizeof(acPend))) &&
          (0 == strcmp(acPend, acAcctC)));
      bf_api_local_rpc_resp_free(&stResp);
    }

    /* Case 7b (#3646): bf_api_local_rpc_fini() preserves sticky switch barrier & fails closed */
    {
      dm_http_req_st stH;
      ws_cap_st stWsFini;
      char acHttpBody[] = "{\"id\":99,\"linkId\":5889,\"params\":{}}";
      char acWsFrame[] = "{\"id\":100,\"link_id\":5889,\"params\":{}}";
      bf_api_local_rpc_fini();
      CHECK((DM_FALSE == g_stLocalRpc.bInited) && (DM_TRUE == bf__rpc_session_is_switching()));
      CHECK(BF_SEC_E_ACCOUNT_SWITCHING ==
            bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_LIST, "{}", 2u, &stResp));
      bf_api_local_rpc_resp_free(&stResp);
      CHECK(BF_SEC_E_ACCOUNT_SWITCHING ==
            bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_CREATE,
                                      "{\"name\":\"GhostProj\"}", 20u, &stResp));
      bf_api_local_rpc_resp_free(&stResp);
      memset(&stH, 0, sizeof(stH));
      memset(&stHttpCap, 0, sizeof(stHttpCap));
      stH.u64ConnID = 9099u;
      stH.pcMethod = "POST";
      stH.pcPath = "/rpc";
      stH.pu8Body = (uint8 *)acHttpBody;
      stH.u32BodyLen = (uint32)strlen(acHttpBody);
      bf__rpc_handle_http_req(&stH, on_http_cap, &stHttpCap);
      CHECK((503 == stHttpCap.iStatus) && (NULL != strstr(stHttpCap.acBody, "-202019")));
      memset(&stWsFini, 0, sizeof(stWsFini));
      bf__rpc_handle_ws_msg(9100u, DM_FALSE, (uint8 *)acWsFrame, (uint32)strlen(acWsFrame),
                            on_ws_cap, &stWsFini);
      CHECK((1u == stWsFini.u32Count) && (NULL != strstr(stWsFini.acLast, "-202019")));

      /* Re-init preserves switching barrier until explicit commit + clear */
      dm_set_init_phase(DM_TRUE);
      CHECK(DM_OK == bf_api_local_rpc_init(&stRpcOpt));
      dm_set_init_phase(DM_FALSE);
      CHECK(DM_TRUE == bf__rpc_session_is_switching());
      CHECK(BF_SEC_E_ACCOUNT_SWITCHING ==
            bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_CHAT_PROJ_LIST, "{}", 2u, &stResp));
      bf_api_local_rpc_resp_free(&stResp);
    }

    CHECK(DM_OK == bf_acct_reg_commit_switch(acRoot));
    bf_rpc_session_set_switch_state(DM_FALSE);
    {
      char acEffAct[40] = {0};
      CHECK(DM_OK ==
            bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_DEV_ACCOUNT_LIST, "{}", 2u, &stResp));
      CHECK(
          (NULL != stResp.pcJson) &&
          (DM_OK == extract_str(stResp.pcJson, "/active_account_id", acEffAct, sizeof(acEffAct))) &&
          (0 == strcmp(acEffAct, acAcctC)) &&
          (NULL != strstr(stResp.pcJson, "\"switching\":false")) &&
          (NULL != strstr(stResp.pcJson, "\"pending_target_account_id\":\"\"")));
      bf_api_local_rpc_resp_free(&stResp);
    }
    printf("  [PASS] Case 7 (BE1+#3646): rebinding state, truthful 6441, sticky fini barrier "
           "(-202019 on 5889/5890/HTTP/WS)\n");

    /* Case 8 (BE2): 6444 validate-before-teardown + active removal fallback handoff */
    {
      ws_cap_st stKeepWs;
      char acTokKeep[128] = {0};
      bf__rpc_ws_conn_st *pstKeep = &g_stLocalRpc.astWsConns[0];
      memset(&stKeepWs, 0, sizeof(stKeepWs));
      memset(pstKeep, 0, sizeof(*pstKeep));
      pstKeep->bUsed = DM_TRUE;
      pstKeep->u64ConnID = 779u;
      pstKeep->bAuthed = DM_TRUE;
      pstKeep->u32Role = DM_ROLE_UI;
      pstKeep->u64AuthEpoch = bf__rpc_session_auth_epoch();
      pstKeep->pfSend = on_ws_cap;
      pstKeep->pvSendUser = &stKeepWs;
      CHECK(DM_TRUE == bf__rpc_conn_bind(889u, DM_ROLE_UI));
      CHECK(DM_OK == gate_token_issue(1, 202, acTokKeep, sizeof(acTokKeep)));
      u64EpochBefore = bf__rpc_session_auth_epoch();

      /* 8a: wrong confirm_account_name on active Charlie -> DM_PERM with ZERO teardown */
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"account_id\":\"%s\",\"confirm_account_name\":\"WrongName\"}", acAcctC);
      CHECK(DM_PERM == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                                 BF_RPC_DEV_ACCOUNT_REMOVE, acReq, strlen(acReq),
                                                 &stResp));
      bf_api_local_rpc_resp_free(&stResp);
      CHECK(bf__rpc_session_auth_epoch() == u64EpochBefore);
      CHECK(DM_FALSE == stKeepWs.bSaw4401Closed);
      CHECK(NULL != bf__rpc_conn_find(889u));
      CHECK(DM_OK == gate_token_verify(acTokKeep, &stTokInfo));
      CHECK(DM_OK == bf_acct_reg_load(acRoot, &stRegSnap));
      CHECK(0 == strcmp(stRegSnap.acActiveAccountID, acAcctC));

      /* 8b: active turn + mode=reject -> BF_CLUSTER_E_BOT_BUSY with ZERO teardown */
      memset(&g_astOutRTurns[0], 0, sizeof(g_astOutRTurns[0]));
      g_astOutRTurns[0].bUsed = DM_TRUE;
      g_astOutRTurns[0].i64TurnID = 9002;
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"account_id\":\"%s\",\"confirm_account_name\":\"Charlie\","
                     "\"mode\":\"reject\"}",
                     acAcctC);
      CHECK(BF_CLUSTER_E_BOT_BUSY == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                                               BF_RPC_DEV_ACCOUNT_REMOVE, acReq,
                                                               strlen(acReq), &stResp));
      CHECK((NULL != stResp.pcJson) && (NULL != strstr(stResp.pcJson, "\"active_turn_count\":1")));
      bf_api_local_rpc_resp_free(&stResp);
      bf_cluster_rturn_on_reconciled(9002);
      CHECK(bf__rpc_session_auth_epoch() == u64EpochBefore);
      CHECK(DM_FALSE == stKeepWs.bSaw4401Closed);
      CHECK(DM_OK == gate_token_verify(acTokKeep, &stTokInfo));

      /* 8c: invalid fallback_account_id -> DM_NOT_FOUND with ZERO teardown */
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"account_id\":\"%s\",\"confirm_account_name\":\"Charlie\","
                     "\"fallback_account_id\":\"acct_0000000000000000\"}",
                     acAcctC);
      CHECK(DM_NOT_FOUND == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                                      BF_RPC_DEV_ACCOUNT_REMOVE, acReq,
                                                      strlen(acReq), &stResp));
      bf_api_local_rpc_resp_free(&stResp);
      CHECK(bf__rpc_session_auth_epoch() == u64EpochBefore);
      CHECK(DM_FALSE == stKeepWs.bSaw4401Closed);

      /* 8d: valid active removal with fallback_account_id=acAcctA -> marks DELETING, rebinds */
      g_iShutdownCap = 0;
      (void)snprintf(acReq, sizeof(acReq),
                     "{\"account_id\":\"%s\",\"confirm_account_name\":\"Charlie\","
                     "\"fallback_account_id\":\"%s\"}",
                     acAcctC, acAcctA);
      CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                               BF_RPC_DEV_ACCOUNT_REMOVE, acReq, strlen(acReq),
                                               &stResp));
      CHECK((NULL != stResp.pcJson) && (NULL != strstr(stResp.pcJson, acAcctC)) &&
            (NULL != strstr(stResp.pcJson, "\"state\":\"rebinding\"")) &&
            (NULL != strstr(stResp.pcJson, "\"restart_required\":false")) &&
            (NULL != strstr(stResp.pcJson, "pending_cleanup_account_ids")));
      bf_api_local_rpc_resp_free(&stResp);
      CHECK(1 == g_iShutdownCap);
      CHECK(DM_TRUE == bf_rpc_session_take_rebind_req());
      CHECK(DM_TRUE == stKeepWs.bSaw4401Closed);
      CHECK(BF_SEC_E_BAD_TOKEN == gate_token_verify(acTokKeep, &stTokInfo));
      CHECK(1u == bf_acct_reg_sweep_deleting(acRoot));
      CHECK(DM_OK == bf_acct_reg_load(acRoot, &stRegSnap));
      CHECK(0 == strcmp(stRegSnap.acActiveAccountID, acAcctA));
      bf_rpc_session_set_rebind_supported(DM_FALSE);
      bf_rpc_session_set_switch_state(DM_FALSE);
      (void)snprintf(acReq, sizeof(acReq), "{\"action\":\"ack_cleanup\",\"account_id\":\"%s\"}",
                     acAcctC);
      CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, DM_FRAME_F_SENSITIVE,
                                               BF_RPC_DEV_ACCOUNT_REMOVE, acReq, strlen(acReq),
                                               &stResp));
      CHECK((NULL != stResp.pcJson) &&
            (NULL == strstr(stResp.pcJson, "\"pending_cleanup_account_ids\":[\"")));
      bf_api_local_rpc_resp_free(&stResp);
      printf("  [PASS] Case 8 (BE2): 6444 wrong-name/busy/bad-fb zero-teardown + active fallback "
             "rebind\n");
    }
  }

  CHECK(0 == case9_r2f_upload_stream_fence(&stRpcOpt, stBoot.acAccountDataDir));
  CHECK(0 == case10_r2d_vault_remove_errors(acRoot, acAcctA, acKekHex));
  CHECK(0 == case11_r2d_two_phase_boundaries(acRoot, acAcctA, acKekHex));

  bf_api_local_rpc_fini();
  bf_biz_cluster_fini();
  bf_biz_tool_fini();
  bf_svc_sec_fini();
  gate_acct_vault_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  env_iso_leave(&stEnv);
  (void)dm_fs_rm_rf(acRoot);

  CHECK(0u == dm_mem_leaked_bytes());
  printf("[PASS] test_bf836_rpc_session_iso (11/11 suites, leaked_bytes=0)\n");
  return iRc;
}
