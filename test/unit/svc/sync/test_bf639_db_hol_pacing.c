/**
 * @file    test_bf639_db_hol_pacing.c
 * @brief   BF-639 (SWEEP-BE-03 / #370225) DB HOL pacing, keyset index & 10k benchmark tests
 *          (TC-BF639-01..06: 500/501 cap, 24-ent yield/demote, RX <=3, reset+fini UAF, oplog, 10k).
 */

#include "biz/chat/bf_biz_chat.h"
#include "biz/task/bf_biz_task.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                                                \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define BF639_TC01_MSG_N 1200
#define BF639_TC01_TASK_N 1000
#define BF639_TC01_NONPAGED_N 600
#define BF639_TC02_ENT_N 24u
#define BF639_TC06_ROWS 10000

static void bf639__norm_slashes(dm_io char *pcPath)
{
  size_t uI = 0u;
  if (NULL == pcPath)
    return;
  for (uI = 0u; '\0' != pcPath[uI]; uI++)
  {
    if ('\\' == pcPath[uI])
      pcPath[uI] = '/';
  }
}

static void bf639__pump_until(dm_in const int *piPending, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  uint32 u32Spin = 0u;
  while ((0 != *piPending) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    if ((0 != *piPending) && (0u == (++u32Spin & 63u)))
      dm_sleep(1u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void bf639__pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    uint32 u32K = 0u;
    for (u32K = 0u; u32K < 64u; u32K++)
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(1u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void bf639__compute_sha(dm_in const char *pcFmtPrefix, dm_in int iCount,
                               dm_out char acHexOut[65])
{
  dm_sha256_ctx_t stSha;
  uint8 au8Dig[DM_SHA256_DIGEST_SIZE];
  int i = 0;

  dm_sha256_init(&stSha);
  for (i = 0; i < iCount; i++)
  {
    char acUid[48];
    int iN = snprintf(acUid, sizeof(acUid), "%s%04d", pcFmtPrefix, i);
    (void)dm_sha256_update(&stSha, acUid, (size_t)iN);
    (void)dm_sha256_update(&stSha, "\n", 1u);
  }
  dm_sha256_final(&stSha, au8Dig);
  (void)dm_sha256_to_hex(au8Dig, acHexOut, 65u);
}

static int bf639__cmp_i64(dm_in const void *pvA, dm_in const void *pvB)
{
  int64 i64A = *(const int64 *)pvA;
  int64 i64B = *(const int64 *)pvB;
  return (i64A < i64B) ? -1 : ((i64A > i64B) ? 1 : 0);
}

typedef struct bf639_sync_job
{
  int iPending;
  int iRc;
  void *pvArg;
  dm_db_job_fn pfInner;
} bf639_sync_job_st;

static int bf639__sync_job_wrap(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf639_sync_job_st *pstJ = (bf639_sync_job_st *)pvUser;
  return pstJ->pfInner(pstDb, pstJ->pvArg);
}

static void bf639__sync_job_done(dm_in int iRc, dm_io void *pvUser)
{
  bf639_sync_job_st *pstJ = (bf639_sync_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int bf639__run_db_sync(dm_in dm_db_job_fn pfJob, dm_io void *pvArg, dm_in uint32 u32MaxMs)
{
  bf639_sync_job_st stJ;
  memset(&stJ, 0, sizeof(stJ));
  stJ.iPending = 1;
  stJ.pvArg = pvArg;
  stJ.pfInner = pfJob;
  if (DM_OK != dm_db_submit(bf639__sync_job_wrap, bf639__sync_job_done, &stJ))
    return DM_FAILD;
  bf639__pump_until(&stJ.iPending, u32MaxMs);
  return (0 == stJ.iPending) ? stJ.iRc : DM_TIMEOUT;
}

/* ======================== TC-BF639-01: 分页截断隔离 + 行值 COVERING INDEX ========================
 */

typedef struct bf639_tc01_arg
{
  int iFailLine;
  uint32 u32MsgPages;
  uint32 u32TaskPages;
  char acMsgPlan[512];
  char acTaskPlan[512];
} bf639_tc01_arg_st;

static int bf639__tc01_seed_msg_range(dm_in dm_db_st *pstDb, dm_in int iStart, dm_in int iEnd)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_exec(pstDb, "BEGIN IMMEDIATE;");
  int i = 0;
  if (DM_OK != iRc)
    return iRc;
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO chat_msg(msg_uid, conv_id, conv_seq, client_msg_id, sender_type, sender_bot_id, "
      "msg_kind, body_text, card_json, attachments_json, queue_state, fed_turn_id, status, "
      "origin_device_id, created_ms, updated_ms) "
      "VALUES(?1, 1, ?2, '', 'human', 0, 'text', 'hi', '{}', '[]', 'SENT', 0, 'done', "
      "'d1', ?3, ?3);",
      &pstS);
  if (DM_OK != iRc)
  {
    (void)dm_db_exec(pstDb, "ROLLBACK;");
    return iRc;
  }
  for (i = iStart; i < iEnd; i++)
  {
    char acUid[48];
    /* Include created_ms == 0 boundary on row 0 and 5-row equal timestamp ties */
    int64 i64Ts = (0 == i) ? 0LL : (1796800000000LL + ((int64)(i / 5) * 1000LL));
    (void)snprintf(acUid, sizeof(acUid), "bf639-m-%04d", i);
    dm_db_reset(pstS);
    (void)dm_db_bind_text(pstS, 1, acUid, -1);
    (void)dm_db_bind_int64(pstS, 2, (int64)(i + 1));
    (void)dm_db_bind_int64(pstS, 3, i64Ts);
    iRc = dm_db_step(pstS);
    if (DM_OK != iRc)
    {
      dm_db_finalize(pstS);
      (void)dm_db_exec(pstDb, "ROLLBACK;");
      return iRc;
    }
  }
  dm_db_finalize(pstS);
  return dm_db_exec(pstDb, "COMMIT;");
}

static int bf639__tc01_seed_task_range(dm_in dm_db_st *pstDb, dm_in int iStart, dm_in int iEnd)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_exec(pstDb, "BEGIN IMMEDIATE;");
  int i = 0;
  if (DM_OK != iRc)
    return iRc;
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO task_item(task_uid, proj_id, batch_id, upstream_id, assignee_bot_id, stage, "
      "title, description, accept_criteria, status, progress_pct, submit_note, reject_reason, "
      "reject_count, created_ms, updated_ms) "
      "VALUES(?1, 1, 0, 0, 1, 'S4', 't', '', '', 'TODO', 0, '', '', 0, ?2, ?2);",
      &pstS);
  if (DM_OK != iRc)
  {
    (void)dm_db_exec(pstDb, "ROLLBACK;");
    return iRc;
  }
  for (i = iStart; i < iEnd; i++)
  {
    char acUid[48];
    int64 i64Ts = (0 == i) ? 0LL : (1796900000000LL + ((int64)(i / 5) * 1000LL));
    (void)snprintf(acUid, sizeof(acUid), "bf639-t-%04d", i);
    dm_db_reset(pstS);
    (void)dm_db_bind_text(pstS, 1, acUid, -1);
    (void)dm_db_bind_int64(pstS, 2, i64Ts);
    iRc = dm_db_step(pstS);
    if (DM_OK != iRc)
    {
      dm_db_finalize(pstS);
      (void)dm_db_exec(pstDb, "ROLLBACK;");
      return iRc;
    }
  }
  dm_db_finalize(pstS);
  return dm_db_exec(pstDb, "COMMIT;");
}

static int bf639__tc01_walk_pages(dm_in dm_db_st *pstDb, dm_in const bf__sync_entity_st *pstEnt,
                                  dm_in const char *pcPrefix, dm_in int iTotalRows,
                                  dm_in uint32 u32Limit, dm_out uint32 *pu32PagesOut)
{
  uint8 *pu8Seen = (uint8 *)dm_calloc_tag((size_t)iTotalRows, 1u, DM_MEM_TAG_SCENARIO);
  int64 i64AfterMs = 0;
  char acAfterUid[BF_SYNC_UID_CAP] = "";
  bool_t bHasMore = DM_TRUE;
  uint32 u32Pages = 0u;
  uint32 u32Total = 0u;
  size_t uPfxLen = strlen(pcPrefix);
  int i = 0;

  if (NULL == pu8Seen)
    return DM_ALLOC;
  while ((DM_TRUE == bHasMore) && (u32Pages < 64u))
  {
    char *pcJson = NULL;
    uint32 u32Cnt = 0u;
    int64 i64NextMs = 0;
    char acNextUid[BF_SYNC_UID_CAP] = "";
    size_t uLen = 0u;
    size_t uP = 0u;
    int iRc = pstEnt->stReg.pfListPage(pstDb, i64AfterMs, acAfterUid, u32Limit, &pcJson, &u32Cnt,
                                       &i64NextMs, acNextUid, sizeof(acNextUid), &bHasMore,
                                       pstEnt->stReg.pvCtx);
    if ((DM_OK != iRc) || (NULL == pcJson))
    {
      if (NULL != pcJson)
        dm_free_tag(pcJson);
      dm_free_tag(pu8Seen);
      return DM_FAILD;
    }
    uLen = strlen(pcJson);
    uP = sync__skip_ws(pcJson, 0u, uLen);
    if ((uP >= uLen) || ('[' != pcJson[uP]))
    {
      dm_free_tag(pcJson);
      dm_free_tag(pu8Seen);
      return DM_FAILD;
    }
    for (uP++; uP < uLen;)
    {
      size_t uEnd = 0u;
      size_t uDec = 0u;
      char acUid[BF_SYNC_UID_CAP];
      uP = sync__skip_ws(pcJson, uP, uLen);
      if ((uP >= uLen) || (']' == pcJson[uP]) || !sync__scan_json_str(pcJson, uLen, uP, &uEnd))
        break;
      if (sync__json_unescape_str(pcJson + uP + 1u, (uEnd - uP) - 2u, acUid, sizeof(acUid),
                                  &uDec) &&
          (0 == strncmp(acUid, pcPrefix, uPfxLen)))
      {
        int iIdx = atoi(acUid + uPfxLen);
        if ((iIdx < 0) || (iIdx >= iTotalRows) || (0u != pu8Seen[iIdx]))
        {
          dm_free_tag(pcJson);
          dm_free_tag(pu8Seen);
          return DM_FAILD;
        }
        pu8Seen[iIdx] = 1u;
        u32Total++;
      }
      uP = sync__skip_ws(pcJson, uEnd, uLen);
      if ((uP < uLen) && (',' == pcJson[uP]))
        uP++;
    }
    dm_free_tag(pcJson);
    if ((u32Pages > 0u) && ((i64NextMs < i64AfterMs) ||
                            ((i64NextMs == i64AfterMs) && (strcmp(acNextUid, acAfterUid) <= 0))))
    {
      dm_free_tag(pu8Seen);
      return DM_FAILD;
    }
    i64AfterMs = i64NextMs;
    bf_str_copy(acAfterUid, sizeof(acAfterUid), acNextUid);
    u32Pages++;
  }
  for (i = 0; i < iTotalRows; i++)
  {
    if (1u != pu8Seen[i])
    {
      dm_free_tag(pu8Seen);
      return DM_FAILD;
    }
  }
  dm_free_tag(pu8Seen);
  *pu32PagesOut = u32Pages;
  return ((int)u32Total == iTotalRows) ? DM_OK : DM_FAILD;
}

static int bf639__tc01_explain_cursor(dm_in dm_db_st *pstDb, dm_in const char *pcSql,
                                      dm_out char *pcPlanOut, dm_in size_t uCap)
{
  dm_stmt_st *pstS = NULL;
  size_t uLen = 0u;
  int iRc = dm_db_prep(pstDb, pcSql, &pstS);
  pcPlanOut[0] = '\0';
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_bind_int64(pstS, 1, 1796800000000LL);
  (void)dm_db_bind_text(pstS, 2, "bf639-m-0100", -1);
  (void)dm_db_bind_int64(pstS, 3, 101);
  while (DM_DB_ROW == dm_db_step(pstS))
  {
    const char *pcDet = dm_db_col_text(pstS, 3);
    if ((NULL != pcDet) && ((uLen + strlen(pcDet) + 4u) < uCap))
    {
      int iN = snprintf(pcPlanOut + uLen, uCap - uLen, "%s%s", (uLen > 0u) ? " | " : "", pcDet);
      if (iN > 0)
        uLen += (size_t)iN;
    }
  }
  dm_db_finalize(pstS);
  return DM_OK;
}

#define TC01_REQ(cond)                                                                             \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      pstA->iFailLine = __LINE__;                                                                  \
      return DM_FAILD;                                                                             \
    }                                                                                              \
  } while (0)

static int bf639__tc01_check_dig(dm_in dm_db_st *pstDb, dm_in const bf__sync_entity_st *pstEnt,
                                 dm_in const char *pcPrefix, dm_in int iExpectN,
                                 dm_in bool_t bExpectTrunc)
{
  bf_sync_digest_st stDig;
  char acExpSha[65];
  char acFirst[64];
  char acLast[64];
  int iRc = pstEnt->stReg.pfDigest(pstDb, &stDig, pstEnt->stReg.pvCtx);
  if (DM_OK != iRc)
    return DM_FAILD;
  bf639__compute_sha(pcPrefix, iExpectN, acExpSha);
  (void)snprintf(acFirst, sizeof(acFirst), "\"%s%04d\"", pcPrefix, 0);
  (void)snprintf(acLast, sizeof(acLast), "\"%s%04d\"", pcPrefix, iExpectN - 1);
  if ((stDig.u32LiveCount != (uint32)iExpectN) || (stDig.bTruncated != bExpectTrunc) ||
      (0 != strcmp(stDig.acSha256Hex, acExpSha)) || (NULL == stDig.pcLiveUidsJson))
  {
    if (NULL != stDig.pcLiveUidsJson)
      dm_free_tag(stDig.pcLiveUidsJson);
    return DM_FAILD;
  }
  if (DM_TRUE == bExpectTrunc)
  {
    iRc = (0 == strcmp(stDig.pcLiveUidsJson, "[]")) ? DM_OK : DM_FAILD;
  }
  else
  {
    iRc = ((0 != strcmp(stDig.pcLiveUidsJson, "[]")) &&
           (NULL != strstr(stDig.pcLiveUidsJson, acFirst)) &&
           (NULL != strstr(stDig.pcLiveUidsJson, acLast)))
              ? DM_OK
              : DM_FAILD;
  }
  dm_free_tag(stDig.pcLiveUidsJson);
  return iRc;
}

static int bf639__tc01_seed_nonpaged(dm_in dm_db_st *pstDb)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_exec(pstDb, "BEGIN IMMEDIATE;");
  int i = 0;
  if (DM_OK != iRc)
    return iRc;
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO chat_conv(conv_uid, proj_id, kind, title, group_id, pinned, dissolved, "
      "last_seq, last_read_seq, last_msg_ms, created_ms, updated_ms) "
      "VALUES(?1, 1, 'group', 'c', 0, 0, 0, 0, 0, 0, 1000, 1000);",
      &pstS);
  if (DM_OK == iRc)
  {
    for (i = 0; (DM_OK == iRc) && (i < BF639_TC01_NONPAGED_N); i++)
    {
      char acUid[48];
      (void)snprintf(acUid, sizeof(acUid), "bf639-c-%04d", i);
      dm_db_reset(pstS);
      (void)dm_db_bind_text(pstS, 1, acUid, -1);
      iRc = dm_db_step(pstS);
    }
    dm_db_finalize(pstS);
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_prep(
        pstDb,
        "INSERT INTO task_batch(batch_uid, proj_id, title, mode, quorum_cnt, total_cnt, done_cnt, "
        "wakeup_bot_id, timeout_ms, status, created_ms, updated_ms) "
        "VALUES(?1, 1, 'b', 'ALL', 0, 1, 0, 1, 0, 'OPEN', 1000, 1000);",
        &pstS);
    if (DM_OK == iRc)
    {
      for (i = 0; (DM_OK == iRc) && (i < BF639_TC01_NONPAGED_N); i++)
      {
        char acUid[48];
        (void)snprintf(acUid, sizeof(acUid), "bf639-b-%04d", i);
        dm_db_reset(pstS);
        (void)dm_db_bind_text(pstS, 1, acUid, -1);
        iRc = dm_db_step(pstS);
      }
      dm_db_finalize(pstS);
    }
  }
  if (DM_OK != iRc)
  {
    (void)dm_db_exec(pstDb, "ROLLBACK;");
    return iRc;
  }
  return dm_db_exec(pstDb, "COMMIT;");
}

static int bf639__tc01_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf639_tc01_arg_st *pstA = (bf639_tc01_arg_st *)pvUser;
  const bf__sync_entity_st *pstMsg = sync__find_entity("msg");
  const bf__sync_entity_st *pstConv = sync__find_entity("conv");
  const bf__sync_entity_st *pstTask = sync__find_entity("task");
  const bf__sync_entity_st *pstBatch = sync__find_entity("task_batch");

  TC01_REQ((NULL != pstMsg) && (NULL != pstMsg->stReg.pfListPage));
  TC01_REQ((NULL != pstTask) && (NULL != pstTask->stReg.pfListPage));
  TC01_REQ((NULL != pstConv) && (NULL == pstConv->stReg.pfListPage));
  TC01_REQ((NULL != pstBatch) && (NULL == pstBatch->stReg.pfListPage));

  /* Seed 1 project for foreign references */
  TC01_REQ(DM_OK == dm_db_exec(pstDb,
                               "INSERT INTO chat_proj(proj_uid, name, created_ms, updated_ms)"
                               " VALUES('proj-639', 'p', 1000, 1000);"));

  /* 1. chat_msg: exact 500 -> DM_FALSE; 501 -> DM_TRUE; 1200 -> DM_TRUE + exact SHA */
  TC01_REQ(DM_OK == bf639__tc01_seed_msg_range(pstDb, 0, 500));
  TC01_REQ(DM_OK == bf639__tc01_check_dig(pstDb, pstMsg, "bf639-m-", 500, DM_FALSE));
  TC01_REQ(DM_OK == bf639__tc01_seed_msg_range(pstDb, 500, 501));
  TC01_REQ(DM_OK == bf639__tc01_check_dig(pstDb, pstMsg, "bf639-m-", 501, DM_TRUE));
  TC01_REQ(DM_OK == bf639__tc01_seed_msg_range(pstDb, 501, BF639_TC01_MSG_N));
  TC01_REQ(DM_OK == bf639__tc01_check_dig(pstDb, pstMsg, "bf639-m-", BF639_TC01_MSG_N, DM_TRUE));

  /* 2. Non-paged chat_conv & task_batch N=600 -> MUST NOT truncate (P0-1) */
  TC01_REQ(DM_OK == bf639__tc01_seed_nonpaged(pstDb));
  TC01_REQ(DM_OK ==
           bf639__tc01_check_dig(pstDb, pstConv, "bf639-c-", BF639_TC01_NONPAGED_N, DM_FALSE));
  TC01_REQ(DM_OK ==
           bf639__tc01_check_dig(pstDb, pstBatch, "bf639-b-", BF639_TC01_NONPAGED_N, DM_FALSE));

  /* 3. task_item: exact 500 -> DM_FALSE; 501 -> DM_TRUE; 1000 -> DM_TRUE */
  TC01_REQ(DM_OK == bf639__tc01_seed_task_range(pstDb, 0, 500));
  TC01_REQ(DM_OK == bf639__tc01_check_dig(pstDb, pstTask, "bf639-t-", 500, DM_FALSE));
  TC01_REQ(DM_OK == bf639__tc01_seed_task_range(pstDb, 500, 501));
  TC01_REQ(DM_OK == bf639__tc01_check_dig(pstDb, pstTask, "bf639-t-", 501, DM_TRUE));
  TC01_REQ(DM_OK == bf639__tc01_seed_task_range(pstDb, 501, BF639_TC01_TASK_N));
  TC01_REQ(DM_OK == bf639__tc01_check_dig(pstDb, pstTask, "bf639-t-", BF639_TC01_TASK_N, DM_TRUE));

  /* 4. Full keyset traversal: chat_msg 100/page (12p), task_item 250/page (4p) */
  TC01_REQ(DM_OK == bf639__tc01_walk_pages(pstDb, pstMsg, "bf639-m-", BF639_TC01_MSG_N, 100u,
                                           &pstA->u32MsgPages));
  TC01_REQ(12u == pstA->u32MsgPages);
  TC01_REQ(DM_OK == bf639__tc01_walk_pages(pstDb, pstTask, "bf639-t-", BF639_TC01_TASK_N, 250u,
                                           &pstA->u32TaskPages));
  TC01_REQ(4u == pstA->u32TaskPages);

  /* 5. EXPLAIN QUERY PLAN hard assertions: SEARCH + USING COVERING INDEX, 0 SCAN, 0 TEMP B-TREE */
  TC01_REQ(DM_OK ==
           bf639__tc01_explain_cursor(pstDb,
                                      "EXPLAIN QUERY PLAN SELECT msg_uid, created_ms FROM chat_msg "
                                      "WHERE (created_ms, msg_uid) > (?1, ?2) "
                                      "ORDER BY created_ms ASC, msg_uid ASC LIMIT ?3;",
                                      pstA->acMsgPlan, sizeof(pstA->acMsgPlan)));
  TC01_REQ((NULL != strstr(pstA->acMsgPlan, "SEARCH")) &&
           (NULL != strstr(pstA->acMsgPlan, "USING COVERING INDEX")) &&
           (NULL != strstr(pstA->acMsgPlan, "idx_chat_msg_created_uid")) &&
           (NULL == strstr(pstA->acMsgPlan, "SCAN")) &&
           (NULL == strstr(pstA->acMsgPlan, "USE TEMP B-TREE")));

  TC01_REQ(DM_OK == bf639__tc01_explain_cursor(
                        pstDb,
                        "EXPLAIN QUERY PLAN SELECT task_uid, created_ms FROM task_item "
                        "WHERE (created_ms, task_uid) > (?1, ?2) "
                        "ORDER BY created_ms ASC, task_uid ASC LIMIT ?3;",
                        pstA->acTaskPlan, sizeof(pstA->acTaskPlan)));
  TC01_REQ((NULL != strstr(pstA->acTaskPlan, "SEARCH")) &&
           (NULL != strstr(pstA->acTaskPlan, "USING COVERING INDEX")) &&
           (NULL != strstr(pstA->acTaskPlan, "idx_task_item_created_uid")) &&
           (NULL == strstr(pstA->acTaskPlan, "SCAN")) &&
           (NULL == strstr(pstA->acTaskPlan, "USE TEMP B-TREE")));
  return DM_OK;
}

static int test_tc01_truncation_and_keyset_index(dm_in const char *pcDir)
{
  char acDb[384];
  bf_svc_sync_opt_st stSyncOpt;
  bf639_tc01_arg_st stArg;
  int iRc = DM_OK;

  (void)snprintf(acDb, sizeof(acDb), "%s/tc01.db", pcDir);
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  memset(&stArg, 0, sizeof(stArg));
  stSyncOpt.pcLocalDeviceID = "dev-tc01";
  stSyncOpt.u32DebounceMs = 50u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  CHECK(DM_OK == bf_biz_workspace_init(NULL));
  CHECK(DM_OK == bf_biz_chat_init(NULL));
  CHECK(DM_OK == bf_biz_task_init(NULL));
  dm_set_init_phase(DM_FALSE);

  iRc = bf639__run_db_sync(bf639__tc01_db_job, &stArg, 20000u);
  if (DM_OK != iRc)
  {
    (void)fprintf(stderr, "  [TC01 FAIL] rc=%d line=%d msg_plan=%s task_plan=%s\n", iRc,
                  stArg.iFailLine, stArg.acMsgPlan, stArg.acTaskPlan);
  }
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  dm_db_close();
  CHECK(DM_OK == iRc);
  printf("  [PASS] TC-BF639-01 cap=500/501 + nonpaged=600 + keyset(%up/%up) + COVERING INDEX\n",
         (unsigned)stArg.u32MsgPages, (unsigned)stArg.u32TaskPages);
  return 0;
}

/* ======================== TC-BF639-02: 逐实体让出对账 + 中途降级中止 ======================== */

typedef struct bf639_tc02_ctx
{
  uint32 u32DigestTxCnt;
  bool_t bDemoteAt5;
  char aacNames[BF639_TC02_ENT_N][24];
} bf639_tc02_ctx_st;

static int bf639__tc02_digest_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                 dm_io void *pvCtx)
{
  const char *pcName = (const char *)pvCtx;
  (void)pstDb;
  dm_sleep(8u);
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), pcName);
  bf_str_copy(pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex),
              "0000000000000000000000000000000000000000000000000000000000000001");
  pstOut->u32LiveCount = 1u;
  pstOut->pcLiveUidsJson = sync__dup_str("[\"u1\"]");
  return (NULL != pstOut->pcLiveUidsJson) ? DM_OK : DM_ALLOC;
}

static int bf639__tc02_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                          dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf639_tc02_ctx_st *pstC = (bf639_tc02_ctx_st *)pvUser;
  dm_frame_head_st stH;
  (void)pcPeerID;
  if ((BF_CHAN_ID_SYNC == u8ChanID) && (u32Len >= DM_FRAME_HEAD) &&
      (DM_OK == dm_frame_get(pu8Frame, &stH)) && (BF_SYNC_OP_DIGEST == stH.u.stNotify.u16TopicID))
  {
    pstC->u32DigestTxCnt++;
    if ((DM_TRUE == pstC->bDemoteAt5) && (5u == pstC->u32DigestTxCnt))
      bf_svc_sync_set_epoch(11u, DM_FALSE);
  }
  return DM_OK;
}

static int bf639__fast_select1_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, "SELECT 1;", &pstS);
  (void)pvUser;
  if (DM_OK != iRc)
    return iRc;
  (void)dm_db_step(pstS);
  dm_db_finalize(pstS);
  return DM_OK;
}

static int test_tc02_reconcile_yield_and_demote(dm_in const char *pcDir)
{
  char acDb[384];
  bf_svc_sync_opt_st stOpt;
  bf639_tc02_ctx_st stCtx;
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  uint32 u32I = 0u;
  int64 i64T0 = 0;
  int64 i64LatMs = 0;
  uint32 u32DemotedCnt = 0u;

  (void)snprintf(acDb, sizeof(acDb), "%s/tc02.db", pcDir);
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stCtx, 0, sizeof(stCtx));
  memset(au8Pub, 0x22, sizeof(au8Pub));
  stOpt.pcLocalDeviceID = "dev-tc02-pri";
  stOpt.u32DebounceMs = 50u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sync_init(&stOpt));
  bf_svc_sync_set_epoch(10u, DM_TRUE);
  bf_svc_sync_set_primary("dev-tc02-pri");
  dm_set_init_phase(DM_FALSE);

  CHECK(DM_OK == sync_peer_register("dev-tc02-fol", au8Pub, DM_TRUE, bf639__tc02_tx, &stCtx));
  sync_peer_set_authed("dev-tc02-fol", DM_TRUE);
  for (u32I = 0u; u32I < BF639_TC02_ENT_N; u32I++)
  {
    bf_sync_entity_reg_st stReg;
    memset(&stReg, 0, sizeof(stReg));
    (void)snprintf(stCtx.aacNames[u32I], sizeof(stCtx.aacNames[u32I]), "tc02_e%02u",
                   (unsigned)u32I);
    stReg.pcEntityType = stCtx.aacNames[u32I];
    stReg.u32SchemaVer = 1u;
    stReg.pfDigest = bf639__tc02_digest_db;
    stReg.pvCtx = stCtx.aacNames[u32I];
    CHECK(DM_OK == sync_register_entity(&stReg));
  }

  /* 1. Trigger 24-entity reconcile + measure interleaved interactive query latency (< 50ms) */
  CHECK(DM_OK == sync_trigger_reconcile("tc02_yield"));
  i64T0 = bf_now_mono_ms();
  CHECK(DM_OK == bf639__run_db_sync(bf639__fast_select1_db, NULL, 5000u));
  i64LatMs = bf_now_mono_ms() - i64T0;
  {
    uint64 u64WaitEnd = (uint64)bf_now_mono_ms() + 3000u;
    while ((stCtx.u32DigestTxCnt < BF639_TC02_ENT_N) && ((uint64)bf_now_mono_ms() < u64WaitEnd))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      dm_sleep(2u);
    }
  }

  /* 2. Mid-reconcile demotion at entity #5 -> must abort before scanning all 24 */
  stCtx.u32DigestTxCnt = 0u;
  stCtx.bDemoteAt5 = DM_TRUE;
  CHECK(DM_OK == sync_trigger_reconcile("tc02_demote"));
  bf639__pump_ms(350u);
  u32DemotedCnt = stCtx.u32DigestTxCnt;

  bf_svc_sync_fini();
  dm_db_close();
  CHECK(i64LatMs < 50LL);
  CHECK((u32DemotedCnt >= 5u) && (u32DemotedCnt < 10u));
  printf("  [PASS] TC-BF639-02 yield_lat=%lldms (<50ms) demote_stopped_at=%u/24\n",
         (long long)i64LatMs, (unsigned)u32DemotedCnt);
  return 0;
}

/* ======================== TC-BF639-03: RX 准入风暴 + 512 尾丢 0B 泄漏 ======================== */

typedef struct bf639_tc03_ctx
{
  uint32 u32Applied;
} bf639_tc03_ctx_st;

typedef struct bf639_tc03_probe
{
  int64 i64StartMs;
  int64 i64LatMs;
  int iRc;
  int *piRem;
  uint32 u32AppliedAtDone;
  const bf639_tc03_ctx_st *pstCtx;
} bf639_tc03_probe_st;

static int bf639__tc03_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                dm_in const char *pcJson, dm_io void *pvCtx)
{
  bf639_tc03_ctx_st *pstC = (bf639_tc03_ctx_st *)pvCtx;
  (void)pstDb;
  (void)pcUid;
  (void)pcJson;
  dm_sleep(3u);
  if (NULL != pstC)
    pstC->u32Applied++;
  return DM_OK;
}

static int bf639__tc03_digest_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                 dm_io void *pvCtx)
{
  (void)pstDb;
  (void)pvCtx;
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), "tc03_ent");
  bf_str_copy(pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex),
              "0000000000000000000000000000000000000000000000000000000000000002");
  pstOut->pcLiveUidsJson = sync__dup_str("[]");
  return (NULL != pstOut->pcLiveUidsJson) ? DM_OK : DM_ALLOC;
}

static void bf639__tc03_probe_done(dm_in int iRc, dm_io void *pvUser)
{
  bf639_tc03_probe_st *pstP = (bf639_tc03_probe_st *)pvUser;
  pstP->iRc = iRc;
  pstP->i64LatMs = bf_now_mono_ms() - pstP->i64StartMs;
  pstP->u32AppliedAtDone = pstP->pstCtx->u32Applied;
  (*(pstP->piRem))--;
}

static void bf639__submit_rx_pair(dm_in const char *pcPeer, dm_in uint32 u32Seq,
                                  dm_in const char *pcPfx, dm_in uint32 u32Idx, dm_in bool_t bDelta,
                                  dm_in bool_t bDigest)
{
  char acBuf[256];
  if (DM_TRUE == bDelta)
  {
    int iN = snprintf(acBuf, sizeof(acBuf),
                      "{\"type\":\"delta\",\"epoch\":10,\"seq\":%u,\"items\":["
                      "{\"entity_type\":\"tc03_ent\",\"uid\":\"%s-%u\",\"op\":\"put\","
                      "\"deleted_ms\":0,\"payload\":{\"k\":%u}}]}",
                      (unsigned)u32Seq, pcPfx, (unsigned)u32Idx, (unsigned)u32Idx);
    sync__tr_submit_delta_rx(pcPeer, acBuf, (uint32)iN);
  }
  if (DM_TRUE == bDigest)
  {
    int iN = snprintf(acBuf, sizeof(acBuf),
                      "{\"type\":\"digest\",\"epoch\":10,\"entity_type\":\"tc03_ent\","
                      "\"sha256_hex\":\"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
                      "aaaaaaaa\",\"live_count\":1,\"truncated\":false,"
                      "\"live_uids\":[\"%sd-%u\"]}",
                      pcPfx, (unsigned)u32Idx);
    sync__tr_submit_digest_rx(pcPeer, acBuf, (uint32)iN);
  }
}

static int test_tc03_rx_admission_and_drop_zero_leak(dm_in const char *pcDir)
{
  char acDb[384];
  bf_svc_sync_opt_st stOpt = {.pcLocalDeviceID = "dev-tc03-fol", .u32DebounceMs = 50u};
  bf_sync_entity_reg_st stReg = {0};
  bf639_tc03_ctx_st stCtx = {0u};
  bf639_tc03_probe_st astProbes[20];
  int64 ai64Lats[20];
  dm_db_stats_st stDbSt;
  int iRem = 20;
  uint32 u32I = 0u;
  uint32 u32QAfterBurst = 0u;
  int64 i64P99 = 0;
  uint32 u32AppliedWhenProbesDone = 0u;

  (void)snprintf(acDb, sizeof(acDb), "%s/tc03.db", pcDir);
  memset(astProbes, 0, sizeof(astProbes));

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sync_init(&stOpt));
  bf_svc_sync_set_epoch(10u, DM_FALSE);
  bf_svc_sync_set_primary("dev-tc03-pri");
  dm_set_init_phase(DM_FALSE);

  stReg.pcEntityType = "tc03_ent";
  stReg.u32SchemaVer = 1u;
  stReg.pfApply = bf639__tc03_apply_db;
  stReg.pfDigest = bf639__tc03_digest_db;
  stReg.pvCtx = &stCtx;
  CHECK(DM_OK == sync_register_entity(&stReg));
  {
    uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
    memset(au8Pub, 0x33, sizeof(au8Pub));
    CHECK(DM_OK == sync_peer_register("dev-tc03-pri", au8Pub, DM_TRUE, NULL, NULL));
    sync_peer_set_authed("dev-tc03-pri", DM_TRUE);
  }

  /* 1. Burst 200 OP_DELTA + 24 OP_DIGEST, then submit 20 interactive queries */
  for (u32I = 0u; u32I < 200u; u32I++)
    bf639__submit_rx_pair("dev-tc03-pri", u32I + 1u, "u", u32I, DM_TRUE, DM_FALSE);
  for (u32I = 0u; u32I < 24u; u32I++)
    bf639__submit_rx_pair("dev-tc03-pri", 0u, "d", u32I, DM_FALSE, DM_TRUE);
  dm_db_stats_get(&stDbSt);
  u32QAfterBurst = stDbSt.u32QueueCur;

  for (u32I = 0u; u32I < 20u; u32I++)
  {
    astProbes[u32I].i64StartMs = bf_now_mono_ms();
    astProbes[u32I].piRem = &iRem;
    astProbes[u32I].pstCtx = &stCtx;
    CHECK(DM_OK == dm_db_submit(bf639__fast_select1_db, bf639__tc03_probe_done, &astProbes[u32I]));
  }
  bf639__pump_until(&iRem, 10000u);
  CHECK(0 == iRem);
  for (u32I = 0u; u32I < 20u; u32I++)
  {
    CHECK(DM_OK == astProbes[u32I].iRc);
    ai64Lats[u32I] = astProbes[u32I].i64LatMs;
    if (astProbes[u32I].u32AppliedAtDone > u32AppliedWhenProbesDone)
      u32AppliedWhenProbesDone = astProbes[u32I].u32AppliedAtDone;
  }
  qsort(ai64Lats, 20u, sizeof(ai64Lats[0]), bf639__cmp_i64);
  i64P99 = ai64Lats[19];

  /* 2. Burst 2100 DELTA + 2100 DIGEST (>2048 queue cap) to verify tail-drop frees nested buffers */
  for (u32I = 0u; u32I < 2100u; u32I++)
    bf639__submit_rx_pair("dev-tc03-pri", 1000u + u32I, "drop", u32I, DM_TRUE, DM_TRUE);
  sync__tr_catchup_reset();
  bf639__pump_ms(80u);
  bf_svc_sync_fini();
  dm_db_close();

  CHECK(u32QAfterBurst <= 3u);
  CHECK(u32AppliedWhenProbesDone < 200u);
  CHECK(i64P99 < 100LL);
  printf("  [PASS] TC-BF639-03 burst_q=%u (<=3) p99=%lldms (<100ms) probes_before_200=%u\n",
         (unsigned)u32QAfterBurst, (long long)i64P99, (unsigned)u32AppliedWhenProbesDone);
  return 0;
}

/* ==================== TC-BF639-04: 50x reset + fini before dm_db_close ==================== */

static int bf639__tc04_list_page_db(dm_in dm_db_st *pstDb, dm_in int64 i64AfterMs,
                                    dm_in const char *pcAfterUid, dm_in uint32 u32Limit,
                                    dm_out char **ppcItemsJsonOut, dm_out uint32 *pu32CountOut,
                                    dm_out int64 *pi64NextMsOut, dm_out char *pcNextUidOut,
                                    dm_in size_t uNextUidCap, dm_out bool_t *pbHasMoreOut,
                                    dm_io void *pvCtx)
{
  (void)pstDb;
  (void)pcAfterUid;
  (void)u32Limit;
  (void)pvCtx;
  dm_sleep(2u);
  *ppcItemsJsonOut = sync__dup_str("[\"p-1\"]");
  *pu32CountOut = 1u;
  *pi64NextMsOut = i64AfterMs + 1000LL;
  bf_str_copy(pcNextUidOut, uNextUidCap, "p-1");
  *pbHasMoreOut = (i64AfterMs < 3000LL) ? DM_TRUE : DM_FALSE;
  return (NULL != *ppcItemsJsonOut) ? DM_OK : DM_ALLOC;
}

static int bf639__tc04_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                              dm_out char **ppcJsonOut, dm_io void *pvCtx)
{
  (void)pstDb;
  (void)pcUid;
  (void)pvCtx;
  *ppcJsonOut = sync__dup_str("{\"v\":1}");
  return (NULL != *ppcJsonOut) ? DM_OK : DM_ALLOC;
}

static int test_tc04_reset_and_fini_before_db_close(dm_in const char *pcDir)
{
  char acDb[384];
  bf_svc_sync_opt_st stOpt = {.pcLocalDeviceID = "dev-tc04-fol", .u32DebounceMs = 50u};
  bf_sync_entity_reg_st stReg;
  bf639_tc03_ctx_st stCtx = {0u};
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  uint32 u32I = 0u;
  uint32 u32Before = 0u;

  (void)snprintf(acDb, sizeof(acDb), "%s/tc04.db", pcDir);
  memset(&stReg, 0, sizeof(stReg));
  memset(au8Pub, 0x44, sizeof(au8Pub));
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sync_init(&stOpt));
  bf_svc_sync_set_epoch(10u, DM_FALSE);
  bf_svc_sync_set_primary("dev-tc04-pri");
  dm_set_init_phase(DM_FALSE);

  stReg.pcEntityType = "tc03_ent";
  stReg.u32SchemaVer = 1u;
  stReg.pfApply = bf639__tc03_apply_db;
  stReg.pfSerialize = bf639__tc04_ser_db;
  stReg.pfDigest = bf639__tc03_digest_db;
  stReg.pfListPage = bf639__tc04_list_page_db;
  stReg.pvCtx = &stCtx;
  CHECK(DM_OK == sync_register_entity(&stReg));
  CHECK(DM_OK == sync_peer_register("dev-tc04-pri", au8Pub, DM_TRUE, NULL, NULL));
  sync_peer_set_authed("dev-tc04-pri", DM_TRUE);

  /* 1. 50x interleaved in-flight DELTA+DIGEST catchup_reset */
  for (u32I = 0u; u32I < 50u; u32I++)
  {
    bf639__submit_rx_pair("dev-tc04-pri", u32I + 1u, "r", u32I, DM_TRUE, DM_TRUE);
    sync__tr_catchup_reset();
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
  bf639__pump_ms(60u);
  u32Before = stCtx.u32Applied;
  bf639__submit_rx_pair("dev-tc04-pri", 999u, "post", 0u, DM_TRUE, DM_FALSE);
  bf639__pump_ms(120u);
  CHECK(stCtx.u32Applied > u32Before);

  /* 2. In-flight DELTA + DIGEST + real paged catchup -> fini BEFORE dm_db_close */
  for (u32I = 0u; u32I < 8u; u32I++)
    bf639__submit_rx_pair("dev-tc04-pri", 2000u + u32I, "uaf", u32I, DM_TRUE, DM_TRUE);
  sync__page_catchup_start("dev-tc04-pri", 0);
  bf_svc_sync_fini();
  dm_db_close();
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);

  /* 3. In-flight sync_trigger_reconcile() -> bf_svc_sync_fini() -> dm_db_close() */
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  stOpt.pcLocalDeviceID = "dev-tc04-pri";
  CHECK(DM_OK == bf_svc_sync_init(&stOpt));
  bf_svc_sync_set_epoch(11u, DM_TRUE);
  bf_svc_sync_set_primary("dev-tc04-pri");
  dm_set_init_phase(DM_FALSE);
  CHECK(DM_OK == sync_register_entity(&stReg));
  CHECK(DM_OK == sync_peer_register("dev-tc04-fol", au8Pub, DM_TRUE, NULL, NULL));
  sync_peer_set_authed("dev-tc04-fol", DM_TRUE);
  CHECK(DM_OK == sync_trigger_reconcile("tc04-shutdown"));
  bf_svc_sync_fini();
  dm_db_close();
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  printf("  [PASS] TC-BF639-04 50x_reset + page/rx/reconcile fini_before_db_close 0 UAF\n");
  return 0;
}

/* ===================== TC-BF639-05: Follower-only OP_OPLOG_REQ + 去重 ===================== */

typedef struct bf639_tc05_mock
{
  uint8 au8SrvPriv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8SrvPub[DM_CRYPTO_ED25519_PUB_LEN];
  uint8 au8CliPriv[DM_CRYPTO_ED25519_PRIV_LEN];
  uint8 au8CliPub[DM_CRYPTO_ED25519_PUB_LEN];
  char acCliDevID[64];
  char acCliPrimary[64];
  dm_tcp_st stCliTcp;
  dm_connect_st stConn;
  uint8 au8Rx[4096];
  size_t uRxLen;
  bool_t bClosed;
  bool_t bHbSeen;
  bool_t bDemoteInHb;
  uint32 u32OplogReqRx;
  uint32 u32TombOnlyReqRx;
  uint32 u32SerCalls;
} bf639_tc05_mock_st;

static int bf639__tc05_srv_build_hello(dm_in const char *pcNonce,
                                       dm_out bf_sync_hello_info_st *pstOut, dm_io void *pvUser)
{
  bf639_tc05_mock_st *pstM = (bf639_tc05_mock_st *)pvUser;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acMsg[128];
  int iN = snprintf(acMsg, sizeof(acMsg), "%s:%s", g_stSync.acLocalDevID, pcNonce);

  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acDeviceID, sizeof(pstOut->acDeviceID), g_stSync.acLocalDevID);
  bf_str_copy(pstOut->acName, sizeof(pstOut->acName), "Srv");
  bf_str_copy(pstOut->acOs, sizeof(pstOut->acOs), "windows");
  bf_str_copy(pstOut->acFormFactor, sizeof(pstOut->acFormFactor), "desktop");
  bf_str_copy(pstOut->acRole, sizeof(pstOut->acRole),
              (DM_TRUE == g_stSync.bIsPrimary) ? "primary" : "follower");
  pstOut->u32RoleTier = 30u;
  pstOut->u64ClusterEpoch = g_stSync.u64ClusterEpoch;
  bf_str_copy(pstOut->acPrimaryDeviceID, sizeof(pstOut->acPrimaryDeviceID),
              g_stSync.acPrimaryDevID);
  sync__tr_hex_encode(pstM->au8SrvPub, sizeof(pstM->au8SrvPub), pstOut->acEd25519PubHex);
  bf_str_copy(pstOut->acNonce, sizeof(pstOut->acNonce), pcNonce);
  (void)dm_crypto_ed25519_sign(pstM->au8SrvPriv, (const uint8 *)acMsg, (size_t)iN, au8Sig);
  sync__tr_hex_encode(au8Sig, sizeof(au8Sig), pstOut->acSigHex);
  return DM_OK;
}

static int bf639__tc05_srv_verify_peer(dm_in const bf_sync_hello_info_st *pstPeer,
                                       dm_in const char *pcRemoteIp, dm_in uint16 u16SyncPort,
                                       dm_io void *pvUser)
{
  (void)pstPeer;
  (void)pcRemoteIp;
  (void)u16SyncPort;
  (void)pvUser;
  return DM_OK;
}

static void bf639__tc05_srv_on_hb(dm_in const char *pcPeerID, dm_in uint32 u32RttMs,
                                  dm_in uint64 u64RemoteEpoch, dm_in const char *pcRemotePrimary,
                                  dm_io void *pvUser)
{
  bf639_tc05_mock_st *pstM = (bf639_tc05_mock_st *)pvUser;
  (void)pcPeerID;
  (void)u32RttMs;
  pstM->bHbSeen = DM_TRUE;
  if (DM_TRUE == pstM->bDemoteInHb)
  {
    bf_svc_sync_set_epoch(u64RemoteEpoch, DM_FALSE);
    bf_svc_sync_set_primary(pcRemotePrimary);
  }
}

static void bf639__tc05_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug, dm_out dm_buf_st *pstB)
{
  (void)pstH;
  (void)uSug;
  pstB->base = (char *)dm_malloc_tag(2048u, DM_MEM_TAG_SCENARIO);
  pstB->len = (NULL != pstB->base) ? 2048u : 0u;
}

static void bf639__tc05_read(dm_io dm_stream_st *pstS, dm_in ssize_t nRead,
                             dm_in const dm_buf_st *pstB)
{
  bf639_tc05_mock_st *pstM = (bf639_tc05_mock_st *)pstS->data;
  if ((NULL != pstM) && (nRead > 0) && ((pstM->uRxLen + (size_t)nRead) <= sizeof(pstM->au8Rx)))
  {
    memcpy(pstM->au8Rx + pstM->uRxLen, pstB->base, (size_t)nRead);
    pstM->uRxLen += (size_t)nRead;
  }
  if (NULL != pstB->base)
    dm_free_tag(pstB->base);
  while ((NULL != pstM) && (pstM->uRxLen >= (1u + DM_FRAME_HEAD)))
  {
    dm_frame_head_st stH;
    size_t uFL = 0u;
    memset(&stH, 0, sizeof(stH));
    if (DM_OK != dm_frame_get(pstM->au8Rx + 1u, &stH))
      break;
    uFL = ((size_t)stH.u8Hlen * 4u) + (size_t)stH.u32Len;
    if (pstM->uRxLen < (1u + uFL))
      break;
    if ((BF_CHAN_ID_SYNC == pstM->au8Rx[0]) && (BF_SYNC_OP_OPLOG_REQ == stH.u.stNotify.u16TopicID))
    {
      int iErr = DM_OK;
      const char *pcPay = (const char *)(pstM->au8Rx + 1u + ((size_t)stH.u8Hlen * 4u));
      dm_json_doc_t *pstDoc = dm_json_read(pcPay, (size_t)stH.u32Len, 4096u, &iErr);
      bool_t bTombOnly = DM_FALSE;
      bool_t bNeedSnap = DM_TRUE;
      if (NULL != pstDoc)
      {
        const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
        bTombOnly = dm_json_bool(pstR, "/tombstones_only", DM_FALSE);
        bNeedSnap = dm_json_bool(pstR, "/need_snapshot", DM_TRUE);
        dm_json_doc_free(pstDoc);
      }
      if ((DM_TRUE == bTombOnly) && (DM_FALSE == bNeedSnap))
        pstM->u32TombOnlyReqRx++;
      else
        pstM->u32OplogReqRx++;
    }
    memmove(pstM->au8Rx, pstM->au8Rx + 1u + uFL, pstM->uRxLen - (1u + uFL));
    pstM->uRxLen -= (1u + uFL);
  }
}

static void bf639__tc05_on_connect(dm_io dm_connect_st *pstReq, dm_in int iStatus)
{
  bf639_tc05_mock_st *pstM = (bf639_tc05_mock_st *)pstReq->data;
  uint8 au8Sig[DM_CRYPTO_ED25519_SIG_LEN];
  char acPubHex[65];
  char acSigHex[129];
  char acMsg[128];
  char acHello[512];
  int iMN = 0;
  int iLen = 0;

  if ((NULL == pstM) || (iStatus < 0))
    return;
  (void)dm_read_start((dm_stream_st *)&pstM->stCliTcp, bf639__tc05_alloc, bf639__tc05_read);
  sync__tr_hex_encode(pstM->au8CliPub, sizeof(pstM->au8CliPub), acPubHex);
  iMN = snprintf(acMsg, sizeof(acMsg), "%s:nonce-tc05", pstM->acCliDevID);
  (void)dm_crypto_ed25519_sign(pstM->au8CliPriv, (const uint8 *)acMsg, (size_t)iMN, au8Sig);
  sync__tr_hex_encode(au8Sig, sizeof(au8Sig), acSigHex);
  iLen = snprintf(acHello, sizeof(acHello),
                  "{\"proto_ver\":3,\"device_id\":\"%s\",\"name\":\"Cli\",\"os\":\"windows\","
                  "\"device_form_factor\":\"desktop\",\"role\":\"primary\",\"role_tier\":20,"
                  "\"cluster_epoch\":12,\"primary_device_id\":\"%s\",\"ed25519_pub\":\"%s\","
                  "\"nonce\":\"nonce-tc05\",\"sig_hex\":\"%s\",\"sync_port\":0}",
                  pstM->acCliDevID, pstM->acCliPrimary, acPubHex, acSigHex);
  (void)sync__tr_send_stream_framed(&pstM->stCliTcp, BF_CHAN_ID_CTRL, BF_SYNC_OP_HELLO, 1u, acHello,
                                    (uint32)iLen);
}

static void bf639__tc05_on_closed(dm_io dm_handle_st *pstH)
{
  bf639_tc05_mock_st *pstM = (bf639_tc05_mock_st *)pstH->data;
  if (NULL != pstM)
    pstM->bClosed = DM_TRUE;
}

static int bf639__tc05_slow_ser_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                   dm_out char **ppcJsonOut, dm_io void *pvCtx)
{
  bf639_tc05_mock_st *pstM = (bf639_tc05_mock_st *)pvCtx;
  (void)pstDb;
  (void)pcUid;
  dm_sleep(20u);
  pstM->u32SerCalls++;
  *ppcJsonOut = sync__dup_str("{\"ok\":1}");
  return (NULL != *ppcJsonOut) ? DM_OK : DM_ALLOC;
}

static int bf639__tc05_slow_dig_db(dm_in dm_db_st *pstDb, dm_out bf_sync_digest_st *pstOut,
                                   dm_io void *pvCtx)
{
  (void)pstDb;
  (void)pvCtx;
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acEntityType, sizeof(pstOut->acEntityType), "tc05_ent");
  bf_str_copy(pstOut->acSha256Hex, sizeof(pstOut->acSha256Hex),
              "0000000000000000000000000000000000000000000000000000000000000005");
  pstOut->u32LiveCount = 1u;
  pstOut->pcLiveUidsJson = sync__dup_str("[\"u-dedup\"]");
  return (NULL != pstOut->pcLiveUidsJson) ? DM_OK : DM_ALLOC;
}

static int bf639__tc05_run_handshake(dm_io bf639_tc05_mock_st *pstM, dm_in uint16 u16Port,
                                     dm_in const char *pcCliDev, dm_in const char *pcCliPrimary,
                                     dm_in bool_t bDemoteInHb)
{
  struct sockaddr_in stAddr;
  uint32 u32G = 0u;
  pstM->uRxLen = 0u;
  pstM->bClosed = DM_FALSE;
  pstM->bHbSeen = DM_FALSE;
  pstM->bDemoteInHb = bDemoteInHb;
  pstM->u32OplogReqRx = 0u;
  pstM->u32TombOnlyReqRx = 0u;
  bf_str_copy(pstM->acCliDevID, sizeof(pstM->acCliDevID), pcCliDev);
  bf_str_copy(pstM->acCliPrimary, sizeof(pstM->acCliPrimary), pcCliPrimary);
  CHECK(0 == dm_tcp_init(dm_default_loop(), &pstM->stCliTcp));
  pstM->stCliTcp.data = pstM;
  pstM->stConn.data = pstM;
  memset(&stAddr, 0, sizeof(stAddr));
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stAddr);
  CHECK(0 == dm_tcp_connect(&pstM->stConn, &pstM->stCliTcp, (const struct sockaddr *)&stAddr,
                            bf639__tc05_on_connect));
  while ((DM_FALSE == pstM->bHbSeen) && (u32G++ < 300u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(2u);
  }
  bf639__pump_ms(60u);
  dm_close((dm_handle_st *)&pstM->stCliTcp, bf639__tc05_on_closed);
  u32G = 0u;
  while ((DM_FALSE == pstM->bClosed) && (u32G++ < 200u))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(1u);
  }
  return 0;
}

static int test_tc05_follower_only_oplog_and_dedup(dm_in const char *pcDir)
{
  char acDb[384];
  bf_svc_sync_opt_st stOpt;
  bf_svc_sync_transport_hooks_st stHooks;
  bf_sync_entity_reg_st stReg;
  bf639_tc05_mock_st stM;
  uint16 u16Port = 0u;
  uint32 u32PriOplog = 0u;
  uint32 u32PriTombReq = 0u;
  uint32 u32FolOplog = 0u;
  uint32 u32SerDedup = 0u;
  uint32 u32SerAfterDisc = 0u;

  (void)snprintf(acDb, sizeof(acDb), "%s/tc05.db", pcDir);
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stHooks, 0, sizeof(stHooks));
  memset(&stReg, 0, sizeof(stReg));
  memset(&stM, 0, sizeof(stM));
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stM.au8SrvPriv, stM.au8SrvPub));
  CHECK(DM_OK == dm_crypto_ed25519_keygen(stM.au8CliPriv, stM.au8CliPub));
  stOpt.pcLocalDeviceID = "srv-tc05";
  stOpt.u32DebounceMs = 50u;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sync_init(&stOpt));
  bf_svc_sync_set_epoch(10u, DM_TRUE);
  bf_svc_sync_set_primary("srv-tc05");
  dm_set_init_phase(DM_FALSE);

  stHooks.pfBuildHello = bf639__tc05_srv_build_hello;
  stHooks.pfVerifyPeer = bf639__tc05_srv_verify_peer;
  stHooks.pfOnHeartbeat = bf639__tc05_srv_on_hb;
  stHooks.pvUser = &stM;
  CHECK(DM_OK == bf_svc_sync_transport_start(0u, &stHooks));
  u16Port = bf_svc_sync_transport_port();
  CHECK(u16Port > 0u);

  /* Part A: Primary emits ZERO full-snapshot OP_OPLOG_REQ (BF-639), only tombstones_only (BF-904)
   */
  CHECK(0 == bf639__tc05_run_handshake(&stM, u16Port, "cli-fol", "srv-tc05", DM_FALSE));
  CHECK(DM_TRUE == stM.bHbSeen);
  u32PriOplog = stM.u32OplogReqRx;
  u32PriTombReq = stM.u32TombOnlyReqRx;

  /* Part B: pfOnHeartbeat demotes node -> MUST run before check and emit OP_OPLOG_REQ */
  CHECK(0 == bf639__tc05_run_handshake(&stM, u16Port, "cli-pri", "cli-pri", DM_TRUE));
  CHECK(DM_TRUE == stM.bHbSeen);
  u32FolOplog = stM.u32OplogReqRx;
  bf_svc_sync_transport_stop();

  /* Part C: bOplogInFlight dedup + disconnect reset */
  bf_svc_sync_set_epoch(12u, DM_TRUE);
  bf_svc_sync_set_primary("srv-tc05");
  stReg.pcEntityType = "tc05_ent";
  stReg.u32SchemaVer = 1u;
  stReg.pfSerialize = bf639__tc05_slow_ser_db;
  stReg.pfDigest = bf639__tc05_slow_dig_db;
  stReg.pvCtx = &stM;
  CHECK(DM_OK == sync_register_entity(&stReg));
  CHECK(DM_OK == sync_peer_register("peer-dedup", stM.au8CliPub, DM_TRUE, NULL, NULL));
  sync_peer_set_authed("peer-dedup", DM_TRUE);
  {
    static const char s_acReq[] = "{\"since_ms\":0,\"need_snapshot\":true}";
    sync__tr_submit_oplog_req("peer-dedup", s_acReq, (uint32)strlen(s_acReq));
    sync__tr_submit_oplog_req("peer-dedup", s_acReq, (uint32)strlen(s_acReq));
    bf639__pump_ms(120u);
    u32SerDedup = stM.u32SerCalls;
    sync__tr_submit_oplog_req("peer-dedup", s_acReq, (uint32)strlen(s_acReq));
    sync__page_catchup_cancel_peer("peer-dedup");
    sync_peer_disconnect("peer-dedup");
    bf639__pump_ms(80u);
    CHECK(DM_OK == sync_peer_register("peer-dedup", stM.au8CliPub, DM_TRUE, NULL, NULL));
    sync_peer_set_authed("peer-dedup", DM_TRUE);
    sync__tr_submit_oplog_req("peer-dedup", s_acReq, (uint32)strlen(s_acReq));
    bf639__pump_ms(120u);
    u32SerAfterDisc = stM.u32SerCalls;
  }

  dm_crypto_zero(stM.au8SrvPriv, sizeof(stM.au8SrvPriv));
  dm_crypto_zero(stM.au8CliPriv, sizeof(stM.au8CliPriv));
  bf_svc_sync_fini();
  dm_db_close();
  CHECK(0u == u32PriOplog);
  CHECK(1u == u32PriTombReq);
  CHECK(u32FolOplog >= 1u);
  CHECK(1u == u32SerDedup);
  CHECK(u32SerAfterDisc >= 2u);
  printf("  [PASS] TC-BF639-05 pri_full_oplog=%u pri_tomb_req=%u fol_oplog=%u dedup=%u "
         "after_disc=%u\n",
         (unsigned)u32PriOplog, (unsigned)u32PriTombReq, (unsigned)u32FolOplog,
         (unsigned)u32SerDedup, (unsigned)u32SerAfterDisc);
  return 0;
}

/* ======================== TC-BF639-06: 10,000 x 4KB 消息大库并发压测 ======================== */

typedef struct bf639_tc06_tx
{
  uint32 u32DeltaFrames;
} bf639_tc06_tx_st;

static int bf639__tc06_tx_sink(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                               dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf639_tc06_tx_st *pstT = (bf639_tc06_tx_st *)pvUser;
  dm_frame_head_st stH;
  (void)pcPeerID;
  if ((BF_CHAN_ID_SYNC == u8ChanID) && (u32Len >= DM_FRAME_HEAD) &&
      (DM_OK == dm_frame_get(pu8Frame, &stH)) && (BF_SYNC_OP_DELTA == stH.u.stNotify.u16TopicID))
    pstT->u32DeltaFrames++;
  return DM_OK;
}

static int bf639__tc06_seed_10k_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  dm_stmt_st *pstS = NULL;
  char *pcBody = (char *)dm_malloc_tag(4097u, DM_MEM_TAG_SCENARIO);
  int iRc = DM_OK;
  int i = 0;

  (void)pvUser;
  if (NULL == pcBody)
    return DM_ALLOC;
  memset(pcBody, 'A', 4096u);
  pcBody[4096] = '\0';
  iRc = dm_db_exec(
      pstDb, "BEGIN IMMEDIATE;"
             "INSERT INTO chat_proj(proj_uid, name, created_ms, updated_ms)"
             " VALUES('proj-10k', 'p', 1000, 1000);"
             "INSERT INTO chat_conv(conv_uid, proj_id, kind, title, group_id, pinned, dissolved,"
             " last_seq, last_read_seq, last_msg_ms, created_ms, updated_ms)"
             " VALUES('conv-10k', 1, 'group', 'c', 0, 0, 0, 10000, 0, 1796800000000, 1000, 1000);");
  if (DM_OK != iRc)
  {
    dm_free_tag(pcBody);
    return iRc;
  }
  iRc = dm_db_prep(
      pstDb,
      "INSERT INTO chat_msg(msg_uid, conv_id, conv_seq, client_msg_id, sender_type, sender_bot_id, "
      "msg_kind, body_text, card_json, attachments_json, queue_state, fed_turn_id, status, "
      "origin_device_id, created_ms, updated_ms) "
      "VALUES(?1, 1, ?2, '', 'human', 0, 'text', ?3, '{}', '[]', 'SENT', 0, 'done', 'd1', ?4, ?4);",
      &pstS);
  if (DM_OK != iRc)
  {
    dm_free_tag(pcBody);
    (void)dm_db_exec(pstDb, "ROLLBACK;");
    return iRc;
  }
  for (i = 0; i < BF639_TC06_ROWS; i++)
  {
    char acUid[48];
    (void)snprintf(acUid, sizeof(acUid), "m10k-%05d", i);
    dm_db_reset(pstS);
    (void)dm_db_bind_text(pstS, 1, acUid, -1);
    (void)dm_db_bind_int64(pstS, 2, (int64)(i + 1));
    (void)dm_db_bind_text(pstS, 3, pcBody, 4096);
    (void)dm_db_bind_int64(pstS, 4, 1796800000000LL + ((int64)i * 10LL));
    iRc = dm_db_step(pstS);
    if (DM_OK != iRc)
    {
      dm_db_finalize(pstS);
      dm_free_tag(pcBody);
      (void)dm_db_exec(pstDb, "ROLLBACK;");
      return iRc;
    }
  }
  dm_db_finalize(pstS);
  dm_free_tag(pcBody);
  return dm_db_exec(pstDb, "COMMIT;");
}

static int bf639__tc06_interactive_list_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  dm_stmt_st *pstS = NULL;
  uint32 u32Cnt = 0u;
  int iRc = dm_db_prep(pstDb,
                       "SELECT id, msg_uid, length(body_text) FROM chat_msg "
                       "WHERE conv_id=1 ORDER BY conv_seq DESC LIMIT 20;",
                       &pstS);
  (void)pvUser;
  if (DM_OK != iRc)
    return iRc;
  while (DM_DB_ROW == dm_db_step(pstS))
    u32Cnt++;
  dm_db_finalize(pstS);
  return (20u == u32Cnt) ? DM_OK : DM_FAILD;
}

static int test_tc06_10k_4kb_large_db_benchmark(dm_in const char *pcDir)
{
  char acDb[384];
  bf_svc_sync_opt_st stOpt = {.pcLocalDeviceID = "dev-tc06-pri", .u32DebounceMs = 50u};
  bf639_tc06_tx_st stTx = {0u};
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  int64 ai64Lats[100];
  int64 i64MaxMs = 0;
  int64 i64P99Ms = 0;
  const char *pcReq = "{\"since_ms\":0,\"need_snapshot\":true}";
  uint32 u32I = 0u;
  (void)snprintf(acDb, sizeof(acDb), "%s/tc06_10k.db", pcDir);
  memset(au8Pub, 0x66, sizeof(au8Pub));
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sync_init(&stOpt));
  bf_svc_sync_set_epoch(10u, DM_TRUE);
  bf_svc_sync_set_primary("dev-tc06-pri");
  CHECK(DM_OK == bf_biz_workspace_init(NULL));
  CHECK(DM_OK == bf_biz_chat_init(NULL));
  dm_set_init_phase(DM_FALSE);
  CHECK(DM_OK == bf639__run_db_sync(bf639__tc06_seed_10k_db, NULL, 30000u));
  CHECK(DM_OK == sync_peer_register("dev-tc06-fol", au8Pub, DM_TRUE, bf639__tc06_tx_sink, &stTx));
  sync_peer_set_authed("dev-tc06-fol", DM_TRUE);
  sync__tr_submit_oplog_req("dev-tc06-fol", pcReq, (uint32)strlen(pcReq));
  for (u32I = 0u; u32I < 100u; u32I++)
  {
    int64 i64T0 = bf_now_mono_ms();
    int iRc = bf639__run_db_sync(bf639__tc06_interactive_list_db, NULL, 5000u);
    CHECK(DM_OK == iRc);
    ai64Lats[u32I] = bf_now_mono_ms() - i64T0;
    if (ai64Lats[u32I] > i64MaxMs)
      i64MaxMs = ai64Lats[u32I];
  }
  qsort(ai64Lats, 100u, sizeof(ai64Lats[0]), bf639__cmp_i64);
  i64P99Ms = ai64Lats[98];
  bf639__pump_ms(120u);

  sync__tr_catchup_reset();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  dm_db_close();
  CHECK(stTx.u32DeltaFrames > 0u);
  CHECK(i64MaxMs < 150LL);
  CHECK(i64P99Ms < 80LL);
  printf("  [PASS] TC-BF639-06 10k*4KB frames=%u max=%lldms (<150) p99=%lldms (<80)\n",
         (unsigned)stTx.u32DeltaFrames, (long long)i64MaxMs, (long long)i64P99Ms);
  return 0;
}

typedef struct bf882_tx_cap
{
  uint32 u32OplogReqCnt;
} bf882_tx_cap_st;

static int bf882__tx_cap(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                         dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvUser)
{
  bf882_tx_cap_st *pstC = (bf882_tx_cap_st *)pvUser;
  dm_frame_head_st stH;

  (void)pcPeerID;
  (void)u8ChanID;
  if ((NULL == pstC) || (NULL == pu8Frame) || (u32Len < DM_FRAME_HEAD))
  {
    return DM_OK;
  }
  memset(&stH, 0, sizeof(stH));
  if ((0 == dm_frame_get(pu8Frame, &stH)) && (BF_SYNC_OP_OPLOG_REQ == stH.u.stNotify.u16TopicID))
  {
    pstC->u32OplogReqCnt++;
  }
  return DM_OK;
}

static int bf882__fast_apply_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                dm_in const char *pcJson, dm_io void *pvCtx)
{
  uint32 *pu32Cnt = (uint32 *)pvCtx;
  (void)pstDb;
  (void)pcUid;
  (void)pcJson;
  if (NULL != pu32Cnt)
  {
    (*pu32Cnt)++;
  }
  return DM_OK;
}

static void bf639__pump_tc07_drain(dm_in const bf__sync_peer_st *pstPeer,
                                   dm_in const bf882_tx_cap_st *pstTx, dm_in uint32 u32MaxMs)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32MaxMs;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    uint32 u32K = 0u;
    for (u32K = 0u; u32K < 64u; u32K++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      if ((pstTx->u32OplogReqCnt >= 1u) && (DM_FALSE == pstPeer->bDeltaOverflowed))
        return;
    }
    dm_sleep(1u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int test_tc07_bf882_overflow_recovery_and_backpressure(dm_in const char *pcDir)
{
  char acDb[384];
  bf_svc_sync_opt_st stOpt = {.pcLocalDeviceID = "dev-bf882-fol", .u32DebounceMs = 50u};
  bf_sync_entity_reg_st stReg = {0};
  bf882_tx_cap_st stTx = {0u};
  uint32 u32Applied = 0u;
  uint8 au8Pub[DM_CRYPTO_ED25519_PUB_LEN];
  uint32 u32I = 0u;
  bf__sync_peer_st *pstPeer = NULL;
  bool_t bPeerFound = DM_FALSE;
  bool_t bHadDrops = DM_FALSE;
  bool_t bOverflowCleared = DM_FALSE;
  uint32 u32OplogCnt = 0u;
  uint64 u64Drops = 0u;

  (void)snprintf(acDb, sizeof(acDb), "%s/tc07_bf882.db", pcDir);
  memset(au8Pub, 0x77, sizeof(au8Pub));
  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(acDb));
  CHECK(DM_OK == bf_svc_sync_init(&stOpt));
  bf_svc_sync_set_epoch(10u, DM_FALSE);
  bf_svc_sync_set_primary("dev-bf882-pri");
  dm_set_init_phase(DM_FALSE);

  stReg.pcEntityType = "tc03_ent";
  stReg.u32SchemaVer = 1u;
  stReg.pfApply = bf882__fast_apply_db;
  stReg.pfDigest = bf639__tc03_digest_db;
  stReg.pvCtx = &u32Applied;
  CHECK(DM_OK == sync_register_entity(&stReg));
  CHECK(DM_OK == sync_peer_register("dev-bf882-pri", au8Pub, DM_TRUE, bf882__tx_cap, &stTx));
  sync_peer_set_authed("dev-bf882-pri", DM_TRUE);

  /* Burst 2100 deltas (>2048 cap): must record overflow & auto-trigger oplog_req on drain */
  for (u32I = 0u; u32I < 2100u; u32I++)
  {
    bf639__submit_rx_pair("dev-bf882-pri", 2000u + u32I, "bf882", u32I, DM_TRUE, DM_FALSE);
  }
  pstPeer = sync__find_peer("dev-bf882-pri");
  if (NULL != pstPeer)
  {
    bPeerFound = DM_TRUE;
    u64Drops = pstPeer->u64OverflowDropCnt;
    bHadDrops = (u64Drops > 0u) ? DM_TRUE : DM_FALSE;
    bf639__pump_tc07_drain(pstPeer, &stTx, 30000u);
    u32OplogCnt = stTx.u32OplogReqCnt;
    bOverflowCleared = (DM_FALSE == pstPeer->bDeltaOverflowed) ? DM_TRUE : DM_FALSE;
  }
  sync__tr_catchup_reset();
  bf639__pump_ms(50u);
  bf_svc_sync_fini();
  dm_db_close();
  CHECK(DM_TRUE == bPeerFound);
  CHECK(DM_TRUE == bHadDrops);
  CHECK(u32OplogCnt >= 1u);
  CHECK(DM_TRUE == bOverflowCleared);
  printf("  [PASS] TC-BF882-07 overflow_drops=%llu oplog_resync=%u applied=%u\n",
         (unsigned long long)u64Drops, (unsigned)u32OplogCnt, (unsigned)u32Applied);
  return 0;
}

int main(int iArgc, char **ppcArgv)
{
  char acTmp[256];
  char acDir[320];
  size_t uTmpSz = sizeof(acTmp);
  const char *pcCase = NULL;
  int iRc = 0;
  size_t uLeaked = 0u;

  if ((iArgc >= 2) && (0 == strncmp(ppcArgv[1], "--case=", 7u)))
    pcCase = ppcArgv[1] + 7;

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_console(0);
  if (0 != dm_os_tmpdir(acTmp, &uTmpSz))
    bf_str_copy(acTmp, sizeof(acTmp), "/tmp");
  bf639__norm_slashes(acTmp);
  (void)snprintf(acDir, sizeof(acDir), "%s/bf639_hol_test_%lld", acTmp,
                 (long long)bf_now_mono_ms());
  (void)dm_fs_rm_rf(acDir);
  CHECK(DM_OK == dm_fs_mkdir_p(acDir, 0755u));

  if ((NULL == pcCase) || (0 == strcmp(pcCase, "tc01")) || (0 == strcmp(pcCase, "TC-BF639-01")))
    iRc |= test_tc01_truncation_and_keyset_index(acDir);
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "tc02")) || (0 == strcmp(pcCase, "TC-BF639-02")))
    iRc |= test_tc02_reconcile_yield_and_demote(acDir);
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "tc03")) || (0 == strcmp(pcCase, "TC-BF639-03")))
    iRc |= test_tc03_rx_admission_and_drop_zero_leak(acDir);
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "tc04")) || (0 == strcmp(pcCase, "TC-BF639-04")))
    iRc |= test_tc04_reset_and_fini_before_db_close(acDir);
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "tc05")) || (0 == strcmp(pcCase, "TC-BF639-05")))
    iRc |= test_tc05_follower_only_oplog_and_dedup(acDir);
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "tc06")) || (0 == strcmp(pcCase, "TC-BF639-06")))
    iRc |= test_tc06_10k_4kb_large_db_benchmark(acDir);
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "tc07")) || (0 == strcmp(pcCase, "TC-BF882-07")))
    iRc |= test_tc07_bf882_overflow_recovery_and_backpressure(acDir);

  bf639__pump_ms(30u);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
    (void)fprintf(stderr, "[FAIL] leaked=%llu bytes\n", (unsigned long long)uLeaked);
    iRc = 1;
  }
  return iRc;
}
