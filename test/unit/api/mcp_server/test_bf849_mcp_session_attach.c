/**
 ******************************************************************************
 * @file    test_bf849_mcp_session_attach.c
 * @brief   BF-849 cross-OS real-core CTest (0 /tmp, 0 <unistd.h>, 0 OS macros):
 *          - Direct DB contract check for pre-copy native_sess_id length guard
 *            (127B ok; 128B & 136B flagged bSessIdOverlong=DM_TRUE with empty buf);
 *          - TC-3B-05a: ANTIGRAVITY_APP_DATA_DIR override (P1 exclusive) on
 *            remote-only project -> botflow_chat_send 200, CAS + DB + 5696 exact
 *            byte round-trip, and P2 ignored when P1 override is set;
 *          - TC-3B-05b: Isolated native home (override BOTH unset AND empty "")
 *            verified via dm_os_homedir() BEFORE writing any test file ->
 *            <isolated_home>/.gemini/antigravity-cli/brain/<sess_id>/... -> 200
 *            + exact 5696 byte round-trip + exact 127B session ID boundary;
 *          - TC-3B-06: Full N1..N12 negative matrix under BOTH P1 override AND
 *            native-home (unset & empty "") incl. complete N8 ('../outside_secret',
 *            'a/b', '.', '..', 128B & 136B overlong against real 127B dir),
 *            independent server DFX assertions (MCP_ATTACH_DENY + rc=-206002 +
 *            bot/item ONLY; 0 raw path / 0 /brain/ / 0 active sess ID / 0 token),
 *            independent client acErrMsg[768] assertions (managed_attach_dir hint;
 *            0 active sess ID / 0 token / 0 foreign path), explicit zero-CAS
 *            accounting (chat_msg / blob_index / tool_attach_idx / CAS disk files)
 *            on every denied call, and 0B memory leak.
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/mcp_server/bf_api_mcp.h"
#include "bf_mem_tags.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void (*bf_dfx_log_sink_fn)(dm_in dm_log_level_et eLevel, dm_in const char *pcLine,
                                   dm_io void *pvUser);
extern void bf_dfx_log_set_sink(dm_in bf_dfx_log_sink_fn pfSink, dm_io void *pvUser);

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      iFail = 1;                                                                                   \
      goto cleanup;                                                                                \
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
      iFail = 1;                                                                                   \
      goto cleanup;                                                                                \
    }                                                                                              \
  } while (0)

#define BF849_DFX_MAX_LINES 32u

typedef struct sql_job
{
  int iPending;
  int iRc;
  const char *pcSql;
  int64 i64Out;
  char acOut[4096];
} sql_job_st;

typedef struct sess_probe_job
{
  int iPending;
  int iRc;
  int64 i64BotID;
  const char *pcDev;
  bf_chat_active_sess_item_st astItems[4];
  uint32 u32Cnt;
} sess_probe_job_st;

typedef struct rpc_cap
{
  int iPending;
  int iRc;
  char acJson[4096];
} rpc_cap_st;

typedef struct mcp_cli
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  dm_write_st stWrite;
  char *pcReq;
  char acResp[65536];
  size_t uRespLen;
  bool_t bDone;
} mcp_cli_st;

typedef struct env_slot
{
  bool_t bSet;
  char acVal[512];
} env_slot_st;

typedef struct dfx_cap
{
  dm_mutex_t stMtx;
  bool_t bMtxReady;
  uint32 u32Count;
  char aacLines[BF849_DFX_MAX_LINES][640];
} dfx_cap_st;

typedef struct cas_acct
{
  int64 i64MsgCnt;
  int64 i64BlobCnt;
  int64 i64AttachCnt;
  uint32 u32CasFiles;
} cas_acct_st;

typedef struct bf849_ctx
{
  uint16 u16Port;
  int iNextReqId;
  char acDataDir[448];
  char acCasRoot[512];
  char acManagedDir[512];
  char acOverride[448];
  char acIsoHome[448];
  char acOutside[448];
  char acOutsideFile[560];
  char acTok101[128];
  char acTok103[128];
  char acTok104[128];
  char acTok105[128];
  char acLen127Id[128];
  char acLen128Id[132];
  char acLen136Id[144];
  dfx_cap_st *pstDfx;
} bf849_ctx_st;

typedef struct brain_fixtures
{
  char acBrainRoot[512];
  char acSessDir[600];
  char acSessMedia[640];
  char acPoster[680];
  char acEmptyFile[680];
  char acBrainTop[600];
  char acSiblingDir[600];
  char acSiblingFile[680];
  char acOtherDir[600];
  char acOtherFile[680];
  char acRemoteDir[600];
  char acRemoteFile[680];
  char acRetDir[600];
  char acRetFile[680];
  char acRotDir[600];
  char acRotFile[680];
  char acCodexDir[600];
  char acCodexFile[680];
  char acLen127Dir[600];
  char acLen127File[680];
  char acLinkInside[640];
  char acLinkInsideFile[680];
  char acLinkSess[600];
  char acLinkSessFile[680];
} brain_fixtures_st;

static const uint8 g_au8Png1[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 1, 2, 3, 4};
static const uint8 g_au8Png2[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 5, 6, 7, 8};
static const uint8 g_au8Png3[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 9, 10, 11, 12};
static const uint8 g_au8Png4[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 13, 14, 15, 16};

static void norm_slashes(dm_io char *pcS)
{
  size_t uI = 0u;
  size_t uL = 0u;
  if (NULL == pcS)
    return;
  for (uI = 0u; '\0' != pcS[uI]; uI++)
  {
    if ('\\' == pcS[uI])
      pcS[uI] = '/';
  }
  uL = uI;
  while ((uL > 1u) && ('/' == pcS[uL - 1u]))
  {
    if ((3u == uL) && (':' == pcS[1]))
      break;
    pcS[--uL] = '\0';
  }
}

static void env_save(dm_in const char *pcName, dm_out env_slot_st *pstS)
{
  size_t uSz = sizeof(pstS->acVal);
  memset(pstS, 0, sizeof(*pstS));
  if (0 == dm_os_getenv(pcName, pstS->acVal, &uSz))
    pstS->bSet = DM_TRUE;
}

static void env_restore(dm_in const char *pcName, dm_in const env_slot_st *pstS)
{
  if (DM_TRUE == pstS->bSet)
    (void)dm_os_setenv(pcName, pstS->acVal);
  else
    (void)dm_os_unsetenv(pcName);
}

static void on_dfx_line(dm_in dm_log_level_et eLevel, dm_in const char *pcLine, dm_io void *pvUser)
{
  dfx_cap_st *pstCap = (dfx_cap_st *)pvUser;
  (void)eLevel;
  if ((NULL == pstCap) || (DM_FALSE == pstCap->bMtxReady) || (NULL == pcLine))
    return;
  dm_mutex_lock(&pstCap->stMtx);
  if (pstCap->u32Count < BF849_DFX_MAX_LINES)
  {
    bf_str_copy(pstCap->aacLines[pstCap->u32Count], sizeof(pstCap->aacLines[0]), pcLine);
    pstCap->u32Count++;
  }
  dm_mutex_unlock(&pstCap->stMtx);
}

static void dfx_cap_reset(dm_io dfx_cap_st *pstCap)
{
  if ((NULL == pstCap) || (DM_FALSE == pstCap->bMtxReady))
    return;
  dm_mutex_lock(&pstCap->stMtx);
  pstCap->u32Count = 0u;
  memset(pstCap->aacLines, 0, sizeof(pstCap->aacLines));
  dm_mutex_unlock(&pstCap->stMtx);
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

static int sql_exec_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  return dm_db_exec(pstDb, ((sql_job_st *)pvU)->pcSql);
}
static int sql_i64_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    pstJ->i64Out = dm_db_col_int64(pstS, 0);
  dm_db_finalize(pstS);
  return DM_OK;
}
static int sql_str_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sql_job_st *pstJ = (sql_job_st *)pvU;
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pstJ->pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  if (DM_DB_ROW == dm_db_step(pstS))
    bf_str_copy(pstJ->acOut, sizeof(pstJ->acOut), dm_db_col_text(pstS, 0));
  dm_db_finalize(pstS);
  return DM_OK;
}
static void sql_done(dm_in int iRc, dm_io void *pvU)
{
  ((sql_job_st *)pvU)->iRc = iRc;
  ((sql_job_st *)pvU)->iPending = 0;
}
static int exec_sql(dm_in const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.pcSql = pcSql;
  if (DM_OK != dm_db_submit(sql_exec_fn, sql_done, &stJ))
    return DM_IO;
  pump_until(&stJ.iPending, 4000u);
  return stJ.iRc;
}
static int64 query_i64(dm_in const char *pcSql)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.pcSql = pcSql;
  (void)dm_db_submit(sql_i64_fn, sql_done, &stJ);
  pump_until(&stJ.iPending, 4000u);
  return stJ.i64Out;
}
static void query_str(dm_in const char *pcSql, dm_out char *pcOut, dm_in size_t uCap)
{
  sql_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.pcSql = pcSql;
  (void)dm_db_submit(sql_str_fn, sql_done, &stJ);
  pump_until(&stJ.iPending, 4000u);
  bf_str_copy(pcOut, uCap, stJ.acOut);
}

static int sess_probe_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  sess_probe_job_st *pstJ = (sess_probe_job_st *)pvU;
  return bf_chat_list_active_local_sessions_db(pstDb, pstJ->i64BotID, pstJ->pcDev, pstJ->astItems,
                                               4u, &pstJ->u32Cnt);
}
static void sess_probe_done(dm_in int iRc, dm_io void *pvU)
{
  ((sess_probe_job_st *)pvU)->iRc = iRc;
  ((sess_probe_job_st *)pvU)->iPending = 0;
}

static uint32 count_tree_files(dm_in const char *pcDir, dm_in uint32 u32Depth)
{
  dm_fs_st stScan;
  dm_dirent_st stEnt;
  uint32 u32Total = 0u;
  if ((NULL == pcDir) || ('\0' == pcDir[0]) || (u32Depth > 4u))
    return 0u;
  memset(&stScan, 0, sizeof(stScan));
  if (dm_fs_scandir(NULL, &stScan, pcDir, 0, NULL) < 0)
  {
    dm_fs_req_cleanup(&stScan);
    return 0u;
  }
  while (DM_EOF != dm_fs_scandir_next(&stScan, &stEnt))
  {
    char acChild[768];
    int iN = snprintf(acChild, sizeof(acChild), "%s/%s", pcDir, stEnt.name);
    if ((iN <= 0) || ((size_t)iN >= sizeof(acChild)))
      continue;
    if (DM_DIRENT_DIR == stEnt.type)
      u32Total += count_tree_files(acChild, u32Depth + 1u);
    else
      u32Total++;
  }
  dm_fs_req_cleanup(&stScan);
  return u32Total;
}

static void cas_acct_snap(dm_in const char *pcCasRoot, dm_out cas_acct_st *pstOut)
{
  memset(pstOut, 0, sizeof(*pstOut));
  pstOut->i64MsgCnt = query_i64("SELECT COUNT(*) FROM chat_msg;");
  pstOut->i64BlobCnt = query_i64("SELECT COUNT(*) FROM blob_index;");
  pstOut->i64AttachCnt = query_i64("SELECT COUNT(*) FROM tool_attach_idx;");
  pstOut->u32CasFiles = count_tree_files(pcCasRoot, 0u);
}

static void on_rpc(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  rpc_cap_st *pstC = (rpc_cap_st *)pvU;
  size_t uCp = (uLen < sizeof(pstC->acJson)) ? uLen : (sizeof(pstC->acJson) - 1u);
  pstC->iRc = iRc;
  if ((NULL != pcJson) && (uCp > 0u))
    memcpy(pstC->acJson, pcJson, uCp);
  pstC->acJson[uCp] = '\0';
  pstC->iPending = 0;
}

static void mcli_alloc(dm_io dm_handle_st *pstH, dm_in size_t uS, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uS;
  pstB->base = (char *)dm_malloc_tag(4096u, BF_MEM_TAG_HTTP);
  pstB->len = (NULL != pstB->base) ? 4096u : 0u;
}
static void mcli_close(dm_io dm_handle_st *pstH)
{
  ((mcp_cli_st *)pstH->data)->bDone = DM_TRUE;
}
static bool_t mcli_resp_complete(dm_in const char *pcBuf, dm_in size_t uLen)
{
  const char *pcEnd = strstr(pcBuf, "\r\n\r\n");
  const char *pcCl = NULL;
  size_t uHdrLen = 0u, uNeed = 0u;
  if (NULL == pcEnd)
    return DM_FALSE;
  uHdrLen = (size_t)(pcEnd - pcBuf) + 4u;
  pcCl = strstr(pcBuf, "Content-Length:");
  if (NULL == pcCl)
    pcCl = strstr(pcBuf, "content-length:");
  if ((NULL == pcCl) || (pcCl > pcEnd))
    return DM_TRUE;
  uNeed = (size_t)strtoull(pcCl + 15u, NULL, 10);
  return (uLen >= (uHdrLen + uNeed)) ? DM_TRUE : DM_FALSE;
}
static void mcli_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead, dm_in const dm_buf_st *pstB)
{
  mcp_cli_st *pstC = (mcp_cli_st *)pstS->data;
  if (nRead > 0)
  {
    size_t uAdd = (size_t)nRead;
    if (pstC->uRespLen + uAdd >= sizeof(pstC->acResp))
      uAdd = sizeof(pstC->acResp) - 1u - pstC->uRespLen;
    memcpy(pstC->acResp + pstC->uRespLen, pstB->base, uAdd);
    pstC->uRespLen += uAdd;
    pstC->acResp[pstC->uRespLen] = '\0';
    if (DM_TRUE == mcli_resp_complete(pstC->acResp, pstC->uRespLen))
    {
      (void)dm_read_stop(pstS);
      if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
        dm_close((dm_handle_st *)&pstC->stTcp, mcli_close);
    }
  }
  else
  {
    (void)dm_read_stop(pstS);
    if (!dm_is_closing((dm_handle_st *)&pstC->stTcp))
      dm_close((dm_handle_st *)&pstC->stTcp, mcli_close);
  }
  dm_free_tag(pstB->base);
}
static void mcli_write(dm_io dm_write_st *pstW, dm_in int iSt)
{
  (void)pstW;
  (void)iSt;
}
static void mcli_conn(dm_io dm_connect_st *pstR, dm_in int iSt)
{
  mcp_cli_st *pstC = (mcp_cli_st *)pstR->data;
  if (0 != iSt)
  {
    dm_close((dm_handle_st *)&pstC->stTcp, mcli_close);
    return;
  }
  (void)dm_read_start((dm_stream_st *)&pstC->stTcp, mcli_alloc, mcli_read);
  {
    dm_buf_st stB = dm_buf_init(pstC->pcReq, (uint32)strlen(pstC->pcReq));
    (void)dm_write(&pstC->stWrite, (dm_stream_st *)&pstC->stTcp, &stB, 1u, mcli_write);
  }
}

static int mcp_post(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in const char *pcBody,
                    dm_out int *piHttpOut, dm_out char *pcRespOut, dm_in size_t uCap)
{
  mcp_cli_st stC;
  struct sockaddr_in stAddr;
  size_t uReqCap = strlen(pcBody) + 512u;
  uint64 u64End = 0u;

  memset(&stC, 0, sizeof(stC));
  stC.pcReq = (char *)dm_malloc_tag(uReqCap, BF_MEM_TAG_HTTP);
  if (NULL == stC.pcReq)
    return DM_ALLOC;
  (void)snprintf(stC.pcReq, uReqCap,
                 "POST /mcp HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nAuthorization: Bearer %s\r\n"
                 "Content-Type: application/json\r\nContent-Length: %llu\r\n"
                 "Connection: close\r\n\r\n%s",
                 (unsigned)u16Port, pcTok, (unsigned long long)strlen(pcBody), pcBody);
  if (0 != dm_tcp_init(dm_default_loop(), &stC.stTcp))
  {
    dm_free_tag(stC.pcReq);
    return DM_IO;
  }
  stC.stTcp.data = &stC;
  stC.stConn.data = &stC;
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  if (0 != dm_tcp_connect(&stC.stConn, &stC.stTcp, (const struct sockaddr *)&stAddr, mcli_conn))
  {
    dm_close((dm_handle_st *)&stC.stTcp, mcli_close);
    while (DM_FALSE == stC.bDone)
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_free_tag(stC.pcReq);
    return DM_IO;
  }
  u64End = (uint64)bf_now_mono_ms() + 8000u;
  while ((DM_FALSE == stC.bDone) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  if (DM_FALSE == stC.bDone)
  {
    if (!dm_is_closing((dm_handle_st *)&stC.stTcp))
      dm_close((dm_handle_st *)&stC.stTcp, mcli_close);
    while (DM_FALSE == stC.bDone)
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  dm_free_tag(stC.pcReq);
  if (NULL != piHttpOut)
  {
    int iCode = 0;
    (void)sscanf(stC.acResp, "HTTP/%*s %d", &iCode);
    *piHttpOut = iCode;
  }
  if ((NULL != pcRespOut) && (uCap > 0u))
    bf_str_copy(pcRespOut, uCap, stC.acResp);
  return DM_OK;
}

static int send_attach(dm_in uint16 u16Port, dm_in const char *pcTok, dm_in int iId,
                       dm_in const char *pcPath, dm_out int *piHttp, dm_out char *pcResp,
                       dm_in size_t uCap)
{
  char acBody[2048];
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":%d,\"method\":\"tools/call\",\"params\":{"
                 "\"name\":\"botflow_chat_send\",\"arguments\":{\"conv_id\":1001,"
                 "\"attachments\":[\"%s\"]}}}",
                 iId, pcPath);
  return mcp_post(u16Port, pcTok, acBody, piHttp, pcResp, uCap);
}

static int verify_preview_roundtrip(dm_in const uint8 *pu8Expect, dm_in size_t uExpectLen)
{
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  uint8 au8CasDig[DM_SHA256_DIGEST_SIZE];
  char acSha[65], acCasSha[65], acReq[256], acToken[128], acCasPath[512];
  rpc_cap_st stC = {1, DM_OK, ""};
  dm_json_doc_t *pstD = NULL;
  const char *pcTok = NULL;
  uint32 u32Rem = 0u;
  char *pcReadBuf = NULL;
  size_t uReadLen = 0u;
  int iMatch = DM_INVALID;

  if ((DM_OK != dm_sha256_buf(pu8Expect, uExpectLen, au8Dig)) ||
      (DM_OK != dm_sha256_to_hex(au8Dig, acSha, sizeof(acSha))))
    return DM_IO;
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":1,\"sha256\":\"%s\"}", acSha);
  if (DM_OK != bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN,
                                               acReq, strlen(acReq), on_rpc, &stC))
    return DM_IO;
  pump_until(&stC.iPending, 4000u);
  if (DM_OK != stC.iRc)
    return stC.iRc;
  pstD = dm_json_read(stC.acJson, strlen(stC.acJson), 4096u, NULL);
  if (NULL == pstD)
    return DM_JSON_SYNTAX;
  pcTok = dm_json_str(dm_json_doc_root(pstD), "/token", "");
  bf_str_copy(acToken, sizeof(acToken), pcTok);
  dm_json_doc_free(pstD);
  if ('\0' == acToken[0])
    return DM_NOT_FOUND;

  memset(acCasPath, 0, sizeof(acCasPath));
  if (DM_OK != bf_biz_tool_file_preview_token_consume(acToken, bf_now_utc_ms(), acCasPath,
                                                      sizeof(acCasPath), &u32Rem))
    return DM_NOT_FOUND;
  if ((DM_OK != dm_sha256_file(acCasPath, au8CasDig)) ||
      (DM_OK != dm_sha256_to_hex(au8CasDig, acCasSha, sizeof(acCasSha))))
    return DM_IO;
  if (0 != strcmp(acSha, acCasSha))
    return DM_INVALID;
  if (DM_OK != dm_fs_read_file(acCasPath, 4096u, &pcReadBuf, &uReadLen))
    return DM_IO;
  if ((uReadLen == uExpectLen) && (0 == memcmp(pcReadBuf, pu8Expect, uExpectLen)))
    iMatch = DM_OK;
  dm_free(pcReadBuf);
  return iMatch;
}

static int create_link_or_junction(dm_in const char *pcTargetDir, dm_in const char *pcLinkDir)
{
  dm_fs_st stFs;
  int iRc = 0;
  memset(&stFs, 0, sizeof(stFs));
  iRc = dm_fs_symlink(NULL, &stFs, pcTargetDir, pcLinkDir, DM_FS_SYMLINK_DIR, NULL);
  dm_fs_req_cleanup(&stFs);
  if (0 == iRc)
    return 0;
  memset(&stFs, 0, sizeof(stFs));
  iRc = dm_fs_symlink(NULL, &stFs, pcTargetDir, pcLinkDir, DM_FS_SYMLINK_JUNCTION, NULL);
  dm_fs_req_cleanup(&stFs);
  return iRc;
}

static void remove_link_safe(dm_in const char *pcLink)
{
  dm_fs_st stFs;
  if ((NULL == pcLink) || ('\0' == pcLink[0]))
    return;
  memset(&stFs, 0, sizeof(stFs));
  if (0 != dm_fs_unlink(NULL, &stFs, pcLink, NULL))
  {
    dm_fs_req_cleanup(&stFs);
    memset(&stFs, 0, sizeof(stFs));
    (void)dm_fs_rmdir(NULL, &stFs, pcLink, NULL);
  }
  dm_fs_req_cleanup(&stFs);
}

static int update_bot101_sess(dm_in const char *pcSessId)
{
  char acSql[512];
  (void)snprintf(acSql, sizeof(acSql),
                 "UPDATE chat_session_ref SET native_sess_id='%s' "
                 "WHERE bot_id=101 AND device_id='dev-powerpc';",
                 pcSessId);
  return exec_sql(acSql);
}

static int expect_denied_attach(dm_io bf849_ctx_st *pstCtx, dm_in const char *pcTok,
                                dm_in int64 i64BotID, dm_in const char *pcPath,
                                dm_in int iExpectHttp, dm_in bool_t bExpectRootDeny,
                                dm_in int iExpectBadSessOverlong)
{
  int iFail = 0;
  int iHttp = 0;
  char acResp[65536];
  char acBotKv[48];
  char acOverKv[32];
  cas_acct_st stBefore, stAfter;
  bool_t bSawDeny = DM_FALSE;
  bool_t bSawBadSess = DM_FALSE;
  bool_t bSawBadOver = DM_FALSE;
  uint32 u32I = 0u;

  cas_acct_snap(pstCtx->acCasRoot, &stBefore);
  dfx_cap_reset(pstCtx->pstDfx);
  ASSERT_EQ(send_attach(pstCtx->u16Port, pcTok, pstCtx->iNextReqId++, pcPath, &iHttp, acResp,
                        sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, iExpectHttp);
  ASSERT_TRUE(200 != iHttp);

  /* Independent client acErrMsg[768] verification */
  if (DM_TRUE == bExpectRootDeny)
  {
    ASSERT_TRUE(NULL != strstr(acResp, "stage local files into:"));
    ASSERT_TRUE(NULL != strstr(acResp, pstCtx->acManagedDir));
  }
  ASSERT_TRUE(NULL == strstr(acResp, pcTok));
  ASSERT_TRUE(NULL == strstr(acResp, "sess_bf849_"));
  ASSERT_TRUE(NULL == strstr(acResp, pcPath));
  ASSERT_TRUE(NULL == strstr(acResp, "/brain/"));
  ASSERT_TRUE(NULL == strstr(acResp, pstCtx->acOutside));
  ASSERT_TRUE(NULL == strstr(acResp, pstCtx->acOverride));
  ASSERT_TRUE(NULL == strstr(acResp, pstCtx->acIsoHome));

  /* Independent server DFX diagnostics verification */
  (void)snprintf(acBotKv, sizeof(acBotKv), "bot=%lld", (long long)i64BotID);
  (void)snprintf(acOverKv, sizeof(acOverKv), "overlong=%d", (iExpectBadSessOverlong > 0) ? 1 : 0);
  dm_mutex_lock(&pstCtx->pstDfx->stMtx);
  for (u32I = 0u; u32I < pstCtx->pstDfx->u32Count; u32I++)
  {
    const char *pcL = pstCtx->pstDfx->aacLines[u32I];
    if ((NULL != strstr(pcL, pcPath)) || (NULL != strstr(pcL, "path=")) ||
        (NULL != strstr(pcL, "/brain/")) || (NULL != strstr(pcL, "\\brain\\")) ||
        (NULL != strstr(pcL, "brain/")) || (NULL != strstr(pcL, "sess_bf849_")) ||
        (NULL != strstr(pcL, pcTok)) || (NULL != strstr(pcL, pstCtx->acOutside)) ||
        (NULL != strstr(pcL, pstCtx->acOverride)) || (NULL != strstr(pcL, pstCtx->acIsoHome)))
    {
      (void)fprintf(stderr, "[FAIL] DFX leaked sensitive metadata: %s\n", pcL);
      iFail = 1;
      break;
    }
    if ((NULL != strstr(pcL, "MCP_ATTACH_DENY")) && (NULL != strstr(pcL, "rc=-206002")) &&
        (NULL != strstr(pcL, acBotKv)) && (NULL != strstr(pcL, "item=0")))
    {
      bSawDeny = DM_TRUE;
    }
    if ((NULL != strstr(pcL, "MCP_ATTACH_BAD_SESS_ID")) && (NULL != strstr(pcL, "rc=-100001")) &&
        (NULL != strstr(pcL, acBotKv)))
    {
      bSawBadSess = DM_TRUE;
      if (NULL != strstr(pcL, acOverKv))
        bSawBadOver = DM_TRUE;
    }
  }
  dm_mutex_unlock(&pstCtx->pstDfx->stMtx);
  ASSERT_EQ(iFail, 0);
  if (DM_TRUE == bExpectRootDeny)
    ASSERT_TRUE(DM_TRUE == bSawDeny);
  if (iExpectBadSessOverlong >= 0)
  {
    ASSERT_TRUE(DM_TRUE == bSawBadSess);
    ASSERT_TRUE(DM_TRUE == bSawBadOver);
  }

  /* Explicit zero-CAS accounting (DB rows + on-disk CAS blobs) */
  cas_acct_snap(pstCtx->acCasRoot, &stAfter);
  ASSERT_EQ(stAfter.i64MsgCnt, stBefore.i64MsgCnt);
  ASSERT_EQ(stAfter.i64BlobCnt, stBefore.i64BlobCnt);
  ASSERT_EQ(stAfter.i64AttachCnt, stBefore.i64AttachCnt);
  ASSERT_EQ(stAfter.u32CasFiles, stBefore.u32CasFiles);

cleanup:
  return iFail;
}

static int prepare_brain_fixtures(dm_in const bf849_ctx_st *pstCtx, dm_in const char *pcBrainRoot,
                                  dm_out brain_fixtures_st *pstF)
{
  int iFail = 0;
  memset(pstF, 0, sizeof(*pstF));
  bf_str_copy(pstF->acBrainRoot, sizeof(pstF->acBrainRoot), pcBrainRoot);

  (void)snprintf(pstF->acSessDir, sizeof(pstF->acSessDir), "%s/sess_bf849_active_01", pcBrainRoot);
  (void)snprintf(pstF->acSessMedia, sizeof(pstF->acSessMedia), "%s/media", pstF->acSessDir);
  (void)snprintf(pstF->acPoster, sizeof(pstF->acPoster), "%s/poster.png", pstF->acSessMedia);
  (void)snprintf(pstF->acEmptyFile, sizeof(pstF->acEmptyFile), "%s/empty.png", pstF->acSessMedia);
  (void)snprintf(pstF->acBrainTop, sizeof(pstF->acBrainTop), "%s/top_secret.png", pcBrainRoot);
  (void)snprintf(pstF->acSiblingDir, sizeof(pstF->acSiblingDir), "%s/sess_bf849_active_01_evil",
                 pcBrainRoot);
  (void)snprintf(pstF->acSiblingFile, sizeof(pstF->acSiblingFile), "%s/loot.png",
                 pstF->acSiblingDir);
  (void)snprintf(pstF->acOtherDir, sizeof(pstF->acOtherDir), "%s/sess_bf849_other_bot",
                 pcBrainRoot);
  (void)snprintf(pstF->acOtherFile, sizeof(pstF->acOtherFile), "%s/private.png", pstF->acOtherDir);
  (void)snprintf(pstF->acRemoteDir, sizeof(pstF->acRemoteDir), "%s/sess_bf849_remote_mac",
                 pcBrainRoot);
  (void)snprintf(pstF->acRemoteFile, sizeof(pstF->acRemoteFile), "%s/remote.png",
                 pstF->acRemoteDir);
  (void)snprintf(pstF->acRetDir, sizeof(pstF->acRetDir), "%s/sess_bf849_retired_01", pcBrainRoot);
  (void)snprintf(pstF->acRetFile, sizeof(pstF->acRetFile), "%s/ret.png", pstF->acRetDir);
  (void)snprintf(pstF->acRotDir, sizeof(pstF->acRotDir), "%s/sess_bf849_rotated_02", pcBrainRoot);
  (void)snprintf(pstF->acRotFile, sizeof(pstF->acRotFile), "%s/rot.png", pstF->acRotDir);
  (void)snprintf(pstF->acCodexDir, sizeof(pstF->acCodexDir), "%s/sess_bf849_codex_01", pcBrainRoot);
  (void)snprintf(pstF->acCodexFile, sizeof(pstF->acCodexFile), "%s/codex.png", pstF->acCodexDir);
  (void)snprintf(pstF->acLen127Dir, sizeof(pstF->acLen127Dir), "%s/%s", pcBrainRoot,
                 pstCtx->acLen127Id);
  (void)snprintf(pstF->acLen127File, sizeof(pstF->acLen127File), "%s/t.png", pstF->acLen127Dir);
  (void)snprintf(pstF->acLinkInside, sizeof(pstF->acLinkInside), "%s/junc_escape", pstF->acSessDir);
  (void)snprintf(pstF->acLinkInsideFile, sizeof(pstF->acLinkInsideFile), "%s/secret.txt",
                 pstF->acLinkInside);
  (void)snprintf(pstF->acLinkSess, sizeof(pstF->acLinkSess), "%s/sess_bf849_link_esc", pcBrainRoot);
  (void)snprintf(pstF->acLinkSessFile, sizeof(pstF->acLinkSessFile), "%s/secret.txt",
                 pstF->acLinkSess);

  ASSERT_EQ(dm_fs_mkdir_p(pstF->acSessMedia, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(pstF->acSiblingDir, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(pstF->acOtherDir, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(pstF->acRemoteDir, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(pstF->acRetDir, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(pstF->acRotDir, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(pstF->acCodexDir, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(pstF->acLen127Dir, 0700), DM_OK);

  ASSERT_EQ(dm_fs_write_atomic(pstF->acPoster, g_au8Png1, sizeof(g_au8Png1), 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(pstF->acEmptyFile, "", 0u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(pstF->acBrainTop, "top-secret", 10u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(pstF->acSiblingFile, "sibling-loot", 12u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(pstF->acOtherFile, "other-bot", 9u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(pstF->acRemoteFile, "remote-mac", 10u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(pstF->acRetFile, "retired-bot", 11u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(pstF->acRotFile, g_au8Png3, sizeof(g_au8Png3), 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(pstF->acCodexFile, "codex-deny", 10u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(pstF->acLen127File, g_au8Png4, sizeof(g_au8Png4), 0600), DM_OK);
  ASSERT_EQ(create_link_or_junction(pstCtx->acOutside, pstF->acLinkInside), 0);
  ASSERT_EQ(create_link_or_junction(pstCtx->acOutside, pstF->acLinkSess), 0);

cleanup:
  return iFail;
}

static void cleanup_brain_links(dm_in const brain_fixtures_st *pstF)
{
  remove_link_safe(pstF->acLinkInside);
  remove_link_safe(pstF->acLinkSess);
}

static int verify_sess_len_db_contract(dm_in const bf849_ctx_st *pstCtx)
{
  int iFail = 0;
  sess_probe_job_st stP;

  /* Exact 127B session ID -> accepted without truncation */
  ASSERT_EQ(update_bot101_sess(pstCtx->acLen127Id), DM_OK);
  memset(&stP, 0, sizeof(stP));
  stP.iPending = 1;
  stP.i64BotID = 101;
  stP.pcDev = "dev-powerpc";
  ASSERT_EQ(dm_db_submit(sess_probe_fn, sess_probe_done, &stP), DM_OK);
  pump_until(&stP.iPending, 4000u);
  ASSERT_EQ(stP.iRc, DM_OK);
  ASSERT_EQ(stP.u32Cnt, 1u);
  ASSERT_EQ(stP.astItems[0].bSessIdOverlong, DM_FALSE);
  ASSERT_EQ(strlen(stP.astItems[0].acNativeSessID), BF_CHAT_NATIVE_SESS_ID_MAX);
  ASSERT_TRUE(0 == strcmp(stP.astItems[0].acNativeSessID, pstCtx->acLen127Id));

  /* 128B (>127B) session ID -> flagged bSessIdOverlong=DM_TRUE with empty buf (0 truncation) */
  ASSERT_EQ(update_bot101_sess(pstCtx->acLen128Id), DM_OK);
  memset(&stP, 0, sizeof(stP));
  stP.iPending = 1;
  stP.i64BotID = 101;
  stP.pcDev = "dev-powerpc";
  ASSERT_EQ(dm_db_submit(sess_probe_fn, sess_probe_done, &stP), DM_OK);
  pump_until(&stP.iPending, 4000u);
  ASSERT_EQ(stP.iRc, DM_OK);
  ASSERT_EQ(stP.u32Cnt, 1u);
  ASSERT_EQ(stP.astItems[0].bSessIdOverlong, DM_TRUE);
  ASSERT_EQ(stP.astItems[0].acNativeSessID[0], '\0');

  /* 136B (>128B) session ID -> flagged bSessIdOverlong=DM_TRUE with empty buf (0 truncation) */
  ASSERT_EQ(update_bot101_sess(pstCtx->acLen136Id), DM_OK);
  memset(&stP, 0, sizeof(stP));
  stP.iPending = 1;
  stP.i64BotID = 101;
  stP.pcDev = "dev-powerpc";
  ASSERT_EQ(dm_db_submit(sess_probe_fn, sess_probe_done, &stP), DM_OK);
  pump_until(&stP.iPending, 4000u);
  ASSERT_EQ(stP.iRc, DM_OK);
  ASSERT_EQ(stP.u32Cnt, 1u);
  ASSERT_EQ(stP.astItems[0].bSessIdOverlong, DM_TRUE);
  ASSERT_EQ(stP.astItems[0].acNativeSessID[0], '\0');

  ASSERT_EQ(update_bot101_sess("sess_bf849_active_01"), DM_OK);
  printf("  [PASS] DB pre-copy length guard (127B ok; 128B & 136B overlong flagged, 0 trunc)\n");

cleanup:
  return iFail;
}

static int run_n8_poison_cases(dm_io bf849_ctx_st *pstCtx, dm_in const brain_fixtures_st *pstF)
{
  int iFail = 0;

  /* N8a: '../outside_secret' */
  ASSERT_EQ(update_bot101_sess("../outside_secret"), DM_OK);
  ASSERT_EQ(
      expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstCtx->acOutsideFile, 403, DM_TRUE, 0),
      0);
  /* N8b: 'a/b' */
  ASSERT_EQ(update_bot101_sess("a/b"), DM_OK);
  ASSERT_EQ(expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acPoster, 403, DM_TRUE, 0),
            0);
  /* N8c: '.' */
  ASSERT_EQ(update_bot101_sess("."), DM_OK);
  ASSERT_EQ(expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acBrainTop, 403, DM_TRUE, 0),
            0);
  /* N8d: '..' */
  ASSERT_EQ(update_bot101_sess(".."), DM_OK);
  ASSERT_EQ(expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acBrainTop, 403, DM_TRUE, 0),
            0);
  /* N8e: 128B (>127B) whose first 127B match an existing real dir on disk -> MUST reject! */
  ASSERT_EQ(update_bot101_sess(pstCtx->acLen128Id), DM_OK);
  ASSERT_EQ(
      expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acLen127File, 403, DM_TRUE, 1), 0);
  /* N8f: 136B (>128B) whose first 127B match an existing real dir on disk -> MUST reject! */
  ASSERT_EQ(update_bot101_sess(pstCtx->acLen136Id), DM_OK);
  ASSERT_EQ(
      expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acLen127File, 403, DM_TRUE, 1), 0);
  ASSERT_EQ(update_bot101_sess("sess_bf849_active_01"), DM_OK);

cleanup:
  return iFail;
}

static int run_full_negative_matrix(dm_io bf849_ctx_st *pstCtx, dm_in const brain_fixtures_st *pstF,
                                    dm_in const char *pcCrossModeBlockedPath,
                                    dm_in const char *pcLabel)
{
  int iFail = 0;
  int iHttp = 0;
  char acBadPath[768];
  char acResp[65536];

  ASSERT_EQ(update_bot101_sess("sess_bf849_active_01"), DM_OK);

  /* Cross-mode isolation (P2 blocked under P1 override; P1 blocked under native-home) */
  if ((NULL != pcCrossModeBlockedPath) && ('\0' != pcCrossModeBlockedPath[0]))
  {
    ASSERT_EQ(expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pcCrossModeBlockedPath, 403,
                                   DM_TRUE, -1),
              0);
  }
  /* N1: Parent brain/ dir */
  ASSERT_EQ(expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acBrainTop, 403, DM_TRUE, -1),
            0);
  /* N2: Sibling prefix boundary bypass */
  ASSERT_EQ(
      expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acSiblingFile, 403, DM_TRUE, -1),
      0);
  /* N3: Other Bot 102's active session dir */
  ASSERT_EQ(
      expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acOtherFile, 403, DM_TRUE, -1), 0);
  /* N4: Remote-device session row (dev-mac) */
  ASSERT_EQ(
      expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acRemoteFile, 403, DM_TRUE, -1), 0);
  /* N5: Retired ephemeral Bot 104 */
  ASSERT_EQ(expect_denied_attach(pstCtx, pstCtx->acTok104, 104, pstF->acRetFile, 403, DM_TRUE, -1),
            0);
  /* N7: Traversal .. & %2e%2e (parse-rejected before root check) */
  (void)snprintf(acBadPath, sizeof(acBadPath), "%s/../top_secret.png", pstF->acSessDir);
  ASSERT_EQ(expect_denied_attach(pstCtx, pstCtx->acTok101, 101, acBadPath, 403, DM_FALSE, -1), 0);
  (void)snprintf(acBadPath, sizeof(acBadPath), "%s/%%2e%%2e/top_secret.png", pstF->acSessDir);
  ASSERT_EQ(expect_denied_attach(pstCtx, pstCtx->acTok101, 101, acBadPath, 403, DM_FALSE, -1), 0);
  /* N9: Symlink / NTFS junction INSIDE session dir -> outside dir */
  ASSERT_EQ(
      expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acLinkInsideFile, 403, DM_TRUE, -1),
      0);
  /* N10: Symlink / NTFS junction AT brain/<sess_id> -> outside dir */
  ASSERT_EQ(update_bot101_sess("sess_bf849_link_esc"), DM_OK);
  ASSERT_EQ(
      expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acLinkSessFile, 403, DM_TRUE, -1),
      0);
  /* N8: Complete poisoned DB native_sess_id incl. '.', '..', 128B & 136B overlong */
  ASSERT_EQ(run_n8_poison_cases(pstCtx, pstF), 0);
  /* N11: Non-AGY harness (codex) */
  ASSERT_EQ(
      expect_denied_attach(pstCtx, pstCtx->acTok105, 105, pstF->acCodexFile, 403, DM_TRUE, -1), 0);
  /* N12: 0-byte file (400), directory path (403), non-member Bot 103 (403) */
  ASSERT_EQ(
      expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acEmptyFile, 400, DM_FALSE, -1), 0);
  ASSERT_EQ(
      expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acSessMedia, 403, DM_FALSE, -1), 0);
  ASSERT_EQ(expect_denied_attach(pstCtx, pstCtx->acTok103, 103, pstF->acPoster, 403, DM_FALSE, -1),
            0);
  /* N6: Rotated & cleared session revokes old dir immediately */
  ASSERT_EQ(update_bot101_sess("sess_bf849_rotated_02"), DM_OK);
  ASSERT_EQ(expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acPoster, 403, DM_TRUE, -1),
            0);
  ASSERT_EQ(send_attach(pstCtx->u16Port, pstCtx->acTok101, pstCtx->iNextReqId++, pstF->acRotFile,
                        &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_EQ(update_bot101_sess(""), DM_OK);
  ASSERT_EQ(expect_denied_attach(pstCtx, pstCtx->acTok101, 101, pstF->acRotFile, 403, DM_TRUE, -1),
            0);
  ASSERT_EQ(update_bot101_sess("sess_bf849_active_01"), DM_OK);
  printf("  [PASS] %s: Full N1..N12 + DFX redaction + acErrMsg + zero-CAS\n", pcLabel);

cleanup:
  return iFail;
}

static int seed_test_db(dm_io bf849_ctx_st *pstCtx)
{
  int iFail = 0;
  ASSERT_EQ(
      exec_sql("INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
               "VALUES(1,'proj-novel','Novel',1000,1000);"
               "INSERT INTO dev_proj_workspace(proj_uid,device_id,local_work_dir,updated_ms) "
               "VALUES('proj-novel','dev-mac','/remote_host/novel_proj',1000);"
               "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,ephemeral,"
               "retired_ms,created_ms,updated_ms) VALUES"
               "(101,'bot-101',1,'WriterAgy','dev-powerpc',0,0,1000,1000),"
               "(102,'bot-102',1,'OtherAgy','dev-powerpc',0,0,1000,1000),"
               "(103,'bot-103',1,'OutsiderAgy','dev-powerpc',0,0,1000,1000),"
               "(104,'bot-104',1,'RetiredEph','dev-powerpc',1,2000,1000,2000),"
               "(105,'bot-105',1,'CodexBot','dev-powerpc',0,0,1000,1000);"
               "INSERT INTO chat_bot_device_binding(bot_id,device_id,vendor,enabled,updated_ms) "
               "VALUES"
               "(101,'dev-powerpc','agy',1,1000),"
               "(102,'dev-powerpc','agy',1,1000),"
               "(103,'dev-powerpc','agy',1,1000),"
               "(104,'dev-powerpc','agy',1,1000),"
               "(105,'dev-powerpc','codex',1,1000);"
               "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
               "VALUES(1001,'conv-112',1,'named_group','Novel',1000,1000);"
               "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) "
               "VALUES(1001,101,1000),(1001,102,1000),(1001,104,1000),(1001,105,1000);"
               "INSERT INTO chat_session_ref(bot_id,device_id,vendor,native_sess_id,created_ms,"
               "updated_ms) VALUES"
               "(101,'dev-powerpc','agy','sess_bf849_active_01',1000,5000),"
               "(101,'dev-mac','agy','sess_bf849_remote_mac',1000,4000),"
               "(102,'dev-powerpc','agy','sess_bf849_other_bot',1000,5000),"
               "(103,'dev-powerpc','agy','sess_bf849_active_01',1000,5000),"
               "(104,'dev-powerpc','agy','sess_bf849_retired_01',1000,5000),"
               "(105,'dev-powerpc','codex','sess_bf849_codex_01',1000,5000),"
               "(105,'dev-powerpc','agy','sess_bf849_codex_01',1000,4000);"),
      DM_OK);
  ASSERT_EQ(gate_token_issue(1, 101, pstCtx->acTok101, sizeof(pstCtx->acTok101)), DM_OK);
  ASSERT_EQ(gate_token_issue(1, 103, pstCtx->acTok103, sizeof(pstCtx->acTok103)), DM_OK);
  ASSERT_EQ(gate_token_issue(1, 104, pstCtx->acTok104, sizeof(pstCtx->acTok104)), DM_OK);
  ASSERT_EQ(gate_token_issue(1, 105, pstCtx->acTok105, sizeof(pstCtx->acTok105)), DM_OK);

cleanup:
  return iFail;
}

static void init_len_test_ids(dm_io bf849_ctx_st *pstCtx)
{
  const char *pcPref = "sess_bf849_127_";
  size_t uPrefLen = strlen(pcPref);
  memset(pstCtx->acLen127Id, 'a', BF_CHAT_NATIVE_SESS_ID_MAX);
  memcpy(pstCtx->acLen127Id, pcPref, uPrefLen);
  pstCtx->acLen127Id[BF_CHAT_NATIVE_SESS_ID_MAX] = '\0';
  (void)snprintf(pstCtx->acLen128Id, sizeof(pstCtx->acLen128Id), "%sX", pstCtx->acLen127Id);
  (void)snprintf(pstCtx->acLen136Id, sizeof(pstCtx->acLen136Id), "%s_overflow", pstCtx->acLen127Id);
}

static int init_core_services(dm_io bf849_ctx_st *pstCtx, dm_in const char *pcDb,
                              dm_out bool_t *pbInited)
{
  int iFail = 0;
  ASSERT_EQ(dm_db_open(pcDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sec_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_blob_init(&(bf_svc_blob_opt_st){.pcDataDir = pstCtx->acDataDir}), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-powerpc"}), DM_OK);
  ASSERT_EQ(bf_biz_cluster_init(&(bf_biz_cluster_opt_st){.pcLocalDeviceID = "dev-powerpc",
                                                         .pcLocalName = "PowerPC",
                                                         .eInitialRole = BF_CROLE_PRIMARY}),
            DM_OK);
  ASSERT_EQ(bf_biz_workspace_init(&(bf_biz_workspace_hooks_st){.pcLocalDeviceID = "dev-powerpc",
                                                               .pcLocalOs = "windows",
                                                               .pcBackupDir = pstCtx->acDataDir}),
            DM_OK);
  {
    bf_biz_chat_hooks_st stChatH;
    memset(&stChatH, 0, sizeof(stChatH));
    stChatH.pcLocalDeviceID = "dev-powerpc";
    bf_chat_wire_default_hooks(&stChatH);
    ASSERT_EQ(bf_biz_chat_init(&stChatH), DM_OK);
  }
  ASSERT_EQ(bf_biz_tool_init(&(bf_biz_tool_opt_st){.pcDataDir = pstCtx->acDataDir}), DM_OK);
  ASSERT_EQ(bf_api_local_rpc_init(&(bf_api_local_rpc_opt_st){.pcLocalDeviceID = "dev-powerpc",
                                                             .pcDataDir = pstCtx->acDataDir}),
            DM_OK);
  ASSERT_EQ(bf_api_mcp_start(&(bf_api_mcp_opt_st){.u16Port = 0u}), DM_OK);
  pstCtx->u16Port = bf_api_mcp_port();
  ASSERT_TRUE(pstCtx->u16Port > 0u);
  *pbInited = DM_TRUE;
  dm_set_init_phase(DM_FALSE);

cleanup:
  return iFail;
}

static void fini_core_services(void)
{
  bf_api_mcp_stop();
  bf_api_local_rpc_fini();
  dm_link_fini();
  bf_biz_tool_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_biz_cluster_fini();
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
}

int main(void)
{
  int iFail = 0;
  bool_t bInited = DM_FALSE;
  env_slot_st stEnvAppData, stEnvHome, stEnvUserProf;
  dfx_cap_st stDfx;
  bf849_ctx_st stCtx;
  brain_fixtures_st stOvFix, stNatFix;
  char acTmp[256], acBase[384], acDb[512], acRealHomeOrig[512];
  char acOvBrain[512], acNatBrain[512], acResp[65536], acAttCol[4096];
  size_t uSz = 0u;
  int iHttp = 0;

  memset(&stDfx, 0, sizeof(stDfx));
  memset(&stCtx, 0, sizeof(stCtx));
  memset(&stOvFix, 0, sizeof(stOvFix));
  memset(&stNatFix, 0, sizeof(stNatFix));
  memset(acBase, 0, sizeof(acBase));
  stCtx.iNextReqId = 1;
  stCtx.pstDfx = &stDfx;
  init_len_test_ids(&stCtx);

  env_save("ANTIGRAVITY_APP_DATA_DIR", &stEnvAppData);
  env_save("HOME", &stEnvHome);
  env_save("USERPROFILE", &stEnvUserProf);

  uSz = sizeof(acRealHomeOrig);
  memset(acRealHomeOrig, 0, sizeof(acRealHomeOrig));
  if (0 == dm_os_homedir(acRealHomeOrig, &uSz))
    norm_slashes(acRealHomeOrig);

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(dm_mutex_init(&stDfx.stMtx), 0);
  stDfx.bMtxReady = DM_TRUE;
  bf_dfx_log_set_sink(on_dfx_line, &stDfx);
  ASSERT_EQ(dm_link_init(), DM_OK);

  uSz = sizeof(acTmp);
  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ(dm_os_tmpdir(acTmp, &uSz), 0);
  norm_slashes(acTmp);
  (void)snprintf(acBase, sizeof(acBase), "%s/bf849_%u_%llu", acTmp, (unsigned)dm_os_getpid(),
                 (unsigned long long)bf_now_utc_ms());
  (void)snprintf(stCtx.acDataDir, sizeof(stCtx.acDataDir), "%s/d", acBase);
  (void)snprintf(stCtx.acCasRoot, sizeof(stCtx.acCasRoot), "%s/files/blobs/sha256",
                 stCtx.acDataDir);
  (void)snprintf(stCtx.acOverride, sizeof(stCtx.acOverride), "%s/ov", acBase);
  (void)snprintf(stCtx.acIsoHome, sizeof(stCtx.acIsoHome), "%s/ih", acBase);
  (void)snprintf(stCtx.acOutside, sizeof(stCtx.acOutside), "%s/out", acBase);
  (void)snprintf(stCtx.acOutsideFile, sizeof(stCtx.acOutsideFile), "%s/secret.txt",
                 stCtx.acOutside);
  ASSERT_EQ(dm_fs_mkdir_p(stCtx.acDataDir, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(stCtx.acOverride, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(stCtx.acIsoHome, 0700), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(stCtx.acOutside, 0700), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(stCtx.acOutsideFile, "outside-secret", 14u, 0600), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf849.db", stCtx.acDataDir);

  ASSERT_EQ(init_core_services(&stCtx, acDb, &bInited), 0);
  ASSERT_TRUE(bf_biz_tool_get_managed_attach_dir(stCtx.acManagedDir, sizeof(stCtx.acManagedDir)));
  norm_slashes(stCtx.acManagedDir);
  ASSERT_EQ(seed_test_db(&stCtx), 0);

  /* Isolate native home & prove dm_os_homedir() is isolated BEFORE creating ANY files in iso_home!
   */
  ASSERT_EQ(dm_os_setenv("HOME", stCtx.acIsoHome), 0);
  ASSERT_EQ(dm_os_setenv("USERPROFILE", stCtx.acIsoHome), 0);
  {
    char acCheckHome[512];
    size_t uHomeSz = sizeof(acCheckHome);
    memset(acCheckHome, 0, sizeof(acCheckHome));
    ASSERT_EQ(dm_os_homedir(acCheckHome, &uHomeSz), 0);
    norm_slashes(acCheckHome);
    ASSERT_TRUE(0 == strcmp(acCheckHome, stCtx.acIsoHome));
    ASSERT_TRUE(('\0' == acRealHomeOrig[0]) || (0 != strcmp(acCheckHome, acRealHomeOrig)));
  }

  (void)snprintf(acOvBrain, sizeof(acOvBrain), "%s/brain", stCtx.acOverride);
  (void)snprintf(acNatBrain, sizeof(acNatBrain), "%s/.gemini/antigravity-cli/brain",
                 stCtx.acIsoHome);
  ASSERT_EQ(prepare_brain_fixtures(&stCtx, acOvBrain, &stOvFix), 0);
  ASSERT_EQ(prepare_brain_fixtures(&stCtx, acNatBrain, &stNatFix), 0);
  ASSERT_EQ(dm_fs_write_atomic(stNatFix.acPoster, g_au8Png2, sizeof(g_au8Png2), 0600), DM_OK);

  /* ================= 1. Direct DB Pre-Copy Length Contract ================= */
  ASSERT_EQ(verify_sess_len_db_contract(&stCtx), 0);

  /* ================= 2. TC-3B-05a: P1 Override Positive + Exclusivity ================= */
  ASSERT_EQ(dm_os_setenv("ANTIGRAVITY_APP_DATA_DIR", stCtx.acOverride), 0);
  ASSERT_EQ(send_attach(stCtx.u16Port, stCtx.acTok101, stCtx.iNextReqId++, stOvFix.acPoster, &iHttp,
                        acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "poster.png"));
  ASSERT_TRUE(query_i64("SELECT COUNT(*) FROM blob_index;") >= 1);
  ASSERT_TRUE(query_i64("SELECT COUNT(*) FROM tool_attach_idx;") >= 1);
  query_str("SELECT attachments_json FROM chat_msg ORDER BY id DESC LIMIT 1;", acAttCol,
            sizeof(acAttCol));
  ASSERT_TRUE(NULL != strstr(acAttCol, "poster.png"));
  ASSERT_EQ(verify_preview_roundtrip(g_au8Png1, sizeof(g_au8Png1)), DM_OK);
  printf("  [PASS] TC-3B-05a: P1 ANTIGRAVITY_APP_DATA_DIR override + 5696 round-trip\n");

  /* ================= 3. TC-3B-06 (Override Mode): Full N1..N12 + P2 Exclusivity =================
   */
  ASSERT_EQ(run_full_negative_matrix(&stCtx, &stOvFix, stNatFix.acPoster, "TC-3B-06 (P1 override)"),
            0);

  /* ================= 4. TC-3B-05b: Native-Home Positive (unset & "" + 127B max) =================
   */
  (void)dm_os_unsetenv("ANTIGRAVITY_APP_DATA_DIR");
  ASSERT_EQ(send_attach(stCtx.u16Port, stCtx.acTok101, stCtx.iNextReqId++, stNatFix.acPoster,
                        &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_EQ(verify_preview_roundtrip(g_au8Png2, sizeof(g_au8Png2)), DM_OK);

  ASSERT_EQ(dm_os_setenv("ANTIGRAVITY_APP_DATA_DIR", ""), 0);
  ASSERT_EQ(send_attach(stCtx.u16Port, stCtx.acTok101, stCtx.iNextReqId++, stNatFix.acPoster,
                        &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_EQ(verify_preview_roundtrip(g_au8Png2, sizeof(g_au8Png2)), DM_OK);

  /* Exact 127B session ID succeeds under native home (while 128B/136B are rejected in N8) */
  ASSERT_EQ(update_bot101_sess(stCtx.acLen127Id), DM_OK);
  ASSERT_EQ(send_attach(stCtx.u16Port, stCtx.acTok101, stCtx.iNextReqId++, stNatFix.acLen127File,
                        &iHttp, acResp, sizeof(acResp)),
            DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_EQ(verify_preview_roundtrip(g_au8Png4, sizeof(g_au8Png4)), DM_OK);
  ASSERT_EQ(update_bot101_sess("sess_bf849_active_01"), DM_OK);
  printf("  [PASS] TC-3B-05b: Isolated native home (unset & \"\" & exact 127B sess ID boundary)\n");

  /* ================= 5. TC-3B-06 (Native-Home UNSET): Full N1..N12 + P1 Blocked =================
   */
  (void)dm_os_unsetenv("ANTIGRAVITY_APP_DATA_DIR");
  ASSERT_EQ(
      run_full_negative_matrix(&stCtx, &stNatFix, stOvFix.acPoster, "TC-3B-06 (native-home unset)"),
      0);

  /* ================= 6. TC-3B-06 (Native-Home EMPTY ""): Full N1..N12 + P1 Blocked ===============
   */
  ASSERT_EQ(dm_os_setenv("ANTIGRAVITY_APP_DATA_DIR", ""), 0);
  ASSERT_EQ(run_full_negative_matrix(&stCtx, &stNatFix, stOvFix.acPoster,
                                     "TC-3B-06 (native-home empty \"\")"),
            0);

cleanup:
  cleanup_brain_links(&stOvFix);
  cleanup_brain_links(&stNatFix);
  if (DM_TRUE == bInited)
    fini_core_services();
  bf_dfx_log_set_sink(NULL, NULL);
  if (DM_TRUE == stDfx.bMtxReady)
    dm_mutex_destroy(&stDfx.stMtx);
  env_restore("ANTIGRAVITY_APP_DATA_DIR", &stEnvAppData);
  env_restore("HOME", &stEnvHome);
  env_restore("USERPROFILE", &stEnvUserProf);
  if ('\0' != acBase[0])
    (void)dm_fs_rm_rf(acBase);

  if ((0 == iFail) && (0u != dm_mem_leaked_bytes()))
  {
    dm_mem_dump();
    (void)fprintf(stderr, "[FAIL] leaked_bytes=%llu\n", (unsigned long long)dm_mem_leaked_bytes());
    return 1;
  }
  if (0 == iFail)
    printf("[PASS] test_bf849_mcp_session_attach (DB len guard + TC-3B-05a/05b + "
           "3x full N1..N12 [override/unset/empty] + DFX/acErrMsg + zero-CAS, leaked_bytes=0)\n");
  return iFail;
}
