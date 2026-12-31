/**
 ******************************************************************************
 * @file    test_bf1147_proj_groups_sync.c
 * @brief   BF-1147 看板项目分组跨设备同步后端全链路单测：
 *          1) RPC 5942/5943 元数据校验 + 空文档默认值 + CRUD + project_ids 回退解析；
 *          2) 边界归一化（>64 组 / >128 项目 / 空或超长 id/name 拒收；重复 id/proj_uid 首组胜出；
 *             sort_order 稳定归一；updated_ms 严格单调递增）；
 *          3) 乱序/未同步 proj_uid 无损保留与项目落地后自动回填本地 project_ids；
 *          4) Primary -> Follower M3 同步（零 project_ids 线缆泄漏、跨机不同本地 project_ids 映射、
 *             LWW 拒收旧版本、del 墓碑删除、pfAfterCommit 触发 TOPIC_PROJ proj_groups_updated
 * 推送）； 5) Follower 5943 代理改写（本地 project_ids -> proj_uids 且剥离
 * project_ids）与响应回填； 6) 全程零内存泄漏（dm_mem_leaked_bytes() == 0）。
 ******************************************************************************
 */

#include "../../common/bf_test_rpc_sync.h"
#include "api/local_rpc/bf_api_local_rpc.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_common_util.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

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

typedef struct pgrp_push_cap
{
  uint32 u32Count;
  uint16 u16LastTopic;
  char acLastJson[256];
} pgrp_push_cap_st;

static int pgrp__on_push_send(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                              dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  pgrp_push_cap_st *pstC = (pgrp_push_cap_st *)pvUser;
  size_t uCp = 0u;
  (void)u64ConnID;
  if ((NULL == pstC) || (NULL == pvJson))
  {
    return DM_OK;
  }
  pstC->u32Count++;
  pstC->u16LastTopic = u16TopicID;
  uCp =
      (u32Len < (sizeof(pstC->acLastJson) - 1u)) ? (size_t)u32Len : (sizeof(pstC->acLastJson) - 1u);
  memcpy(pstC->acLastJson, pvJson, uCp);
  pstC->acLastJson[uCp] = '\0';
  return DM_OK;
}

typedef struct pgrp_raw_wait
{
  int iPending;
  int iRc;
  char *pcJson;
  size_t uLen;
} pgrp_raw_wait_st;

static void pgrp__on_raw_done(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                              dm_io void *pvUser)
{
  pgrp_raw_wait_st *pstW = (pgrp_raw_wait_st *)pvUser;
  pstW->iRc = iRc;
  if ((NULL != pcJson) && (uLen > 0u))
  {
    pstW->pcJson = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pstW->pcJson)
    {
      memcpy(pstW->pcJson, pcJson, uLen);
      pstW->pcJson[uLen] = '\0';
      pstW->uLen = uLen;
    }
  }
  pstW->iPending = 0;
}

static void pgrp__drain_loop(void)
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

static int pgrp__wait_raw(dm_io pgrp_raw_wait_st *pstW)
{
  uint64 u64End = (uint64)bf_now_mono_ms() + 10000u;
  while ((0 != pstW->iPending) && ((uint64)bf_now_mono_ms() < u64End))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    if (0 != pstW->iPending)
    {
      dm_sleep(1u);
    }
  }
  return (0 == pstW->iPending) ? pstW->iRc : DM_TIMEOUT;
}

typedef struct pgrp_db_wrap
{
  int iPending;
  int iRc;
  dm_db_job_fn pfInner;
  void *pvArg;
} pgrp_db_wrap_st;

static int pgrp__db_fn(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  pgrp_db_wrap_st *pstW = (pgrp_db_wrap_st *)pvUser;
  return pstW->pfInner(pstDb, pstW->pvArg);
}

static void pgrp__db_done(dm_in int iRc, dm_io void *pvUser)
{
  pgrp_db_wrap_st *pstW = (pgrp_db_wrap_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending = 0;
}

static int pgrp__run_db(dm_in dm_db_job_fn pfJob, dm_io void *pvArg)
{
  pgrp_db_wrap_st stW;
  uint64 u64End = (uint64)bf_now_mono_ms() + 10000u;
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  stW.pfInner = pfJob;
  stW.pvArg = pvArg;
  if (DM_OK != dm_db_submit(pgrp__db_fn, pgrp__db_done, &stW))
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

typedef struct pgrp_seed_proj
{
  int64 i64ExplicitId;
  const char *pcUid;
  const char *pcName;
  int64 i64OutId;
} pgrp_seed_proj_st;

static int pgrp__job_insert_proj(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  pgrp_seed_proj_st *pstP = (pgrp_seed_proj_st *)pvUser;
  dm_stmt_st *pstS = NULL;
  int iRc = DM_OK;

  if (pstP->i64ExplicitId > 0)
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_proj(id, proj_uid, name, stage, description, stages_json, "
                     "created_ms, updated_ms) VALUES(?1, ?2, ?3, 'S1', '', '[]', 1, 1);",
                     &pstS);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_int64(pstS, 1, pstP->i64ExplicitId);
    (void)dm_db_bind_text(pstS, 2, pstP->pcUid, -1);
    (void)dm_db_bind_text(pstS, 3, pstP->pcName, -1);
  }
  else
  {
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_proj(proj_uid, name, stage, description, stages_json, "
                     "created_ms, updated_ms) VALUES(?1, ?2, 'S1', '', '[]', 1, 1);",
                     &pstS);
    if (DM_OK != iRc)
    {
      return iRc;
    }
    (void)dm_db_bind_text(pstS, 1, pstP->pcUid, -1);
    (void)dm_db_bind_text(pstS, 2, pstP->pcName, -1);
  }
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstP->i64OutId = dm_db_last_rowid(pstDb);
  return DM_OK;
}

static int pgrp__init_node(dm_in const char *pcDbPath, dm_in const char *pcDevID,
                           dm_in bool_t bPrimary, dm_io pgrp_push_cap_st *pstCap)
{
  bf_svc_push_hooks_st stPushHooks;
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_workspace_hooks_st stWsHooks;

  memset(&stPushHooks, 0, sizeof(stPushHooks));
  stPushHooks.pfSend = pgrp__on_push_send;
  stPushHooks.pvUser = pstCap;

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = pcDevID;
  stSyncOpt.u32DebounceMs = 50u;

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = pcDevID;
  stWsHooks.pcLocalOs = "mac";

  dm_set_init_phase(DM_TRUE);
  CHECK(DM_OK == dm_db_open(pcDbPath));
  CHECK(DM_OK == bf_svc_sched_init(DM_TRUE, 1u));
  CHECK(DM_OK == bf_svc_push_init(&stPushHooks));
  CHECK(DM_OK == bf_svc_push_sub_add_local_only(1u, (1u << 1u)));
  CHECK(DM_OK == bf_svc_sync_init(&stSyncOpt));
  bf_svc_sync_set_epoch(10u, bPrimary);
  bf_svc_sync_set_primary("dev_pgrp_pri");
  CHECK(DM_OK == bf_biz_workspace_init(&stWsHooks));
  CHECK(DM_OK == bf_api_local_rpc_init(NULL));
  CHECK(DM_OK == bf_svc_push_register_hooks(&stPushHooks));
  dm_set_init_phase(DM_FALSE);
  return 0;
}

static void pgrp__fini_node(void)
{
  bf_api_local_rpc_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  pgrp__drain_loop();
  dm_db_close();
}

static int pgrp__job_serialize_default(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  char **ppcOut = (char **)pvUser;
  bf__sync_entity_st *pstEnt = sync__find_entity("proj_groups");
  if ((NULL == pstEnt) || (NULL == pstEnt->stReg.pfSerialize))
  {
    return DM_NOT_FOUND;
  }
  return pstEnt->stReg.pfSerialize(pstDb, "default", ppcOut, pstEnt->stReg.pvCtx);
}

typedef struct pgrp_delta_ctx
{
  const char *pcDeltaJson;
  size_t uLen;
} pgrp_delta_ctx_st;

static int pgrp__job_apply_delta(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  const pgrp_delta_ctx_st *pstC = (const pgrp_delta_ctx_st *)pvUser;
  return sync_apply_delta_frame(pstDb, "dev_pgrp_pri", pstC->pcDeltaJson, pstC->uLen);
}

static int test_primary_crud_bounds_and_unknown_uids(dm_in const char *pcDbPath,
                                                     dm_out char **ppcSerOut)
{
  pgrp_push_cap_st stPush;
  const bf_rpc_meta_st *pstM = NULL;
  bf_api_rpc_resp_st stResp;
  dm_json_doc_t *pstDoc = NULL;
  pgrp_seed_proj_st stP1 = {0, "proj_uid_alpha", "Alpha", 0};
  pgrp_seed_proj_st stP2 = {0, "proj_uid_beta", "Beta", 0};
  pgrp_seed_proj_st stP3 = {0, "proj_uid_future", "Future", 0};
  char acReq[8192];
  int64 i64Ts1 = 0;
  int64 i64Ts2 = 0;
  int iRc = 0;
  uint32 u32I = 0u;

  memset(&stPush, 0, sizeof(stPush));
  CHECK(0 == pgrp__init_node(pcDbPath, "dev_pgrp_pri", DM_TRUE, &stPush));

  /* 1. RPC metadata contract */
  pstM = bf_api_local_rpc_find(BF_RPC_WORKSPACE_PROJ_GROUPS_GET);
  CHECK(NULL != pstM);
  CHECK(DM_FALSE == pstM->bPrimaryOnly);
  CHECK(0u != (pstM->u32RolesMask & DM_ROLE_MOBILE));
  CHECK(4096u == pstM->u32MaxReqBytes);

  pstM = bf_api_local_rpc_find(BF_RPC_WORKSPACE_PROJ_GROUPS_SET);
  CHECK(NULL != pstM);
  CHECK(DM_TRUE == pstM->bPrimaryOnly);
  CHECK(0u != (pstM->u32RolesMask & DM_ROLE_MOBILE));
  CHECK(0u != (pstM->u32RolesMask & DM_ROLE_PEER));
  CHECK(65536u == pstM->u32MaxReqBytes);

  /* 2. Empty default */
  memset(&stResp, 0, sizeof(stResp));
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_WORKSPACE_PROJ_GROUPS_GET, "{}",
                                           2u, &stResp));
  CHECK(NULL != strstr(stResp.pcJson, "\"groups\":[]"));
  CHECK(NULL != strstr(stResp.pcJson, "\"updated_ms\":0"));
  bf_api_local_rpc_resp_free(&stResp);

  /* 3. Seed 2 projects, write via fallback project_ids + verify TOPIC_PROJ push */
  CHECK(DM_OK == pgrp__run_db(pgrp__job_insert_proj, &stP1));
  CHECK(DM_OK == pgrp__run_db(pgrp__job_insert_proj, &stP2));
  CHECK((stP1.i64OutId > 0) && (stP2.i64OutId > 0));

  (void)snprintf(acReq, sizeof(acReq),
                 "{\"groups\":[{\"id\":\"pg_core\",\"name\":\"核心\",\"project_ids\":[%lld,%lld],"
                 "\"collapsed\":false,\"sort_order\":5}]}",
                 (long long)stP1.i64OutId, (long long)stP2.i64OutId);
  memset(&stResp, 0, sizeof(stResp));
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_WORKSPACE_PROJ_GROUPS_SET, acReq,
                                           strlen(acReq), &stResp));
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 16384u, NULL);
  CHECK(NULL != pstDoc);
  CHECK(DM_TRUE == dm_json_bool(dm_json_doc_root(pstDoc), "/ok", DM_FALSE));
  CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/groups/0/proj_uids/0", ""),
                    "proj_uid_alpha"));
  CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/groups/0/proj_uids/1", ""),
                    "proj_uid_beta"));
  CHECK(stP1.i64OutId == dm_json_int(dm_json_doc_root(pstDoc), "/groups/0/project_ids/0", 0));
  CHECK(stP2.i64OutId == dm_json_int(dm_json_doc_root(pstDoc), "/groups/0/project_ids/1", 0));
  CHECK(0 == dm_json_int(dm_json_doc_root(pstDoc), "/groups/0/sort_order", -1));
  i64Ts1 = dm_json_int(dm_json_doc_root(pstDoc), "/updated_ms", 0);
  CHECK(i64Ts1 > 0);
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  CHECK(stPush.u32Count >= 1u);
  CHECK(1u == stPush.u16LastTopic);
  CHECK(NULL != strstr(stPush.acLastJson, "\"event\":\"proj_groups_updated\""));

  /* 4. Bounds rejection: invalid groups, >64 groups, >128 proj_uids, empty/oversized id/name */
  memset(&stResp, 0, sizeof(stResp));
  CHECK(DM_INVALID == bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_WORKSPACE_PROJ_GROUPS_SET,
                                                "{\"groups\":\"bad\"}", 16u, &stResp));
  bf_api_local_rpc_resp_free(&stResp);

  memset(&stResp, 0, sizeof(stResp));
  CHECK(DM_INVALID ==
        bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_WORKSPACE_PROJ_GROUPS_SET,
                                  "{\"groups\":[{\"id\":\"\",\"name\":\"x\",\"proj_uids\":[]}]}",
                                  52u, &stResp));
  bf_api_local_rpc_resp_free(&stResp);

  {
    char acBigId[80];
    memset(acBigId, 'a', 65u);
    acBigId[65] = '\0';
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"groups\":[{\"id\":\"%s\",\"name\":\"ok\",\"proj_uids\":[]}]}", acBigId);
    memset(&stResp, 0, sizeof(stResp));
    CHECK(DM_INVALID == bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_WORKSPACE_PROJ_GROUPS_SET,
                                                  acReq, strlen(acReq), &stResp));
    bf_api_local_rpc_resp_free(&stResp);
  }
  {
    char acBigName[140];
    memset(acBigName, 'n', 129u);
    acBigName[129] = '\0';
    (void)snprintf(acReq, sizeof(acReq),
                   "{\"groups\":[{\"id\":\"g1\",\"name\":\"%s\",\"proj_uids\":[]}]}", acBigName);
    memset(&stResp, 0, sizeof(stResp));
    CHECK(DM_INVALID == bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_WORKSPACE_PROJ_GROUPS_SET,
                                                  acReq, strlen(acReq), &stResp));
    bf_api_local_rpc_resp_free(&stResp);
  }
  {
    size_t uP = (size_t)snprintf(acReq, sizeof(acReq), "{\"groups\":[");
    for (u32I = 0u; u32I < 65u; u32I++)
    {
      uP += (size_t)snprintf(acReq + uP, sizeof(acReq) - uP,
                             "%s{\"id\":\"g%u\",\"name\":\"G%u\",\"proj_uids\":[]}",
                             (u32I > 0u) ? "," : "", u32I, u32I);
    }
    uP += (size_t)snprintf(acReq + uP, sizeof(acReq) - uP, "]}");
    memset(&stResp, 0, sizeof(stResp));
    CHECK(DM_INVALID == bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_WORKSPACE_PROJ_GROUPS_SET,
                                                  acReq, uP, &stResp));
    bf_api_local_rpc_resp_free(&stResp);
  }
  {
    size_t uP = (size_t)snprintf(acReq, sizeof(acReq),
                                 "{\"groups\":[{\"id\":\"g1\",\"name\":\"G1\",\"proj_uids\":[");
    for (u32I = 0u; u32I < 129u; u32I++)
    {
      uP += (size_t)snprintf(acReq + uP, sizeof(acReq) - uP, "%s\"p%u\"", (u32I > 0u) ? "," : "",
                             u32I);
    }
    uP += (size_t)snprintf(acReq + uP, sizeof(acReq) - uP, "]}]}");
    memset(&stResp, 0, sizeof(stResp));
    CHECK(DM_INVALID == bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_WORKSPACE_PROJ_GROUPS_SET,
                                                  acReq, uP, &stResp));
    bf_api_local_rpc_resp_free(&stResp);
  }

  /* 5. Dedup (first group wins for group.id and proj_uid) + sort_order + unknown proj_uid */
  (void)snprintf(
      acReq, sizeof(acReq),
      "{\"groups\":["
      "{\"id\":\"pg_b\",\"name\":\"SecondSortedFirst\",\"proj_uids\":[\"proj_uid_alpha\","
      "\"proj_uid_future\"],\"collapsed\":true,\"sort_order\":20},"
      "{\"id\":\"pg_b\",\"name\":\"DupIdDropped\",\"proj_uids\":[\"proj_uid_beta\"],"
      "\"collapsed\":false,\"sort_order\":1},"
      "{\"id\":\"pg_a\",\"name\":\"FirstSorted\",\"proj_uids\":[\"proj_uid_alpha\","
      "\"proj_uid_beta\"],\"collapsed\":false,\"sort_order\":5}"
      "]}");
  memset(&stResp, 0, sizeof(stResp));
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_WORKSPACE_PROJ_GROUPS_SET, acReq,
                                           strlen(acReq), &stResp));
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 16384u, NULL);
  CHECK(NULL != pstDoc);
  i64Ts2 = dm_json_int(dm_json_doc_root(pstDoc), "/updated_ms", 0);
  CHECK(i64Ts2 > i64Ts1);
  /* pg_a (sort_order 5) sorted to index 0; proj_uid_alpha owned by pg_b (appeared first!) */
  CHECK(2u == dm_json_arr_size(dm_json_obj_get(dm_json_doc_root(pstDoc), "groups")));
  CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/groups/0/id", ""), "pg_a"));
  CHECK(0 == dm_json_int(dm_json_doc_root(pstDoc), "/groups/0/sort_order", -1));
  CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/groups/0/proj_uids/0", ""),
                    "proj_uid_beta"));
  CHECK(1u == dm_json_arr_size(dm_json_obj_get(
                  dm_json_arr_get(dm_json_obj_get(dm_json_doc_root(pstDoc), "groups"), 0u),
                  "proj_uids")));
  CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/groups/1/id", ""), "pg_b"));
  CHECK(1 == dm_json_int(dm_json_doc_root(pstDoc), "/groups/1/sort_order", -1));
  CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/groups/1/proj_uids/0", ""),
                    "proj_uid_alpha"));
  CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/groups/1/proj_uids/1", ""),
                    "proj_uid_future"));
  /* proj_uid_future not yet in DB -> omitted from project_ids[] */
  CHECK(1u == dm_json_arr_size(dm_json_obj_get(
                  dm_json_arr_get(dm_json_obj_get(dm_json_doc_root(pstDoc), "groups"), 1u),
                  "project_ids")));
  CHECK(stP1.i64OutId == dm_json_int(dm_json_doc_root(pstDoc), "/groups/1/project_ids/0", 0));
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* Once proj_uid_future arrives locally, 5942 resolves BOTH project_ids automatically */
  CHECK(DM_OK == pgrp__run_db(pgrp__job_insert_proj, &stP3));
  memset(&stResp, 0, sizeof(stResp));
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_WORKSPACE_PROJ_GROUPS_GET, "{}",
                                           2u, &stResp));
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 16384u, NULL);
  CHECK(NULL != pstDoc);
  CHECK(stP1.i64OutId == dm_json_int(dm_json_doc_root(pstDoc), "/groups/1/project_ids/0", 0));
  CHECK(stP3.i64OutId == dm_json_int(dm_json_doc_root(pstDoc), "/groups/1/project_ids/1", 0));
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* 6. Serialize M3 payload and verify ZERO project_ids leaked on wire */
  iRc = pgrp__run_db(pgrp__job_serialize_default, ppcSerOut);
  CHECK((DM_OK == iRc) && (NULL != *ppcSerOut));
  CHECK(NULL == strstr(*ppcSerOut, "project_ids"));
  CHECK(NULL != strstr(*ppcSerOut, "proj_uid_future"));

  pgrp__fini_node();
  return 0;
}

static int test_follower_sync_lww_del_and_proxy_rewrite(dm_in const char *pcDbPath,
                                                        dm_in const char *pcPriSerJson)
{
  pgrp_push_cap_st stPush;
  pgrp_seed_proj_st stF1 = {11, "proj_uid_alpha", "AlphaF", 0};
  pgrp_seed_proj_st stF2 = {22, "proj_uid_beta", "BetaF", 0};
  bf_api_rpc_resp_st stResp;
  dm_json_doc_t *pstDoc = NULL;
  char acDelta[8192];
  pgrp_delta_ctx_st stDelta;
  pgrp_raw_wait_st stWait;
  bf__sync_entity_st *pstEnt = NULL;
  char *pcProbe = NULL;

  memset(&stPush, 0, sizeof(stPush));
  CHECK(0 == pgrp__init_node(pcDbPath, "dev_pgrp_fol", DM_FALSE, &stPush));

  /* Seed Follower projects with DIFFERENT local numeric IDs (11, 22) */
  CHECK(DM_OK == pgrp__run_db(pgrp__job_insert_proj, &stF1));
  CHECK(DM_OK == pgrp__run_db(pgrp__job_insert_proj, &stF2));
  CHECK((11 == stF1.i64OutId) && (22 == stF2.i64OutId));

  /* Apply Primary M3 delta on Follower + invoke pfAfterCommit */
  (void)snprintf(acDelta, sizeof(acDelta),
                 "{\"type\":\"delta\",\"epoch\":10,\"seq\":1,\"items\":["
                 "{\"entity_type\":\"proj_groups\",\"uid\":\"default\",\"op\":\"put\","
                 "\"deleted_ms\":0,\"payload\":%s}]}",
                 pcPriSerJson);
  stDelta.pcDeltaJson = acDelta;
  stDelta.uLen = strlen(acDelta);
  CHECK(DM_OK == pgrp__run_db(pgrp__job_apply_delta, &stDelta));
  pstEnt = sync__find_entity("proj_groups");
  CHECK((NULL != pstEnt) && (NULL != pstEnt->stReg.pfAfterCommit));
  pstEnt->stReg.pfAfterCommit(1u, pstEnt->stReg.pvCtx);
  CHECK(stPush.u32Count >= 1u);
  CHECK(1u == stPush.u16LastTopic);
  CHECK(NULL != strstr(stPush.acLastJson, "\"event\":\"proj_groups_updated\""));

  /* Follower 5942 resolves Follower's local project_ids (22, 11) and preserves unknown future uid
   */
  memset(&stResp, 0, sizeof(stResp));
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_MOBILE, 0u, BF_RPC_WORKSPACE_PROJ_GROUPS_GET,
                                           "{}", 2u, &stResp));
  pstDoc = dm_json_read(stResp.pcJson, stResp.uLen, 16384u, NULL);
  CHECK(NULL != pstDoc);
  CHECK(22 == dm_json_int(dm_json_doc_root(pstDoc), "/groups/0/project_ids/0", 0));
  CHECK(11 == dm_json_int(dm_json_doc_root(pstDoc), "/groups/1/project_ids/0", 0));
  CHECK(0 == strcmp(dm_json_str(dm_json_doc_root(pstDoc), "/groups/1/proj_uids/1", ""),
                    "proj_uid_future"));
  dm_json_doc_free(pstDoc);
  bf_api_local_rpc_resp_free(&stResp);

  /* Stale LWW put (updated_ms=100) must NOT overwrite newer doc */
  (void)snprintf(
      acDelta, sizeof(acDelta),
      "{\"type\":\"delta\",\"epoch\":10,\"seq\":2,\"items\":["
      "{\"entity_type\":\"proj_groups\",\"uid\":\"default\",\"op\":\"put\",\"deleted_ms\":0,"
      "\"payload\":{\"doc_key\":\"default\",\"groups\":[],\"updated_ms\":100}}]}");
  stDelta.pcDeltaJson = acDelta;
  stDelta.uLen = strlen(acDelta);
  CHECK(DM_OK == pgrp__run_db(pgrp__job_apply_delta, &stDelta));
  memset(&stResp, 0, sizeof(stResp));
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_WORKSPACE_PROJ_GROUPS_GET, "{}",
                                           2u, &stResp));
  CHECK(NULL != strstr(stResp.pcJson, "\"pg_a\""));
  bf_api_local_rpc_resp_free(&stResp);

  /* Follower proxy outbound rewrite: local project_ids [11,22] -> proj_uids only, 0 project_ids */
  {
    const char *pcLocalReq =
        "{\"groups\":[{\"id\":\"pg_mob\",\"name\":\"Mobile\",\"project_ids\":[11,22],"
        "\"collapsed\":true,\"sort_order\":0}]}";
    memset(&stWait, 0, sizeof(stWait));
    stWait.iPending = 1;
    CHECK(DM_OK == bf_ws_proj_groups_rewrite_for_primary_async(pcLocalReq, strlen(pcLocalReq),
                                                               pgrp__on_raw_done, &stWait));
    CHECK(DM_OK == pgrp__wait_raw(&stWait));
    CHECK(NULL != stWait.pcJson);
    CHECK(NULL == strstr(stWait.pcJson, "project_ids"));
    CHECK(NULL != strstr(stWait.pcJson, "proj_uid_alpha"));
    CHECK(NULL != strstr(stWait.pcJson, "proj_uid_beta"));
    dm_free_tag(stWait.pcJson);
  }

  /* Follower proxy inbound response remap: Primary project_ids [1,2] -> Follower [11,22] */
  {
    const char *pcPriResp =
        "{\"ok\":true,\"groups\":[{\"id\":\"pg_mob\",\"name\":\"Mobile\","
        "\"proj_uids\":[\"proj_uid_alpha\",\"proj_uid_beta\"],\"project_ids\":[1,2],"
        "\"collapsed\":true,\"sort_order\":0}],\"updated_ms\":1798680000777}";
    memset(&stWait, 0, sizeof(stWait));
    stWait.iPending = 1;
    CHECK(DM_OK == bf_ws_proj_groups_remap_resp_async(pcPriResp, strlen(pcPriResp),
                                                      pgrp__on_raw_done, &stWait));
    CHECK(DM_OK == pgrp__wait_raw(&stWait));
    pstDoc = dm_json_read(stWait.pcJson, stWait.uLen, 16384u, NULL);
    CHECK(NULL != pstDoc);
    CHECK(DM_TRUE == dm_json_bool(dm_json_doc_root(pstDoc), "/ok", DM_FALSE));
    CHECK(11 == dm_json_int(dm_json_doc_root(pstDoc), "/groups/0/project_ids/0", 0));
    CHECK(22 == dm_json_int(dm_json_doc_root(pstDoc), "/groups/0/project_ids/1", 0));
    CHECK(1798680000777LL == dm_json_int(dm_json_doc_root(pstDoc), "/updated_ms", 0));
    dm_json_doc_free(pstDoc);
    dm_free_tag(stWait.pcJson);
  }

  /* M3 delete removes row cleanly */
  (void)snprintf(acDelta, sizeof(acDelta),
                 "{\"type\":\"delta\",\"epoch\":10,\"seq\":3,\"items\":["
                 "{\"entity_type\":\"proj_groups\",\"uid\":\"default\",\"op\":\"del\","
                 "\"deleted_ms\":1798680099999}]}");
  stDelta.pcDeltaJson = acDelta;
  stDelta.uLen = strlen(acDelta);
  CHECK(DM_OK == pgrp__run_db(pgrp__job_apply_delta, &stDelta));
  CHECK(DM_NOT_FOUND == pgrp__run_db(pgrp__job_serialize_default, &pcProbe));
  memset(&stResp, 0, sizeof(stResp));
  CHECK(DM_OK == bf_api_local_rpc_dispatch(DM_ROLE_UI, 0u, BF_RPC_WORKSPACE_PROJ_GROUPS_GET, "{}",
                                           2u, &stResp));
  CHECK(NULL != strstr(stResp.pcJson, "\"groups\":[]"));
  bf_api_local_rpc_resp_free(&stResp);

  pgrp__fini_node();
  return 0;
}

int main(void)
{
  char acTmp[256];
  char acDir[320];
  char acDbPri[384];
  char acDbFol[384];
  size_t uTmpSz = sizeof(acTmp);
  char *pcPriSer = NULL;
  size_t uLeak = 0u;
  int iRc = 0;

  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_console(0);
  if (0 != dm_os_tmpdir(acTmp, &uTmpSz))
  {
    bf_str_copy(acTmp, sizeof(acTmp), "/tmp");
  }
  (void)snprintf(acDir, sizeof(acDir), "%s/bf1147_pgrp_%lld", acTmp, (long long)bf_now_mono_ms());
  (void)dm_fs_rm_rf(acDir);
  CHECK(DM_OK == dm_fs_mkdir_p(acDir, 0755u));
  (void)snprintf(acDbPri, sizeof(acDbPri), "%s/primary.db", acDir);
  (void)snprintf(acDbFol, sizeof(acDbFol), "%s/follower.db", acDir);

  iRc = test_primary_crud_bounds_and_unknown_uids(acDbPri, &pcPriSer);
  if (0 == iRc)
  {
    iRc = test_follower_sync_lww_del_and_proxy_rewrite(acDbFol, pcPriSer);
  }
  if (NULL != pcPriSer)
  {
    dm_free_tag(pcPriSer);
  }

  pgrp__drain_loop();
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
    printf("[PASS] test_bf1147_proj_groups_sync (CRUD+bounds+unknown+M3+LWW+del+proxy+WS, "
           "leaked=0)\n");
  }
  return iRc;
}
