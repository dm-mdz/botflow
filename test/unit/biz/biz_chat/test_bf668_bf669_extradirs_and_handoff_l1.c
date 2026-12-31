/**
 ******************************************************************************
 * @file    test_bf668_bf669_extradirs_and_handoff_l1.c
 * @brief   BF-668 (ACP extraDirs 同源工作树/规则指纹去重 + 缓存失效 + DFX 零路径)
 *          与 BF-669 (5要素退场提示词 + L1 崩溃恢复骨架 + 元数据继承 + mode 标签)
 *          L1 回归单测（TC-BF668-01/02 + TC-BF669-01/02 + 0B 内存泄漏）。
 ******************************************************************************
 */

#include "api/agent_acp/bf_api_acp.h"
#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/chat/bf_biz_chat_priv.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include "../../common/bf_test_db_fixture.h"
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#define bf668_sleep_ms(ms) Sleep((DWORD)(ms))
#else
#include <unistd.h>
#define bf668_sleep_ms(ms) usleep((useconds_t)(ms) * 1000u)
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
    bf668_sleep_ms(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static void pump_ms(dm_in uint32 u32Ms)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + (uint64)u32Ms;
  while ((uint64)bf_now_mono_ms() < u64End)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    bf668_sleep_ms(2u);
  }
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

typedef struct dfx_cap
{
  uint32 u32Count;
  char aacLines[32][512];
} dfx_cap_st;

static void on_dfx_line(dm_in dm_log_level_et eLevel, dm_in const char *pcLine, dm_io void *pvUser)
{
  dfx_cap_st *pstC = (dfx_cap_st *)pvUser;
  (void)eLevel;
  if ((NULL != pstC) && (NULL != pcLine) && (pstC->u32Count < 32u))
  {
    bf_str_copy(pstC->aacLines[pstC->u32Count], sizeof(pstC->aacLines[0]), pcLine);
    pstC->u32Count++;
  }
}

static const char *dfx_find(dm_in const dfx_cap_st *pstC, dm_in const char *pcNeedle1,
                            dm_in const char *pcNeedle2)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < pstC->u32Count; u32I++)
  {
    if ((NULL != strstr(pstC->aacLines[u32I], pcNeedle1)) &&
        ((NULL == pcNeedle2) || (NULL != strstr(pstC->aacLines[u32I], pcNeedle2))))
    {
      return pstC->aacLines[u32I];
    }
  }
  return NULL;
}

typedef struct extra_set_wait
{
  int iPending;
  int iRc;
} extra_set_wait_st;

static void on_extra_set(dm_in int iRc, dm_in const bf_ws_extra_dir_res_st *pstRes,
                         dm_io void *pvUser)
{
  extra_set_wait_st *pstW = (extra_set_wait_st *)pvUser;
  (void)pstRes;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

typedef struct handoff_wait
{
  int iPending;
  int iRc;
  bf_chat_handoff_trigger_out_st stOut;
} handoff_wait_st;

static void on_handoff_done(dm_in int iRc, dm_in const bf_chat_handoff_trigger_out_st *pstOut,
                            dm_io void *pvUser)
{
  handoff_wait_st *pstW = (handoff_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
  {
    pstW->stOut = *pstOut;
  }
  pstW->iPending = 0;
}

typedef struct peek_wait
{
  int iPending;
  int iRc;
  bool_t bPending;
  char acBuf[BF_CHAT_RECOVERY_PREAMBLE_MAX + 64u];
} peek_wait_st;

static void on_peek_done(dm_in int iRc, dm_in bool_t bPending, dm_in const char *pcPreamble,
                         dm_in size_t uLen, dm_io void *pvUser)
{
  peek_wait_st *pstW = (peek_wait_st *)pvUser;
  (void)uLen;
  pstW->iRc = iRc;
  pstW->bPending = bPending;
  pstW->acBuf[0] = '\0';
  if (NULL != pcPreamble)
  {
    bf_str_copy(pstW->acBuf, sizeof(pstW->acBuf), pcPreamble);
  }
  pstW->iPending = 0;
}

typedef struct redline_wait
{
  int iPending;
  int iRc;
} redline_wait_st;

static void on_redline_done(dm_in int iRc, dm_in const bf_chat_redline_state_st *pstState,
                            dm_io void *pvUser)
{
  redline_wait_st *pstW = (redline_wait_st *)pvUser;
  (void)pstState;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

typedef struct seed_job
{
  int iPending;
  int iRc;
  char acWorkDir[256];
} seed_job_st;

static int write_text(dm_in const char *pcPath, dm_in const char *pcText)
{
  return dm_fs_write_atomic(pcPath, pcText, strlen(pcText), 0644);
}

static bool_t is_valid_utf8(dm_in const char *pcS, dm_in size_t uLen)
{
  size_t uI = 0u;
  while (uI < uLen)
  {
    unsigned char u8C = (unsigned char)pcS[uI];
    if (u8C < 0x80u)
    {
      uI += 1u;
    }
    else if ((u8C & 0xE0u) == 0xC0u)
    {
      if ((uI + 1u >= uLen) || (((unsigned char)pcS[uI + 1u] & 0xC0u) != 0x80u))
      {
        return DM_FALSE;
      }
      uI += 2u;
    }
    else if ((u8C & 0xF0u) == 0xE0u)
    {
      if ((uI + 2u >= uLen) || (((unsigned char)pcS[uI + 1u] & 0xC0u) != 0x80u) ||
          (((unsigned char)pcS[uI + 2u] & 0xC0u) != 0x80u))
      {
        return DM_FALSE;
      }
      uI += 3u;
    }
    else if ((u8C & 0xF8u) == 0xF0u)
    {
      if ((uI + 3u >= uLen) || (((unsigned char)pcS[uI + 1u] & 0xC0u) != 0x80u) ||
          (((unsigned char)pcS[uI + 2u] & 0xC0u) != 0x80u) ||
          (((unsigned char)pcS[uI + 3u] & 0xC0u) != 0x80u))
      {
        return DM_FALSE;
      }
      uI += 4u;
    }
    else
    {
      return DM_FALSE;
    }
  }
  return DM_TRUE;
}

static int db_seed_fixture_db(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  seed_job_st *pstJ = (seed_job_st *)pvUser;
  int64 i64Now = bf_now_utc_ms();
  char acLongBotReply[1200];
  char acSql[4096];
  size_t uPos = 0u;
  int iRc = DM_OK;

  while (uPos + 60u < 900u)
  {
    int iN = snprintf(acLongBotReply + uPos, sizeof(acLongBotReply) - uPos,
                      "前期背景日志段落填充数据用于触发尾部截断验证，");
    if (iN <= 0)
    {
      break;
    }
    uPos += (size_t)iN;
  }
  (void)snprintf(acLongBotReply + uPos, sizeof(acLongBotReply) - uPos,
                 "最后关键追问 TAIL_MARKER_669_END");

  iRc = dm_db_exec(
      pstDb, "CREATE TABLE IF NOT EXISTS task_item ("
             "  id INTEGER PRIMARY KEY AUTOINCREMENT, task_uid TEXT NOT NULL UNIQUE,"
             "  proj_id INTEGER NOT NULL, batch_id INTEGER NOT NULL DEFAULT 0,"
             "  upstream_id INTEGER NOT NULL DEFAULT 0, assignee_bot_id INTEGER NOT NULL,"
             "  stage TEXT NOT NULL DEFAULT 'dev', title TEXT NOT NULL,"
             "  description TEXT NOT NULL DEFAULT '', accept_criteria TEXT NOT NULL DEFAULT '',"
             "  status TEXT NOT NULL DEFAULT 'TODO', progress_pct INTEGER NOT NULL DEFAULT 0,"
             "  submit_note TEXT NOT NULL DEFAULT '', reject_reason TEXT NOT NULL DEFAULT '',"
             "  reject_count INTEGER NOT NULL DEFAULT 0, creator_bot_id INTEGER NOT NULL DEFAULT 0,"
             "  created_ms INTEGER NOT NULL, updated_ms INTEGER NOT NULL);");
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id, proj_uid, name, manager_bot_id, created_ms, updated_ms) "
      "VALUES(1, 'proj-bf669', 'BF669Proj', 10, %lld, %lld);"
      "INSERT INTO chat_bot(id, bot_uid, proj_id, name, org_role, exec_device_id, "
      "created_ms, updated_ms) VALUES"
      "(10, 'bot-mgr-10', 1, 'Mgr10', 'manager', 'dev-local', %lld, %lld),"
      "(11, 'bot-dev-11', 1, 'Dev11', 'worker', 'dev-local', %lld, %lld);"
      "INSERT INTO chat_mem_bot(bot_id, content, updated_ms) "
      "VALUES(10, 'SECRET_BOT_MEM_DO_NOT_COPY_L1', %lld);"
      "INSERT INTO ws_bot_work_dir(bot_uid, device_id, local_work_dir, path_exists, updated_ms) "
      "VALUES('bot-mgr-10', 'dev-local', '%s', 1, %lld);"
      "INSERT INTO chat_conv(id, conv_uid, proj_id, kind, title, created_ms, updated_ms) VALUES"
      "(100, 'conv-dm-human', 1, 'dm_human', 'BossDM', %lld, %lld),"
      "(101, 'conv-dm-bot', 1, 'dm_bot', 'PeerDM', %lld, %lld);"
      "INSERT INTO chat_conv_member(conv_id, bot_id, joined_ms) VALUES"
      "(100, 10, %lld), (101, 10, %lld), (101, 11, %lld);"
      "INSERT INTO task_item(id, task_uid, proj_id, assignee_bot_id, creator_bot_id, stage, "
      "title, status, created_ms, updated_ms) VALUES"
      "(9001, 'tsk-9001', 1, 10, 10, 'S4', 'OwnActiveTask669', 'DOING', %lld, %lld),"
      "(9002, 'tsk-9002', 1, 11, 10, 'S4', 'DelegatedReviewTask669', 'REVIEW', %lld, %lld),"
      "(9003, 'tsk-9003', 1, 10, 10, 'S4', 'ClosedDoneTaskIgnore', 'DONE', %lld, %lld);"
      "INSERT INTO chat_msg(id, msg_uid, conv_id, conv_seq, sender_type, sender_bot_id, "
      "msg_kind, body_text, status, created_ms, updated_ms) VALUES"
      "(501, 'msg-501', 100, 1, 'human', 0, 'text', 'HEAD_HUMAN_669_START 请先给架构拍板', "
      "'done', %lld, %lld),"
      "(502, 'msg-502', 100, 2, 'bot', 10, 'text', '%s', 'done', %lld, %lld),"
      "(503, 'msg-503', 101, 1, 'bot', 11, 'text', 'DM_BOT_ANCHOR_LATEST 交付就绪', "
      "'done', %lld, %lld);",
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, pstJ->acWorkDir, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now, acLongBotReply,
      (long long)i64Now, (long long)i64Now, (long long)i64Now, (long long)i64Now);
  return dm_db_exec(pstDb, acSql);
}

static void db_seed_done(dm_in int iRc, dm_io void *pvUser)
{
  seed_job_st *pstJ = (seed_job_st *)pvUser;
  pstJ->iRc = iRc;
  pstJ->iPending = 0;
}

static int set_extra_dirs_sync(dm_in int64 i64BotID, dm_in const char *const *ppcDirs,
                               dm_in uint32 u32Cnt)
{
  extra_set_wait_st stW;
  size_t auLens[BF_WS_EXTRA_DIR_MAX];
  uint32 u32I = 0u;

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  for (u32I = 0u; u32I < u32Cnt; u32I++)
  {
    auLens[u32I] = strlen(ppcDirs[u32I]);
  }
  if (DM_OK != bf_ws_extra_dirs_set(i64BotID, "dev-local", dm_os_platform_tag(), DM_FALSE, ppcDirs,
                                    auLens, u32Cnt, on_extra_set, &stW))
  {
    return DM_INVALID;
  }
  pump_until(&stW.iPending, 2000u);
  return stW.iRc;
}

static void join_real_sub(dm_out char *pcOut, dm_in size_t uCap, dm_in const char *pcBase,
                          dm_in const char *pcSub)
{
  (void)snprintf(pcOut, uCap, "%s/%s", pcBase, pcSub);
}

static int test_bf668_git_worktree_dedup_cache_and_epoch(dm_in const char *pcBaseDir,
                                                         dm_in const char *pcRealBase,
                                                         dm_io dfx_cap_st *pstDfx)
{
  char acMain[320], acMainGitWt1[384], acMainGitWt2[384];
  char acWt1[320], acWt1DotGit[384], acWt1Dirty[384];
  char acWt2[320], acWt2DotGit[384], acArtifacts[320], acMissing[320], acNotDir[320];
  char acRealArtifacts[320], acRealWt2[320];
  char acBuf[512];
  const char *apcDirs[6];
  bf_acp_turn_runner_st stRun;
  char aacExtra[BF_ACP_EXTRA_DIRS_MAX][BF_WS_PATH_CAP];
  const char *apcPtrs[BF_ACP_EXTRA_DIRS_MAX];
  char acEnvFp[64];
  bf_acp_spawn_req_st stReq;
  bf_api_acp_hooks_st stAcp;
  const char *pcDfxLine = NULL;

  (void)snprintf(acMain, sizeof(acMain), "%s/repo_main", pcBaseDir);
  (void)snprintf(acMainGitWt1, sizeof(acMainGitWt1), "%s/.git/worktrees/wt1", acMain);
  (void)snprintf(acMainGitWt2, sizeof(acMainGitWt2), "%s/.git/worktrees/wt2", acMain);
  (void)snprintf(acWt1, sizeof(acWt1), "%s/wt1", pcBaseDir);
  (void)snprintf(acWt1Dirty, sizeof(acWt1Dirty), "%s/wt1/", pcBaseDir);
  (void)snprintf(acWt2, sizeof(acWt2), "%s/wt2", pcBaseDir);
  (void)snprintf(acArtifacts, sizeof(acArtifacts), "%s/artifacts", pcBaseDir);
  (void)snprintf(acMissing, sizeof(acMissing), "%s/stale_missing", pcBaseDir);
  (void)snprintf(acNotDir, sizeof(acNotDir), "%s/not_a_dir.txt", pcBaseDir);
  join_real_sub(acRealArtifacts, sizeof(acRealArtifacts), pcRealBase, "artifacts");
  join_real_sub(acRealWt2, sizeof(acRealWt2), pcRealBase, "wt2");

  ASSERT_EQ(dm_fs_mkdir_p(acMainGitWt1, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acMainGitWt2, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acWt1, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acWt2, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acArtifacts, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acMissing, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acNotDir, 0755u), DM_OK);

  (void)snprintf(acBuf, sizeof(acBuf), "%s/commondir", acMainGitWt1);
  ASSERT_EQ(write_text(acBuf, "../..\n"), DM_OK);
  (void)snprintf(acBuf, sizeof(acBuf), "%s/commondir", acMainGitWt2);
  ASSERT_EQ(write_text(acBuf, "../..\n"), DM_OK);
  (void)snprintf(acWt1DotGit, sizeof(acWt1DotGit), "%s/.git", acWt1);
  ASSERT_EQ(write_text(acWt1DotGit, "gitdir: ../repo_main/.git/worktrees/wt1\n"), DM_OK);
  (void)snprintf(acWt2DotGit, sizeof(acWt2DotGit), "%s/.git", acWt2);
  (void)snprintf(acBuf, sizeof(acBuf), "gitdir: %s\n", acMainGitWt2);
  ASSERT_EQ(write_text(acWt2DotGit, acBuf), DM_OK);

  apcDirs[0] = acWt2;
  apcDirs[1] = acMain;
  apcDirs[2] = acWt1Dirty;
  apcDirs[3] = acArtifacts;
  apcDirs[4] = acMissing;
  apcDirs[5] = acNotDir;
  ASSERT_EQ(set_extra_dirs_sync(10, apcDirs, 6u), DM_OK);
  ASSERT_EQ(dm_fs_rm_rf(acMissing), DM_OK);
  ASSERT_EQ(dm_fs_rm_rf(acNotDir), DM_OK);
  ASSERT_EQ(write_text(acNotDir, "regular file"), DM_OK);

  memset(&stRun, 0, sizeof(stRun));
  stRun.i64BotID = 10;
  stRun.i64ConvID = 100;
  stRun.i64TurnID = 7001;
  bf_str_copy(stRun.acDeviceID, sizeof(stRun.acDeviceID), "dev-local");
  bf_str_copy(stRun.acCwd, sizeof(stRun.acCwd), acWt1);
  memset(pstDfx, 0, sizeof(*pstDfx));

  bf_acp__runner_fill_spawn_req(&stRun, aacExtra, apcPtrs, acEnvFp, &stReq);
  ASSERT_EQ(stReq.u32ExtraDirCount, 1u);
  ASSERT_TRUE(0 == strcmp(stReq.ppcExtraDirs[0], acRealArtifacts));

  pcDfxLine = dfx_find(pstDfx, "EXTRADIR_DEDUP", "kept=1 skipped_dup=3 skipped_missing=2");
  ASSERT_TRUE(NULL != pcDfxLine);
  ASSERT_TRUE(NULL == strstr(pcDfxLine, "repo_main"));
  ASSERT_TRUE(NULL == strstr(pcDfxLine, "wt1"));
  ASSERT_TRUE(NULL == strstr(pcDfxLine, "artifacts"));

  /* 2nd call hits 32-slot cache with identical result */
  bf_acp__runner_fill_spawn_req(&stRun, aacExtra, apcPtrs, acEnvFp, &stReq);
  ASSERT_EQ(stReq.u32ExtraDirCount, 1u);
  ASSERT_TRUE(0 == strcmp(stReq.ppcExtraDirs[0], acRealArtifacts));

  /* Remove wt2/.git + cycle bf_api_acp_fini/init -> epoch reset preserves wt2 */
  ASSERT_EQ(dm_fs_rm_rf(acWt2DotGit), DM_OK);
  bf_api_acp_fini();
  memset(&stAcp, 0, sizeof(stAcp));
  stAcp.pcDataDir = pcBaseDir;
  ASSERT_EQ(bf_api_acp_init(&stAcp), DM_OK);
  bf_acp__runner_fill_spawn_req(&stRun, aacExtra, apcPtrs, acEnvFp, &stReq);
  ASSERT_EQ(stReq.u32ExtraDirCount, 2u);
  ASSERT_TRUE(0 == strcmp(stReq.ppcExtraDirs[0], acRealWt2));
  ASSERT_TRUE(0 == strcmp(stReq.ppcExtraDirs[1], acRealArtifacts));
  printf("  [PASS] TC-BF668-01 git worktree dedup + cache + epoch reset\n");
  return 0;
}

static int test_bf668_rules_sha256_and_cross_repo_preserve(dm_in const char *pcBaseDir,
                                                           dm_in const char *pcRealBase)
{
  char acNgA[320], acNgB[320], acNgC[320], acOther[320], acPlain[320], acPath[384];
  char acRealNgB[320], acRealNgC[320], acRealOther[320], acRealPlain[320];
  const char *apcDirs[4];
  bf_acp_turn_runner_st stRun;
  char aacExtra[BF_ACP_EXTRA_DIRS_MAX][BF_WS_PATH_CAP];
  const char *apcPtrs[BF_ACP_EXTRA_DIRS_MAX];
  char acEnvFp[64];
  bf_acp_spawn_req_st stReq;

  (void)snprintf(acNgA, sizeof(acNgA), "%s/nongit_a", pcBaseDir);
  (void)snprintf(acNgB, sizeof(acNgB), "%s/nongit_b", pcBaseDir);
  (void)snprintf(acNgC, sizeof(acNgC), "%s/nongit_c", pcBaseDir);
  (void)snprintf(acOther, sizeof(acOther), "%s/other_repo", pcBaseDir);
  (void)snprintf(acPlain, sizeof(acPlain), "%s/plain_dir", pcBaseDir);
  join_real_sub(acRealNgB, sizeof(acRealNgB), pcRealBase, "nongit_b");
  join_real_sub(acRealNgC, sizeof(acRealNgC), pcRealBase, "nongit_c");
  join_real_sub(acRealOther, sizeof(acRealOther), pcRealBase, "other_repo");
  join_real_sub(acRealPlain, sizeof(acRealPlain), pcRealBase, "plain_dir");

  ASSERT_EQ(dm_fs_mkdir_p(acNgA, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acNgB, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acNgC, 0755u), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/.git", acOther);
  ASSERT_EQ(dm_fs_mkdir_p(acPath, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acPlain, 0755u), DM_OK);

  (void)snprintf(acPath, sizeof(acPath), "%s/AGENTS.md", acNgA);
  ASSERT_EQ(write_text(acPath, "RULE_SET_ALPHA_v1"), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/GEMINI.md", acNgA);
  ASSERT_EQ(write_text(acPath, "see AGENTS.md"), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/AGENTS.md", acNgB);
  ASSERT_EQ(write_text(acPath, "RULE_SET_ALPHA_v1"), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/GEMINI.md", acNgB);
  ASSERT_EQ(write_text(acPath, "see AGENTS.md"), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/AGENTS.md", acNgC);
  ASSERT_EQ(write_text(acPath, "RULE_SET_BETA_v2"), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/AGENTS.md", acOther);
  ASSERT_EQ(write_text(acPath, "OTHER_REPO_RULES"), DM_OK);

  apcDirs[0] = acNgB;
  apcDirs[1] = acNgC;
  apcDirs[2] = acOther;
  apcDirs[3] = acPlain;
  ASSERT_EQ(set_extra_dirs_sync(11, apcDirs, 4u), DM_OK);

  memset(&stRun, 0, sizeof(stRun));
  stRun.i64BotID = 11;
  stRun.i64ConvID = 101;
  bf_str_copy(stRun.acDeviceID, sizeof(stRun.acDeviceID), "dev-local");
  bf_str_copy(stRun.acCwd, sizeof(stRun.acCwd), acNgA);

  bf_acp__runner_fill_spawn_req(&stRun, aacExtra, apcPtrs, acEnvFp, &stReq);
  ASSERT_EQ(stReq.u32ExtraDirCount, 3u);
  ASSERT_TRUE(0 == strcmp(stReq.ppcExtraDirs[0], acRealNgC));
  ASSERT_TRUE(0 == strcmp(stReq.ppcExtraDirs[1], acRealOther));
  ASSERT_TRUE(0 == strcmp(stReq.ppcExtraDirs[2], acRealPlain));

  /* Mutate nongit_b/AGENTS.md (size changes) -> stat fingerprint invalidates cache immediately */
  (void)snprintf(acPath, sizeof(acPath), "%s/AGENTS.md", acNgB);
  ASSERT_EQ(write_text(acPath, "RULE_SET_MUTATED_LONG_v999"), DM_OK);
  bf_acp__runner_fill_spawn_req(&stRun, aacExtra, apcPtrs, acEnvFp, &stReq);
  ASSERT_EQ(stReq.u32ExtraDirCount, 4u);
  ASSERT_TRUE(0 == strcmp(stReq.ppcExtraDirs[0], acRealNgB));
  printf("  [PASS] TC-BF668-02 rules SHA-256 dedup + cross-repo preserve + stat invalidation\n");
  return 0;
}

static int test_bf668_cache_eviction_preserves_pinned_slots(dm_in const char *pcBaseDir,
                                                            dm_in const char *pcRealBase)
{
  char acMain[320], acWtCwd[320], acWtDup[320], acGitWt1[384], acGitWt2[384], acPath[416];
  char aacDirs[34][320];
  char acRealD31[320], acRealD32[320], acRealD33[320];
  const char *apcBatch[8];
  bf_acp_turn_runner_st stRun;
  char aacExtra[BF_ACP_EXTRA_DIRS_MAX][BF_WS_PATH_CAP];
  const char *apcPtrs[BF_ACP_EXTRA_DIRS_MAX];
  char acEnvFp[64];
  bf_acp_spawn_req_st stReq;
  bf_api_acp_hooks_st stAcp;
  uint32 u32I = 0u;

  (void)snprintf(acMain, sizeof(acMain), "%s/ev_main", pcBaseDir);
  (void)snprintf(acWtCwd, sizeof(acWtCwd), "%s/ev_wt_cwd", pcBaseDir);
  (void)snprintf(acWtDup, sizeof(acWtDup), "%s/ev_wt_dup", pcBaseDir);
  (void)snprintf(acGitWt1, sizeof(acGitWt1), "%s/.git/worktrees/w1", acMain);
  (void)snprintf(acGitWt2, sizeof(acGitWt2), "%s/.git/worktrees/w2", acMain);
  ASSERT_EQ(dm_fs_mkdir_p(acGitWt1, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acGitWt2, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acWtCwd, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acWtDup, 0755u), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/commondir", acGitWt1);
  ASSERT_EQ(write_text(acPath, "../..\n"), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/commondir", acGitWt2);
  ASSERT_EQ(write_text(acPath, "../..\n"), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/.git", acWtCwd);
  ASSERT_EQ(write_text(acPath, "gitdir: ../ev_main/.git/worktrees/w1\n"), DM_OK);
  (void)snprintf(acPath, sizeof(acPath), "%s/.git", acWtDup);
  ASSERT_EQ(write_text(acPath, "gitdir: ../ev_main/.git/worktrees/w2\n"), DM_OK);

  for (u32I = 0u; u32I < 34u; u32I++)
  {
    (void)snprintf(aacDirs[u32I], sizeof(aacDirs[0]), "%s/ev_d%02u", pcBaseDir, (unsigned)u32I);
    ASSERT_EQ(dm_fs_mkdir_p(aacDirs[u32I], 0755u), DM_OK);
  }
  join_real_sub(acRealD31, sizeof(acRealD31), pcRealBase, "ev_d31");
  join_real_sub(acRealD32, sizeof(acRealD32), pcRealBase, "ev_d32");
  join_real_sub(acRealD33, sizeof(acRealD33), pcRealBase, "ev_d33");

  /* Reset epoch so acWtCwd occupies slot 0 and s_u32EdirCacheNextEvict wraps at slot 0 */
  bf_api_acp_fini();
  memset(&stAcp, 0, sizeof(stAcp));
  stAcp.pcDataDir = pcBaseDir;
  ASSERT_EQ(bf_api_acp_init(&stAcp), DM_OK);

  memset(&stRun, 0, sizeof(stRun));
  stRun.i64BotID = 10;
  stRun.i64ConvID = 100;
  bf_str_copy(stRun.acDeviceID, sizeof(stRun.acDeviceID), "dev-local");
  bf_str_copy(stRun.acCwd, sizeof(stRun.acCwd), acWtCwd);

  /* Fill slots 0 (acWtCwd) + 1..31 (ev_d00..ev_d30) in batches of <=8 */
  for (u32I = 0u; u32I < 31u; u32I += 8u)
  {
    uint32 u32Cnt = ((31u - u32I) < 8u) ? (31u - u32I) : 8u;
    uint32 u32K = 0u;
    for (u32K = 0u; u32K < u32Cnt; u32K++)
      apcBatch[u32K] = aacDirs[u32I + u32K];
    ASSERT_EQ(set_extra_dirs_sync(10, apcBatch, u32Cnt), DM_OK);
    bf_acp__runner_fill_spawn_req(&stRun, aacExtra, apcPtrs, acEnvFp, &stReq);
    ASSERT_EQ(stReq.u32ExtraDirCount, u32Cnt);
  }

  /* Now all 32 slots are full and next-evict cursor is 0 (acWtCwd).
   * Probing ev_d31/ev_d32/ev_wt_dup/ev_d33 must skip pinned slot 0, keep all 3 plain dirs,
   * and still deduplicate ev_wt_dup against pinned acWtCwd. */
  apcBatch[0] = aacDirs[31];
  apcBatch[1] = aacDirs[32];
  apcBatch[2] = acWtDup;
  apcBatch[3] = aacDirs[33];
  ASSERT_EQ(set_extra_dirs_sync(10, apcBatch, 4u), DM_OK);
  bf_acp__runner_fill_spawn_req(&stRun, aacExtra, apcPtrs, acEnvFp, &stReq);
  ASSERT_EQ(stReq.u32ExtraDirCount, 3u);
  ASSERT_TRUE(0 == strcmp(stReq.ppcExtraDirs[0], acRealD31));
  ASSERT_TRUE(0 == strcmp(stReq.ppcExtraDirs[1], acRealD32));
  ASSERT_TRUE(0 == strcmp(stReq.ppcExtraDirs[2], acRealD33));
  printf("  [PASS] TC-BF668-03 >32-dir cache eviction preserves pinned cwd & kept slots\n");
  return 0;
}

static int test_bf669_retire_prompts_5_elements(void)
{
  static const bf_acp_retire_role_et s_aeRoles[5] = {
      BF_ACP_RETIRE_ROLE_GENERIC, BF_ACP_RETIRE_ROLE_MANAGER, BF_ACP_RETIRE_ROLE_ARCHITECT,
      BF_ACP_RETIRE_ROLE_DEV, BF_ACP_RETIRE_ROLE_QC};
  uint32 u32I = 0u;

  for (u32I = 0u; u32I < 5u; u32I++)
  {
    const char *pcP = bf_acp__retire_pick_prompt(s_aeRoles[u32I]);
    ASSERT_TRUE((NULL != pcP) && ('\0' != pcP[0]));
    ASSERT_TRUE(NULL != strstr(pcP, "方向与红线变化"));
    ASSERT_TRUE(NULL != strstr(pcP, "已否决路线"));
    ASSERT_TRUE(NULL != strstr(pcP, "未闭环断点"));
    ASSERT_TRUE(NULL != strstr(pcP, "产物路径指针"));
    ASSERT_TRUE(NULL != strstr(pcP, "下一步第一动作"));
    ASSERT_TRUE(NULL != strstr(pcP, "1200"));
    ASSERT_TRUE(NULL != strstr(pcP, "<botflow_bot_memory>"));
    ASSERT_TRUE(NULL != strstr(pcP, "<botflow_global_memory>"));
    ASSERT_TRUE(NULL != strstr(pcP, "Do not call tools."));
  }
  ASSERT_TRUE(NULL != strstr(bf_acp__retire_pick_prompt(BF_ACP_RETIRE_ROLE_MANAGER),
                             "Pending User Question:"));
  ASSERT_TRUE(NULL != strstr(bf_acp__retire_pick_prompt(BF_ACP_RETIRE_ROLE_ARCHITECT),
                             "Active Pipeline Queue:"));
  ASSERT_TRUE(NULL !=
              strstr(bf_acp__retire_pick_prompt(BF_ACP_RETIRE_ROLE_DEV), "Workspace Checkpoint:"));
  ASSERT_TRUE(NULL !=
              strstr(bf_acp__retire_pick_prompt(BF_ACP_RETIRE_ROLE_QC), "Target Under Test:"));
  printf("  [PASS] TC-BF669-01 5 role retire prompts (5 elements + anti-copy + role lines)\n");
  return 0;
}

static int test_bf669_kernel_fallback_l1_skeleton_and_mode_tag(dm_in const char *pcWorkDir)
{
  bf_chat_handoff_trigger_in_st stIn;
  handoff_wait_st stHW;
  peek_wait_st stPW;
  bf_chat_redline_set_in_st stRl;
  redline_wait_st stRW;
  const char *apcRl[1] = {"Do not push directly to main"};

  /* 1. Graceful self_write establishes state_file + must_read + mode=graceful */
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = 10;
  stIn.i64ConvID = 100;
  stIn.pcReasonOpt = "manual";
  stIn.pcModeOpt = "self_write";
  stIn.pcSelfSummaryOpt = "GRACEFUL_SUMMARY_669";
  stIn.pcStateFileOpt = "/tmp/state_669.md";
  stIn.pcMustReadJsonOpt = "[\"docs/arch.md\"]";
  stIn.bManual = DM_TRUE;
  memset(&stHW, 0, sizeof(stHW));
  stHW.iPending = 1;
  ASSERT_EQ(bf_chat_handoff_trigger(&stIn, on_handoff_done, &stHW), DM_OK);
  pump_until(&stHW.iPending, 3000u);
  ASSERT_EQ(stHW.iRc, DM_OK);

  memset(&stPW, 0, sizeof(stPW));
  stPW.iPending = 1;
  ASSERT_EQ(bf_chat_handoff_peek_persisted(10, 100, on_peek_done, &stPW), DM_OK);
  pump_until(&stPW.iPending, 2000u);
  ASSERT_EQ(stPW.iRc, DM_OK);
  ASSERT_EQ(stPW.bPending, DM_TRUE);
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, "[SESSION_HANDOFF mode=graceful]"));
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, "GRACEFUL_SUMMARY_669"));
  ASSERT_TRUE(NULL == strstr(stPW.acBuf, "L2 Recovery:"));

  /* 2. Add a redline (redline_rev > 0) before crash_recovery */
  memset(&stRl, 0, sizeof(stRl));
  stRl.i64BotID = 10;
  stRl.i64ConvID = 100;
  stRl.bForceReplace = DM_TRUE;
  stRl.ppcItems = apcRl;
  stRl.u32ItemCount = 1u;
  memset(&stRW, 0, sizeof(stRW));
  stRW.iPending = 1;
  ASSERT_EQ(bf_chat_redline_set(&stRl, on_redline_done, &stRW), DM_OK);
  pump_until(&stRW.iPending, 2000u);
  ASSERT_EQ(stRW.iRc, DM_OK);

  /* 3. kernel_fallback builds L1 skeleton, inherits meta + ws_bot_work_dir, keeps mode */
  memset(&stIn, 0, sizeof(stIn));
  stIn.i64BotID = 10;
  stIn.i64ConvID = 100;
  stIn.pcReasonOpt = "retire_timeout";
  stIn.pcModeOpt = "kernel_fallback";
  memset(&stHW, 0, sizeof(stHW));
  stHW.iPending = 1;
  ASSERT_EQ(bf_chat_handoff_trigger(&stIn, on_handoff_done, &stHW), DM_OK);
  pump_until(&stHW.iPending, 3000u);
  ASSERT_EQ(stHW.iRc, DM_OK);

  memset(&stPW, 0, sizeof(stPW));
  stPW.iPending = 1;
  ASSERT_EQ(bf_chat_handoff_peek_persisted(10, 100, on_peek_done, &stPW), DM_OK);
  pump_until(&stPW.iPending, 2000u);
  ASSERT_EQ(stPW.iRc, DM_OK);
  ASSERT_EQ(stPW.bPending, DM_TRUE);
  ASSERT_TRUE(DM_TRUE == is_valid_utf8(stPW.acBuf, strlen(stPW.acBuf)));
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, "[SESSION_HANDOFF mode=crash_recovery]"));
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, "[/SESSION_HANDOFF]"));
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, "L2 Recovery:"));
  ASSERT_TRUE(NULL == strstr(stPW.acBuf, "SECRET_BOT_MEM_DO_NOT_COPY_L1"));
  ASSERT_TRUE(NULL == strstr(stPW.acBuf, "Bot Memory"));
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, "#9001"));
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, "OwnActiveTask669"));
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, "#9002"));
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, "DelegatedReviewTask669"));
  ASSERT_TRUE(NULL == strstr(stPW.acBuf, "ClosedDoneTaskIgnore"));
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, "TAIL_MARKER_669_END"));
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, "HEAD_HUMAN_669_START"));
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, "DM_BOT_ANCHOR_LATEST"));
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, "/tmp/state_669.md"));
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, "docs/arch.md"));
  ASSERT_TRUE(NULL != strstr(stPW.acBuf, pcWorkDir));
  printf("  [PASS] TC-BF669-02 L1 crash_recovery skeleton + meta inherit + mode tag\n");
  return 0;
}

int main(void)
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acRealDir[BF_TEST_DB_PATH_CAP];
  char acDb[576];
  char acWorkDir[576];
  dm_fs_st stReal;
  bf_biz_workspace_hooks_st stWs;
  bf_biz_chat_hooks_st stHooks;
  bf_api_acp_hooks_st stAcp;
  dfx_cap_st stDfx;
  seed_job_st stSeed;
  size_t uLeaked = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  dm_log_set_console(0);
  ASSERT_EQ(bf_test_db_fixture_make_dir("bf668_669", acDir, sizeof(acDir)), DM_OK);
  memset(&stReal, 0, sizeof(stReal));
  if ((0 == dm_fs_realpath(NULL, &stReal, acDir, NULL)) && (NULL != stReal.ptr))
  {
    bf_str_copy(acRealDir, sizeof(acRealDir), (const char *)stReal.ptr);
  }
  else
  {
    bf_str_copy(acRealDir, sizeof(acRealDir), acDir);
  }
  dm_fs_req_cleanup(&stReal);
  {
    size_t uRLen = strlen(acRealDir);
    size_t uRI = 0u;
    for (uRI = 0u; uRI < uRLen; uRI++)
    {
      if ('\\' == acRealDir[uRI])
      {
        acRealDir[uRI] = '/';
      }
    }
    while ((uRLen > 1u) && ('/' == acRealDir[uRLen - 1u]) &&
           !((3u == uRLen) && (':' == acRealDir[1])))
    {
      acRealDir[--uRLen] = '\0';
    }
  }
  (void)snprintf(acDb, sizeof(acDb), "%s/chat.db", acDir);
  (void)snprintf(acWorkDir, sizeof(acWorkDir), "%s/ws_mgr_10_dir", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acWorkDir, 0755u), DM_OK);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(
      bf_svc_sync_init(&(bf_svc_sync_opt_st){.pcLocalDeviceID = "dev-local", .u32DebounceMs = 50u}),
      DM_OK);
  memset(&stWs, 0, sizeof(stWs));
  stWs.pcLocalDeviceID = "dev-local";
  stWs.pcLocalOs = dm_os_platform_tag();
  stWs.pcBackupDir = acDir;
  bf_ws_wire_default_hooks(&stWs);
  ASSERT_EQ(bf_biz_workspace_init(&stWs), DM_OK);
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "dev-local";
  bf_chat_wire_default_hooks(&stHooks);
  ASSERT_EQ(bf_biz_chat_init(&stHooks), DM_OK);
  memset(&stAcp, 0, sizeof(stAcp));
  stAcp.pcDataDir = acDir;
  ASSERT_EQ(bf_api_acp_init(&stAcp), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stDfx, 0, sizeof(stDfx));
  bf_dfx_log_set_sink(on_dfx_line, &stDfx);

  memset(&stSeed, 0, sizeof(stSeed));
  stSeed.iPending = 1;
  bf_str_copy(stSeed.acWorkDir, sizeof(stSeed.acWorkDir), acWorkDir);
  ASSERT_EQ(dm_db_submit(db_seed_fixture_db, db_seed_done, &stSeed), DM_OK);
  pump_until(&stSeed.iPending, 2000u);
  ASSERT_EQ(stSeed.iRc, DM_OK);
  bf_chat__cache_upsert(10, "bot-mgr-10", 1, "dev-local", 1, "codex");
  bf_chat__cache_upsert(11, "bot-dev-11", 1, "dev-local", 1, "codex");

  ASSERT_EQ(test_bf668_git_worktree_dedup_cache_and_epoch(acDir, acRealDir, &stDfx), 0);
  ASSERT_EQ(test_bf668_rules_sha256_and_cross_repo_preserve(acDir, acRealDir), 0);
  ASSERT_EQ(test_bf668_cache_eviction_preserves_pinned_slots(acDir, acRealDir), 0);
  ASSERT_EQ(test_bf669_retire_prompts_5_elements(), 0);
  ASSERT_EQ(test_bf669_kernel_fallback_l1_skeleton_and_mode_tag(acWorkDir), 0);

  bf_dfx_log_set_sink(NULL, NULL);
  bf_api_acp_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  pump_ms(30u);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    dm_mem_dump();
  }
  ASSERT_EQ(uLeaked, 0u);
  printf("ALL BF-668/669 L1 TESTS PASSED (leaked=0B)\n");
  return 0;
}
