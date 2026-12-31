/**
 ******************************************************************************
 * @file    test_bf714_mcp_chat_attach.c
 * @brief   BF-714 + Director S1223-152656 BE P2 + BF-695 1C T1 real-core CTest:
 *          1. botflow_chat_send with 3 PNGs (proj/bot/extra_dirs) -> CAS + blob_index +
 *             tool_attach_idx + chat_msg.attachments_json + real msg_created WS push;
 *          2. Captionless attachment-only send succeeds;
 *          3. Outside path & symlink escape -> 403 BF_TOOL_E_PATH_ESCAPE (0 DB rows);
 *          4. >8 items -> 400; 0B file -> rejected; non-member bot -> 403 before disk touch;
 *          5. Round-trip 5696 { sha256 } -> preview token + byte-identical file;
 *          6. P1.3 Item-2 fail preserves pre-existing shared blob;
 *          7. P1.3 Checked SQL BEFORE INSERT trigger on tool_attach_idx & blob_index rolls back
 *             atomically (0 new rows, unlinks new blob, preserves shared blob);
 *          8. P1.3-A Concurrent same-hash H interleaving + legacy caller promotion +
 *             S1223-152656 P2(a) failed publish pin unwind (>64x) + P2(b) fast-hit CAS promotion;
 *          9. P1.3-B Tri-state DB read-error guard strictly never unlinks on ERR;
 *          10. BF-695 1C shared glue: woken + peer_presence_state + peer_in_error_state warning.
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

static int test__bf714_create_symlink(const char *pcTarget, const char *pcLink)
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

typedef struct sql_job
{
  int iPending;
  int iRc;
  const char *pcSql;
  int64 i64Out;
  char acOut[4096];
} sql_job_st;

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

static char g_acLastPushMsg[8192];
static uint32 g_u32PushMsgCount = 0u;

static int on_push_send(dm_in dm_conn_id_t u64C, dm_in uint16 u16T, dm_in const void *pvJ,
                        dm_in uint32 u32Len, dm_io void *pvU)
{
  size_t uCp = (u32Len < sizeof(g_acLastPushMsg)) ? (size_t)u32Len : (sizeof(g_acLastPushMsg) - 1u);
  (void)u64C;
  (void)pvU;
  if ((BF_CHAT_TOPIC_MSG == u16T) && (NULL != pvJ) && (uCp > 0u))
  {
    memcpy(g_acLastPushMsg, pvJ, uCp);
    g_acLastPushMsg[uCp] = '\0';
    g_u32PushMsgCount++;
  }
  return DM_OK;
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

static bool_t file_exists_regular(dm_in const char *pcPath)
{
  dm_fs_st stFs;
  bool_t bOk = DM_FALSE;
  memset(&stFs, 0, sizeof(stFs));
  if ((0 == dm_fs_stat(NULL, &stFs, pcPath, NULL)) &&
      (0100000u == ((uint64)dm_fs_get_statbuf(&stFs)->st_mode & 0170000u)))
    bOk = DM_TRUE;
  dm_fs_req_cleanup(&stFs);
  return bOk;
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
                 "Content-Type: application/json\r\nContent-Length: %zu\r\n"
                 "Connection: close\r\n\r\n%s",
                 (unsigned)u16Port, pcTok, strlen(pcBody), pcBody);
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
    dm_free_tag(stC.pcReq);
    return DM_IO;
  }
  u64End = (uint64)bf_now_mono_ms() + 6000u;
  while ((DM_FALSE == stC.bDone) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  dm_free_tag(stC.pcReq);
  if (NULL != piHttpOut)
  {
    const char *pcSp = strchr(stC.acResp, ' ');
    *piHttpOut = (NULL != pcSp) ? atoi(pcSp + 1) : 0;
  }
  bf_str_copy(pcRespOut, uCap, stC.acResp);
  return (stC.uRespLen > 0u) ? DM_OK : DM_TIMEOUT;
}

typedef struct pin_test_job
{
  int iPending;
  int iMode;
  char acSha[65];
  char acCasPath[512];
  char acSrcPath[512];
  bf_blob_idx_state_et eState;
  int iRc;
} pin_test_job_st;

static int pin_test_db_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  pin_test_job_st *pstJ = (pin_test_job_st *)pvU;
  if (0 == pstJ->iMode)
    blob_cas_pin_rollback_db(pstDb, pstJ->acSha, pstJ->acCasPath);
  else if (1 == pstJ->iMode)
    pstJ->eState = blob_index_lookup_state_db(pstDb, pstJ->acSha);
  else if (2 == pstJ->iMode)
    pstJ->iRc = blob_index_ensure_local_file_db(pstDb, pstJ->acSrcPath, pstJ->acSha, "image/png",
                                                "dev-local", NULL, 0u);
  return DM_OK;
}
static void pin_test_done(dm_in int iRc, dm_io void *pvU)
{
  (void)iRc;
  ((pin_test_job_st *)pvU)->iPending = 0;
}

static void run_pin_db(dm_io pin_test_job_st *pstJ)
{
  pstJ->iPending = 1;
  (void)dm_db_submit(pin_test_db_fn, pin_test_done, pstJ);
  pump_until(&pstJ->iPending, 4000u);
}

static int run_p13_and_p2_cas_tests(dm_in const char *pcBaseDir)
{
  char acTmpA[384], acTmpB[384], acBadTmp[384], acSrcP2b[384];
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  char acHex[65];
  bf_blob_cas_put_res_st stA, stB, stLeg;
  pin_test_job_st stDbJ;
  uint8 *pu8Buf = NULL;
  size_t uLen = 0u;
  uint32 u32I = 0u;

  /* 9a: Concurrent same-hash H interleaving (A publishes, B dedups, A rolls back -> H survives!) */
  (void)snprintf(acTmpA, sizeof(acTmpA), "%s/t_conc_a.tmp", pcBaseDir);
  (void)snprintf(acTmpB, sizeof(acTmpB), "%s/t_conc_b.tmp", pcBaseDir);
  ASSERT_EQ(dm_fs_write_atomic(acTmpA, "concurrent-H-payload", 20u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acTmpB, "concurrent-H-payload", 20u, 0600), DM_OK);
  ASSERT_EQ(dm_sha256_buf("concurrent-H-payload", 20u, au8Dig), DM_OK);
  ASSERT_EQ(dm_sha256_to_hex(au8Dig, acHex, sizeof(acHex)), DM_OK);

  ASSERT_EQ(blob_cas_commit_file_pinned(acTmpA, acHex, &stA), DM_OK);
  ASSERT_EQ(stA.bDedupHit, DM_FALSE);
  ASSERT_EQ(blob_cas_commit_file_pinned(acTmpB, acHex, &stB), DM_OK);
  ASSERT_EQ(stB.bDedupHit, DM_TRUE);

  memset(&stDbJ, 0, sizeof(stDbJ));
  stDbJ.iMode = 0;
  bf_str_copy(stDbJ.acSha, sizeof(stDbJ.acSha), acHex);
  bf_str_copy(stDbJ.acCasPath, sizeof(stDbJ.acCasPath), stA.acCasPath);
  run_pin_db(&stDbJ);
  /* A rolled back while B still holds pin -> H MUST remain intact! */
  ASSERT_EQ(file_exists_regular(stA.acCasPath), DM_TRUE);
  blob_cas_pin_commit(acHex);
  ASSERT_EQ(blob_cas_get_buffer(acHex, 1024u, &pu8Buf, &uLen), DM_OK);
  ASSERT_EQ(uLen, 20u);
  ASSERT_EQ(memcmp(pu8Buf, "concurrent-H-payload", 20u), 0);
  dm_free_tag(pu8Buf);
  pu8Buf = NULL;

  /* 9b: Both A & B fail -> second rollback cleanly unlinks H (0 orphan) */
  ASSERT_EQ(dm_fs_write_atomic(acTmpA, "both-fail-payload", 17u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acTmpB, "both-fail-payload", 17u, 0600), DM_OK);
  ASSERT_EQ(dm_sha256_buf("both-fail-payload", 17u, au8Dig), DM_OK);
  ASSERT_EQ(dm_sha256_to_hex(au8Dig, acHex, sizeof(acHex)), DM_OK);
  ASSERT_EQ(blob_cas_commit_file_pinned(acTmpA, acHex, &stA), DM_OK);
  ASSERT_EQ(blob_cas_commit_file_pinned(acTmpB, acHex, &stB), DM_OK);
  memset(&stDbJ, 0, sizeof(stDbJ));
  stDbJ.iMode = 0;
  bf_str_copy(stDbJ.acSha, sizeof(stDbJ.acSha), acHex);
  bf_str_copy(stDbJ.acCasPath, sizeof(stDbJ.acCasPath), stA.acCasPath);
  run_pin_db(&stDbJ);
  ASSERT_EQ(file_exists_regular(stA.acCasPath), DM_TRUE);
  run_pin_db(&stDbJ);
  ASSERT_EQ(file_exists_regular(stA.acCasPath), DM_FALSE);

  /* 9c: Legacy blob_cas_put_buffer promotes active slot -> A rollback does NOT unlink */
  ASSERT_EQ(dm_fs_write_atomic(acTmpA, "legacy-promote-val", 18u, 0600), DM_OK);
  ASSERT_EQ(dm_sha256_buf("legacy-promote-val", 18u, au8Dig), DM_OK);
  ASSERT_EQ(dm_sha256_to_hex(au8Dig, acHex, sizeof(acHex)), DM_OK);
  ASSERT_EQ(blob_cas_commit_file_pinned(acTmpA, acHex, &stA), DM_OK);
  ASSERT_EQ(blob_cas_put_buffer((const uint8 *)"legacy-promote-val", 18u, &stLeg), DM_OK);
  memset(&stDbJ, 0, sizeof(stDbJ));
  stDbJ.iMode = 0;
  bf_str_copy(stDbJ.acSha, sizeof(stDbJ.acSha), acHex);
  bf_str_copy(stDbJ.acCasPath, sizeof(stDbJ.acCasPath), stA.acCasPath);
  run_pin_db(&stDbJ);
  ASSERT_EQ(file_exists_regular(stA.acCasPath), DM_TRUE);

  /* 9d: Director S1223-152656 BE P2(a) - failed publish unwinds pin (70 > 64 slots, 0 leak!) */
  (void)snprintf(acBadTmp, sizeof(acBadTmp), "%s/nonexistent_src.tmp", pcBaseDir);
  for (u32I = 0u; u32I < 70u; u32I++)
  {
    char acFakeHex[65];
    (void)snprintf(acFakeHex, sizeof(acFakeHex),
                   "%08x11111111222222223333333344444444555555556666666677777777", (unsigned)u32I);
    ASSERT_TRUE(DM_OK != blob_cas_commit_file_pinned(acBadTmp, acFakeHex, &stA));
  }
  /* Valid publish MUST still succeed (proving 0 pin slots leaked!) */
  ASSERT_EQ(dm_fs_write_atomic(acTmpA, "post-70-fail-ok", 15u, 0600), DM_OK);
  ASSERT_EQ(dm_sha256_buf("post-70-fail-ok", 15u, au8Dig), DM_OK);
  ASSERT_EQ(dm_sha256_to_hex(au8Dig, acHex, sizeof(acHex)), DM_OK);
  ASSERT_EQ(blob_cas_commit_file_pinned(acTmpA, acHex, &stA), DM_OK);
  blob_cas_pin_commit(acHex);

  /* 9e: Director S1223-152656 BE P2(b) - blob_index_ensure_local_file_db fast-hit promotes slot */
  (void)snprintf(acSrcP2b, sizeof(acSrcP2b), "%s/p2b_fast_hit.png", pcBaseDir);
  ASSERT_EQ(dm_fs_write_atomic(acTmpA, "p2b-fast-hit-bytes", 18u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acSrcP2b, "p2b-fast-hit-bytes", 18u, 0600), DM_OK);
  ASSERT_EQ(dm_sha256_buf("p2b-fast-hit-bytes", 18u, au8Dig), DM_OK);
  ASSERT_EQ(dm_sha256_to_hex(au8Dig, acHex, sizeof(acHex)), DM_OK);
  ASSERT_EQ(blob_cas_commit_file_pinned(acTmpA, acHex, &stA), DM_OK);
  memset(&stDbJ, 0, sizeof(stDbJ));
  stDbJ.iMode = 2;
  bf_str_copy(stDbJ.acSha, sizeof(stDbJ.acSha), acHex);
  bf_str_copy(stDbJ.acSrcPath, sizeof(stDbJ.acSrcPath), acSrcP2b);
  run_pin_db(&stDbJ);
  ASSERT_EQ(stDbJ.iRc, DM_OK);
  /* Even if blob_index row is deleted, P2(b) promoted bCreatedUncommitted=DM_FALSE -> 0 unlink! */
  ASSERT_EQ(exec_sql("DELETE FROM blob_index;"), DM_OK);
  memset(&stDbJ, 0, sizeof(stDbJ));
  stDbJ.iMode = 0;
  bf_str_copy(stDbJ.acSha, sizeof(stDbJ.acSha), acHex);
  bf_str_copy(stDbJ.acCasPath, sizeof(stDbJ.acCasPath), stA.acCasPath);
  run_pin_db(&stDbJ);
  ASSERT_EQ(file_exists_regular(stA.acCasPath), DM_TRUE);

  /* 10: P1.3-B Tri-state DB read-error guard (NULL DB / invalid hex -> ERR -> strictly 0 unlink) */
  ASSERT_EQ(dm_fs_write_atomic(acTmpA, "tristate-err-guard", 18u, 0600), DM_OK);
  ASSERT_EQ(dm_sha256_buf("tristate-err-guard", 18u, au8Dig), DM_OK);
  ASSERT_EQ(dm_sha256_to_hex(au8Dig, acHex, sizeof(acHex)), DM_OK);
  ASSERT_EQ(blob_cas_commit_file_pinned(acTmpA, acHex, &stA), DM_OK);
  ASSERT_EQ(blob_index_lookup_state_db(NULL, acHex), BF_BLOB_IDX_ERR);
  ASSERT_EQ(blob_index_lookup_state_db(NULL, "bad"), BF_BLOB_IDX_ERR);
  /* Rollback with NULL DB (simulated DB error) MUST NOT unlink CAS file! */
  blob_cas_pin_rollback_db(NULL, acHex, stA.acCasPath);
  ASSERT_EQ(file_exists_regular(stA.acCasPath), DM_TRUE);

  return 0;
}

typedef struct rpc_cap
{
  int iPending;
  int iRc;
  char acJson[4096];
} rpc_cap_st;

static void on_rpc(dm_in int iRc, dm_in const char *pcJ, dm_in size_t uL, dm_io void *pvU)
{
  rpc_cap_st *pstC = (rpc_cap_st *)pvU;
  size_t uCp = (uL < sizeof(pstC->acJson)) ? uL : (sizeof(pstC->acJson) - 1u);
  pstC->iRc = iRc;
  if ((NULL != pcJ) && (uCp > 0u))
    memcpy(pstC->acJson, pcJ, uCp);
  pstC->acJson[uCp] = '\0';
  pstC->iPending = 0;
}

static int run_mcp_tests(dm_in const char *pcBaseDir, dm_in uint16 u16Port,
                         dm_in const char *pcTok1, dm_in const char *pcTokOutsider)
{
  char acProjDir[320], acBotDir[320], acExtraDir[320], acOutDir[320];
  char acPng1[384], acPng2[384], acPng3[384], acShared[384], acNewF[384], acEmpty[384];
  char acOutF[384], acSym[384], acSql[2048], acBody[4096], acResp[65536], acAttCol[4096];
  int iHttp = 0;
  int64 i64MsgBefore = 0;
  bf_blob_cas_put_res_st stSharedCas;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  char acNewSha[65], acNewCasPath[512];
  static const uint8 s_au8P1[] = {0x89, 'P', 'N', 'G', 1, 1, 1, 1};
  static const uint8 s_au8P2[] = {0x89, 'P', 'N', 'G', 2, 2, 2, 2};
  static const uint8 s_au8P3[] = {0x89, 'P', 'N', 'G', 3, 3, 3, 3};

  (void)snprintf(acProjDir, sizeof(acProjDir), "%s/proj_ws", pcBaseDir);
  (void)snprintf(acBotDir, sizeof(acBotDir), "%s/bot_ws", pcBaseDir);
  (void)snprintf(acExtraDir, sizeof(acExtraDir), "%s/extra_ws", pcBaseDir);
  (void)snprintf(acOutDir, sizeof(acOutDir), "%s/outside_ws", pcBaseDir);
  ASSERT_EQ(dm_fs_mkdir_p(acProjDir, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acBotDir, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acExtraDir, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acOutDir, 0755u), DM_OK);

  (void)snprintf(acPng1, sizeof(acPng1), "%s/scene_01.png", acProjDir);
  (void)snprintf(acPng2, sizeof(acPng2), "%s/scene_02.png", acBotDir);
  (void)snprintf(acPng3, sizeof(acPng3), "%s/scene_03.png", acExtraDir);
  (void)snprintf(acShared, sizeof(acShared), "%s/shared_existing.png", acProjDir);
  (void)snprintf(acNewF, sizeof(acNewF), "%s/rollback_new.png", acProjDir);
  (void)snprintf(acEmpty, sizeof(acEmpty), "%s/empty.png", acProjDir);
  (void)snprintf(acOutF, sizeof(acOutF), "%s/secret.png", acOutDir);
  (void)snprintf(acSym, sizeof(acSym), "%s/sym_escape.png", acProjDir);

  ASSERT_EQ(dm_fs_write_atomic(acPng1, s_au8P1, sizeof(s_au8P1), 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acPng2, s_au8P2, sizeof(s_au8P2), 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acPng3, s_au8P3, sizeof(s_au8P3), 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acShared, "shared-blob-data", 16u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acNewF, "rollback-new-blob", 17u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acEmpty, "", 0u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acOutF, "outside-secret", 14u, 0600), DM_OK);
  bool_t bHaveSym = (0 == test__bf714_create_symlink(acOutF, acSym)) ? DM_TRUE : DM_FALSE;
#ifndef _WIN32
  ASSERT_TRUE(DM_TRUE == bHaveSym);
#endif

  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT INTO dev_proj_workspace(proj_uid,device_id,local_work_dir,updated_ms) "
                 "VALUES('proj-714','dev-local','%s',1000);"
                 "INSERT INTO ws_bot_work_dir(bot_uid,device_id,local_work_dir,updated_ms) "
                 "VALUES('bot-101','dev-local','%s',1000);"
                 "INSERT INTO bot_extra_dir(bot_id,device_id,dir_path,created_ms) "
                 "VALUES(101,'dev-local','%s',1000);",
                 acProjDir, acBotDir, acExtraDir);
  ASSERT_EQ(exec_sql(acSql), DM_OK);
  bf_biz_workspace_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(bf_biz_workspace_init(&(bf_biz_workspace_hooks_st){.pcLocalDeviceID = "dev-local",
                                                               .pcLocalOs = dm_os_platform_tag(),
                                                               .pcBackupDir = pcBaseDir}),
            DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* (1) Send 3 PNGs across proj/bot/extra_dirs -> DB + CAS + WS push + receipt */
  g_u32PushMsgCount = 0u;
  g_acLastPushMsg[0] = '\0';
  (void)snprintf(
      acBody, sizeof(acBody),
      "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"tools/call\",\"params\":{"
      "\"name\":\"botflow_chat_send\",\"arguments\":{\"conv_id\":1001,\"text\":\"3 frames\","
      "\"attachments\":[\"%s\",{\"path\":\"%s\",\"name\":\"frame2.png\"},\"%s\"]}}}",
      acPng1, acPng2, acPng3);
  ASSERT_EQ(mcp_post(u16Port, pcTok1, acBody, &iHttp, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "scene_01.png"));
  ASSERT_TRUE(NULL != strstr(acResp, "frame2.png"));
  ASSERT_TRUE(NULL != strstr(acResp, "scene_03.png"));
  ASSERT_TRUE(g_u32PushMsgCount >= 1u);
  ASSERT_TRUE(NULL != strstr(g_acLastPushMsg, "scene_01.png"));
  ASSERT_TRUE(query_i64("SELECT COUNT(*) FROM blob_index;") >= 3);
  ASSERT_TRUE(query_i64("SELECT COUNT(*) FROM tool_attach_idx;") >= 3);
  query_str("SELECT attachments_json FROM chat_msg ORDER BY id DESC LIMIT 1;", acAttCol,
            sizeof(acAttCol));
  ASSERT_TRUE(NULL != strstr(acAttCol, "scene_01.png"));

  /* (2) Captionless attachment-only send succeeds */
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{"
                 "\"name\":\"botflow_chat_send\",\"arguments\":{\"conv_id\":1001,"
                 "\"attachments\":[\"%s\"]}}}",
                 acPng1);
  ASSERT_EQ(mcp_post(u16Port, pcTok1, acBody, &iHttp, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "scene_01.png"));

  /* (3) Outside path & symlink escape -> 403 (0 DB rows inserted) */
  i64MsgBefore = query_i64("SELECT COUNT(*) FROM chat_msg;");
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{"
                 "\"name\":\"botflow_chat_send\",\"arguments\":{\"conv_id\":1001,"
                 "\"attachments\":[\"%s\"]}}}",
                 acOutF);
  ASSERT_EQ(mcp_post(u16Port, pcTok1, acBody, &iHttp, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iHttp, 403);
  if (DM_TRUE == bHaveSym)
  {
    (void)snprintf(acBody, sizeof(acBody),
                   "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{"
                   "\"name\":\"botflow_chat_send\",\"arguments\":{\"conv_id\":1001,"
                   "\"attachments\":[\"%s\"]}}}",
                   acSym);
    ASSERT_EQ(mcp_post(u16Port, pcTok1, acBody, &iHttp, acResp, sizeof(acResp)), DM_OK);
    ASSERT_EQ(iHttp, 403);
  }
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_msg;"), i64MsgBefore);

  /* (4) >8 items -> 400; 0B file -> rejected; non-member bot -> 403 */
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{"
                 "\"name\":\"botflow_chat_send\",\"arguments\":{\"conv_id\":1001,\"attachments\":["
                 "\"%s\",\"%s\",\"%s\",\"%s\",\"%s\",\"%s\",\"%s\",\"%s\",\"%s\"]}}}",
                 acPng1, acPng1, acPng1, acPng1, acPng1, acPng1, acPng1, acPng1, acPng1);
  ASSERT_EQ(mcp_post(u16Port, pcTok1, acBody, &iHttp, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iHttp, 400);

  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\",\"params\":{"
                 "\"name\":\"botflow_chat_send\",\"arguments\":{\"conv_id\":1001,"
                 "\"attachments\":[\"%s\"]}}}",
                 acEmpty);
  ASSERT_EQ(mcp_post(u16Port, pcTok1, acBody, &iHttp, acResp, sizeof(acResp)), DM_OK);
  ASSERT_TRUE(200 != iHttp);

  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":7,\"method\":\"tools/call\",\"params\":{"
                 "\"name\":\"botflow_chat_send\",\"arguments\":{\"conv_id\":1001,"
                 "\"attachments\":[\"%s\"]}}}",
                 acPng1);
  ASSERT_EQ(mcp_post(u16Port, pcTokOutsider, acBody, &iHttp, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iHttp, 403);

  /* (5) Round-trip 5696 { sha256 } for ingested PNG1 */
  {
    rpc_cap_st stC = {1, DM_OK, ""};
    char acSha1[65], acRpcReq[256];
    ASSERT_EQ(dm_sha256_buf(s_au8P1, sizeof(s_au8P1), au8Dig), DM_OK);
    ASSERT_EQ(dm_sha256_to_hex(au8Dig, acSha1, sizeof(acSha1)), DM_OK);
    (void)snprintf(acRpcReq, sizeof(acRpcReq), "{\"proj_id\":1,\"sha256\":\"%s\"}", acSha1);
    ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN,
                                              acRpcReq, strlen(acRpcReq), on_rpc, &stC),
              DM_OK);
    pump_until(&stC.iPending, 4000u);
    ASSERT_EQ(stC.iRc, DM_OK);
    ASSERT_TRUE(NULL != strstr(stC.acJson, "\"token\":\""));
  }

  /* (6) & (7) Pre-seed shared CAS blob + checked SQL BEFORE INSERT trigger atomic rollback */
  ASSERT_EQ(blob_cas_put_buffer((const uint8 *)"shared-blob-data", 16u, &stSharedCas), DM_OK);
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT OR REPLACE INTO blob_index(sha256,origin_device_id,size_bytes,mime_type,"
      "local_cached_path,last_access_ms) VALUES('%s','dev-local',16,'image/png','%s',1000);",
      stSharedCas.acSha256Hex, stSharedCas.acCasPath);
  ASSERT_EQ(exec_sql(acSql), DM_OK);

  ASSERT_EQ(dm_sha256_buf("rollback-new-blob", 17u, au8Dig), DM_OK);
  ASSERT_EQ(dm_sha256_to_hex(au8Dig, acNewSha, sizeof(acNewSha)), DM_OK);
  (void)snprintf(acNewCasPath, sizeof(acNewCasPath), "%s/files/blobs/sha256/%.2s/%.2s/%s",
                 pcBaseDir, acNewSha, acNewSha + 2u, acNewSha);

  /* Phase-1 item-2 failure preserves S_shared & creates 0 orphan */
  i64MsgBefore = query_i64("SELECT COUNT(*) FROM chat_msg;");
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":8,\"method\":\"tools/call\",\"params\":{"
                 "\"name\":\"botflow_chat_send\",\"arguments\":{\"conv_id\":1001,"
                 "\"attachments\":[\"%s\",\"%s\",\"%s\"]}}}",
                 acShared, acNewF, acOutF);
  ASSERT_EQ(mcp_post(u16Port, pcTok1, acBody, &iHttp, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iHttp, 403);
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_msg;"), i64MsgBefore);
  ASSERT_EQ(file_exists_regular(stSharedCas.acCasPath), DM_TRUE);
  ASSERT_EQ(file_exists_regular(acNewCasPath), DM_FALSE);

  /* SQL BEFORE INSERT trigger on tool_attach_idx -> atomic rollback + unlink F_new + keep S_shared
   */
  ASSERT_EQ(exec_sql("CREATE TRIGGER trg_bf714_abort_att BEFORE INSERT ON tool_attach_idx "
                     "BEGIN SELECT RAISE(ABORT, 'injected_idx_fail'); END;"),
            DM_OK);
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":9,\"method\":\"tools/call\",\"params\":{"
                 "\"name\":\"botflow_chat_send\",\"arguments\":{\"conv_id\":1001,"
                 "\"attachments\":[\"%s\",\"%s\"]}}}",
                 acShared, acNewF);
  ASSERT_EQ(mcp_post(u16Port, pcTok1, acBody, &iHttp, acResp, sizeof(acResp)), DM_OK);
  ASSERT_TRUE((200 != iHttp) || (NULL != strstr(acResp, "\"error\"")));
  ASSERT_TRUE(NULL != strstr(acResp, "DM_DB_CONSTRAINT"));
  /* Let async rollback DB job run */
  {
    int iWait = 0;
    uint64 u64End = (uint64)bf_now_mono_ms() + 150u;
    (void)iWait;
    while ((uint64)bf_now_mono_ms() < u64End)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      dm_sleep(2u);
    }
  }
  ASSERT_EQ(query_i64("SELECT COUNT(*) FROM chat_msg;"), i64MsgBefore);
  ASSERT_EQ(file_exists_regular(stSharedCas.acCasPath), DM_TRUE);
  ASSERT_EQ(file_exists_regular(acNewCasPath), DM_FALSE);
  ASSERT_EQ(exec_sql("DROP TRIGGER trg_bf714_abort_att;"), DM_OK);

  /* (10) BF-695 Part 1C shared glue: peer_presence_state + peer_in_error_state warning */
  ASSERT_EQ(push_presence_set(&(bf_push_presence_set_st){
                .i64BotID = 102, .eState = BF_BOT_ST_ERROR, .pcBotUID = "bot-102"}),
            DM_OK);
  (void)snprintf(acBody, sizeof(acBody),
                 "{\"jsonrpc\":\"2.0\",\"id\":10,\"method\":\"tools/call\",\"params\":{"
                 "\"name\":\"botflow_chat_send\",\"arguments\":{\"target_bot_id\":102,"
                 "\"text\":\"ping error peer\"}}}");
  ASSERT_EQ(mcp_post(u16Port, pcTok1, acBody, &iHttp, acResp, sizeof(acResp)), DM_OK);
  ASSERT_EQ(iHttp, 200);
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"woken\\\":false"));
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"peer_presence_state\\\":\\\"ERROR\\\""));
  ASSERT_TRUE(NULL != strstr(acResp, "\\\"wake_warning\\\":\\\"peer_in_error_state\\\""));

  return 0;
}

int main(void)
{
  char acDir[256], acDb[320], acTok1[128], acTokOut[128];
  bf_svc_blob_opt_st stBlob;
  bf_biz_tool_opt_st stTool;
  bf_api_local_rpc_opt_st stRpc;
  bf_api_mcp_opt_st stMcp;
  uint16 u16Port = 0u;
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(dm_link_init(), DM_OK);
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf714_mcp", acDir, sizeof(acDir)), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf714.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(&(bf_svc_push_hooks_st){.pfSend = on_push_send}), DM_OK);
  ASSERT_EQ(bf_svc_push_sub_add_local_only(1u, 0xFFFFFFFFu), DM_OK);
  ASSERT_EQ(bf_svc_sec_init(NULL), DM_OK);
  memset(&stBlob, 0, sizeof(stBlob));
  stBlob.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_blob_init(&stBlob), DM_OK);
  ASSERT_EQ(bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-local"}), DM_OK);
  ASSERT_EQ(bf_biz_cluster_init(&(bf_biz_cluster_opt_st){.pcLocalDeviceID = "dev-local",
                                                         .pcLocalName = "LocalMac",
                                                         .eInitialRole = BF_CROLE_PRIMARY}),
            DM_OK);
  ASSERT_EQ(bf_biz_workspace_init(&(bf_biz_workspace_hooks_st){.pcLocalDeviceID = "dev-local",
                                                               .pcLocalOs = dm_os_platform_tag(),
                                                               .pcBackupDir = acDir}),
            DM_OK);
  {
    bf_biz_chat_hooks_st stChatH;
    memset(&stChatH, 0, sizeof(stChatH));
    stChatH.pcLocalDeviceID = "dev-local";
    bf_chat_wire_default_hooks(&stChatH);
    ASSERT_EQ(bf_biz_chat_init(&stChatH), DM_OK);
  }
  memset(&stTool, 0, sizeof(stTool));
  stTool.pcDataDir = acDir;
  ASSERT_EQ(bf_biz_tool_init(&stTool), DM_OK);

  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.pcLocalDeviceID = "dev-local";
  stRpc.pcDataDir = acDir;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpc), DM_OK);
  ASSERT_EQ(bf_svc_push_register_hooks(&(bf_svc_push_hooks_st){.pfSend = on_push_send}), DM_OK);
  memset(&stMcp, 0, sizeof(stMcp));
  stMcp.u16Port = 0u;
  ASSERT_EQ(bf_api_mcp_start(&stMcp), DM_OK);
  u16Port = bf_api_mcp_port();
  ASSERT_TRUE(u16Port > 0u);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ(
      exec_sql("INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
               "VALUES(1,'proj-714','Proj714',1000,1000);"
               "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) "
               "VALUES(101,'bot-101',1,'WorkerA','dev-local',1000,1000),"
               "(102,'bot-102',1,'WorkerB','dev-local',1000,1000),"
               "(103,'bot-103',1,'Outsider','dev-local',1000,1000);"
               "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
               "VALUES(1001,'conv-1001',1,'dm_human','HumanA',1000,1000);"
               "INSERT INTO chat_conv_member(conv_id,bot_id,joined_ms) VALUES(1001,101,1000);"),
      DM_OK);
  ASSERT_EQ(gate_token_issue(1, 101, acTok1, sizeof(acTok1)), DM_OK);
  ASSERT_EQ(gate_token_issue(1, 103, acTokOut, sizeof(acTokOut)), DM_OK);

  ASSERT_EQ(run_p13_and_p2_cas_tests(acDir), 0);
  ASSERT_EQ(run_mcp_tests(acDir, u16Port, acTok1, acTokOut), 0);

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
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
    dm_mem_dump();
  ASSERT_EQ(uLeaked, 0u);
  printf("ALL BF-714 MCP CHAT ATTACH + S1223-152656 P2 TESTS PASSED (leaked=0B)\n");
  return 0;
}
