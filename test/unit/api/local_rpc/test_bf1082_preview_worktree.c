/**
 ******************************************************************************
 * @file    test_bf1082_preview_worktree.c
 * @brief   BF-1082 CTest (0B leak):
 *          1. Verified linked git worktree preview PASS (abs + relative gitdir,
 *             direct API, local UI RPC, cross-peer _stage_blob with foreign
 *             numeric proj_id/bot_id/conv_id + cross-bot ws_bot_work_dir);
 *          2. Fail-closed REJECT: unlinked sibling dir, forged gitdir without
 *             bidirectional .git backlink, symlinked .git backlink, symlink
 *             inside worktree escaping out, symlinked gitdir file, ".." traversal,
 *             cross-project bot_uid DM_PERM, unknown UID DM_NOT_FOUND;
 *          3. conv_id-only remote proxy resolution (DB conv_id->proj_uid +
 *             Win11 D:/... fallback on explicit authed peer, dev-ghost 0-tx);
 *          4. Remote peer error propagation in bf__prev_w_on_stage_resp
 *             (exact error code + sanitized detail + empty-body errno fallback).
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
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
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

static uint32 g_u32TxCount = 0u;
static uint32 g_u32LastReqID = 0u;
static char g_acLastPeer[64];
static char g_acLastReq[2048];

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
    g_u32TxCount++;
    bf_str_copy(g_acLastPeer, sizeof(g_acLastPeer), pcPeerID);
    g_u32LastReqID = (u32PayLen >= 4u) ? get_u32_be(pu8Pay) : 0u;
    g_acLastReq[0] = '\0';
    if (NULL != pu8Json)
    {
      size_t uJsonLen = (size_t)((pu8Pay + u32PayLen) - pu8Json);
      if (uJsonLen >= sizeof(g_acLastReq))
        uJsonLen = sizeof(g_acLastReq) - 1u;
      memcpy(g_acLastReq, pu8Json, uJsonLen);
      g_acLastReq[uJsonLen] = '\0';
    }
  }
  return DM_OK;
}

static void inject_peer_resp(dm_in const char *pcPeer, dm_in uint32 u32ReqID, dm_in int iCode,
                             dm_in const char *pcJson)
{
  size_t uSrcL = strlen(pcPeer);
  size_t uDstL = strlen(g_stSync.acLocalDevID);
  size_t uJsonL = (NULL != pcJson) ? strlen(pcJson) : 0u;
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
    if (uJsonL > 0u)
      memcpy(pu8Pay + 10u + uSrcL + uDstL, pcJson, uJsonL);
    sync__rpc_on_frame(pcPeer, BF_SYNC_RPC_OP_RESP, 0u, pu8Pay, (uint32)uTotal);
    dm_free_tag(pu8Pay);
  }
}

static int make_symlink(dm_in const char *pcTarget, dm_in const char *pcLink)
{
  dm_fs_st stFs;
  int iRc = 0;
  memset(&stFs, 0, sizeof(stFs));
  iRc = dm_fs_symlink(NULL, &stFs, pcTarget, pcLink, 0, NULL);
  dm_fs_req_cleanup(&stFs);
  return iRc;
}

static int reinit_ws_and_chat(dm_in const char *pcBaseDir)
{
  bf_biz_workspace_fini();
  bf_biz_chat_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ(bf_biz_workspace_init(&(bf_biz_workspace_hooks_st){.pcLocalDeviceID = "dev-local",
                                                               .pcLocalOs = dm_os_platform_tag(),
                                                               .pcBackupDir = pcBaseDir}),
            DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);
  return 0;
}

static int test_worktree_security_and_cross_peer(dm_in const char *pcBaseDir)
{
  char acMainRepo[320], acWtAbs[320], acWtRel[320], acBotBRepo[320], acBotBWt[320];
  char acUnlinked[320], acForgedNoBack[320], acForgedSymBack[320], acSymGitdirTarget[320];
  char acOutside[320], acP1[512], acP2[512], acContent[512];
  char acFAbs[384], acFRel[384], acFBotBWt[384], acFUnlinked[384], acFForged[384];
  char acFSymBack[384], acFOutside[384], acFEscapeLink[384], acFSymGitdir[384], acFTrav[448];
  char acSql[4096], acReq[1024];
  bf_tool_preview_token_st stTok;
  rpc_cap_st stC;
  bool_t bSymBack = DM_FALSE, bSymGitdir = DM_FALSE, bSymEscape = DM_FALSE;

  (void)snprintf(acMainRepo, sizeof(acMainRepo), "%s/dao", pcBaseDir);
  (void)snprintf(acWtAbs, sizeof(acWtAbs), "%s/dao_wt_v6", pcBaseDir);
  (void)snprintf(acWtRel, sizeof(acWtRel), "%s/dao_wt_rel", pcBaseDir);
  (void)snprintf(acBotBRepo, sizeof(acBotBRepo), "%s/botb_repo", pcBaseDir);
  (void)snprintf(acBotBWt, sizeof(acBotBWt), "%s/botb_wt", pcBaseDir);
  (void)snprintf(acUnlinked, sizeof(acUnlinked), "%s/sibling_unlinked", pcBaseDir);
  (void)snprintf(acForgedNoBack, sizeof(acForgedNoBack), "%s/forged_noback", pcBaseDir);
  (void)snprintf(acForgedSymBack, sizeof(acForgedSymBack), "%s/forged_symback", pcBaseDir);
  (void)snprintf(acSymGitdirTarget, sizeof(acSymGitdirTarget), "%s/sym_gitdir_wt", pcBaseDir);
  (void)snprintf(acOutside, sizeof(acOutside), "%s/outside_secret", pcBaseDir);

  /* Build main repo + abs worktree + rel worktree + forged/symlinked entries */
  (void)snprintf(acP1, sizeof(acP1), "%s/.git/worktrees/wt_abs", acMainRepo);
  ASSERT_EQ(dm_fs_mkdir_p(acP1, 0755u), DM_OK);
  (void)snprintf(acP1, sizeof(acP1), "%s/.git/worktrees/wt_rel", acMainRepo);
  ASSERT_EQ(dm_fs_mkdir_p(acP1, 0755u), DM_OK);
  (void)snprintf(acP1, sizeof(acP1), "%s/.git/worktrees/forged_noback", acMainRepo);
  ASSERT_EQ(dm_fs_mkdir_p(acP1, 0755u), DM_OK);
  (void)snprintf(acP1, sizeof(acP1), "%s/.git/worktrees/forged_symback", acMainRepo);
  ASSERT_EQ(dm_fs_mkdir_p(acP1, 0755u), DM_OK);
  (void)snprintf(acP1, sizeof(acP1), "%s/.git/worktrees/sym_gitdir", acMainRepo);
  ASSERT_EQ(dm_fs_mkdir_p(acP1, 0755u), DM_OK);

  (void)snprintf(acP1, sizeof(acP1), "%s/.dao/ti", acWtAbs);
  ASSERT_EQ(dm_fs_mkdir_p(acP1, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acWtRel, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acUnlinked, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acForgedNoBack, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acForgedSymBack, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acSymGitdirTarget, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acOutside, 0755u), DM_OK);

  /* (a) Valid absolute worktree bidirectional link */
  (void)snprintf(acP1, sizeof(acP1), "%s/.git/worktrees/wt_abs/gitdir", acMainRepo);
  (void)snprintf(acContent, sizeof(acContent), "%s/.git\n", acWtAbs);
  ASSERT_EQ(dm_fs_write_atomic(acP1, acContent, strlen(acContent), 0600), DM_OK);
  (void)snprintf(acP1, sizeof(acP1), "%s/.git", acWtAbs);
  (void)snprintf(acContent, sizeof(acContent), "gitdir: %s/.git/worktrees/wt_abs\n", acMainRepo);
  ASSERT_EQ(dm_fs_write_atomic(acP1, acContent, strlen(acContent), 0600), DM_OK);

  /* (b) Valid relative worktree bidirectional link (git worktree.useRelativePaths) */
  (void)snprintf(acP1, sizeof(acP1), "%s/.git/worktrees/wt_rel/gitdir", acMainRepo);
  ASSERT_EQ(dm_fs_write_atomic(acP1, "../../../../dao_wt_rel/.git\n", 28u, 0600), DM_OK);
  (void)snprintf(acP1, sizeof(acP1), "%s/.git", acWtRel);
  ASSERT_EQ(dm_fs_write_atomic(acP1, "gitdir: ../dao/.git/worktrees/wt_rel\n", 37u, 0600), DM_OK);

  /* (c) Forged gitdir without .git backlink */
  (void)snprintf(acP1, sizeof(acP1), "%s/.git/worktrees/forged_noback/gitdir", acMainRepo);
  (void)snprintf(acContent, sizeof(acContent), "%s/.git\n", acForgedNoBack);
  ASSERT_EQ(dm_fs_write_atomic(acP1, acContent, strlen(acContent), 0600), DM_OK);

  /* (d) Forged worktree whose .git backlink is a symlink (must reject via lstat!) */
  (void)snprintf(acP1, sizeof(acP1), "%s/.git/worktrees/forged_symback/gitdir", acMainRepo);
  (void)snprintf(acContent, sizeof(acContent), "%s/.git\n", acForgedSymBack);
  ASSERT_EQ(dm_fs_write_atomic(acP1, acContent, strlen(acContent), 0600), DM_OK);
  (void)snprintf(acP1, sizeof(acP1), "%s/real_backlink.txt", acOutside);
  (void)snprintf(acContent, sizeof(acContent), "gitdir: %s/.git/worktrees/forged_symback\n",
                 acMainRepo);
  ASSERT_EQ(dm_fs_write_atomic(acP1, acContent, strlen(acContent), 0600), DM_OK);
  (void)snprintf(acP2, sizeof(acP2), "%s/.git", acForgedSymBack);
  bSymBack = (0 == make_symlink(acP1, acP2)) ? DM_TRUE : DM_FALSE;
#ifndef _WIN32
  ASSERT_TRUE(DM_TRUE == bSymBack);
#endif

  /* (e) Symlinked gitdir file inside .git/worktrees/sym_gitdir/gitdir (must reject!) */
  (void)snprintf(acP1, sizeof(acP1), "%s/real_gitdir.txt", acOutside);
  (void)snprintf(acContent, sizeof(acContent), "%s/.git\n", acSymGitdirTarget);
  ASSERT_EQ(dm_fs_write_atomic(acP1, acContent, strlen(acContent), 0600), DM_OK);
  (void)snprintf(acP2, sizeof(acP2), "%s/.git/worktrees/sym_gitdir/gitdir", acMainRepo);
  bSymGitdir = (0 == make_symlink(acP1, acP2)) ? DM_TRUE : DM_FALSE;
#ifndef _WIN32
  ASSERT_TRUE(DM_TRUE == bSymGitdir);
#endif
  (void)snprintf(acP1, sizeof(acP1), "%s/.git", acSymGitdirTarget);
  (void)snprintf(acContent, sizeof(acContent), "gitdir: %s/.git/worktrees/sym_gitdir\n",
                 acMainRepo);
  ASSERT_EQ(dm_fs_write_atomic(acP1, acContent, strlen(acContent), 0600), DM_OK);

  /* (f) Bot-B's repo + linked worktree in same project */
  (void)snprintf(acP1, sizeof(acP1), "%s/.git/worktrees/botb_wt", acBotBRepo);
  ASSERT_EQ(dm_fs_mkdir_p(acP1, 0755u), DM_OK);
  ASSERT_EQ(dm_fs_mkdir_p(acBotBWt, 0755u), DM_OK);
  (void)snprintf(acP1, sizeof(acP1), "%s/.git/worktrees/botb_wt/gitdir", acBotBRepo);
  (void)snprintf(acContent, sizeof(acContent), "%s/.git\n", acBotBWt);
  ASSERT_EQ(dm_fs_write_atomic(acP1, acContent, strlen(acContent), 0600), DM_OK);
  (void)snprintf(acP1, sizeof(acP1), "%s/.git", acBotBWt);
  (void)snprintf(acContent, sizeof(acContent), "gitdir: %s/.git/worktrees/botb_wt\n", acBotBRepo);
  ASSERT_EQ(dm_fs_write_atomic(acP1, acContent, strlen(acContent), 0600), DM_OK);

  /* Materialize target files + escaping symlink inside valid worktree */
  (void)snprintf(acFAbs, sizeof(acFAbs), "%s/.dao/ti/v5_v6_beeswarm_four_tier_whiteboard.md",
                 acWtAbs);
  (void)snprintf(acFRel, sizeof(acFRel), "%s/rel_doc.md", acWtRel);
  (void)snprintf(acFBotBWt, sizeof(acFBotBWt), "%s/botb_report.md", acBotBWt);
  (void)snprintf(acFUnlinked, sizeof(acFUnlinked), "%s/unlinked.md", acUnlinked);
  (void)snprintf(acFForged, sizeof(acFForged), "%s/forged.md", acForgedNoBack);
  (void)snprintf(acFSymBack, sizeof(acFSymBack), "%s/symback.md", acForgedSymBack);
  (void)snprintf(acFSymGitdir, sizeof(acFSymGitdir), "%s/symgitdir.md", acSymGitdirTarget);
  (void)snprintf(acFOutside, sizeof(acFOutside), "%s/secret.txt", acOutside);
  (void)snprintf(acFEscapeLink, sizeof(acFEscapeLink), "%s/escape_link.txt", acWtAbs);
  (void)snprintf(acFTrav, sizeof(acFTrav), "%s/../outside_secret/secret.txt", acWtAbs);

  ASSERT_EQ(dm_fs_write_atomic(acFAbs, "# Whiteboard\n", 13u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFRel, "# Relative WT\n", 14u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFBotBWt, "# BotB WT\n", 10u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFUnlinked, "no", 2u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFForged, "no", 2u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFSymBack, "no", 2u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFSymGitdir, "no", 2u, 0600), DM_OK);
  ASSERT_EQ(dm_fs_write_atomic(acFOutside, "secret", 6u, 0600), DM_OK);
  bSymEscape = (0 == make_symlink(acFOutside, acFEscapeLink)) ? DM_TRUE : DM_FALSE;
#ifndef _WIN32
  ASSERT_TRUE(DM_TRUE == bSymEscape);
#endif

  /* Direct API bf_biz_tool_file_preview_token_issue checks */
  ASSERT_EQ(bf_biz_tool_file_preview_token_issue(acMainRepo, 43430, acFAbs, 1000, &stTok), DM_OK);
  ASSERT_EQ(bf_biz_tool_file_preview_token_issue(acMainRepo, 43430, acFRel, 1000, &stTok), DM_OK);
  ASSERT_EQ(bf_biz_tool_file_preview_token_issue(acMainRepo, 43430, acFUnlinked, 1000, &stTok),
            BF_TOOL_E_PATH_ESCAPE);
  ASSERT_EQ(bf_biz_tool_file_preview_token_issue(acMainRepo, 43430, acFForged, 1000, &stTok),
            BF_TOOL_E_PATH_ESCAPE);
  if (DM_TRUE == bSymBack)
    ASSERT_EQ(bf_biz_tool_file_preview_token_issue(acMainRepo, 43430, acFSymBack, 1000, &stTok),
              BF_TOOL_E_PATH_ESCAPE);
  if (DM_TRUE == bSymGitdir)
    ASSERT_EQ(bf_biz_tool_file_preview_token_issue(acMainRepo, 43430, acFSymGitdir, 1000, &stTok),
              BF_TOOL_E_PATH_ESCAPE);
  if (DM_TRUE == bSymEscape)
    ASSERT_EQ(bf_biz_tool_file_preview_token_issue(acMainRepo, 43430, acFEscapeLink, 1000, &stTok),
              BF_TOOL_E_PATH_ESCAPE);
  ASSERT_EQ(bf_biz_tool_file_preview_token_issue(acMainRepo, 43430, acFTrav, 1000, &stTok),
            BF_TOOL_E_PATH_ESCAPE);

  /* Seed DB: proj 43430 (proj-1082) -> acMainRepo; bot-a (88401, no custom dir) & bot-b (88402 ->
   * acBotBRepo); decoy proj 6 (proj-other) + bot-other (127). */
  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_proj(id,proj_uid,name,created_ms,updated_ms) "
      "VALUES(6,'proj-other','Other',1000,1000),(43430,'proj-1082','DaoProj',1000,1000);"
      "INSERT INTO dev_proj_workspace(proj_uid,device_id,local_work_dir,updated_ms) "
      "VALUES('proj-other','dev-local','%s',1000),('proj-1082','dev-local','%s',1000);"
      "INSERT INTO chat_bot(id,bot_uid,proj_id,name,exec_device_id,created_ms,updated_ms) "
      "VALUES(127,'bot-other',6,'OtherBot','dev-local',1000,1000),"
      "(88401,'bot-a',43430,'BotA','dev-local',1000,1000),"
      "(88402,'bot-b',43430,'BotB','dev-local',1000,1000);"
      "INSERT INTO ws_bot_work_dir(bot_uid,device_id,local_work_dir,updated_ms) "
      "VALUES('bot-b','dev-local','%s',1000);"
      "INSERT INTO chat_conv(id,conv_uid,proj_id,kind,title,created_ms,updated_ms) "
      "VALUES(777,'conv-1082',43430,'dm_human','DaoConv',1000,1000);",
      acUnlinked, acMainRepo, acBotBRepo);
  ASSERT_EQ(exec_sql_sync(acSql), DM_OK);
  ASSERT_EQ(reinit_ws_and_chat(pcBaseDir), 0);

  /* Local UI RPC PASS on abs & rel linked worktrees */
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":43430,\"file_path\":\"%s\"}", acFAbs);
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), DM_OK);
  (void)snprintf(acReq, sizeof(acReq), "{\"proj_id\":43430,\"file_path\":\"%s\"}", acFRel);
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), DM_OK);

  /* Cross-peer _stage_blob PASS: foreign numeric proj_id=6, bot_id=127, conv_id=999999,
   * sender passed bot_uid='bot-a' while file lives in bot-b's ws_bot_work_dir linked worktree! */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"_stage_blob\":true,\"proj_id\":6,\"bot_id\":127,\"conv_id\":999999,"
                 "\"proj_uid\":\"proj-1082\",\"bot_uid\":\"bot-a\",\"file_path\":\"%s\"}",
                 acFBotBWt);
  ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), DM_OK);
  ASSERT_TRUE(NULL != strstr(stC.acJson, "\"staged\":true"));

  /* Also PASS on main project linked worktree via _stage_blob with foreign conv_id=999999 */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"_stage_blob\":true,\"proj_id\":6,\"conv_id\":999999,"
                 "\"proj_uid\":\"proj-1082\",\"file_path\":\"%s\"}",
                 acFAbs);
  ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), DM_OK);

  /* Preserved security refusals on _stage_blob: cross-project bot_uid -> DM_PERM; unknown ->
   * DM_NOT_FOUND; forged/unlinked/escape -> BF_TOOL_E_PATH_ESCAPE with non-empty message */
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"_stage_blob\":true,\"proj_uid\":\"proj-1082\",\"bot_uid\":\"bot-other\","
                 "\"file_path\":\"%s\"}",
                 acFAbs);
  ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), DM_PERM);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"_stage_blob\":true,\"proj_uid\":\"proj-1082\",\"bot_uid\":\"bot-missing\","
                 "\"file_path\":\"%s\"}",
                 acFAbs);
  ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), DM_NOT_FOUND);

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"_stage_blob\":true,\"proj_uid\":\"proj-1082\",\"file_path\":\"%s\"}",
                 acFForged);
  ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);
  ASSERT_TRUE(NULL != strstr(stC.acJson, "path outside authorized workspace roots"));

  if (DM_TRUE == bSymEscape)
  {
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"_stage_blob\":true,\"proj_uid\":\"proj-1082\",\"file_path\":\"%s\"}",
                   acFEscapeLink);
    ASSERT_EQ(call_5696(DM_ROLE_PEER, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);
  }
  return 0;
}

static int test_conv_only_proxy_and_remote_err_prop(void)
{
  rpc_cap_st stC;
  const char *pcWinPath = "D:/aaa_qmq/dao_wt_v6/.dao/ti/v5_v6_beeswarm_four_tier_whiteboard.md";
  char acReq[512];

  /* (3a) conv_id-only request targeting authed peer dev-win11 resolves conv_id->proj_uid via local
   * DB and proxies even though MacPC local check returns BF_TOOL_E_PATH_ESCAPE on D:/... */
  g_u32TxCount = 0u;
  g_u32LastReqID = 0u;
  g_acLastReq[0] = '\0';
  memset(&stC, 0, sizeof(stC));
  stC.iPending = 1;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":777,\"device_id\":\"dev-win11\",\"file_path\":\"%s\"}", pcWinPath);
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, acReq,
                                            strlen(acReq), on_rpc, &stC),
            DM_OK);
  {
    uint64 u64End = (uint64)bf_now_mono_ms() + 3000u;
    while ((0u == g_u32TxCount) && ((uint64)bf_now_mono_ms() < u64End))
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
      dm_sleep(2u);
    }
  }
  ASSERT_EQ(g_u32TxCount, 1u);
  ASSERT_EQ(strcmp(g_acLastPeer, "dev-win11"), 0);
  ASSERT_TRUE(NULL != strstr(g_acLastReq, "\"proj_uid\":\"proj-1082\""));
  ASSERT_TRUE(0u != g_u32LastReqID);

  /* (4a) Inject remote BF_TOOL_E_PATH_ESCAPE with control chars -> exact code + sanitized detail */
  inject_peer_resp("dev-win11", g_u32LastReqID, BF_TOOL_E_PATH_ESCAPE,
                   "{\"ok\":false,\"error\":{\"code\":-206002,\"name\":\"BF_TOOL_E_PATH_ESCAPE\","
                   "\"message\":\"path outside\\nauthorized\\tworkspace roots\"}}");
  ASSERT_EQ(stC.iPending, 0);
  ASSERT_EQ(stC.iRc, BF_TOOL_E_PATH_ESCAPE);
  ASSERT_TRUE(NULL != strstr(stC.acJson,
                             "remote peer preview stage failed (BF_TOOL_E_PATH_ESCAPE: path "
                             "outside authorized workspace roots)"));

  /* (4b) Inject remote DM_NOT_FOUND with structured error JSON */
  g_u32TxCount = 0u;
  g_u32LastReqID = 0u;
  memset(&stC, 0, sizeof(stC));
  stC.iPending = 1;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"proj_id\":43430,\"device_id\":\"dev-win11\",\"file_path\":\"%s\"}", pcWinPath);
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, acReq,
                                            strlen(acReq), on_rpc, &stC),
            DM_OK);
  ASSERT_EQ(g_u32TxCount, 1u);
  {
    char acErrJson[256];
    (void)snprintf(acErrJson, sizeof(acErrJson),
                   "{\"ok\":false,\"error\":{\"code\":%d,\"name\":\"DM_NOT_FOUND\","
                   "\"message\":\"file not found\"}}",
                   (int)DM_NOT_FOUND);
    inject_peer_resp("dev-win11", g_u32LastReqID, DM_NOT_FOUND, acErrJson);
  }
  ASSERT_EQ(stC.iPending, 0);
  ASSERT_EQ(stC.iRc, DM_NOT_FOUND);
  ASSERT_TRUE(NULL != strstr(stC.acJson, "remote peer preview stage failed (DM_NOT_FOUND: file not "
                                         "found)"));

  /* (4c) Inject remote DM_OK with JSON error payload (missing sha256) */
  g_u32TxCount = 0u;
  g_u32LastReqID = 0u;
  memset(&stC, 0, sizeof(stC));
  stC.iPending = 1;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, acReq,
                                            strlen(acReq), on_rpc, &stC),
            DM_OK);
  ASSERT_EQ(g_u32TxCount, 1u);
  {
    char acErrJson[256];
    (void)snprintf(acErrJson, sizeof(acErrJson),
                   "{\"ok\":false,\"error\":{\"code\":%d,\"name\":\"BF_TOOL_E_PATH_ESCAPE\","
                   "\"message\":\"outside worktree\"}}",
                   (int)BF_TOOL_E_PATH_ESCAPE);
    inject_peer_resp("dev-win11", g_u32LastReqID, DM_OK, acErrJson);
  }
  ASSERT_EQ(stC.iPending, 0);
  ASSERT_EQ(stC.iRc, BF_TOOL_E_PATH_ESCAPE);
  ASSERT_TRUE(NULL !=
              strstr(stC.acJson,
                     "remote peer preview stage failed (BF_TOOL_E_PATH_ESCAPE: outside worktree)"));

  /* (4d) Inject remote DM_PERM where name==message -> deduplicated (DM_PERM), not (DM_PERM:
   * DM_PERM) */
  g_u32TxCount = 0u;
  g_u32LastReqID = 0u;
  memset(&stC, 0, sizeof(stC));
  stC.iPending = 1;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, acReq,
                                            strlen(acReq), on_rpc, &stC),
            DM_OK);
  ASSERT_EQ(g_u32TxCount, 1u);
  {
    char acErrJson[256];
    (void)snprintf(acErrJson, sizeof(acErrJson),
                   "{\"ok\":false,\"error\":{\"code\":%d,\"name\":\"DM_PERM\","
                   "\"message\":\"DM_PERM\"}}",
                   (int)DM_PERM);
    inject_peer_resp("dev-win11", g_u32LastReqID, DM_PERM, acErrJson);
  }
  ASSERT_EQ(stC.iPending, 0);
  ASSERT_EQ(stC.iRc, DM_PERM);
  ASSERT_TRUE(NULL != strstr(stC.acJson, "remote peer preview stage failed (DM_PERM)"));
  ASSERT_TRUE(NULL == strstr(stC.acJson, "DM_PERM: DM_PERM"));

  /* (4e) Inject remote DM_PERM with empty body -> concise errno fallback */
  g_u32TxCount = 0u;
  g_u32LastReqID = 0u;
  memset(&stC, 0, sizeof(stC));
  stC.iPending = 1;
  ASSERT_EQ(bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_FILE_PREVIEW_TOKEN, acReq,
                                            strlen(acReq), on_rpc, &stC),
            DM_OK);
  ASSERT_EQ(g_u32TxCount, 1u);
  inject_peer_resp("dev-win11", g_u32LastReqID, DM_PERM, "");
  ASSERT_EQ(stC.iPending, 0);
  ASSERT_EQ(stC.iRc, DM_PERM);
  ASSERT_TRUE(NULL != strstr(stC.acJson, "remote peer preview stage failed (DM_PERM)"));

  /* (3b) dev-ghost fail-closed: 0 tx, exact BF_TOOL_E_PATH_ESCAPE + concise message */
  g_u32TxCount = 0u;
  (void)snprintf(acReq, sizeof(acReq),
                 "{\"conv_id\":777,\"device_id\":\"dev-ghost\",\"file_path\":\"%s\"}", pcWinPath);
  ASSERT_EQ(call_5696(DM_ROLE_UI, acReq, &stC), BF_TOOL_E_PATH_ESCAPE);
  ASSERT_EQ(g_u32TxCount, 0u);
  ASSERT_TRUE(NULL != strstr(stC.acJson, "path outside authorized workspace roots"));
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
  uint16 u16Port = (uint16)(39400u + ((unsigned)dm_os_getpid() % 1000u));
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
  (void)snprintf(acDir, sizeof(acDir), "%s/bf1082_wt_%u", acTmp, (unsigned)dm_os_getpid());
  (void)dm_fs_rm_rf(acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0755u), DM_OK);
  (void)snprintf(acDb, sizeof(acDb), "%s/bf1082.db", acDir);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ(bf_svc_sec_init(NULL), DM_OK);
  memset(&stBlob, 0, sizeof(stBlob));
  stBlob.pcDataDir = acDir;
  ASSERT_EQ(bf_svc_blob_init(&stBlob), DM_OK);
  memset(&stSync, 0, sizeof(stSync));
  stSync.pcLocalDeviceID = "dev-local";
  ASSERT_EQ(bf_svc_sync_init(&stSync), DM_OK);
  bf_svc_sync_set_epoch(1u, DM_TRUE);
  bf_svc_sync_set_primary("dev-local");
  ASSERT_EQ(bf_svc_sync_transport_start(0u, NULL), DM_OK);
  memset(&stCl, 0, sizeof(stCl));
  stCl.pcLocalDeviceID = "dev-local";
  stCl.pcLocalName = "MacPrimary";
  ASSERT_EQ(bf_biz_cluster_init(&stCl), DM_OK);
  g_stCluster.stStatus.eRole = BF_CROLE_PRIMARY;
  ASSERT_EQ(bf_biz_workspace_init(&(bf_biz_workspace_hooks_st){.pcLocalDeviceID = "dev-local",
                                                               .pcLocalOs = dm_os_platform_tag(),
                                                               .pcBackupDir = acDir}),
            DM_OK);
  ASSERT_EQ(bf_biz_chat_init(NULL), DM_OK);
  memset(&stTool, 0, sizeof(stTool));
  stTool.pcDataDir = acDir;
  ASSERT_EQ(bf_biz_tool_init(&stTool), DM_OK);
  memset(&stRpc, 0, sizeof(stRpc));
  stRpc.pcLocalDeviceID = "dev-local";
  stRpc.pcDataDir = acDir;
  stRpc.u16HttpPort = u16Port;
  ASSERT_EQ(bf_api_local_rpc_init(&stRpc), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ(sync_peer_register("dev-win11", NULL, DM_TRUE, mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-win11", DM_TRUE);

  ASSERT_EQ(test_worktree_security_and_cross_peer(acDir), 0);
  ASSERT_EQ(test_conv_only_proxy_and_remote_err_prop(), 0);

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
  printf("ALL BF-1082 WORKTREE & REMOTE ERROR PREVIEW TESTS PASSED (leaked=0B)\n");
  return 0;
}
