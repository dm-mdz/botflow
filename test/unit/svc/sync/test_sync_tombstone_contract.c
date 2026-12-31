/**
 ******************************************************************************
 * @file    test_sync_tombstone_contract.c
 * @brief   AGENTS.md §8.3 参数化跨端同步删除契约单测（P1-5 / GAP-SEC-03）：
 *          初始化全部真实业务模块（0 伪造桩，覆盖全仓 25 同步实体），动态遍历全部
 *          14 个可删实体（pfDelete != NULL），逐一端到端实测：
 *          1) 双库种子写入与 pfSerialize/pfDigest 存活校验；
 *          2) Node A op="del" 删除 -> DB 行清除 + sync_tombstone 持久化 + hash 清除；
 *          3) Node A 重放滞后 op="put" -> 墓碑拦截拒收、0 幽灵复活；
 *          4) Node A sync_oplog_pull_db 吐出 del 墓碑 -> 离线 Node B 回放删行、
 *             落墓碑、拒收旧 put，且双节点 pfDigest SHA-256 严格收敛一致；
 *          5) 零内存泄漏（dm_mem_leaked_bytes() == 0）。
 ******************************************************************************
 */

#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/task/bf_biz_task.h"
#include "biz/voice/bf_biz_voice_asr.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sec/bf_svc_sec.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/usage/bf_svc_usage.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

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

#define BF_TOMB_EXPECT_TOTAL 26u
#define BF_TOMB_EXPECT_DELETABLE 15u

typedef struct bf_tomb_spec
{
  const char *pcEntityType;
  const char *pcUid;
  const char *pcSeedPayloadJson;
} bf_tomb_spec_st;

/*
 * Seed order = FK topological order (parents first: proj -> role/group -> bot -> conv -> msg,
 * task_batch -> task/task_decision/task_schedule/task_pause + independent dev_node/acct_asset/
 * sec_vault_item). Contract deletion iterates in REVERSE order (leaves first, proj last) so
 * parent FKs stay live while testing every child entity!
 */
static const bf_tomb_spec_st s_astSpecs[BF_TOMB_EXPECT_DELETABLE] = {
    {"proj", "proj_tomb_1",
     "{\"proj_uid\":\"proj_tomb_1\",\"name\":\"TombProj\",\"stage\":\"S4\","
     "\"description\":\"contract\",\"stages_json\":\"[]\",\"created_ms\":1796800001000,"
     "\"updated_ms\":1796800001000}"},
    {"role", "role_tomb_1",
     "{\"role_uid\":\"role_tomb_1\",\"proj_uid\":\"proj_tomb_1\",\"name\":\"TombRole\","
     "\"role_prompt\":\"audit\",\"created_ms\":1796800002000,\"updated_ms\":1796800002000}"},
    {"group", "group_tomb_1",
     "{\"group_uid\":\"group_tomb_1\",\"proj_uid\":\"proj_tomb_1\",\"name\":\"TombGroup\","
     "\"collapsed\":0,\"sort_order\":1,\"created_ms\":1796800003000,"
     "\"updated_ms\":1796800003000}"},
    {"bot", "bot_tomb_1",
     "{\"bot_uid\":\"bot_tomb_1\",\"proj_uid\":\"proj_tomb_1\",\"role_uid\":\"role_tomb_1\","
     "\"group_uid\":\"group_tomb_1\",\"name\":\"TombBot\",\"harness_vendor\":\"codex\","
     "\"model\":\"gpt-5\",\"exec_device_id\":\"dev_tomb_pri\",\"bind_epoch\":1,"
     "\"created_ms\":1796800004000,\"updated_ms\":1796800004000}"},
    {"conv", "conv_tomb_1",
     "{\"conv_uid\":\"conv_tomb_1\",\"proj_uid\":\"proj_tomb_1\",\"kind\":\"group\","
     "\"title\":\"TombConv\",\"group_uid\":\"group_tomb_1\",\"pinned\":0,\"dissolved\":0,"
     "\"last_seq\":1,\"created_ms\":1796800005000,\"updated_ms\":1796800005000}"},
    {"msg", "msg_tomb_1",
     "{\"msg_uid\":\"msg_tomb_1\",\"conv_uid\":\"conv_tomb_1\",\"conv_seq\":1,"
     "\"sender_type\":\"human\",\"msg_kind\":\"text\",\"body_text\":\"hello tombstone\","
     "\"card_json\":\"{}\",\"attachments_json\":\"[]\",\"queue_state\":\"SENT\","
     "\"status\":\"done\",\"origin_device_id\":\"dev_tomb_pri\","
     "\"created_ms\":1796800006000,\"updated_ms\":1796800006000}"},
    {"task_batch", "batch_tomb_1",
     "{\"batch_uid\":\"batch_tomb_1\",\"proj_uid\":\"proj_tomb_1\",\"title\":\"TombBatch\","
     "\"status\":\"OPEN\",\"created_ms\":1796800007000,\"updated_ms\":1796800007000}"},
    {"task", "task_tomb_1",
     "{\"task_uid\":\"task_tomb_1\",\"proj_uid\":\"proj_tomb_1\",\"batch_uid\":\"batch_tomb_1\","
     "\"assignee_bot_uid\":\"bot_tomb_1\",\"stage\":\"S4\",\"title\":\"TombTask\","
     "\"description\":\"d\",\"accept_criteria\":\"a\",\"status\":\"TODO\",\"progress_pct\":0,"
     "\"created_ms\":1796800008000,\"updated_ms\":1796800008000}"},
    {"task_decision", "dec_tomb_1",
     "{\"decision_uid\":\"dec_tomb_1\",\"proj_uid\":\"proj_tomb_1\",\"conv_uid\":\"conv_tomb_1\","
     "\"bot_uid\":\"bot_tomb_1\",\"title\":\"TombDec\",\"context_text\":\"ctx\","
     "\"options_json\":\"[\\\"A\\\",\\\"B\\\"]\",\"required\":1,\"status\":\"PENDING\","
     "\"created_ms\":1796800009000,\"updated_ms\":1796800009000}"},
    {"task_schedule", "sched_tomb_1",
     "{\"sched_uid\":\"sched_tomb_1\",\"proj_uid\":\"proj_tomb_1\",\"bot_uid\":\"bot_tomb_1\","
     "\"expr\":\"0 * * * *\",\"prompt\":\"tick\",\"enabled\":1,\"last_run_ms\":0,"
     "\"next_run_ms\":1796803600000,\"skip_count\":0,\"created_ms\":1796800010000,"
     "\"updated_ms\":1796800010000}"},
    {"task_pause", "proj:proj_tomb_1",
     "{\"scope_type\":\"proj\",\"scope_id\":\"proj_tomb_1\",\"scope_uid\":\"proj_tomb_1\","
     "\"proj_uid\":\"proj_tomb_1\",\"reason\":\"pause_test\",\"paused_ms\":1796800011000}"},
    {"dev_node", "dev_tomb_ghost",
     "{\"device_id\":\"dev_tomb_ghost\",\"name\":\"GhostWin\",\"os\":\"windows\","
     "\"device_form_factor\":\"desktop\",\"role_tier\":20,\"is_metered\":0,\"online\":0,"
     "\"harnesses_json\":\"[]\",\"last_sync_seq\":1,\"updated_ms\":1796800012000}"},
    {"acct_asset", "skill:tomb_skill_1",
     "{\"kind\":\"skill\",\"name\":\"tomb_skill_1\",\"source\":\"local\","
     "\"spec_json\":\"{}\",\"updated_ms\":1796800013000}"},
    {"sec_vault_item", "vault_tomb_1",
     "{\"ref_id\":\"vault_tomb_1\",\"scope\":\"test.scope\",\"username\":\"u1\","
     "\"note\":\"n1\",\"owner_device_id\":\"dev_tomb_pri\",\"secret_kind\":\"credential\","
     "\"meta_json\":\"{}\",\"updated_ms\":1796800014000}"},
    {"proj_groups", "default",
     "{\"doc_key\":\"default\",\"groups\":[{\"id\":\"pg_tomb\",\"name\":\"TombGrp\","
     "\"proj_uids\":[\"proj_tomb_1\"],\"collapsed\":false,\"sort_order\":0}],"
     "\"updated_ms\":1796800015000}"},
};

typedef struct bf_tomb_job_wrap
{
  int iPending;
  int iRc;
  dm_db_job_fn pfInner;
  void *pvArg;
} bf_tomb_job_wrap_st;

static int tomb__wrap_fn(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_tomb_job_wrap_st *pstW = (bf_tomb_job_wrap_st *)pvUser;
  return pstW->pfInner(pstDb, pstW->pvArg);
}

static void tomb__wrap_done(dm_in int iRc, dm_io void *pvUser)
{
  bf_tomb_job_wrap_st *pstW = (bf_tomb_job_wrap_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

static void tomb__drain_loop(void)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < 64u; u32I++)
  {
    if (0 == dm_run(dm_default_loop(), DM_RUN_NOWAIT))
    {
      break;
    }
    dm_sleep(2u);
  }
}

static int tomb__run_db(dm_in dm_db_job_fn pfJob, dm_io void *pvArg)
{
  bf_tomb_job_wrap_st stW;
  uint64 u64End = (uint64)bf_now_mono_ms() + 10000u;

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  stW.pfInner = pfJob;
  stW.pvArg = pvArg;
  if (DM_OK != dm_db_submit(tomb__wrap_fn, tomb__wrap_done, &stW))
  {
    return DM_FAILD;
  }
  while ((0 != stW.iPending) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    if (0 != stW.iPending)
    {
      dm_sleep(1u);
    }
  }
  return (0 == stW.iPending) ? stW.iRc : DM_TIMEOUT;
}

static int tomb__init_stack(dm_in const char *pcDataDir, dm_in const char *pcDbPath,
                            dm_in const char *pcDevID)
{
  bf_svc_sync_opt_st stSyncOpt;
  bf_svc_sec_hooks_st stSecHooks;
  bf_biz_cluster_opt_st stClOpt;

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = pcDevID;
  stSyncOpt.u32DebounceMs = 50u;
  memset(&stSecHooks, 0, sizeof(stSecHooks));
  stSecHooks.pcDataDir = pcDataDir;
  stSecHooks.bIsolatedSecrets = DM_TRUE;
  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = pcDevID;
  stClOpt.pcLocalName = pcDevID;
  stClOpt.pcLocalOs = "windows";
  stClOpt.pcLocalFormFactor = "desktop";
  stClOpt.u32LocalRoleTier = BF_ROLE_TIER_WORKSTATION;

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  bf_svc_sync_set_epoch(10u, DM_TRUE);
  bf_svc_sync_set_primary("dev_tomb_pri");
  CHECK(DM_OK == bf_svc_sec_init(&stSecHooks));
  bf_svc_sec_set_local_device_id(pcDevID);
  CHECK(DM_OK == bf_svc_usage_init(NULL));
  CHECK(DM_OK == bf_biz_workspace_init(NULL));
  CHECK(DM_OK == bf_biz_chat_init(NULL));
  CHECK(DM_OK == bf_biz_task_init(NULL));
  CHECK(DM_OK == bf_biz_cluster_init(&stClOpt));
  bf_cluster_wire_usage_sync();
  CHECK(DM_OK == bf_biz_voice_init(pcDataDir));
  dm_set_init_phase(DM_FALSE);
  return 0;
}

static void tomb__fini_stack(void)
{
  bf_biz_voice_fini();
  bf_biz_cluster_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_usage_fini();
  bf_svc_sec_fini();
  bf_svc_sync_fini();
  bf_svc_sched_fini();
  tomb__drain_loop();
  dm_db_close();
}

static int tomb__verify_registry_completeness(void)
{
  uint32 u32Total = 0u;
  uint32 u32Del = 0u;
  uint32 u32I = 0u;
  uint32 u32J = 0u;

  for (u32I = 0u; u32I < BF_SYNC_ENTITY_MAX; u32I++)
  {
    const bf__sync_entity_st *pstE = &g_stSync.astEntities[u32I];
    if (DM_FALSE == pstE->bUsed)
    {
      continue;
    }
    u32Total++;
    if (NULL != pstE->stReg.pfDelete)
    {
      bool_t bFound = DM_FALSE;
      u32Del++;
      for (u32J = 0u; u32J < BF_TOMB_EXPECT_DELETABLE; u32J++)
      {
        if (0 == strcmp(s_astSpecs[u32J].pcEntityType, pstE->acType))
        {
          bFound = DM_TRUE;
          break;
        }
      }
      if (DM_FALSE == bFound)
      {
        (void)fprintf(stderr, "[FAIL] Deletable entity '%s' missing from contract table!\n",
                      pstE->acType);
        return 1;
      }
    }
  }
  CHECK(BF_TOMB_EXPECT_TOTAL == u32Total);
  CHECK(BF_TOMB_EXPECT_DELETABLE == u32Del);
  return 0;
}

typedef struct bf_tomb_seed_ctx
{
  char *apcSavedJson[BF_TOMB_EXPECT_DELETABLE];
  char aacInitSha[BF_TOMB_EXPECT_DELETABLE][65];
} bf_tomb_seed_ctx_st;

static int tomb__job_seed_all(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_tomb_seed_ctx_st *pstS = (bf_tomb_seed_ctx_st *)pvUser;
  uint32 u32I = 0u;
  char acFrame[2048];

  for (u32I = 0u; u32I < BF_TOMB_EXPECT_DELETABLE; u32I++)
  {
    const bf_tomb_spec_st *pstSp = &s_astSpecs[u32I];
    bf__sync_entity_st *pstEnt = sync__find_entity(pstSp->pcEntityType);
    bf_sync_digest_st stDig;
    char *pcSer = NULL;
    int iN = 0;

    CHECK((NULL != pstEnt) && (NULL != pstEnt->stReg.pfSerialize) &&
          (NULL != pstEnt->stReg.pfDelete) && (NULL != pstEnt->stReg.pfDigest));
    iN = snprintf(acFrame, sizeof(acFrame),
                  "{\"type\":\"delta\",\"epoch\":10,\"seq\":%u,\"items\":["
                  "{\"entity_type\":\"%s\",\"uid\":\"%s\",\"op\":\"put\","
                  "\"deleted_ms\":0,\"payload\":%s}]}",
                  (unsigned)(u32I + 1u), pstSp->pcEntityType, pstSp->pcUid,
                  pstSp->pcSeedPayloadJson);
    CHECK((iN > 0) && ((size_t)iN < sizeof(acFrame)));
    CHECK(DM_OK == sync_apply_delta_frame(pstDb, "dev_tomb_pri", acFrame, (size_t)iN));
    CHECK(DM_OK == pstEnt->stReg.pfSerialize(pstDb, pstSp->pcUid, &pcSer, pstEnt->stReg.pvCtx));
    CHECK(NULL != pcSer);
    memset(&stDig, 0, sizeof(stDig));
    CHECK(DM_OK == pstEnt->stReg.pfDigest(pstDb, &stDig, pstEnt->stReg.pvCtx));
    CHECK((NULL != stDig.pcLiveUidsJson) && (NULL != strstr(stDig.pcLiveUidsJson, pstSp->pcUid)));
    if (NULL != pstS)
    {
      pstS->apcSavedJson[u32I] = pcSer;
      bf_str_copy(pstS->aacInitSha[u32I], sizeof(pstS->aacInitSha[u32I]), stDig.acSha256Hex);
    }
    else
    {
      dm_free_tag(pcSer);
    }
    if (NULL != stDig.pcLiveUidsJson)
    {
      dm_free_tag(stDig.pcLiveUidsJson);
    }
  }
  return DM_OK;
}

typedef struct bf_tomb_del_ctx
{
  uint32 u32Idx;
  const char *pcSavedPayload;
  char *pcOplogPullJson;
  char acPostDelSha[65];
} bf_tomb_del_ctx_st;

static int tomb__job_node_a_del_and_reject(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf_tomb_del_ctx_st *pstC = (bf_tomb_del_ctx_st *)pvUser;
  const bf_tomb_spec_st *pstSp = &s_astSpecs[pstC->u32Idx];
  bf__sync_entity_st *pstEnt = sync__find_entity(pstSp->pcEntityType);
  char acDel[512];
  char acStale[2048];
  char *pcProbe = NULL;
  bool_t bTomb = DM_FALSE;
  bool_t bHash = DM_FALSE;
  char acHash[DM_SHA256_HEX_SIZE];
  bf_sync_digest_st stDig;
  int iN = 0;

  CHECK(NULL != pstEnt);
  iN = snprintf(
      acDel, sizeof(acDel),
      "{\"type\":\"delta\",\"epoch\":10,\"seq\":%u,\"items\":["
      "{\"entity_type\":\"%s\",\"uid\":\"%s\",\"op\":\"del\","
      "\"deleted_ms\":%lld}]}",
      (unsigned)(100u + pstC->u32Idx), pstSp->pcEntityType, pstSp->pcUid,
      (long long)(1796800999000LL + (int64)(BF_TOMB_EXPECT_DELETABLE - 1u - pstC->u32Idx) * 10LL));
  CHECK((iN > 0) && ((size_t)iN < sizeof(acDel)));
  CHECK(DM_OK == sync_apply_delta_frame(pstDb, "dev_tomb_pri", acDel, (size_t)iN));

  /* Row removed, durable tombstone written, sync_entity_hash cleared */
  CHECK(DM_NOT_FOUND ==
        pstEnt->stReg.pfSerialize(pstDb, pstSp->pcUid, &pcProbe, pstEnt->stReg.pvCtx));
  CHECK(DM_OK == sync__tombstone_exists_db(pstDb, pstSp->pcEntityType, pstSp->pcUid, &bTomb));
  CHECK(DM_TRUE == bTomb);
  (void)sync__hash_get_db(pstDb, pstSp->pcEntityType, pstSp->pcUid, acHash, &bHash);
  CHECK(DM_FALSE == bHash);

  /* Replay stale put -> rejected by tombstone, 0 ghost resurrection */
  iN = snprintf(acStale, sizeof(acStale),
                "{\"type\":\"delta\",\"epoch\":10,\"seq\":%u,\"items\":["
                "{\"entity_type\":\"%s\",\"uid\":\"%s\",\"op\":\"put\","
                "\"deleted_ms\":0,\"payload\":%s}]}",
                (unsigned)(200u + pstC->u32Idx), pstSp->pcEntityType, pstSp->pcUid,
                pstC->pcSavedPayload);
  CHECK((iN > 0) && ((size_t)iN < sizeof(acStale)));
  CHECK(DM_OK == sync_apply_delta_frame(pstDb, "dev_tomb_peer", acStale, (size_t)iN));
  CHECK(0u == g_stSync.u32LastDeltaChanged);
  CHECK(DM_NOT_FOUND ==
        pstEnt->stReg.pfSerialize(pstDb, pstSp->pcUid, &pcProbe, pstEnt->stReg.pvCtx));

  memset(&stDig, 0, sizeof(stDig));
  CHECK(DM_OK == pstEnt->stReg.pfDigest(pstDb, &stDig, pstEnt->stReg.pvCtx));
  CHECK((NULL != stDig.pcLiveUidsJson) && (NULL == strstr(stDig.pcLiveUidsJson, pstSp->pcUid)));
  bf_str_copy(pstC->acPostDelSha, sizeof(pstC->acPostDelSha), stDig.acSha256Hex);
  if (NULL != stDig.pcLiveUidsJson)
  {
    dm_free_tag(stDig.pcLiveUidsJson);
  }
  return DM_OK;
}

static int tomb__job_oplog_pull(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  char **ppcOut = (char **)pvUser;
  return sync_oplog_pull_db(pstDb, "dev_tomb_peer", 0, 1796801000000LL, ppcOut);
}

typedef struct bf_tomb_peer_ctx
{
  const char *pcPullJson;
  const char *const *ppcSavedPayloads;
  const char (*paacExpectedSha)[65];
} bf_tomb_peer_ctx_st;

static int tomb__job_node_b_converge(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const bf_tomb_peer_ctx_st *pstP = (const bf_tomb_peer_ctx_st *)pvUser;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  char *pcDelta = NULL;
  size_t uCap = 8192u;
  size_t uLen = 0u;
  uint32 u32Cnt = 0u;
  uint32 u32I = 0u;
  int iErr = DM_OK;
  int iIdx = 0;

  pstDoc = dm_json_read(pstP->pcPullJson, strlen(pstP->pcPullJson), BF_SYNC_FRAME_MAX, &iErr);
  CHECK(NULL != pstDoc);
  pstRoot = dm_json_doc_root(pstDoc);

  pcDelta = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  CHECK(NULL != pcDelta);
  uLen =
      (size_t)snprintf(pcDelta, uCap, "{\"type\":\"delta\",\"epoch\":10,\"seq\":300,\"items\":[");
  for (u32I = 0u; u32I < 64u; u32I++)
  {
    char acPtrT[64];
    char acPtrU[64];
    char acPtrD[64];
    const char *pcT = NULL;
    const char *pcU = NULL;
    int64 i64D = 0;
    int iW = 0;
    (void)snprintf(acPtrT, sizeof(acPtrT), "/tombstones/%u/entity_type", u32I);
    pcT = dm_json_str(pstRoot, acPtrT, "");
    if ('\0' == pcT[0])
    {
      break;
    }
    (void)snprintf(acPtrU, sizeof(acPtrU), "/tombstones/%u/uid", u32I);
    (void)snprintf(acPtrD, sizeof(acPtrD), "/tombstones/%u/deleted_ms", u32I);
    pcU = dm_json_str(pstRoot, acPtrU, "");
    i64D = dm_json_int(pstRoot, acPtrD, 0);
    iW = snprintf(pcDelta + uLen, uCap - uLen,
                  "%s{\"entity_type\":\"%s\",\"uid\":\"%s\",\"op\":\"del\",\"deleted_ms\":%lld}",
                  (u32Cnt > 0u) ? "," : "", pcT, pcU, (long long)i64D);
    CHECK((iW > 0) && ((uLen + (size_t)iW + 8u) < uCap));
    uLen += (size_t)iW;
    u32Cnt++;
  }
  dm_json_doc_free(pstDoc);
  CHECK(u32Cnt >= BF_TOMB_EXPECT_DELETABLE);
  uLen += (size_t)snprintf(pcDelta + uLen, uCap - uLen, "]}");

  CHECK(DM_OK == sync_apply_delta_frame(pstDb, "dev_tomb_pri", pcDelta, uLen));
  dm_free_tag(pcDelta);

  for (iIdx = (int)BF_TOMB_EXPECT_DELETABLE - 1; iIdx >= 0; iIdx--)
  {
    const bf_tomb_spec_st *pstSp = &s_astSpecs[iIdx];
    bf__sync_entity_st *pstEnt = sync__find_entity(pstSp->pcEntityType);
    char acStale[2048];
    char *pcProbe = NULL;
    bool_t bTomb = DM_FALSE;
    bf_sync_digest_st stDig;
    int iN = 0;

    CHECK(NULL != pstEnt);
    CHECK(DM_NOT_FOUND ==
          pstEnt->stReg.pfSerialize(pstDb, pstSp->pcUid, &pcProbe, pstEnt->stReg.pvCtx));
    CHECK(DM_OK == sync__tombstone_exists_db(pstDb, pstSp->pcEntityType, pstSp->pcUid, &bTomb));
    CHECK(DM_TRUE == bTomb);

    iN = snprintf(acStale, sizeof(acStale),
                  "{\"type\":\"delta\",\"epoch\":10,\"seq\":%u,\"items\":["
                  "{\"entity_type\":\"%s\",\"uid\":\"%s\",\"op\":\"put\","
                  "\"deleted_ms\":0,\"payload\":%s}]}",
                  (unsigned)(400u + (uint32)iIdx), pstSp->pcEntityType, pstSp->pcUid,
                  pstP->ppcSavedPayloads[iIdx]);
    CHECK((iN > 0) && ((size_t)iN < sizeof(acStale)));
    CHECK(DM_OK == sync_apply_delta_frame(pstDb, "dev_tomb_pri", acStale, (size_t)iN));
    CHECK(0u == g_stSync.u32LastDeltaChanged);
    CHECK(DM_NOT_FOUND ==
          pstEnt->stReg.pfSerialize(pstDb, pstSp->pcUid, &pcProbe, pstEnt->stReg.pvCtx));

    memset(&stDig, 0, sizeof(stDig));
    CHECK(DM_OK == pstEnt->stReg.pfDigest(pstDb, &stDig, pstEnt->stReg.pvCtx));
    CHECK((NULL != stDig.pcLiveUidsJson) && (NULL == strstr(stDig.pcLiveUidsJson, pstSp->pcUid)));
    if (0 == strcmp(pstSp->pcEntityType, "dev_node"))
    {
      CHECK(0 == strcmp(stDig.pcLiveUidsJson, "[\"dev_tomb_peer\"]"));
    }
    else
    {
      CHECK(0 == strcmp(stDig.acSha256Hex, pstP->paacExpectedSha[iIdx]));
    }
    if (NULL != stDig.pcLiveUidsJson)
    {
      dm_free_tag(stDig.pcLiveUidsJson);
    }
    printf("  [PASS] contract entity=%-15s uid=%-20s (del+tomb+reject+converge)\n",
           pstSp->pcEntityType, pstSp->pcUid);
  }
  return DM_OK;
}

static int run_contract_suite(dm_in const char *pcDir)
{
  char acDbA[384];
  char acDbB[384];
  bf_tomb_seed_ctx_st stSeed;
  char aacNodeASha[BF_TOMB_EXPECT_DELETABLE][65];
  char *pcPull = NULL;
  int iIdx = 0;
  uint32 u32I = 0u;

  memset(&stSeed, 0, sizeof(stSeed));
  memset(aacNodeASha, 0, sizeof(aacNodeASha));
  (void)snprintf(acDbA, sizeof(acDbA), "%s/node_a.db", pcDir);
  (void)snprintf(acDbB, sizeof(acDbB), "%s/node_b.db", pcDir);

  /* 1. Seed Node B (simulating offline peer that holds all 14 live rows before disconnect) */
  CHECK(0 == tomb__init_stack(pcDir, acDbB, "dev_tomb_peer"));
  CHECK(0 == tomb__verify_registry_completeness());
  CHECK(DM_OK == tomb__run_db(tomb__job_seed_all, NULL));
  tomb__fini_stack();

  /* 2. Seed Node A, delete all 14 entities in reverse FK order, verify tombstone + stale reject */
  CHECK(0 == tomb__init_stack(pcDir, acDbA, "dev_tomb_pri"));
  CHECK(0 == tomb__verify_registry_completeness());
  CHECK(DM_OK == tomb__run_db(tomb__job_seed_all, &stSeed));
  for (iIdx = (int)BF_TOMB_EXPECT_DELETABLE - 1; iIdx >= 0; iIdx--)
  {
    bf_tomb_del_ctx_st stDel;
    memset(&stDel, 0, sizeof(stDel));
    stDel.u32Idx = (uint32)iIdx;
    stDel.pcSavedPayload = stSeed.apcSavedJson[iIdx];
    CHECK(DM_OK == tomb__run_db(tomb__job_node_a_del_and_reject, &stDel));
    bf_str_copy(aacNodeASha[iIdx], sizeof(aacNodeASha[iIdx]), stDel.acPostDelSha);
  }
  CHECK(DM_OK == tomb__run_db(tomb__job_oplog_pull, &pcPull));
  CHECK(NULL != pcPull);
  for (u32I = 0u; u32I < BF_TOMB_EXPECT_DELETABLE; u32I++)
  {
    CHECK(NULL != strstr(pcPull, s_astSpecs[u32I].pcEntityType));
    CHECK(NULL != strstr(pcPull, s_astSpecs[u32I].pcUid));
  }
  tomb__fini_stack();

  /* 3. Reconnect Node B, apply Node A's tombstone oplog pull, verify 14/14 convergence */
  CHECK(0 == tomb__init_stack(pcDir, acDbB, "dev_tomb_peer"));
  {
    bf_tomb_peer_ctx_st stPeer;
    stPeer.pcPullJson = pcPull;
    stPeer.ppcSavedPayloads = (const char *const *)stSeed.apcSavedJson;
    stPeer.paacExpectedSha = (const char (*)[65])aacNodeASha;
    CHECK(DM_OK == tomb__run_db(tomb__job_node_b_converge, &stPeer));
  }
  tomb__fini_stack();

  dm_free_tag(pcPull);
  for (u32I = 0u; u32I < BF_TOMB_EXPECT_DELETABLE; u32I++)
  {
    if (NULL != stSeed.apcSavedJson[u32I])
    {
      dm_free_tag(stSeed.apcSavedJson[u32I]);
    }
  }
  return 0;
}

int main(void)
{
  char acTmp[256];
  char acDir[320];
  size_t uTmpSz = sizeof(acTmp);
  size_t uLeak = 0u;
  int iRc = 0;

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_console(0);
  if (0 != dm_os_tmpdir(acTmp, &uTmpSz))
  {
    bf_str_copy(acTmp, sizeof(acTmp), "/tmp");
  }
  (void)snprintf(acDir, sizeof(acDir), "%s/bf_tomb_contract_%lld", acTmp,
                 (long long)bf_now_mono_ms());
  (void)dm_fs_rm_rf(acDir);
  CHECK(DM_OK == dm_fs_mkdir_p(acDir, 0755u));

  iRc = run_contract_suite(acDir);

  tomb__drain_loop();
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    (void)fprintf(stderr, "[FAIL] memory leaked: %zu bytes\n", uLeak);
    return 1;
  }
  if (0 == iRc)
  {
    printf("[PASS] test_sync_tombstone_contract (15/15 deletable entities, 26 total, leaked=0)\n");
  }
  return iRc;
}
