/**
 ******************************************************************************
 * @file    test_biz_workspace.c
 * @brief   B1 项目与工作区管理单元测试（覆盖 4 表幂等迁移、CRUD、归档恢复、保护态删除、
 *          跨设备 dev_proj_workspace 隔离、路径穿越/\0/UNC/异系统拦截、bot_extra_dir、
 *          proj_ui_pref 持久化、复制团队/深度分叉、导出/幂等导入与 0 内存泄漏）。
 ******************************************************************************
 */

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/log.h>
#include <dm/mem.h>

#include "biz/chat/bf_biz_chat.h"
#include "biz/task/bf_biz_task.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "common/bf_jbuf.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"

/* 声明 M3 扩展测试入口（不改冻结头）以端到端验证远端同步删除驱逐缓存 P1-7 */
extern int sync_apply_delta_frame(dm_in dm_db_st *pstDb, dm_in const char *pcFromPeerID,
                                  dm_in const char *pcDeltaJson, dm_in size_t uJsonLen);
extern int bf_biz_tool_attach_dir_register_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                              dm_in const char *pcAttachDir);

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ_INT(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    int64 _va = (int64)(a);                                                                        \
    int64 _vb = (int64)(b);                                                                        \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a,            \
              (long long)_va, #b, (long long)_vb);                                                 \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static void wait_until_done(const int *piPending)
{
  while (*piPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void drain_loop(void)
{
  int i = 0;
  for (i = 0; i < 8; i++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static void make_temp_dir(const char *pcTag, char *pcOut, size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8Rand[4];

  memset(acTmp, 0, sizeof(acTmp));
  ASSERT_EQ_INT(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8Rand, 0, sizeof(au8Rand));
  ASSERT_EQ_INT(dm_crypto_random(au8Rand, sizeof(au8Rand)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf_p3a_ws_%s_%u_%02x%02x%02x%02x", acTmp, pcTag,
                 (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                 (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  ASSERT_EQ_INT(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

/* ======================== 异步回调状态收集器 ======================== */

typedef struct test_ws_ctx
{
  int iPending;
  int iRc;
  bf_ws_proj_create_res_st stCreate;
  bf_proj_st stProj;
  uint32 u32ListCount;
  bf_proj_st astList[16];
  bf_ws_dev_map_st stDevMap;
  bf_ws_extra_dir_res_st stExtra;
  bf_ws_ui_pref_st stPref;
  bf_ws_import_res_st stImport;
  uint32 u32ExportVersion;
  char acExportDst[BF_WS_PATH_CAP];
  char acExportPayload[32768];
  char acExportRedacted[512];
} test_ws_ctx_st;

static void on_op_done(dm_in int iRc, dm_io void *pvUser)
{
  test_ws_ctx_st *pstC = (test_ws_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static void on_create_done(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstRes,
                           dm_io void *pvUser)
{
  test_ws_ctx_st *pstC = (test_ws_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
  {
    pstC->stCreate = *pstRes;
  }
  pstC->iPending--;
}

static void on_get_done(dm_in int iRc, dm_in const bf_proj_st *pstProj, dm_io void *pvUser)
{
  test_ws_ctx_st *pstC = (test_ws_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstProj)
  {
    pstC->stProj = *pstProj;
  }
  pstC->iPending--;
}

static void on_list_done(dm_in int iRc, dm_in const bf_ws_proj_list_res_st *pstRes,
                         dm_io void *pvUser)
{
  test_ws_ctx_st *pstC = (test_ws_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->u32ListCount = 0u;
  if (NULL != pstRes)
  {
    uint32 u32N = (pstRes->u32Count < 16u) ? pstRes->u32Count : 16u;
    pstC->u32ListCount = pstRes->u32Count;
    if ((u32N > 0u) && (NULL != pstRes->pstItems))
    {
      memcpy(pstC->astList, pstRes->pstItems, (size_t)u32N * sizeof(bf_proj_st));
    }
  }
  pstC->iPending--;
}

static void on_dev_map_done(dm_in int iRc, dm_in const bf_ws_dev_map_st *pstRes, dm_io void *pvUser)
{
  test_ws_ctx_st *pstC = (test_ws_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
  {
    pstC->stDevMap = *pstRes;
  }
  pstC->iPending--;
}

static void on_extra_done(dm_in int iRc, dm_in const bf_ws_extra_dir_res_st *pstRes,
                          dm_io void *pvUser)
{
  test_ws_ctx_st *pstC = (test_ws_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
  {
    pstC->stExtra = *pstRes;
  }
  pstC->iPending--;
}

static void on_pref_done(dm_in int iRc, dm_in const bf_ws_ui_pref_st *pstRes, dm_io void *pvUser)
{
  test_ws_ctx_st *pstC = (test_ws_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
  {
    pstC->stPref = *pstRes;
  }
  pstC->iPending--;
}

static void on_export_done(dm_in int iRc, dm_in const bf_ws_export_res_st *pstRes,
                           dm_io void *pvUser)
{
  test_ws_ctx_st *pstC = (test_ws_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
  {
    pstC->u32ExportVersion = pstRes->u32Version;
    (void)snprintf(pstC->acExportDst, sizeof(pstC->acExportDst), "%s", pstRes->acDstPath);
    if (NULL != pstRes->pcPayloadJson)
    {
      (void)snprintf(pstC->acExportPayload, sizeof(pstC->acExportPayload), "%s",
                     pstRes->pcPayloadJson);
    }
    if (NULL != pstRes->pcRedactedSecretsJson)
    {
      (void)snprintf(pstC->acExportRedacted, sizeof(pstC->acExportRedacted), "%s",
                     pstRes->pcRedactedSecretsJson);
    }
  }
  pstC->iPending--;
}

static void on_import_done(dm_in int iRc, dm_in const bf_ws_import_res_st *pstRes,
                           dm_io void *pvUser)
{
  test_ws_ctx_st *pstC = (test_ws_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
  {
    pstC->stImport = *pstRes;
  }
  pstC->iPending--;
}

/* ======================== Mock 跨模块钩子 ======================== */

typedef struct mock_ws_hooks
{
  int iCreatedCalls;
  int iArchivedCalls;
  int iDeletedCalls;
  int iCopyCalls;
  bool_t bLastCopyDeep;
  bool_t bLastCopyMem;
  bool_t bLastCopyExcludeSess;
  bool_t bBlockDelete;
  int64 i64NextBotID;
  int64 i64NextConvID;
  int64 i64ValidBotForProj;
  bool_t bSaturateDbInCreatedHook;
  bool_t bSaturateDbInCopyHook;
  dm_sem_t stBlockSem;
  int iNoopPending;
} mock_ws_hooks_st;

static int test__block_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  mock_ws_hooks_st *pstM = (mock_ws_hooks_st *)pvUser;
  (void)pstDb;
  dm_sem_wait(&pstM->stBlockSem);
  return DM_OK;
}

static int test__noop_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pstDb;
  (void)pvUser;
  return DM_OK;
}

static void test__noop_done(dm_in int iRc, dm_io void *pvUser)
{
  mock_ws_hooks_st *pstM = (mock_ws_hooks_st *)pvUser;
  (void)iRc;
  pstM->iNoopPending--;
}

static void test__saturate_db_queue(mock_ws_hooks_st *pstM)
{
  uint32 u32I = 0u;

  ASSERT_EQ_INT(dm_sem_init(&pstM->stBlockSem, 0u), 0);
  pstM->iNoopPending = 1;
  ASSERT_EQ_INT(dm_db_submit(test__block_db_job, test__noop_done, pstM), DM_OK);
  for (u32I = 0u; u32I < DM_DB_QUEUE_MAX + 2u; u32I++)
  {
    int iRc = dm_db_submit(test__noop_db_job, test__noop_done, pstM);
    if (DM_OK == iRc)
    {
      pstM->iNoopPending++;
    }
    else
    {
      ASSERT_EQ_INT(iRc, DM_BUSY);
      break;
    }
  }
}

static void test__release_and_drain_db_queue(mock_ws_hooks_st *pstM)
{
  dm_sem_post(&pstM->stBlockSem);
  wait_until_done(&pstM->iNoopPending);
  dm_sem_destroy(&pstM->stBlockSem);
}

static int mock_on_created(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                           dm_in const char *pcVendor, dm_out int64 *pi64ManagerBotID,
                           dm_out int64 *pi64DmConvID, dm_io void *pvUser)
{
  mock_ws_hooks_st *pstM = (mock_ws_hooks_st *)pvUser;
  (void)i64ProjID;
  (void)pcProjUID;
  (void)pcVendor;
  pstM->iCreatedCalls++;
  *pi64ManagerBotID = ++pstM->i64NextBotID;
  *pi64DmConvID = ++pstM->i64NextConvID;
  if (DM_TRUE == pstM->bSaturateDbInCreatedHook)
  {
    test__saturate_db_queue(pstM);
  }
  return DM_OK;
}

static bool_t mock_check_bot_in_proj(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                     dm_io void *pvUser)
{
  mock_ws_hooks_st *pstM = (mock_ws_hooks_st *)pvUser;
  (void)i64ProjID;
  return (i64BotID == pstM->i64ValidBotForProj) ? DM_TRUE : DM_FALSE;
}

static int mock_check_delete(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                             dm_in bool_t bForce, dm_io void *pvUser)
{
  mock_ws_hooks_st *pstM = (mock_ws_hooks_st *)pvUser;
  (void)i64ProjID;
  (void)pcProjUID;
  if ((DM_TRUE == pstM->bBlockDelete) && (DM_FALSE == bForce))
  {
    return DM_BUSY;
  }
  return DM_OK;
}

static void mock_on_archived(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                             dm_in bool_t bArchived, dm_io void *pvUser)
{
  mock_ws_hooks_st *pstM = (mock_ws_hooks_st *)pvUser;
  (void)i64ProjID;
  (void)pcProjUID;
  (void)bArchived;
  pstM->iArchivedCalls++;
}

static void mock_on_deleted(dm_in int64 i64ProjID, dm_in const char *pcProjUID, dm_io void *pvUser)
{
  mock_ws_hooks_st *pstM = (mock_ws_hooks_st *)pvUser;
  (void)i64ProjID;
  (void)pcProjUID;
  pstM->iDeletedCalls++;
}

static int mock_on_copy(dm_in int64 i64SrcProjID, dm_in int64 i64DstProjID,
                        dm_in const char *pcDstProjUID, dm_in bool_t bDeepCopy,
                        dm_in bool_t bCopyMemory, dm_in bool_t bExcludeSessionRef,
                        dm_out int64 *pi64NewManagerBotID, dm_out int64 *pi64DmConvID,
                        dm_io void *pvUser)
{
  mock_ws_hooks_st *pstM = (mock_ws_hooks_st *)pvUser;
  (void)i64SrcProjID;
  (void)i64DstProjID;
  (void)pcDstProjUID;
  pstM->iCopyCalls++;
  pstM->bLastCopyDeep = bDeepCopy;
  pstM->bLastCopyMem = bCopyMemory;
  pstM->bLastCopyExcludeSess = bExcludeSessionRef;
  *pi64NewManagerBotID = ++pstM->i64NextBotID;
  *pi64DmConvID = ++pstM->i64NextConvID;
  if (DM_TRUE == pstM->bSaturateDbInCopyHook)
  {
    test__saturate_db_queue(pstM);
  }
  return DM_OK;
}

typedef struct sync_del_job_ctx
{
  int iPending;
  int iRc;
  char acProjUID[BF_WS_UID_CAP];
} sync_del_job_ctx_st;

static int test__sync_del_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  sync_del_job_ctx_st *pstC = (sync_del_job_ctx_st *)pvUser;
  char acDelta[512];
  int iLen = snprintf(acDelta, sizeof(acDelta),
                      "{\"epoch\":1,\"seq\":1,\"items\":[{\"entity_type\":\"proj\",\"uid\":\"%s\","
                      "\"op\":\"del\"}]}",
                      pstC->acProjUID);
  if ((iLen <= 0) || ((size_t)iLen >= sizeof(acDelta)))
  {
    return DM_OVERFLOW;
  }
  return sync_apply_delta_frame(pstDb, "dev_primary", acDelta, (size_t)iLen);
}

static void test__sync_del_done(dm_in int iRc, dm_io void *pvUser)
{
  sync_del_job_ctx_st *pstC = (sync_del_job_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static int mock_export_extra(dm_in bool_t bIncludeArchived, dm_out char **ppcExtraJsonOut,
                             dm_out char **ppcRedactedJsonOut, dm_io void *pvUser)
{
  const char *pcEx = "{\"bots\":2}";
  const char *pcRed = "[\"provider:claude_default\"]";
  char *p1 = NULL;
  char *p2 = NULL;

  (void)bIncludeArchived;
  (void)pvUser;
  p1 = (char *)dm_malloc_tag(strlen(pcEx) + 1u, DM_MEM_TAG_SCENARIO);
  p2 = (char *)dm_malloc_tag(strlen(pcRed) + 1u, DM_MEM_TAG_SCENARIO);
  ASSERT_TRUE((NULL != p1) && (NULL != p2));
  memcpy(p1, pcEx, strlen(pcEx) + 1u);
  memcpy(p2, pcRed, strlen(pcRed) + 1u);
  *ppcExtraJsonOut = p1;
  *ppcRedactedJsonOut = p2;
  return DM_OK;
}

static int mock_import_extra(dm_in const char *pcSourceTag, dm_in const char *pcPayloadJson,
                             dm_in size_t uPayloadLen, dm_out uint32 *pu32ImportedExtra,
                             dm_out uint32 *pu32SkippedExtra, dm_io void *pvUser)
{
  (void)pcSourceTag;
  (void)pcPayloadJson;
  (void)uPayloadLen;
  (void)pvUser;
  *pu32ImportedExtra = 2u;
  *pu32SkippedExtra = 0u;
  return DM_OK;
}

static const char *host_os_family(const char *pcSamplePath)
{
  if ((NULL != pcSamplePath) && ('\0' != pcSamplePath[0]) && (':' == pcSamplePath[1]) &&
      (((pcSamplePath[0] >= 'A') && (pcSamplePath[0] <= 'Z')) ||
       ((pcSamplePath[0] >= 'a') && (pcSamplePath[0] <= 'z'))))
  {
    return "win";
  }
  return "mac";
}

/* ======================== 测试用例 1：路径安全校验器全矩阵 ======================== */

static void test_path_validator_matrix(const char *pcBaseDir)
{
  bf_ws_check_res_st stRes;
  char acFile[512];
  char acSubDir[512];
  const char acWithNul[] = {'/', 't', 'm', 'p', '/', 'a', '\0', 'b'};
  const char *pcHostOs = host_os_family(pcBaseDir);

  /* 合法已存在目录 */
  (void)snprintf(acSubDir, sizeof(acSubDir), "%s/valid_dir", pcBaseDir);
  ASSERT_EQ_INT(dm_fs_mkdir_p(acSubDir, 0700), DM_OK);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir(acSubDir, pcHostOs, &stRes), DM_OK);
  ASSERT_EQ_INT(stRes.bExists, DM_TRUE);

  /* 普通文件应被拒绝（要求目录） */
  (void)snprintf(acFile, sizeof(acFile), "%s/plain.txt", pcBaseDir);
  ASSERT_EQ_INT(dm_fs_write_atomic(acFile, "hello", 5u, 0600), DM_OK);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir(acFile, pcHostOs, &stRes), BF_WS_E_PATH_INVALID);

  /* 不存在但合法绝对路径：允许保存，bExists=DM_FALSE */
  (void)snprintf(acSubDir, sizeof(acSubDir), "%s/future_dir", pcBaseDir);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir(acSubDir, pcHostOs, &stRes), DM_OK);
  ASSERT_EQ_INT(stRes.bExists, DM_FALSE);

  /* 路径穿越 ..、%2e、控制字符与内嵌 \0 */
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("/tmp/../etc", "mac", &stRes), BF_WS_E_PATH_INVALID);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("/tmp/%2e%2e/etc", "mac", &stRes),
                BF_WS_E_PATH_INVALID);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("/tmp/a\nb", "mac", &stRes), BF_WS_E_PATH_INVALID);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir_n(acWithNul, sizeof(acWithNul), "mac", &stRes),
                BF_WS_E_PATH_INVALID);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("relative/path", "mac", &stRes), BF_WS_E_PATH_INVALID);

  /* UNC 网络路径、设备命名空间与 Windows 保留设备名 */
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("\\\\srv\\share", "win", &stRes),
                BF_WS_E_PATH_FORBIDDEN);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("//srv/share", "mac", &stRes), BF_WS_E_PATH_FORBIDDEN);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("\\\\?\\C:\\Windows", "win", &stRes),
                BF_WS_E_PATH_FORBIDDEN);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("D:/work/CON.txt", "win", &stRes),
                BF_WS_E_PATH_FORBIDDEN);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("/tmp/NUL", "mac", &stRes), BF_WS_E_PATH_FORBIDDEN);

  /* 异系统路径检测（含 dm_os_platform_tag 规范标签 windows/win32/macos/darwin 兼容） */
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("/Volumes/SSD/app", "win", &stRes),
                BF_WS_E_CROSS_OS_PATH);
  ASSERT_EQ_INT(stRes.bIsCrossOs, DM_TRUE);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("/Volumes/SSD/app", "windows", &stRes),
                BF_WS_E_CROSS_OS_PATH);
  ASSERT_EQ_INT(stRes.bIsCrossOs, DM_TRUE);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("D:/Projects/BotFlow", "mac", &stRes),
                BF_WS_E_CROSS_OS_PATH);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("D:/Projects/BotFlow", "macos", &stRes),
                BF_WS_E_CROSS_OS_PATH);
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("D:/Projects/BotFlow", "win", &stRes), DM_OK);
  ASSERT_TRUE(0 == strcmp(stRes.acNormPath, "D:/Projects/BotFlow"));
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("D:/Projects/BotFlow", "windows", &stRes), DM_OK);
  ASSERT_TRUE(0 == strcmp(stRes.acNormPath, "D:/Projects/BotFlow"));
  ASSERT_EQ_INT(bf_ws_validate_and_norm_dir("/Volumes/SSD/app", "macos", &stRes), DM_OK);
  ASSERT_TRUE(0 == strcmp(stRes.acNormPath, "/Volumes/SSD/app"));

  printf("[PASS] B1 path validator matrix\n");
}

/* ======================== 测试用例 2：4 表全链路、跨设备隔离、保护态删除与导入导出
 * ======================== */

static void test_workspace_full_lifecycle(void)
{
  char acBase[256];
  char acDbPath[384];
  char acBackupDir[384];
  char acProjDir[384];
  char acSrcFile[512];
  char acExtra1[384];
  char acExtra2[384];
  char acExportFile[384];
  const char *pcHostOs = "mac";
  bool_t bHostWin = DM_FALSE;
  mock_ws_hooks_st stMock;
  bf_biz_workspace_hooks_st stHooks;
  bf_svc_sync_opt_st stSyncOpt;
  test_ws_ctx_st *pstCtx =
      (test_ws_ctx_st *)dm_calloc_tag(1u, sizeof(*pstCtx), DM_MEM_TAG_SCENARIO);
#define stCtx (*pstCtx)
  bf_ws_proj_create_req_st stCre;
  bf_ws_proj_update_req_st stUpd;
  bf_ws_proj_copy_req_st stCopy;
  char acResolved[BF_WS_PATH_CAP];
  char acReal[BF_WS_PATH_CAP];
  char aacExtras[BF_WS_EXTRA_DIR_MAX][BF_WS_PATH_CAP];
  uint32 u32ExtraCnt = 0u;
  bool_t bExists = DM_FALSE;
  int64 i64Proj1ID = 0;
  char acProj1UID[BF_WS_UID_CAP];
  int64 i64Proj2ID = 0;
  char acProj2UID[BF_WS_UID_CAP];

  make_temp_dir("full", acBase, sizeof(acBase));
  pcHostOs = host_os_family(acBase);
  bHostWin = (0 == strcmp(pcHostOs, "win")) ? DM_TRUE : DM_FALSE;
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/botflow.db", acBase);
  (void)snprintf(acBackupDir, sizeof(acBackupDir), "%s/backups", acBase);
  (void)snprintf(acProjDir, sizeof(acProjDir), "%s/proj_src", acBase);
  (void)snprintf(acSrcFile, sizeof(acSrcFile), "%s/code.txt", acProjDir);
  (void)snprintf(acExtra1, sizeof(acExtra1), "%s/extra1", acBase);
  (void)snprintf(acExtra2, sizeof(acExtra2), "%s/extra2", acBase);
  (void)snprintf(acExportFile, sizeof(acExportFile), "%s/export.json", acBase);

  ASSERT_EQ_INT(dm_fs_mkdir_p(acBackupDir, 0700), DM_OK);
  ASSERT_EQ_INT(dm_fs_mkdir_p(acProjDir, 0700), DM_OK);
  ASSERT_EQ_INT(dm_fs_mkdir_p(acExtra1, 0700), DM_OK);
  ASSERT_EQ_INT(dm_fs_mkdir_p(acExtra2, 0700), DM_OK);
  ASSERT_EQ_INT(dm_fs_write_atomic(acSrcFile, "int main(){return 0;}", 21u, 0600), DM_OK);

  test_path_validator_matrix(acBase);

  memset(&stMock, 0, sizeof(stMock));
  stMock.i64NextBotID = 10;
  stMock.i64NextConvID = 100;
  stMock.i64ValidBotForProj = 11;

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pcLocalDeviceID = "dev_mac";
  stHooks.pcLocalOs = pcHostOs;
  stHooks.pcBackupDir = acBackupDir;
  stHooks.pfOnProjCreated = mock_on_created;
  stHooks.pfCheckBotInProj = mock_check_bot_in_proj;
  stHooks.pfCheckProjDelete = mock_check_delete;
  stHooks.pfOnProjArchived = mock_on_archived;
  stHooks.pfOnProjDeleted = mock_on_deleted;
  stHooks.pfOnProjCopy = mock_on_copy;
  stHooks.pfExportExtra = mock_export_extra;
  stHooks.pfImportExtra = mock_import_extra;
  stHooks.pvUser = &stMock;

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_mac";
  stSyncOpt.u32DebounceMs = 50u;

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(&stSyncOpt), DM_OK);
  ASSERT_EQ_INT(bf_biz_workspace_init(&stHooks), DM_OK);
  /* 幂等二次迁移必须返 DM_OK */
  ASSERT_EQ_INT(bf_biz_workspace_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 1. 负向创建：空名 / 非法 vendor / 非法 work_dir */
  memset(&stCre, 0, sizeof(stCre));
  stCre.pcName = "   ";
  ASSERT_EQ_INT(bf_ws_proj_create(&stCre, on_create_done, &stCtx), DM_INVALID);
  stCre.pcName = "BadVendor";
  stCre.pcVendor = "unknown_vendor";
  ASSERT_EQ_INT(bf_ws_proj_create(&stCre, on_create_done, &stCtx), DM_INVALID);
  stCre.pcVendor = "agy";
  stCre.pcWorkDir = (DM_TRUE == bHostWin) ? "C:/tmp/../escape" : "/tmp/../escape";
  ASSERT_EQ_INT(bf_ws_proj_create(&stCre, on_create_done, &stCtx), BF_WS_E_PATH_INVALID);

  /* 2. 正向创建项目 1 */
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  stCre.pcName = "P3Demo";
  stCre.pcWorkDir = acProjDir;
  stCre.pcStage = "设计";
  stCre.pcDesc = "BotFlow Phase 3";
  stCre.pcVendor = "agy";
  ASSERT_EQ_INT(bf_ws_proj_create(&stCre, on_create_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_TRUE(stCtx.stCreate.i64ID > 0);
  ASSERT_EQ_INT(stCtx.stCreate.i64ManagerBotID, 11);
  ASSERT_EQ_INT(stCtx.stCreate.i64DmConvID, 101);
  ASSERT_EQ_INT(stCtx.stCreate.bPathExists, DM_TRUE);
  i64Proj1ID = stCtx.stCreate.i64ID;
  (void)snprintf(acProj1UID, sizeof(acProj1UID), "%s", stCtx.stCreate.acProjUID);

  /* 3. 更新项目：清洗空名 stages_json，拒非法 manager_bot_id，更新 home_modules */
  memset(&stUpd, 0, sizeof(stUpd));
  stUpd.i64ID = i64Proj1ID;
  stUpd.u32Mask = BF_PROJ_PATCH_MANAGER_BOT;
  stUpd.i64ManagerBotID = 999; /* 不属于项目 1 */
  ASSERT_EQ_INT(bf_ws_proj_update(&stUpd, on_get_done, &stCtx), DM_INVALID);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  memset(&stUpd, 0, sizeof(stUpd));
  stUpd.i64ID = i64Proj1ID;
  stUpd.u32Mask = BF_PROJ_PATCH_NAME | BF_PROJ_PATCH_STAGES_JSON | BF_PROJ_PATCH_EXT_DIRECTOR |
                  BF_PROJ_PATCH_HOME_MODULES;
  stUpd.pcName = "P3Demo-V2";
  stUpd.pcStagesJson = "[{\"name\":\"架构\",\"done\":2,\"total\":4,\"next_step\":\"编码\"},"
                       "{\"name\":\"   \",\"done\":0,\"total\":1}]";
  stUpd.bExtDirector = DM_TRUE;
  stUpd.pcHomeModulesJson = "[\"task-board\",\"stages\",\"bot-strip\",\"active-bots\"]";
  ASSERT_EQ_INT(bf_ws_proj_update(&stUpd, on_get_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stCtx.stProj.acName, "P3Demo-V2"));
  ASSERT_EQ_INT(stCtx.stProj.bExtDirector, DM_TRUE);
  ASSERT_TRUE(NULL != strstr(stCtx.stProj.acStagesJson, "架构"));
  ASSERT_TRUE(NULL == strstr(stCtx.stProj.acStagesJson, "   "));
  ASSERT_TRUE(NULL != strstr(stCtx.stProj.acHomeModulesJson, "task-board"));

  /* 4. dev_proj_workspace 跨设备独立映射与异系统拦截 */
  ASSERT_EQ_INT(bf_ws_dev_workspace_set(acProj1UID, "dev_win11", "win", "/Volumes/SSD/a", "",
                                        "manual", on_dev_map_done, &stCtx),
                BF_WS_E_CROSS_OS_PATH);
  ASSERT_EQ_INT(bf_ws_dev_workspace_set(acProj1UID, "dev_iphone", "ios", "/tmp/a", "", "manual",
                                        on_dev_map_done, &stCtx),
                DM_PERM);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_dev_workspace_set(acProj1UID, "dev_win11", "win", "D:/Projects/BotFlow",
                                        "https://example.com/repo.git", "git", on_dev_map_done,
                                        &stCtx),
                DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stCtx.stDevMap.acLocalWorkDir, "D:/Projects/BotFlow"));

  /* Mac 本机路径毫发无损独立存在 */
  ASSERT_EQ_INT(
      bf_ws_resolve_local_dir(acProj1UID, "dev_mac", acResolved, sizeof(acResolved), &bExists),
      DM_OK);
  ASSERT_EQ_INT(bExists, DM_TRUE);
  ASSERT_TRUE(NULL != strstr(acResolved, "proj_src"));
  ASSERT_EQ_INT(
      bf_ws_resolve_local_dir(acProj1UID, "dev_win11", acResolved, sizeof(acResolved), &bExists),
      DM_OK);
  ASSERT_TRUE(0 == strcmp(acResolved, "D:/Projects/BotFlow"));

  /* 5. bot_extra_dir 白名单（合法 + 超 8 上限 + .. / \0 拦截 + MOBILE 禁调） */
  {
    const char *apcOk[2] = {acExtra1, acExtra2};
    const char *apcNine[9] = {"/tmp/d1", "/tmp/d2", "/tmp/d3", "/tmp/d4", "/tmp/d5",
                              "/tmp/d6", "/tmp/d7", "/tmp/d8", "/tmp/d9"};
    const char *apcBad[1];
    const char acNulDir[] = {'/', 't', 'm', 'p', '/', 'x', '\0', 'y'};
    const char *apcNul[1] = {acNulDir};
    size_t auNulLen[1] = {sizeof(acNulDir)};
    const char *pcOutsidePath =
        (DM_TRUE == bHostWin) ? "C:/bf_outside_ws_999/secret.txt" : "/etc/passwd";

    apcBad[0] = (DM_TRUE == bHostWin) ? "C:/tmp/../escape" : "/tmp/../escape";

    ASSERT_EQ_INT(bf_ws_extra_dirs_set(11, "dev_mac", pcHostOs, DM_TRUE, apcOk, NULL, 2u,
                                       on_extra_done, &stCtx),
                  DM_PERM);
    ASSERT_EQ_INT(bf_ws_extra_dirs_set(11, "dev_mac", pcHostOs, DM_FALSE, apcNine, NULL, 9u,
                                       on_extra_done, &stCtx),
                  DM_RANGE);
    ASSERT_EQ_INT(bf_ws_extra_dirs_set(11, "dev_mac", pcHostOs, DM_FALSE, apcBad, NULL, 1u,
                                       on_extra_done, &stCtx),
                  BF_WS_E_PATH_INVALID);
    ASSERT_EQ_INT(bf_ws_extra_dirs_set(11, "dev_mac", pcHostOs, DM_FALSE, apcNul, auNulLen, 1u,
                                       on_extra_done, &stCtx),
                  BF_WS_E_PATH_INVALID);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_ws_extra_dirs_set(11, "dev_mac", pcHostOs, DM_FALSE, apcOk, NULL, 2u,
                                       on_extra_done, &stCtx),
                  DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCtx.stExtra.u32Count, 2);

    ASSERT_EQ_INT(bf_ws_list_extra_dirs(11, "dev_mac", aacExtras, &u32ExtraCnt), DM_OK);
    ASSERT_EQ_INT(u32ExtraCnt, 2);

    /* 工作区路径边界检查：项目内 + 附加目录放行，工作区外强拦 */
    ASSERT_EQ_INT(
        bf_ws_check_path_in_workspace(acProj1UID, 11, "dev_mac", acSrcFile, acReal, sizeof(acReal)),
        DM_OK);
    ASSERT_EQ_INT(
        bf_ws_check_path_in_workspace(acProj1UID, 11, "dev_mac", acExtra1, acReal, sizeof(acReal)),
        DM_OK);
    ASSERT_EQ_INT(bf_ws_check_path_in_workspace(acProj1UID, 11, "dev_mac", pcOutsidePath, acReal,
                                                sizeof(acReal)),
                  BF_WS_E_PATH_FORBIDDEN);
  }

  /* 6. proj_ui_pref 读写与非法拦截（通过公开 bf_ws_proj_update + bf_ws_ui_pref_get） */
  memset(&stUpd, 0, sizeof(stUpd));
  stUpd.i64ID = i64Proj1ID;
  stUpd.u32Mask = BF_PROJ_PATCH_HOME_MODULES;
  stUpd.pcHomeModulesJson = "not_array";
  ASSERT_EQ_INT(bf_ws_proj_update(&stUpd, on_get_done, &stCtx), DM_INVALID);
  stUpd.pcHomeModulesJson = "[]";
  ASSERT_EQ_INT(bf_ws_proj_update(&stUpd, on_get_done, &stCtx), DM_INVALID);
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  stUpd.pcHomeModulesJson = "[\"bot-strip\",\"stages\"]";
  ASSERT_EQ_INT(bf_ws_proj_update(&stUpd, on_get_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stCtx.stProj.acHomeModulesJson, "[\"bot-strip\",\"stages\"]"));
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_ui_pref_get(acProj1UID, on_pref_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stCtx.stPref.acHomeModulesJson, "[\"bot-strip\",\"stages\"]"));

  /* 7. 复制项目（deep_copy 强制复制记忆 & 显式排除 session_ref） */
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  memset(&stCopy, 0, sizeof(stCopy));
  stCopy.i64SrcProjID = i64Proj1ID;
  stCopy.pcName = "ForkB";
  stCopy.bDeepCopy = DM_TRUE;
  stCopy.bCopyMemory = DM_FALSE; /* deep_copy 应强制提升为 DM_TRUE */
  ASSERT_EQ_INT(bf_ws_proj_copy(&stCopy, on_create_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stMock.iCopyCalls, 1);
  ASSERT_EQ_INT(stMock.bLastCopyDeep, DM_TRUE);
  ASSERT_EQ_INT(stMock.bLastCopyMem, DM_TRUE);
  ASSERT_EQ_INT(stMock.bLastCopyExcludeSess, DM_TRUE);
  i64Proj2ID = stCtx.stCreate.i64ID;
  (void)snprintf(acProj2UID, sizeof(acProj2UID), "%s", stCtx.stCreate.acProjUID);
  ASSERT_TRUE(i64Proj2ID != i64Proj1ID);

  /* 8. 导出快照（绝不含 work_dir；P2-6 拦截非法 dst_path）与幂等导入 + 损坏 JSON 拦截 */
  ASSERT_EQ_INT(bf_ws_export_snapshot(DM_TRUE, "/tmp/../evil.json", on_export_done, &stCtx),
                BF_WS_E_PATH_INVALID);
  ASSERT_EQ_INT(bf_ws_export_snapshot(DM_TRUE, "/tmp/bad\nname.json", on_export_done, &stCtx),
                BF_WS_E_PATH_INVALID);
  ASSERT_EQ_INT(bf_ws_export_snapshot(DM_TRUE, "\\\\srv\\share\\out.json", on_export_done, &stCtx),
                BF_WS_E_PATH_FORBIDDEN);
  ASSERT_EQ_INT(bf_ws_export_snapshot(DM_TRUE, "/tmp/CON.json", on_export_done, &stCtx),
                BF_WS_E_PATH_FORBIDDEN);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_export_snapshot(DM_TRUE, acExportFile, on_export_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stCtx.acExportPayload, "P3Demo-V2"));
  ASSERT_TRUE(NULL != strstr(stCtx.acExportPayload, "ForkB"));
  ASSERT_TRUE(NULL == strstr(stCtx.acExportPayload, "local_work_dir"));
  ASSERT_TRUE(NULL == strstr(stCtx.acExportPayload, "D:/Projects/BotFlow"));
  ASSERT_TRUE(NULL != strstr(stCtx.acExportRedacted, "claude_default"));

  /* 损坏 JSON 导入返 BF_CHAT_E_IMPORT_CORRUPT(-207007) */
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_import_snapshot("bad", "{corrupt_json", 13u, on_import_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, BF_CHAT_E_IMPORT_CORRUPT);

  /* 对已存在项目执行幂等导入：skipped == 2, imported == 0 且自动热备生成 */
  {
    char *pcSaved = NULL;
    size_t uSavedLen = 0u;
    ASSERT_EQ_INT(dm_fs_read_file(acExportFile, 0u, &pcSaved, &uSavedLen), DM_OK);
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_ws_import_snapshot("t1", pcSaved, uSavedLen, on_import_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCtx.stImport.u32ImportedProjs, 0);
    ASSERT_EQ_INT(stCtx.stImport.u32SkippedProjs, 2);
    ASSERT_TRUE('\0' != stCtx.stImport.acBackupPath[0]);
    dm_free(pcSaved);
  }

  /* 9. 归档/恢复 */
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_proj_archive(i64Proj1ID, DM_TRUE, on_op_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stMock.iArchivedCalls, 1);

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_proj_list(DM_FALSE, "dev_mac", on_list_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.u32ListCount, 1); /* 仅 ForkB */

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_proj_list(DM_TRUE, "dev_mac", on_list_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.u32ListCount, 2);

  /* 恢复 */
  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_proj_archive(i64Proj1ID, DM_FALSE, on_op_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);

  /* 10. 保护态删除校验与不删磁盘源码验证 */
  stMock.bBlockDelete = DM_TRUE;
  ASSERT_EQ_INT(bf_ws_proj_delete(i64Proj1ID, DM_FALSE, on_op_done, &stCtx), DM_BUSY);
  stMock.bBlockDelete = DM_FALSE;

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_proj_delete(i64Proj1ID, DM_FALSE, on_op_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stMock.iDeletedCalls, 1);

  /* 磁盘源码原件毫发无损存在 */
  {
    char *pcCode = NULL;
    size_t uCodeLen = 0u;
    ASSERT_EQ_INT(dm_fs_read_file(acSrcFile, 0u, &pcCode, &uCodeLen), DM_OK);
    ASSERT_EQ_INT(uCodeLen, 21);
    dm_free(pcCode);
  }

  /* 11. 重启恢复缓存验证（dev_proj_workspace / bot_extra_dir / proj_ui_pref 持久化不丢） */
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(&stSyncOpt), DM_OK);
  ASSERT_EQ_INT(bf_biz_workspace_init(&stHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ_INT(
      bf_ws_resolve_local_dir(acProj2UID, "dev_mac", acResolved, sizeof(acResolved), &bExists),
      DM_OK);
  ASSERT_TRUE(NULL != strstr(acResolved, "proj_src"));
  ASSERT_EQ_INT(bf_ws_list_extra_dirs(11, "dev_mac", aacExtras, &u32ExtraCnt), DM_OK);
  ASSERT_EQ_INT(u32ExtraCnt, 2);

  /* 再次导入刚刚导出的备份：已删的 P3Demo-V2 重新导入(1)，已存在的 ForkB 跳过(1) */
  {
    char *pcSaved = NULL;
    size_t uSavedLen = 0u;
    ASSERT_EQ_INT(dm_fs_read_file(acExportFile, 0u, &pcSaved, &uSavedLen), DM_OK);
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_ws_import_snapshot("t2", pcSaved, uSavedLen, on_import_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stCtx.stImport.u32ImportedProjs, 1);
    ASSERT_EQ_INT(stCtx.stImport.u32SkippedProjs, 1);
    dm_free(pcSaved);
  }

  memset(&stCtx, 0, sizeof(stCtx));
  stCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_ui_pref_get(acProj1UID, on_pref_done, &stCtx), DM_OK);
  wait_until_done(&stCtx.iPending);
  ASSERT_EQ_INT(stCtx.iRc, DM_OK);
  ASSERT_TRUE(0 == strcmp(stCtx.stPref.acHomeModulesJson, "[\"bot-strip\",\"stages\"]"));

  /* 12. P1-7 回归：M3 同步删除项目必须立即驱逐热读工作区缓存，绝不放行已删项目路径 */
  {
    sync_del_job_ctx_st stDel;
    ASSERT_EQ_INT(
        bf_ws_resolve_local_dir(acProj2UID, "dev_mac", acResolved, sizeof(acResolved), &bExists),
        DM_OK);
    ASSERT_EQ_INT(
        bf_ws_check_path_in_workspace(acProj2UID, 0, "dev_mac", acSrcFile, acReal, sizeof(acReal)),
        DM_OK);

    memset(&stDel, 0, sizeof(stDel));
    stDel.iPending = 1;
    (void)snprintf(stDel.acProjUID, sizeof(stDel.acProjUID), "%s", acProj2UID);
    ASSERT_EQ_INT(dm_db_submit(test__sync_del_db_job, test__sync_del_done, &stDel), DM_OK);
    wait_until_done(&stDel.iPending);
    ASSERT_EQ_INT(stDel.iRc, DM_OK);

    ASSERT_EQ_INT(
        bf_ws_resolve_local_dir(acProj2UID, "dev_mac", acResolved, sizeof(acResolved), &bExists),
        DM_NOT_FOUND);
    ASSERT_EQ_INT(
        bf_ws_check_path_in_workspace(acProj2UID, 0, "dev_mac", acSrcFile, acReal, sizeof(acReal)),
        BF_WS_E_PATH_FORBIDDEN);
  }

  /* 13. P1-8 回归：创建/复制写回 manager_bot_id 提交失败（DM_BUSY）时绝不伪报 DM_OK */
  {
    stMock.bSaturateDbInCreatedHook = DM_TRUE;
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    memset(&stCre, 0, sizeof(stCre));
    stCre.pcName = "SubmitFailCreate";
    stCre.pcVendor = "agy";
    ASSERT_EQ_INT(bf_ws_proj_create(&stCre, on_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_BUSY);
    stMock.bSaturateDbInCreatedHook = DM_FALSE;
    test__release_and_drain_db_queue(&stMock);

    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_ws_proj_list(DM_TRUE, "dev_mac", on_list_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_TRUE(stCtx.u32ListCount >= 1u);

    stMock.bSaturateDbInCopyHook = DM_TRUE;
    memset(&stCopy, 0, sizeof(stCopy));
    stCopy.i64SrcProjID = stCtx.astList[0].i64ID;
    stCopy.pcName = "SubmitFailCopy";
    memset(&stCtx, 0, sizeof(stCtx));
    stCtx.iPending = 1;
    ASSERT_EQ_INT(bf_ws_proj_copy(&stCopy, on_create_done, &stCtx), DM_OK);
    wait_until_done(&stCtx.iPending);
    ASSERT_EQ_INT(stCtx.iRc, DM_BUSY);
    stMock.bSaturateDbInCopyHook = DM_FALSE;
    test__release_and_drain_db_queue(&stMock);
  }

  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();
  (void)dm_fs_rm_rf(acBase);
#undef stCtx
  dm_free_tag(pstCtx);
  printf("[PASS] B1 workspace full lifecycle, isolation, copy, export/import & P1-7/P1-8/P2-6\n");
}

/* ======================== Mac P0/P1 Closeout 真实钩子端到端测试 ======================== */

typedef struct ws_closeout_wait
{
  int iPending;
  int iRc;
  int64 i64ID;
  bf_chat_bot_create_out_st stBotOut;
  bf_chat_bot_st astBots[16];
  uint32 u32BotCnt;
  bf_chat_role_st astRoles[16];
  uint32 u32RoleCnt;
  bf_chat_group_st astGroups[16];
  uint32 u32GroupCnt;
  bf_chat_conv_st astConvs[16];
  uint32 u32ConvCnt;
  char acMem[128];
  uint32 u32SessCnt;
  bf_task_create_res_st stTaskRes;
  bf_task_batch_create_res_st stBatchRes;
  bf_task_decision_create_res_st stDecRes;
  bf_task_schedule_upsert_res_st stSchedRes;
  bf_task_item_st astTasks[16];
  uint32 u32TaskCnt;
  bf_task_schedule_st astScheds[16];
  uint32 u32SchedCnt;
  bf_task_decision_st astDecs[16];
  uint32 u32DecCnt;
} ws_closeout_wait_st;

static void on_co_id(dm_in int iRc, dm_in int64 i64ID, dm_in const char *pcUid, dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  (void)pcUid;
  pstW->iRc = iRc;
  pstW->i64ID = i64ID;
  pstW->iPending--;
}

static void on_co_rc(dm_in int iRc, dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->iPending--;
}

static void on_co_bot_create(dm_in int iRc, dm_in const bf_chat_bot_create_out_st *pstOut,
                             dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstOut)
    pstW->stBotOut = *pstOut;
  pstW->iPending--;
}

static void on_co_bot_list(dm_in int iRc, dm_in const bf_chat_bot_st *pastBots,
                           dm_in uint32 u32Count, dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  uint32 u32N = (u32Count < 16u) ? u32Count : 16u;
  pstW->iRc = iRc;
  pstW->u32BotCnt = u32Count;
  if ((NULL != pastBots) && (u32N > 0u))
    memcpy(pstW->astBots, pastBots, u32N * sizeof(*pastBots));
  pstW->iPending--;
}

static void on_co_role_list(dm_in int iRc, dm_in const bf_chat_role_st *pastRoles,
                            dm_in uint32 u32Count, dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  uint32 u32N = (u32Count < 16u) ? u32Count : 16u;
  pstW->iRc = iRc;
  pstW->u32RoleCnt = u32Count;
  if ((NULL != pastRoles) && (u32N > 0u))
    memcpy(pstW->astRoles, pastRoles, u32N * sizeof(*pastRoles));
  pstW->iPending--;
}

static void on_co_group_list(dm_in int iRc, dm_in const bf_chat_group_st *pastGroups,
                             dm_in uint32 u32Count, dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  uint32 u32N = (u32Count < 16u) ? u32Count : 16u;
  pstW->iRc = iRc;
  pstW->u32GroupCnt = u32Count;
  if ((NULL != pastGroups) && (u32N > 0u))
    memcpy(pstW->astGroups, pastGroups, u32N * sizeof(*pastGroups));
  pstW->iPending--;
}

static void on_co_conv_list(dm_in int iRc, dm_in const bf_chat_conv_st *pastConvs,
                            dm_in uint32 u32Count, dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  uint32 u32N = (u32Count < 16u) ? u32Count : 16u;
  pstW->iRc = iRc;
  pstW->u32ConvCnt = u32Count;
  if ((NULL != pastConvs) && (u32N > 0u))
    memcpy(pstW->astConvs, pastConvs, u32N * sizeof(*pastConvs));
  pstW->iPending--;
}

static void on_co_mem(dm_in int iRc, dm_in const bf_chat_mem_st *pstMem, dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->acMem[0] = '\0';
  if ((NULL != pstMem) && (NULL != pstMem->pcContent))
  {
    (void)snprintf(pstW->acMem, sizeof(pstW->acMem), "%s", pstMem->pcContent);
  }
  pstW->iPending--;
}

static void on_co_sess_list(dm_in int iRc, dm_in const bf_chat_session_ref_st *pastSess,
                            dm_in uint32 u32Count, dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  (void)pastSess;
  pstW->iRc = iRc;
  pstW->u32SessCnt = u32Count;
  pstW->iPending--;
}

static void on_co_task_create(dm_in int iRc, dm_in const bf_task_create_res_st *pstRes,
                              dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
    pstW->stTaskRes = *pstRes;
  pstW->iPending--;
}

static void on_co_batch_create(dm_in int iRc, dm_in const bf_task_batch_create_res_st *pstRes,
                               dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
    pstW->stBatchRes = *pstRes;
  pstW->iPending--;
}

static void on_co_dec_create(dm_in int iRc, dm_in const bf_task_decision_create_res_st *pstRes,
                             dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
    pstW->stDecRes = *pstRes;
  pstW->iPending--;
}

static void on_co_sched_upsert(dm_in int iRc, dm_in const bf_task_schedule_upsert_res_st *pstRes,
                               dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  pstW->iRc = iRc;
  if (NULL != pstRes)
    pstW->stSchedRes = *pstRes;
  pstW->iPending--;
}

static void on_co_pause(dm_in int iRc, dm_in const bf_task_pause_res_st *pstRes, dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  (void)pstRes;
  pstW->iRc = iRc;
  pstW->iPending--;
}

static void on_co_task_list(dm_in int iRc, dm_in const bf_task_list_res_st *pstRes,
                            dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->u32TaskCnt = 0u;
  if (NULL != pstRes)
  {
    uint32 u32N = (pstRes->u32Count < 16u) ? pstRes->u32Count : 16u;
    pstW->u32TaskCnt = pstRes->u32Count;
    if ((NULL != pstRes->pstItems) && (u32N > 0u))
      memcpy(pstW->astTasks, pstRes->pstItems, u32N * sizeof(*pstRes->pstItems));
  }
  pstW->iPending--;
}

static void on_co_sched_list(dm_in int iRc, dm_in const bf_task_schedule_list_res_st *pstRes,
                             dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->u32SchedCnt = 0u;
  if (NULL != pstRes)
  {
    uint32 u32N = (pstRes->u32Count < 16u) ? pstRes->u32Count : 16u;
    pstW->u32SchedCnt = pstRes->u32Count;
    if ((NULL != pstRes->pstItems) && (u32N > 0u))
      memcpy(pstW->astScheds, pstRes->pstItems, u32N * sizeof(*pstRes->pstItems));
  }
  pstW->iPending--;
}

static void on_co_dec_list(dm_in int iRc, dm_in const bf_task_decision_list_res_st *pstRes,
                           dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  pstW->iRc = iRc;
  pstW->u32DecCnt = 0u;
  if (NULL != pstRes)
  {
    uint32 u32N = (pstRes->u32Count < 16u) ? pstRes->u32Count : 16u;
    pstW->u32DecCnt = pstRes->u32Count;
    if ((NULL != pstRes->pstItems) && (u32N > 0u))
      memcpy(pstW->astDecs, pstRes->pstItems, u32N * sizeof(*pstRes->pstItems));
  }
  pstW->iPending--;
}

typedef struct co_tool_seed_ctx
{
  int iPending;
  int iRc;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64ConvID;
  char acDir[BF_WS_PATH_CAP];
  char acFile[BF_WS_PATH_CAP];
  int32 i32DaysOut;
  uint32 u32AttachCntOut;
  uint32 u32DirCntOut;
} co_tool_seed_ctx_st;

static int co_tool_seed_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  co_tool_seed_ctx_st *pstC = (co_tool_seed_ctx_st *)pvUser;
  int64 i64Upd = 0;
  int64 i64AttID = 0;
  int iRc = bf_biz_tool_attach_policy_set_db(pstDb, 45, &i64Upd);
  if (DM_OK == iRc)
    iRc = bf_biz_tool_attach_dir_register_db(pstDb, pstC->i64ProjID, pstC->acDir);
  if (DM_OK == iRc)
  {
    iRc = bf_biz_tool_attach_upsert_meta_db(pstDb, pstC->i64ProjID, pstC->i64BotID, pstC->i64ConvID,
                                            pstC->acFile, "deadbeef0123456789", "text/plain", 42,
                                            "ref", &i64AttID);
  }
  return iRc;
}

static void co_tool_seed_done(dm_in int iRc, dm_io void *pvUser)
{
  co_tool_seed_ctx_st *pstC = (co_tool_seed_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static int co_tool_verify_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  co_tool_seed_ctx_st *pstC = (co_tool_seed_ctx_st *)pvUser;
  bf_tool_attach_policy_st stPol;
  bf_tool_attach_item_st astAtt[8];
  dm_stmt_st *pstS = NULL;
  int iRc = bf_biz_tool_attach_policy_get_db(pstDb, &stPol);
  if (DM_OK != iRc)
    return iRc;
  pstC->i32DaysOut = stPol.i32RetentionDays;
  iRc = bf_biz_tool_attach_list_db(pstDb, pstC->i64ProjID, 0, astAtt, 8u, &pstC->u32AttachCntOut);
  if (DM_OK != iRc)
    return iRc;
  if (DM_OK == dm_db_prep(pstDb, "SELECT COUNT(*) FROM tool_attach_dir;", &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
      pstC->u32DirCntOut = (uint32)dm_db_col_int(pstS, 0);
    dm_db_finalize(pstS);
  }
  return DM_OK;
}

static void test_ws_sanitize_stages_compat(void)
{
  char acOut[1024];
  uint32 u32Valid = 0u;

  ASSERT_EQ_INT(
      bf_ws_sanitize_stages_json("[{\"id\":\"s1\",\"title\":\"需求评审\",\"status\":\"done\"},"
                                 "{\"title\":\"编码\",\"status\":\"doing\",\"next\":\"提测\"},"
                                 "{\"title\":\"   \",\"status\":\"todo\"}]",
                                 acOut, sizeof(acOut), &u32Valid),
      DM_OK);
  ASSERT_EQ_INT(u32Valid, 2);
  ASSERT_TRUE(NULL != strstr(acOut, "\"name\":\"需求评审\",\"done\":1,\"total\":1"));
  ASSERT_TRUE(NULL !=
              strstr(acOut, "\"name\":\"编码\",\"done\":0,\"total\":1,\"next_step\":\"提测\""));
  ASSERT_TRUE(NULL == strstr(acOut, "   "));

  ASSERT_EQ_INT(bf_ws_sanitize_stages_json(
                    "[{\"name\":\"架构\",\"done\":2,\"total\":4,\"nextStep\":\"联调\"}]", acOut,
                    sizeof(acOut), &u32Valid),
                DM_OK);
  ASSERT_EQ_INT(u32Valid, 1);
  ASSERT_TRUE(NULL !=
              strstr(acOut, "\"name\":\"架构\",\"done\":2,\"total\":4,\"next_step\":\"联调\""));

  ASSERT_EQ_INT(bf_ws_sanitize_stages_json(
                    "[{\"name\":\"发布\",\"done\":1,\"total\":1,\"next_step\":\"归档\"}]", acOut,
                    sizeof(acOut), &u32Valid),
                DM_OK);
  ASSERT_EQ_INT(u32Valid, 1);
  ASSERT_TRUE(0 ==
              strcmp(acOut, "[{\"name\":\"发布\",\"done\":1,\"total\":1,\"next_step\":\"归档\"}]"));
  printf("[PASS] P1-#2 bf_ws_sanitize_stages_json compat\n");
}

static void test_ws_real_hooks_copy_and_full_backup_v3(void)
{
  char acBase1[256], acDb1[320], acWork[320], acExtraDir[320], acBak1[320];
  char acBase2[256], acDb2[320], acBak2[320];
  char *acExportedV3 = (char *)dm_calloc_tag(1u, 32768u, DM_MEM_TAG_SCENARIO);
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_tool_opt_st stToolOpt;
  test_ws_ctx_st *pstWsCtx =
      (test_ws_ctx_st *)dm_calloc_tag(1u, sizeof(*pstWsCtx), DM_MEM_TAG_SCENARIO);
  ws_closeout_wait_st *pstW =
      (ws_closeout_wait_st *)dm_calloc_tag(1u, sizeof(*pstW), DM_MEM_TAG_SCENARIO);
#define stWsCtx (*pstWsCtx)
#define stW (*pstW)
  bf_ws_proj_create_req_st stCre;
  bf_ws_proj_update_req_st stUpd;
  bf_ws_proj_copy_req_st stCopy;
  int64 i64SrcProjID = 0;
  int64 i64RoleID = 0;
  int64 i64GrpID = 0;
  int64 i64MgrBotID = 0;
  int64 i64WorkerBotID = 0;
  int64 i64WorkerDmConvID = 0;
  int64 i64CopyTeamNoMemProj = 0;
  int64 i64CopyTeamMemProj = 0;
  int64 i64DeepCopyProj = 0;
  int64 i64Task1ID = 0;
  const char *pcHostOs = dm_os_platform_tag();

  make_temp_dir("co_src", acBase1, sizeof(acBase1));
  (void)dm_fs_mkdir_p(acBase1, 0755);
  (void)snprintf(acDb1, sizeof(acDb1), "%s/src.db", acBase1);
  (void)snprintf(acWork, sizeof(acWork), "%s/work", acBase1);
  (void)snprintf(acExtraDir, sizeof(acExtraDir), "%s/extra_a", acBase1);
  (void)snprintf(acBak1, sizeof(acBak1), "%s/bak", acBase1);
  (void)dm_fs_mkdir_p(acWork, 0755);
  (void)dm_fs_mkdir_p(acExtraDir, 0755);
  (void)dm_fs_mkdir_p(acBak1, 0755);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb1), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_mac";
  stWsHooks.pcLocalOs = pcHostOs;
  stWsHooks.pcBackupDir = acBak1;
  bf_ws_wire_default_hooks(&stWsHooks);
  ASSERT_EQ_INT(bf_biz_workspace_init(&stWsHooks), DM_OK);

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_mac";
  ASSERT_EQ_INT(bf_biz_chat_init(&stChatHooks), DM_OK);
  ASSERT_EQ_INT(bf_biz_task_init(NULL), DM_OK);
  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acBase1;
  ASSERT_EQ_INT(bf_biz_tool_init(&stToolOpt), DM_OK);
  ASSERT_EQ_INT(bf_biz_tool_migrate_db(dm_db_init_handle()), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 1. 构建完整源项目（Role + Group + Manager + Worker + extra_dir + memory + 群聊 + session_ref）
   */
  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  memset(&stCre, 0, sizeof(stCre));
  stCre.pcName = "RealSrcProj";
  stCre.pcWorkDir = acWork;
  stCre.pcStage = "开发中";
  stCre.pcDesc = "真实源项目描述";
  ASSERT_EQ_INT(bf_ws_proj_create(&stCre, on_create_done, &stWsCtx), DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  i64SrcProjID = stWsCtx.stCreate.i64ID;
  ASSERT_TRUE(stWsCtx.stCreate.i64ManagerBotID > 0);
  ASSERT_TRUE(stWsCtx.stCreate.i64DmConvID > 0);
  i64MgrBotID = stWsCtx.stCreate.i64ManagerBotID;

  {
    bf_chat_role_st stR;
    memset(&stR, 0, sizeof(stR));
    stR.i64ProjID = i64SrcProjID;
    (void)snprintf(stR.acName, sizeof(stR.acName), "核心开发角色");
    (void)snprintf(stR.acRolePrompt, sizeof(stR.acRolePrompt), "严守零警告与零泄漏");
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_role_upsert(&stR, on_co_id, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.iRc, DM_OK);
    i64RoleID = stW.i64ID;
  }
  {
    bf_chat_group_st stG;
    memset(&stG, 0, sizeof(stG));
    stG.i64ProjID = i64SrcProjID;
    (void)snprintf(stG.acName, sizeof(stG.acName), "研发组");
    stG.i32SortOrder = 1;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_group_upsert(&stG, on_co_id, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.iRc, DM_OK);
    i64GrpID = stW.i64ID;
  }
  {
    bf_chat_bot_create_in_st stB;
    memset(&stB, 0, sizeof(stB));
    stB.i64ProjID = i64SrcProjID;
    stB.i64GroupID = i64GrpID;
    stB.pcName = "Coder";
    stB.pcRole = "C内核开发";
    stB.i64RoleID = i64RoleID;
    stB.pcVendor = "claude";
    stB.pcPermMode = "bypassPermissions";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_bot_create(&stB, on_co_bot_create, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.iRc, DM_OK);
    i64WorkerBotID = stW.stBotOut.i64BotID;
    i64WorkerDmConvID = stW.stBotOut.i64DmConvID;

    /* 已有自动创建的一级项目管理时，chat.proj.update 不可替换 manager_bot_id */
    memset(&stWsCtx, 0, sizeof(stWsCtx));
    stWsCtx.iPending = 1;
    memset(&stUpd, 0, sizeof(stUpd));
    stUpd.i64ID = i64SrcProjID;
    stUpd.u32Mask = BF_PROJ_PATCH_MANAGER_BOT;
    stUpd.i64ManagerBotID = i64WorkerBotID;
    ASSERT_EQ_INT(bf_ws_proj_update(&stUpd, on_get_done, &stWsCtx), DM_OK);
    wait_until_done(&stWsCtx.iPending);
    ASSERT_EQ_INT(stWsCtx.iRc, BF_CHAT_E_MANAGER_PROTECTED);
  }
  {
    const char *apcDirs[1] = {acExtraDir};
    memset(&stWsCtx, 0, sizeof(stWsCtx));
    stWsCtx.iPending = 1;
    ASSERT_EQ_INT(bf_ws_extra_dirs_set(i64WorkerBotID, "dev_mac", pcHostOs, DM_FALSE, apcDirs, NULL,
                                       1u, on_extra_done, &stWsCtx),
                  DM_OK);
    wait_until_done(&stWsCtx.iPending);
    ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  }
  {
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_mem_set("bot", i64WorkerBotID, "源Bot私有记忆XYZ",
                                  strlen("源Bot私有记忆XYZ"), DM_FALSE, i64SrcProjID, 0, on_co_mem,
                                  &stW),
                  DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.iRc, DM_OK);
  }
  {
    int64 ai64M[2] = {i64MgrBotID, i64WorkerBotID};
    bf_chat_conv_create_in_st stC;
    memset(&stC, 0, sizeof(stC));
    stC.i64ProjID = i64SrcProjID;
    stC.pcKind = "named_group";
    stC.pcTitle = "核心开发群";
    stC.i64GroupID = i64GrpID;
    stC.pi64MemberBotIDs = ai64M;
    stC.u32MemberCount = 2u;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_conv_create(&stC, on_co_id, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.iRc, DM_OK);
  }
  {
    bf_chat_session_ref_st stS;
    memset(&stS, 0, sizeof(stS));
    stS.i64BotID = i64WorkerBotID;
    stS.i64ConvID = i64WorkerDmConvID;
    (void)snprintf(stS.acDeviceID, sizeof(stS.acDeviceID), "dev_mac");
    (void)snprintf(stS.acVendor, sizeof(stS.acVendor), "claude");
    (void)snprintf(stS.acNativeSessID, sizeof(stS.acNativeSessID), "orig-sess-must-not-copy");
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_session_upsert(&stS, on_co_rc, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.iRc, DM_OK);
  }

  /* 2a. copy_team (bCopyMemory=DM_FALSE): 角色/分组/Bot/绑定/extra_dir全复制，无记忆、无群聊、0
   * session */
  memset(&stCopy, 0, sizeof(stCopy));
  stCopy.i64SrcProjID = i64SrcProjID;
  stCopy.pcName = "TeamNoMem";
  stCopy.bDeepCopy = DM_FALSE;
  stCopy.bCopyMemory = DM_FALSE;
  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_proj_copy(&stCopy, on_create_done, &stWsCtx), DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  i64CopyTeamNoMemProj = stWsCtx.stCreate.i64ID;
  ASSERT_TRUE(stWsCtx.stCreate.i64ManagerBotID > 0);
  ASSERT_TRUE(stWsCtx.stCreate.i64ManagerBotID != i64MgrBotID);
  ASSERT_EQ_INT(bf_ws_is_manager_bot(i64CopyTeamNoMemProj, stWsCtx.stCreate.i64ManagerBotID),
                DM_TRUE);
  drain_loop();

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_role_list(i64CopyTeamNoMemProj, on_co_role_list, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.u32RoleCnt, 1);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_group_list(i64CopyTeamNoMemProj, on_co_group_list, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.u32GroupCnt, 1);

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_list(i64CopyTeamNoMemProj, DM_TRUE, on_co_bot_list, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.u32BotCnt, 2);
  {
    int64 i64NewCoderID = 0;
    uint32 u32I = 0u;
    char aacDirs[BF_WS_EXTRA_DIR_MAX][BF_WS_PATH_CAP];
    uint32 u32DirCnt = 0u;
    for (u32I = 0u; u32I < stW.u32BotCnt; u32I++)
    {
      if (0 == strcmp(stW.astBots[u32I].acName, "Coder"))
      {
        i64NewCoderID = stW.astBots[u32I].i64ID;
        ASSERT_TRUE(0 == strcmp(stW.astBots[u32I].acRole, "C内核开发"));
        ASSERT_TRUE(0 == strcmp(stW.astBots[u32I].acPermMode, "bypassPermissions"));
      }
    }
    ASSERT_TRUE(i64NewCoderID > 0);
    ASSERT_EQ_INT(bf_ws_list_extra_dirs(i64NewCoderID, "dev_mac", aacDirs, &u32DirCnt), DM_OK);
    ASSERT_EQ_INT(u32DirCnt, 1);

    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_mem_get("bot", i64NewCoderID, on_co_mem, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_TRUE('\0' == stW.acMem[0]);

    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_session_list(i64NewCoderID, on_co_sess_list, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.u32SessCnt, 0);
  }
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_list(i64CopyTeamNoMemProj, DM_FALSE, on_co_conv_list, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.u32ConvCnt, 2); /* 仅 2 个 dm_human，不含 named_group */

  /* 2b. copy_team (bCopyMemory=DM_TRUE): 含私有记忆 */
  stCopy.pcName = "TeamWithMem";
  stCopy.bDeepCopy = DM_FALSE;
  stCopy.bCopyMemory = DM_TRUE;
  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_proj_copy(&stCopy, on_create_done, &stWsCtx), DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  i64CopyTeamMemProj = stWsCtx.stCreate.i64ID;
  drain_loop();
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_list(i64CopyTeamMemProj, DM_TRUE, on_co_bot_list, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  {
    int64 i64NewCoderID = 0;
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < stW.u32BotCnt; u32I++)
    {
      if (0 == strcmp(stW.astBots[u32I].acName, "Coder"))
        i64NewCoderID = stW.astBots[u32I].i64ID;
    }
    ASSERT_TRUE(i64NewCoderID > 0);
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_mem_get("bot", i64NewCoderID, on_co_mem, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_TRUE(0 == strcmp(stW.acMem, "源Bot私有记忆XYZ"));
  }

  /* 2c. deep_copy: 强制复制记忆 + 复制 named_group 群聊 + 0 session_ref */
  stCopy.pcName = "DeepFork";
  stCopy.bDeepCopy = DM_TRUE;
  stCopy.bCopyMemory = DM_FALSE;
  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_proj_copy(&stCopy, on_create_done, &stWsCtx), DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  i64DeepCopyProj = stWsCtx.stCreate.i64ID;
  ASSERT_TRUE(stWsCtx.stCreate.i64ManagerBotID > 0);
  drain_loop();

  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_conv_list(i64DeepCopyProj, DM_FALSE, on_co_conv_list, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  ASSERT_EQ_INT(stW.u32ConvCnt, 3); /* 2 dm_human + 1 named_group */
  {
    bool_t bHasGrp = DM_FALSE;
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < stW.u32ConvCnt; u32I++)
    {
      if (0 == strcmp(stW.astConvs[u32I].acKind, "named_group"))
      {
        bHasGrp = DM_TRUE;
        ASSERT_EQ_INT(stW.astConvs[u32I].u32MemberCount, 2);
      }
    }
    ASSERT_TRUE(bHasGrp);
  }
  memset(&stW, 0, sizeof(stW));
  stW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_list(i64DeepCopyProj, DM_TRUE, on_co_bot_list, &stW), DM_OK);
  wait_until_done(&stW.iPending);
  {
    int64 i64NewCoderID = 0;
    uint32 u32I = 0u;
    for (u32I = 0u; u32I < stW.u32BotCnt; u32I++)
    {
      if (0 == strcmp(stW.astBots[u32I].acName, "Coder"))
        i64NewCoderID = stW.astBots[u32I].i64ID;
    }
    ASSERT_TRUE(i64NewCoderID > 0);
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_mem_get("bot", i64NewCoderID, on_co_mem, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_TRUE(0 == strcmp(stW.acMem, "源Bot私有记忆XYZ"));
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_session_list(i64NewCoderID, on_co_sess_list, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.u32SessCnt, 0);
  }
  printf("[PASS] P0-#1 real bf_ws_wire_default_hooks copy_team & deep_copy\n");

  /* 3. P1-#3: 写入 B3 任务/批次/决策/日程/暂停 + B4 附件索引/策略/目录 -> 导出 v3 -> 干净新库导入
   */
  {
    bf_task_batch_sub_req_st stSub;
    bf_task_batch_create_req_st stBReq;
    bf_task_create_req_st stTReq;
    bf_task_decision_create_req_st stDReq;
    bf_task_schedule_upsert_req_st stSReq;
    co_tool_seed_ctx_st stToolSeed;

    memset(&stSub, 0, sizeof(stSub));
    stSub.pcTitle = "BatchSub1";
    stSub.i64AssigneeBotID = i64WorkerBotID;
    memset(&stBReq, 0, sizeof(stBReq));
    stBReq.i64ProjID = i64SrcProjID;
    stBReq.pcTitle = "ParallelBatch1";
    stBReq.pcMode = "ALL";
    stBReq.i64WakeupBotID = i64MgrBotID;
    stBReq.pstTasks = &stSub;
    stBReq.u32TaskCount = 1u;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_task_batch_create(&stBReq, on_co_batch_create, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.iRc, DM_OK);

    memset(&stTReq, 0, sizeof(stTReq));
    stTReq.i64ProjID = i64SrcProjID;
    stTReq.i64AssigneeBotID = i64WorkerBotID;
    stTReq.pcTitle = "UpstreamTask";
    stTReq.pcStage = "研发";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_task_create(&stTReq, on_co_task_create, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.iRc, DM_OK);
    i64Task1ID = stW.stTaskRes.i64ID;

    stTReq.pcTitle = "DownstreamTask";
    stTReq.i64UpstreamID = i64Task1ID;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_task_create(&stTReq, on_co_task_create, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.iRc, DM_OK);

    memset(&stDReq, 0, sizeof(stDReq));
    stDReq.i64ProjID = i64SrcProjID;
    stDReq.i64ConvID = i64WorkerDmConvID;
    stDReq.i64BotID = i64WorkerBotID;
    stDReq.pcTitle = "封版审批";
    stDReq.pcContextText = "请确认发布";
    stDReq.bRequired = DM_TRUE;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_task_decision_create(&stDReq, on_co_dec_create, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.iRc, DM_OK);

    memset(&stSReq, 0, sizeof(stSReq));
    stSReq.i64ProjID = i64SrcProjID;
    stSReq.i64BotID = i64WorkerBotID;
    stSReq.pcExpr = "every:3600s";
    stSReq.pcPrompt = "每日巡检";
    stSReq.bEnabled = DM_TRUE;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_task_schedule_upsert(&stSReq, on_co_sched_upsert, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.iRc, DM_OK);

    {
      char acBotIdStr[32];
      (void)snprintf(acBotIdStr, sizeof(acBotIdStr), "%lld", (long long)i64WorkerBotID);
      memset(&stW, 0, sizeof(stW));
      stW.iPending = 1;
      ASSERT_EQ_INT(
          bf_task_pause("bot", acBotIdStr, i64SrcProjID, "测试暂停", DM_FALSE, on_co_pause, &stW),
          DM_OK);
      wait_until_done(&stW.iPending);
      ASSERT_EQ_INT(stW.iRc, DM_OK);
    }

    memset(&stToolSeed, 0, sizeof(stToolSeed));
    stToolSeed.iPending = 1;
    stToolSeed.i64ProjID = i64SrcProjID;
    stToolSeed.i64BotID = i64WorkerBotID;
    stToolSeed.i64ConvID = i64WorkerDmConvID;
    (void)snprintf(stToolSeed.acDir, sizeof(stToolSeed.acDir), "%s", acExtraDir);
    (void)snprintf(stToolSeed.acFile, sizeof(stToolSeed.acFile), "%s/spec.txt", acExtraDir);
    ASSERT_EQ_INT(dm_db_submit(co_tool_seed_db_job, co_tool_seed_done, &stToolSeed), DM_OK);
    wait_until_done(&stToolSeed.iPending);
    ASSERT_EQ_INT(stToolSeed.iRc, DM_OK);
  }

  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_export_snapshot(DM_TRUE, NULL, on_export_done, &stWsCtx), DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stWsCtx.u32ExportVersion, 3);
  ASSERT_TRUE(NULL != strstr(stWsCtx.acExportPayload, "\"task_batches\":["));
  ASSERT_TRUE(NULL != strstr(stWsCtx.acExportPayload, "\"tasks\":["));
  ASSERT_TRUE(NULL != strstr(stWsCtx.acExportPayload, "\"task_decisions\":["));
  ASSERT_TRUE(NULL != strstr(stWsCtx.acExportPayload, "\"schedules\":["));
  ASSERT_TRUE(NULL != strstr(stWsCtx.acExportPayload, "\"task_pauses\":["));
  ASSERT_TRUE(NULL != strstr(stWsCtx.acExportPayload, "\"attach_policy\":{\"retention_days\":45}"));
  ASSERT_TRUE(NULL != strstr(stWsCtx.acExportPayload, "\"attach_dirs\":["));
  ASSERT_TRUE(NULL != strstr(stWsCtx.acExportPayload, "\"attachments\":["));
  (void)snprintf(acExportedV3, 32768u, "%s", stWsCtx.acExportPayload);

  /* 关闭源库，打开干净新库恢复 */
  drain_loop();
  bf_biz_tool_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sched_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();

  make_temp_dir("co_dst", acBase2, sizeof(acBase2));
  (void)dm_fs_mkdir_p(acBase2, 0755);
  (void)snprintf(acDb2, sizeof(acDb2), "%s/dst.db", acBase2);
  (void)snprintf(acBak2, sizeof(acBak2), "%s/bak", acBase2);
  (void)dm_fs_mkdir_p(acBak2, 0755);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb2), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_mac";
  stWsHooks.pcLocalOs = pcHostOs;
  stWsHooks.pcBackupDir = acBak2;
  bf_ws_wire_default_hooks(&stWsHooks);
  ASSERT_EQ_INT(bf_biz_workspace_init(&stWsHooks), DM_OK);
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_mac";
  ASSERT_EQ_INT(bf_biz_chat_init(&stChatHooks), DM_OK);
  ASSERT_EQ_INT(bf_biz_task_init(NULL), DM_OK);
  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acBase2;
  ASSERT_EQ_INT(bf_biz_tool_init(&stToolOpt), DM_OK);
  ASSERT_EQ_INT(bf_biz_tool_migrate_db(dm_db_init_handle()), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 首次导入 v3 备份 */
  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_import_snapshot("v3_restore", acExportedV3, strlen(acExportedV3),
                                      on_import_done, &stWsCtx),
                DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedProjs, 4);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedTaskBatches, 1);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedTasks, 3); /* 1 batch sub + 2 DAG tasks */
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedTaskDecisions, 1);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedSchedules, 1);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedAttachments, 1);
  drain_loop();

  /* 核验恢复后的数据完整性（含 DAG upstream_id 重连与工具策略/附件） */
  {
    int64 i64RestoredProjID = 0;
    int64 i64UpID = 0;
    int64 i64DownUpRef = 0;
    uint32 u32I = 0u;
    bf_task_list_filter_st stFlt;
    co_tool_seed_ctx_st stVer;

    memset(&stWsCtx, 0, sizeof(stWsCtx));
    stWsCtx.iPending = 1;
    ASSERT_EQ_INT(bf_ws_proj_list(DM_TRUE, "dev_mac", on_list_done, &stWsCtx), DM_OK);
    wait_until_done(&stWsCtx.iPending);
    for (u32I = 0u; u32I < stWsCtx.u32ListCount; u32I++)
    {
      if (0 == strcmp(stWsCtx.astList[u32I].acName, "RealSrcProj"))
      {
        i64RestoredProjID = stWsCtx.astList[u32I].i64ID;
      }
    }
    ASSERT_TRUE(i64RestoredProjID > 0);

    memset(&stFlt, 0, sizeof(stFlt));
    stFlt.i64ProjID = i64RestoredProjID;
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_task_list(&stFlt, on_co_task_list, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.u32TaskCnt, 3);
    for (u32I = 0u; u32I < stW.u32TaskCnt; u32I++)
    {
      if (0 == strcmp(stW.astTasks[u32I].acTitle, "UpstreamTask"))
      {
        i64UpID = stW.astTasks[u32I].i64ID;
      }
      if (0 == strcmp(stW.astTasks[u32I].acTitle, "DownstreamTask"))
      {
        i64DownUpRef = stW.astTasks[u32I].i64UpstreamID;
      }
    }
    ASSERT_TRUE(i64UpID > 0);
    ASSERT_EQ_INT(i64DownUpRef, i64UpID);

    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_task_decision_list(i64RestoredProjID, NULL, on_co_dec_list, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.u32DecCnt, 1);

    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_task_schedule_list(i64RestoredProjID, 0, on_co_sched_list, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.u32SchedCnt, 1);

    memset(&stVer, 0, sizeof(stVer));
    stVer.iPending = 1;
    stVer.i64ProjID = i64RestoredProjID;
    ASSERT_EQ_INT(dm_db_submit(co_tool_verify_db_job, co_tool_seed_done, &stVer), DM_OK);
    wait_until_done(&stVer.iPending);
    ASSERT_EQ_INT(stVer.iRc, DM_OK);
    ASSERT_EQ_INT(stVer.i32DaysOut, 45);
    ASSERT_EQ_INT(stVer.u32AttachCntOut, 1);
    ASSERT_EQ_INT(stVer.u32DirCntOut, 1);
  }

  /* 二次重复导入同份 v3 备份：0 重复导入，skipped_duplicates > 0 */
  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_import_snapshot("v3_restore", acExportedV3, strlen(acExportedV3),
                                      on_import_done, &stWsCtx),
                DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedProjs, 0);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedTaskBatches, 0);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedTasks, 0);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedTaskDecisions, 0);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedSchedules, 0);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedAttachments, 0);
  ASSERT_TRUE(stWsCtx.stImport.u32SkippedDups >= 10u);

  /* 旧版 v2 备份（无 tasks/schedules/attachments 键）导入返 DM_OK */
  {
    const char *pcV2 =
        "{\"version\":2,\"projects\":[{\"proj_uid\":\"legacy-v2-proj-1\",\"name\":\"V2Proj\"}],"
        "\"extra\":{\"roles\":[],\"groups\":[],\"bots\":[],\"convs\":[],\"msgs\":[],"
        "\"global_memory\":\"\"}}";
    memset(&stWsCtx, 0, sizeof(stWsCtx));
    stWsCtx.iPending = 1;
    ASSERT_EQ_INT(bf_ws_import_snapshot("v2_compat", pcV2, strlen(pcV2), on_import_done, &stWsCtx),
                  DM_OK);
    wait_until_done(&stWsCtx.iPending);
    ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedProjs, 1);
    ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedTasks, 0);
    ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedSchedules, 0);
    ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedAttachments, 0);
  }

  drain_loop();
  bf_biz_tool_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sched_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();
  (void)dm_fs_rm_rf(acBase1);
  (void)dm_fs_rm_rf(acBase2);
#undef stW
#undef stWsCtx
  dm_free_tag(pstW);
  dm_free_tag(pstWsCtx);
  dm_free_tag(acExportedV3);
  printf("[PASS] P1-#3 full DB v3 export/restore, idempotent re-import & v2 compat\n");
}

typedef struct w2b_botdir_wait
{
  int iPending;
  int iRc;
  char acDir[BF_WS_PATH_CAP];
} w2b_botdir_wait_st;

static void on_w2b_botdir(dm_in int iRc, dm_in const bf_ws_bot_dir_st *pstDir, dm_io void *pvUser)
{
  w2b_botdir_wait_st *pstW = (w2b_botdir_wait_st *)pvUser;
  pstW->iRc = iRc;
  (void)snprintf(pstW->acDir, sizeof(pstW->acDir), "%s",
                 (NULL != pstDir) ? pstDir->acLocalWorkDir : "");
  pstW->iPending--;
}

static void test_w2b_workspace_bot_work_dir(void)
{
  char acBase[256];
  char acDbPath[320];
  char acProjDir[320];
  char acWtDir[320];
  char acWtSrcDir[360];
  char acWtFile[400];
  char acOtherDir[320];
  char acOtherFile[400];
  char acResolved[BF_WS_PATH_CAP];
  char acReal[BF_WS_PATH_CAP];
  bool_t bExists = DM_FALSE;
  bf_svc_sync_opt_st stSyncOpt;
  test_ws_ctx_st *pstWsCtx =
      (test_ws_ctx_st *)dm_calloc_tag(1u, sizeof(*pstWsCtx), DM_MEM_TAG_SCENARIO);
  ws_closeout_wait_st *pstBotW =
      (ws_closeout_wait_st *)dm_calloc_tag(1u, sizeof(*pstBotW), DM_MEM_TAG_SCENARIO);
#define stWsCtx (*pstWsCtx)
#define stBotW (*pstBotW)
  w2b_botdir_wait_st stBdW;
  bf_ws_proj_create_req_st stCre;
  bf_chat_bot_create_in_st stBIn;
  int64 i64ProjID = 0;
  char acProjUID[64];
  int64 i64BotAID = 0;
  char acBotAUID[64];
  int64 i64BotBID = 0;
  char acBotBUID[64];
  FILE *pF = NULL;

  make_temp_dir("w2b_botdir", acBase, sizeof(acBase));
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/w2b_ws.db", acBase);
  (void)snprintf(acProjDir, sizeof(acProjDir), "%s/proj_main", acBase);
  (void)snprintf(acWtDir, sizeof(acWtDir), "%s/wt_core", acBase);
  (void)snprintf(acWtSrcDir, sizeof(acWtSrcDir), "%s/src", acWtDir);
  (void)snprintf(acWtFile, sizeof(acWtFile), "%s/a.c", acWtSrcDir);
  (void)snprintf(acOtherDir, sizeof(acOtherDir), "%s/other_dir", acBase);
  (void)snprintf(acOtherFile, sizeof(acOtherFile), "%s/b.c", acOtherDir);

  ASSERT_EQ_INT(dm_fs_mkdir_p(acProjDir, 0700), DM_OK);
  ASSERT_EQ_INT(dm_fs_mkdir_p(acWtSrcDir, 0700), DM_OK);
  ASSERT_EQ_INT(dm_fs_mkdir_p(acOtherDir, 0700), DM_OK);
  pF = fopen(acWtFile, "wb");
  ASSERT_TRUE(NULL != pF);
  (void)fputs("int a = 1;\n", pF);
  (void)fclose(pF);
  pF = fopen(acOtherFile, "wb");
  ASSERT_TRUE(NULL != pF);
  (void)fputs("int b = 2;\n", pF);
  (void)fclose(pF);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev_mac";
  ASSERT_EQ_INT(bf_svc_sync_init(&stSyncOpt), DM_OK);
  ASSERT_EQ_INT(bf_biz_workspace_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_biz_chat_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 创建项目 + 绑定主目录 + 创建 Bot A / Bot B */
  memset(&stCre, 0, sizeof(stCre));
  stCre.pcName = "WorktreeProj";
  stCre.pcWorkDir = acProjDir;
  stCre.pcDeviceID = "dev_mac";
  stCre.pcVendor = "claude";
  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_proj_create(&stCre, on_create_done, &stWsCtx), DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  i64ProjID = stWsCtx.stCreate.i64ID;
  (void)snprintf(acProjUID, sizeof(acProjUID), "%s", stWsCtx.stCreate.acProjUID);

  memset(&stBIn, 0, sizeof(stBIn));
  stBIn.i64ProjID = i64ProjID;
  stBIn.pcName = "CoreBotA";
  stBIn.pcVendor = "claude";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_co_bot_create, &stBotW), DM_OK);
  wait_until_done(&stBotW.iPending);
  ASSERT_EQ_INT(stBotW.iRc, DM_OK);
  i64BotAID = stBotW.stBotOut.i64BotID;
  (void)snprintf(acBotAUID, sizeof(acBotAUID), "%s", stBotW.stBotOut.acBotUID);

  stBIn.pcName = "CoreBotB";
  memset(&stBotW, 0, sizeof(stBotW));
  stBotW.iPending = 1;
  ASSERT_EQ_INT(bf_chat_bot_create(&stBIn, on_co_bot_create, &stBotW), DM_OK);
  wait_until_done(&stBotW.iPending);
  ASSERT_EQ_INT(stBotW.iRc, DM_OK);
  i64BotBID = stBotW.stBotOut.i64BotID;
  (void)snprintf(acBotBUID, sizeof(acBotBUID), "%s", stBotW.stBotOut.acBotUID);

  /* TC-L1-44(1): 路径穿越与空参数必须被拦截 */
  {
    const char *pcHostOs = dm_os_platform_tag();
    ASSERT_EQ_INT(bf_ws_bot_work_dir_set(acBotAUID, "dev_mac", "mac", "/tmp/../escape",
                                         on_w2b_botdir, &stBdW),
                  BF_WS_E_PATH_INVALID);
    ASSERT_EQ_INT(bf_ws_bot_work_dir_set("", "dev_mac", pcHostOs, acWtDir, on_w2b_botdir, &stBdW),
                  DM_INVALID);

    /* TC-L1-44(2): 写入 Bot A 独立目录 + 查询回显 */
    memset(&stBdW, 0, sizeof(stBdW));
    stBdW.iPending = 1;
    ASSERT_EQ_INT(
        bf_ws_bot_work_dir_set(acBotAUID, "dev_mac", pcHostOs, acWtDir, on_w2b_botdir, &stBdW),
        DM_OK);
    wait_until_done(&stBdW.iPending);
    ASSERT_EQ_INT(stBdW.iRc, DM_OK);
    ASSERT_TRUE(NULL != strstr(stBdW.acDir, "wt_core"));
  }

  memset(&stBdW, 0, sizeof(stBdW));
  stBdW.iPending = 1;
  ASSERT_EQ_INT(bf_ws_bot_work_dir_get(acBotAUID, "dev_mac", on_w2b_botdir, &stBdW), DM_OK);
  wait_until_done(&stBdW.iPending);
  ASSERT_EQ_INT(stBdW.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stBdW.acDir, "wt_core"));

  /* TC-L1-45: Bot A 命中独立 work_dir，Bot B 未设返 DM_NOT_FOUND（回落项目主目录）；白名单放行
   * wt_core/src/a.c 拦截 other_dir/b.c */
  ASSERT_EQ_INT(
      bf_ws_resolve_bot_dir(acBotAUID, "dev_mac", acResolved, sizeof(acResolved), &bExists), DM_OK);
  ASSERT_EQ_INT(bExists, DM_TRUE);
  ASSERT_TRUE(NULL != strstr(acResolved, "wt_core"));

  ASSERT_EQ_INT(
      bf_ws_resolve_bot_dir(acBotBUID, "dev_mac", acResolved, sizeof(acResolved), &bExists),
      DM_NOT_FOUND);
  ASSERT_EQ_INT(
      bf_ws_resolve_local_dir(acProjUID, "dev_mac", acResolved, sizeof(acResolved), &bExists),
      DM_OK);
  ASSERT_TRUE(NULL != strstr(acResolved, "proj_main"));

  ASSERT_EQ_INT(bf_ws_check_path_in_workspace(acProjUID, i64BotAID, "dev_mac", acWtFile, acReal,
                                              sizeof(acReal)),
                DM_OK);
  ASSERT_EQ_INT(bf_ws_check_path_in_workspace(acProjUID, i64BotAID, "dev_mac", acOtherFile, acReal,
                                              sizeof(acReal)),
                BF_WS_E_PATH_FORBIDDEN);
  ASSERT_EQ_INT(bf_ws_check_path_in_workspace(acProjUID, i64BotBID, "dev_mac", acWtFile, acReal,
                                              sizeof(acReal)),
                BF_WS_E_PATH_FORBIDDEN);

  /* TC-L1-44(3): 导出快照 JSON 绝不含本机 wt_core 路径字符串（严守路径隐私红线） */
  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_export_snapshot(DM_TRUE, NULL, on_export_done, &stWsCtx), DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  ASSERT_TRUE(NULL == strstr(stWsCtx.acExportPayload, "wt_core"));
  ASSERT_TRUE(NULL == strstr(stWsCtx.acExportPayload, "ws_bot_work_dir"));

  /* TC-L1-44(4): 模拟重启后从 SQLite 恢复内存镜像 + 清空恢复回落项目主目录 */
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbPath), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(&stSyncOpt), DM_OK);
  ASSERT_EQ_INT(bf_biz_workspace_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_biz_chat_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  ASSERT_EQ_INT(
      bf_ws_resolve_bot_dir(acBotAUID, "dev_mac", acResolved, sizeof(acResolved), &bExists), DM_OK);
  ASSERT_TRUE(NULL != strstr(acResolved, "wt_core"));

  memset(&stBdW, 0, sizeof(stBdW));
  stBdW.iPending = 1;
  ASSERT_EQ_INT(
      bf_ws_bot_work_dir_set(acBotAUID, "dev_mac", dm_os_platform_tag(), "", on_w2b_botdir, &stBdW),
      DM_OK);
  wait_until_done(&stBdW.iPending);
  ASSERT_EQ_INT(stBdW.iRc, DM_OK);
  ASSERT_TRUE('\0' == stBdW.acDir[0]);

  ASSERT_EQ_INT(
      bf_ws_resolve_bot_dir(acBotAUID, "dev_mac", acResolved, sizeof(acResolved), &bExists),
      DM_NOT_FOUND);

  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();
  (void)dm_fs_rm_rf(acBase);
#undef stBotW
#undef stWsCtx
  dm_free_tag(pstBotW);
  dm_free_tag(pstWsCtx);
  printf("[PASS] W2-B bot work_dir (TC-L1-44 & TC-L1-45)\n");
}

typedef struct bf610_ws_db_ctx
{
  int iPending;
  int iRc;
  int64 i64ProjID;
  int64 i64BotID;
  int64 i64BigConvID;
  int64 ai64Counts[6];
  char acProjName[128];
  char acBotMem[128];
  char acDirtyBody[128];
  char *pcRoleJson;
  char *pcGroupJson;
  char *pcBotJson;
  char *pcConv1Json;
  char *pcConv2Json;
  char *pcMsgJson;
} bf610_ws_db_ctx_st;

static int64 bf610_query_i64(dm_in dm_db_st *pstDb, dm_in const char *pcSql)
{
  dm_stmt_st *pstS = NULL;
  int64 i64V = 0;

  if (DM_OK == dm_db_prep(pstDb, pcSql, &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
      i64V = dm_db_col_int64(pstS, 0);
    dm_db_finalize(pstS);
  }
  return i64V;
}

static int bf610_exec_sql(dm_in dm_db_st *pstDb, dm_in const char *pcSql)
{
  dm_stmt_st *pstS = NULL;
  int iRc = dm_db_prep(pstDb, pcSql, &pstS);
  if (DM_OK != iRc)
    return iRc;
  iRc = dm_db_step(pstS);
  dm_db_finalize(pstS);
  return iRc;
}

static int bf610_seed_src_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf610_ws_db_ctx_st *pstC = (bf610_ws_db_ctx_st *)pvUser;
  int64 i64ProjID = 0;
  int64 i64RoleID = 0;
  int64 i64GrpID = 0;
  int64 i64BotID = 0;
  int64 i64ConvEmpty = 0;
  int64 i64ConvActive = 0;
  char acSql[1024];
  int iRc = DM_OK;

  iRc = bf610_exec_sql(
      pstDb,
      "INSERT INTO chat_proj(proj_uid, name, stage, description, stages_json, manager_bot_id, "
      "ext_director, archived, sort_order, created_ms, updated_ms) "
      "VALUES('proj_bf610_src', 'MacOrigProj', 'S1', 'src desc', '[]', 0, 0, 0, 2, "
      "1700000001000, 1700000002000);");
  if (DM_OK != iRc)
    return iRc;
  i64ProjID = dm_db_last_rowid(pstDb);

  iRc = bf610_exec_sql(
      pstDb, "INSERT OR REPLACE INTO proj_ui_pref(proj_uid, home_modules_json, updated_ms) "
             "VALUES('proj_bf610_src', '[\"stages\",\"bot-strip\"]', 1700000002000);");
  if (DM_OK != iRc)
    return iRc;

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_role(role_uid, proj_id, name, role_prompt, created_ms, updated_ms) "
      "VALUES('role_bf610_src', %lld, 'ArchRole', 'Design cleanly', 1700000001000, 1700000001000);",
      (long long)i64ProjID);
  iRc = bf610_exec_sql(pstDb, acSql);
  if (DM_OK != iRc)
    return iRc;
  i64RoleID = dm_db_last_rowid(pstDb);

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_group(group_uid, proj_id, name, collapsed, sort_order, created_ms, "
      "updated_ms) VALUES('grp_bf610_src', %lld, 'CoreTeam', 1, 5, 1700000001000, 1700000001000);",
      (long long)i64ProjID);
  iRc = bf610_exec_sql(pstDb, acSql);
  if (DM_OK != iRc)
    return iRc;
  i64GrpID = dm_db_last_rowid(pstDb);

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_bot(bot_uid, proj_id, role_id, group_id, name, role_name, avatar_json, "
      "pinned, hidden, sort_order, handoff_summary, exec_device_id, bind_epoch, created_ms, "
      "updated_ms) VALUES('bot_bf610_src', %lld, %lld, %lld, 'FoxMgr', 'Architect', "
      "'{\"emoji\":\"fox\"}', 1, 0, 7, 0, 'dev_mac', 1, 1700000001000, 1700000001000);",
      (long long)i64ProjID, (long long)i64RoleID, (long long)i64GrpID);
  iRc = bf610_exec_sql(pstDb, acSql);
  if (DM_OK != iRc)
    return iRc;
  i64BotID = dm_db_last_rowid(pstDb);

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT OR REPLACE INTO chat_bot_device_binding(bot_id, device_id, vendor, model, effort, "
      "perm_mode, service_tier, enabled, extra_json, updated_ms) "
      "VALUES(%lld, 'dev_mac', 'agy', 'gemini-4', 'high', 'full_auto', '', 1, '{}', "
      "1700000001000);",
      (long long)i64BotID);
  iRc = bf610_exec_sql(pstDb, acSql);
  if (DM_OK != iRc)
    return iRc;

  (void)snprintf(acSql, sizeof(acSql), "UPDATE chat_proj SET manager_bot_id=%lld WHERE id=%lld;",
                 (long long)i64BotID, (long long)i64ProjID);
  iRc = bf610_exec_sql(pstDb, acSql);
  if (DM_OK != iRc)
    return iRc;

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_conv(conv_uid, proj_id, kind, title, group_id, pinned, dissolved, "
      "last_seq, last_read_seq, last_msg_ms, created_ms, updated_ms) "
      "VALUES('conv_bf610_empty', %lld, 'named_group', 'EmptySidebar', %lld, 1, 0, 0, 0, "
      "1700000003000, 1700000001100, 1700000003000);",
      (long long)i64ProjID, (long long)i64GrpID);
  iRc = bf610_exec_sql(pstDb, acSql);
  if (DM_OK != iRc)
    return iRc;
  i64ConvEmpty = dm_db_last_rowid(pstDb);

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_conv(conv_uid, proj_id, kind, title, group_id, pinned, dissolved, "
      "last_seq, last_read_seq, last_msg_ms, created_ms, updated_ms) "
      "VALUES('conv_bf610_active', %lld, 'dm_human', 'ActiveConv', %lld, 0, 1, 3, 0, "
      "1700000005000, 1700000001200, 1700000005000);",
      (long long)i64ProjID, (long long)i64GrpID);
  iRc = bf610_exec_sql(pstDb, acSql);
  if (DM_OK != iRc)
    return iRc;
  i64ConvActive = dm_db_last_rowid(pstDb);

  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT INTO chat_conv_member(conv_id, bot_id, joined_ms) VALUES(%lld, %lld, 1);",
                 (long long)i64ConvEmpty, (long long)i64BotID);
  iRc = bf610_exec_sql(pstDb, acSql);
  if (DM_OK != iRc)
    return iRc;
  (void)snprintf(acSql, sizeof(acSql),
                 "INSERT INTO chat_conv_member(conv_id, bot_id, joined_ms) VALUES(%lld, %lld, 1);",
                 (long long)i64ConvActive, (long long)i64BotID);
  iRc = bf610_exec_sql(pstDb, acSql);
  if (DM_OK != iRc)
    return iRc;

  (void)snprintf(
      acSql, sizeof(acSql),
      "INSERT INTO chat_msg(msg_uid, conv_id, conv_seq, client_msg_id, sender_type, sender_bot_id, "
      "msg_kind, body_text, card_json, attachments_json, queue_state, reply_to_msg_id, "
      "fed_turn_id, turn_id, status, origin_device_id, created_ms, updated_ms, finished_at_ms) "
      "VALUES('msg_bf610_src', %lld, 3, '', 'bot', %lld, 'text', 'Sparse seq msg', '{}', '[]', "
      "'SENT', 0, 0, 0, 'done', 'dev_mac', 1700000005000, 1700000005000, 1700000005500);",
      (long long)i64ConvActive, (long long)i64BotID);
  iRc = bf610_exec_sql(pstDb, acSql);
  if (DM_OK != iRc)
    return iRc;

  /* 序列化同步载荷供 TC-BF610-L1-03 跨机同账号回放验真 */
  {
    bf__sync_entity_st *pstRole = sync__find_entity("role");
    bf__sync_entity_st *pstGrp = sync__find_entity("group");
    bf__sync_entity_st *pstBot = sync__find_entity("bot");
    bf__sync_entity_st *pstConv = sync__find_entity("conv");
    bf__sync_entity_st *pstMsg = sync__find_entity("msg");
    if ((NULL == pstRole) || (NULL == pstGrp) || (NULL == pstBot) || (NULL == pstConv) ||
        (NULL == pstMsg))
      return DM_NOT_FOUND;
    iRc = pstRole->stReg.pfSerialize(pstDb, "role_bf610_src", &pstC->pcRoleJson,
                                     pstRole->stReg.pvCtx);
    if (DM_OK == iRc)
      iRc = pstGrp->stReg.pfSerialize(pstDb, "grp_bf610_src", &pstC->pcGroupJson,
                                      pstGrp->stReg.pvCtx);
    if (DM_OK == iRc)
      iRc =
          pstBot->stReg.pfSerialize(pstDb, "bot_bf610_src", &pstC->pcBotJson, pstBot->stReg.pvCtx);
    if (DM_OK == iRc)
      iRc = pstConv->stReg.pfSerialize(pstDb, "conv_bf610_empty", &pstC->pcConv1Json,
                                       pstConv->stReg.pvCtx);
    if (DM_OK == iRc)
      iRc = pstConv->stReg.pfSerialize(pstDb, "conv_bf610_active", &pstC->pcConv2Json,
                                       pstConv->stReg.pvCtx);
    if (DM_OK == iRc)
      iRc =
          pstMsg->stReg.pfSerialize(pstDb, "msg_bf610_src", &pstC->pcMsgJson, pstMsg->stReg.pvCtx);
  }
  return iRc;
}

static void bf610_ws_db_done(dm_in int iRc, dm_io void *pvUser)
{
  bf610_ws_db_ctx_st *pstC = (bf610_ws_db_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static int bf610_verify_l1_01_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf610_ws_db_ctx_st *pstC = (bf610_ws_db_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;

  /* chat_proj */
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT id, manager_bot_id, created_ms, updated_ms "
                          "FROM chat_proj WHERE proj_uid='proj_bf610_src';",
                          &pstS))
    return DM_INVALID;
  if (DM_DB_ROW != dm_db_step(pstS))
  {
    dm_db_finalize(pstS);
    return DM_NOT_FOUND;
  }
  pstC->i64ProjID = dm_db_col_int64(pstS, 0);
  pstC->i64BotID = dm_db_col_int64(pstS, 1);
  if ((1700000001000LL != dm_db_col_int64(pstS, 2)) ||
      (1700000002000LL != dm_db_col_int64(pstS, 3)) || (pstC->i64BotID <= 0))
  {
    dm_db_finalize(pstS);
    return DM_INVALID;
  }
  dm_db_finalize(pstS);

  if (1700000002000LL !=
      bf610_query_i64(pstDb,
                      "SELECT updated_ms FROM proj_ui_pref WHERE proj_uid='proj_bf610_src';"))
    return DM_INVALID;
  if (bf610_query_i64(pstDb, "SELECT id FROM chat_role WHERE role_uid='role_bf610_src';") <= 0)
    return DM_INVALID;

  /* chat_group */
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT collapsed, sort_order FROM chat_group "
                          "WHERE group_uid='grp_bf610_src';",
                          &pstS))
    return DM_INVALID;
  if ((DM_DB_ROW != dm_db_step(pstS)) || (1 != dm_db_col_int(pstS, 0)) ||
      (5 != dm_db_col_int(pstS, 1)))
  {
    dm_db_finalize(pstS);
    return DM_INVALID;
  }
  dm_db_finalize(pstS);

  /* chat_bot */
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT id, avatar_json, pinned, hidden, sort_order, handoff_summary "
                          "FROM chat_bot WHERE bot_uid='bot_bf610_src';",
                          &pstS))
    return DM_INVALID;
  if ((DM_DB_ROW != dm_db_step(pstS)) || (pstC->i64BotID != dm_db_col_int64(pstS, 0)) ||
      (0 != strcmp(dm_db_col_text(pstS, 1), "{\"emoji\":\"fox\"}")) ||
      (1 != dm_db_col_int(pstS, 2)) || (0 != dm_db_col_int(pstS, 3)) ||
      (7 != dm_db_col_int(pstS, 4)) || (0 != dm_db_col_int(pstS, 5)))
  {
    dm_db_finalize(pstS);
    return DM_INVALID;
  }
  dm_db_finalize(pstS);

  /* 空会话 last_msg_ms 严禁漂移为 nowMs */
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT pinned, dissolved, last_msg_ms FROM chat_conv "
                          "WHERE conv_uid='conv_bf610_empty';",
                          &pstS))
    return DM_INVALID;
  if ((DM_DB_ROW != dm_db_step(pstS)) || (1 != dm_db_col_int(pstS, 0)) ||
      (0 != dm_db_col_int(pstS, 1)) || (1700000003000LL != dm_db_col_int64(pstS, 2)))
  {
    dm_db_finalize(pstS);
    return DM_INVALID;
  }
  dm_db_finalize(pstS);

  /* 有消息会话 dissolved & last_msg_ms */
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT dissolved, last_msg_ms FROM chat_conv "
                          "WHERE conv_uid='conv_bf610_active';",
                          &pstS))
    return DM_INVALID;
  if ((DM_DB_ROW != dm_db_step(pstS)) || (1 != dm_db_col_int(pstS, 0)) ||
      (1700000005000LL != dm_db_col_int64(pstS, 1)))
  {
    dm_db_finalize(pstS);
    return DM_INVALID;
  }
  dm_db_finalize(pstS);

  /* 稀疏 conv_seq & finished_at_ms */
  if (DM_OK != dm_db_prep(pstDb,
                          "SELECT conv_seq, finished_at_ms FROM chat_msg "
                          "WHERE msg_uid='msg_bf610_src';",
                          &pstS))
    return DM_INVALID;
  if ((DM_DB_ROW != dm_db_step(pstS)) || (3 != dm_db_col_int64(pstS, 0)) ||
      (1700000005500LL != dm_db_col_int64(pstS, 1)))
  {
    dm_db_finalize(pstS);
    return DM_INVALID;
  }
  dm_db_finalize(pstS);

  pstC->ai64Counts[0] = bf610_query_i64(pstDb, "SELECT COUNT(*) FROM chat_proj;");
  pstC->ai64Counts[1] = bf610_query_i64(pstDb, "SELECT COUNT(*) FROM chat_role;");
  pstC->ai64Counts[2] = bf610_query_i64(pstDb, "SELECT COUNT(*) FROM chat_group;");
  pstC->ai64Counts[3] = bf610_query_i64(pstDb, "SELECT COUNT(*) FROM chat_bot;");
  pstC->ai64Counts[4] = bf610_query_i64(pstDb, "SELECT COUNT(*) FROM chat_conv;");
  pstC->ai64Counts[5] = bf610_query_i64(pstDb, "SELECT COUNT(*) FROM chat_msg;");
  return DM_OK;
}

static int bf610_read_counts_and_mem_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf610_ws_db_ctx_st *pstC = (bf610_ws_db_ctx_st *)pvUser;
  dm_stmt_st *pstS = NULL;

  pstC->ai64Counts[0] = bf610_query_i64(pstDb, "SELECT COUNT(*) FROM chat_proj;");
  pstC->ai64Counts[1] = bf610_query_i64(pstDb, "SELECT COUNT(*) FROM chat_role;");
  pstC->ai64Counts[2] = bf610_query_i64(pstDb, "SELECT COUNT(*) FROM chat_group;");
  pstC->ai64Counts[3] = bf610_query_i64(pstDb, "SELECT COUNT(*) FROM chat_bot;");
  pstC->ai64Counts[4] = bf610_query_i64(pstDb, "SELECT COUNT(*) FROM chat_conv;");
  pstC->ai64Counts[5] = bf610_query_i64(pstDb, "SELECT COUNT(*) FROM chat_msg;");
  pstC->acProjName[0] = '\0';
  pstC->acBotMem[0] = '\0';
  pstC->acDirtyBody[0] = '\0';
  if (DM_OK ==
      dm_db_prep(pstDb, "SELECT name FROM chat_proj WHERE proj_uid='proj_bf610_src';", &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
      bf_str_copy(pstC->acProjName, sizeof(pstC->acProjName), dm_db_col_text(pstS, 0));
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT m.content FROM chat_mem_bot m JOIN chat_bot b ON b.id=m.bot_id "
                          "WHERE b.bot_uid='bot_bf610_src';",
                          &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
      bf_str_copy(pstC->acBotMem, sizeof(pstC->acBotMem), dm_db_col_text(pstS, 0));
    dm_db_finalize(pstS);
    pstS = NULL;
  }
  if (DM_OK == dm_db_prep(pstDb,
                          "SELECT body_text FROM chat_msg WHERE msg_uid='msg_bf610_dirty_in';",
                          &pstS))
  {
    if (DM_DB_ROW == dm_db_step(pstS))
      bf_str_copy(pstC->acDirtyBody, sizeof(pstC->acDirtyBody), dm_db_col_text(pstS, 0));
    dm_db_finalize(pstS);
  }
  pstC->i64BigConvID =
      bf610_query_i64(pstDb, "SELECT COUNT(*) FROM chat_msg m JOIN chat_conv c ON c.id=m.conv_id "
                             "WHERE c.conv_uid='conv_bf610_big18m';");
  return DM_OK;
}

static int bf610_sync_replay_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf610_ws_db_ctx_st *pstC = (bf610_ws_db_ctx_st *)pvUser;
  bf__sync_entity_st *pstProj = sync__find_entity("proj");
  bf__sync_entity_st *pstRole = sync__find_entity("role");
  bf__sync_entity_st *pstGrp = sync__find_entity("group");
  bf__sync_entity_st *pstBot = sync__find_entity("bot");
  bf__sync_entity_st *pstConv = sync__find_entity("conv");
  bf__sync_entity_st *pstMsg = sync__find_entity("msg");
  const char *pcProjUpd =
      "{\"proj_uid\":\"proj_bf610_src\",\"name\":\"MacUpdated\",\"stage\":\"S2\","
      "\"description\":\"updated\",\"stages_json\":\"[]\",\"manager_bot_uid\":\"bot_bf610_src\","
      "\"ext_director\":0,\"archived\":0,\"sort_order\":2,\"created_ms\":1700000001000,"
      "\"updated_ms\":1700000009000,\"home_modules_json\":\"[\\\"stages\\\"]\"}";
  int iRc = DM_OK;

  if ((NULL == pstProj) || (NULL == pstRole) || (NULL == pstGrp) || (NULL == pstBot) ||
      (NULL == pstConv) || (NULL == pstMsg))
    return DM_NOT_FOUND;
  iRc = pstProj->stReg.pfApply(pstDb, "proj_bf610_src", pcProjUpd, pstProj->stReg.pvCtx);
  if (DM_OK == iRc)
    iRc = pstRole->stReg.pfApply(pstDb, "role_bf610_src", pstC->pcRoleJson, pstRole->stReg.pvCtx);
  if (DM_OK == iRc)
    iRc = pstGrp->stReg.pfApply(pstDb, "grp_bf610_src", pstC->pcGroupJson, pstGrp->stReg.pvCtx);
  if (DM_OK == iRc)
    iRc = pstBot->stReg.pfApply(pstDb, "bot_bf610_src", pstC->pcBotJson, pstBot->stReg.pvCtx);
  if (DM_OK == iRc)
    iRc =
        pstConv->stReg.pfApply(pstDb, "conv_bf610_empty", pstC->pcConv1Json, pstConv->stReg.pvCtx);
  if (DM_OK == iRc)
    iRc =
        pstConv->stReg.pfApply(pstDb, "conv_bf610_active", pstC->pcConv2Json, pstConv->stReg.pvCtx);
  if (DM_OK == iRc)
    iRc = pstMsg->stReg.pfApply(pstDb, "msg_bf610_src", pstC->pcMsgJson, pstMsg->stReg.pvCtx);
  return iRc;
}

static int bf610_toggle_rb_trigger_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  bf610_ws_db_ctx_st *pstC = (bf610_ws_db_ctx_st *)pvUser;
  if (1 == pstC->i64ProjID)
  {
    return bf610_exec_sql(
        pstDb, "CREATE TEMP TRIGGER bf610_abort_mgr_upd BEFORE UPDATE ON chat_proj "
               "WHEN NEW.proj_uid = 'proj_bf610_rb2' BEGIN SELECT RAISE(ABORT, 'rb'); END;");
  }
  return bf610_exec_sql(pstDb, "DROP TRIGGER IF EXISTS temp.bf610_abort_mgr_upd;");
}

static void bf610_write_big_18mb_file(const char *pcPath)
{
  FILE *pF = fopen(pcPath, "wb");
  char acPad[3600];
  uint32 u32I = 0u;

  ASSERT_TRUE(NULL != pF);
  memset(acPad, 'x', sizeof(acPad) - 1u);
  acPad[sizeof(acPad) - 1u] = '\0';
  (void)fprintf(
      pF, "{\"version\":3,\"projects\":[{\"proj_uid\":\"proj_bf610_big18m\",\"name\":\"Big18M\","
          "\"description\":\"literal \\\"msgs\\\":[{\\\"msg_uid\\\":\\\"fake\\\"}] distractor\"}],"
          "\"extra\":{\"roles\":[],\"groups\":[],"
          "\"bots\":[{\"bot_uid\":\"bot_bf610_big18m\",\"proj_uid\":\"proj_bf610_big18m\","
          "\"name\":\"BigBot\",\"vendor\":\"agy\"}],"
          "\"convs\":[{\"conv_uid\":\"conv_bf610_big18m\",\"proj_uid\":\"proj_bf610_big18m\","
          "\"kind\":\"dm_human\",\"title\":\"BigConv\"}],\"msgs\":[");
  for (u32I = 0u; u32I < 5000u; u32I++)
  {
    if (u32I > 0u)
      (void)fputc(',', pF);
    (void)fprintf(
        pF,
        "{\"msg_uid\":\"msg_big_%u\",\"conv_uid\":\"conv_bf610_big18m\",\"sender_type\":\"bot\","
        "\"sender_bot_uid\":\"bot_bf610_big18m\",\"conv_seq\":%u,\"created_ms\":%lld,"
        "\"body_text\":\"{\\\"nested\\\":[1,2],\\\"msgs\\\":\\\"trap\\\"}_%u_%s\"}",
        (unsigned)u32I, (unsigned)(u32I + 1u), (long long)(1700001000000LL + (int64)u32I),
        (unsigned)u32I, acPad);
  }
  (void)fputs("],\"global_memory\":\"\"}}", pF);
  (void)fclose(pF);
}

static void test_bf610_lossless_export_import_suite(void)
{
  char acBaseA[256];
  char acBaseB[256];
  char acDbA[320];
  char acDbB[320];
  char acBakB[320];
  char acExportFile[320];
  char acBigFile[320];
  char acEmptyFile[320];
  char acDirtyFile[320];
  char acCorruptFile[320];
  char acSymFile[320];
  const char *pcHostOs = dm_os_platform_tag();
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  test_ws_ctx_st *pstWsCtx =
      (test_ws_ctx_st *)dm_calloc_tag(1u, sizeof(*pstWsCtx), DM_MEM_TAG_SCENARIO);
#define stWsCtx (*pstWsCtx)
  bf610_ws_db_ctx_st stDbA;
  bf610_ws_db_ctx_st stDbB;
  int64 ai64BaseCounts[6];
  int64 i64MaxProjBeforeRb = 0;

  make_temp_dir("bf610_src", acBaseA, sizeof(acBaseA));
  make_temp_dir("bf610_dst", acBaseB, sizeof(acBaseB));
  (void)snprintf(acDbA, sizeof(acDbA), "%s/src.db", acBaseA);
  (void)snprintf(acDbB, sizeof(acDbB), "%s/dst.db", acBaseB);
  (void)snprintf(acBakB, sizeof(acBakB), "%s/bak", acBaseB);
  (void)snprintf(acExportFile, sizeof(acExportFile), "%s/mac_backup.json", acBaseA);
  (void)snprintf(acBigFile, sizeof(acBigFile), "%s/big_18mb.json", acBaseB);
  (void)snprintf(acEmptyFile, sizeof(acEmptyFile), "%s/empty_0b.json", acBaseB);
  (void)snprintf(acDirtyFile, sizeof(acDirtyFile), "%s/dirty_utf8.json", acBaseB);
  (void)snprintf(acCorruptFile, sizeof(acCorruptFile), "%s/corrupt_ascii.json", acBaseB);
  (void)snprintf(acSymFile, sizeof(acSymFile), "%s/sym_link.json", acBaseB);
  ASSERT_EQ_INT(dm_fs_mkdir_p(acBakB, 0700), DM_OK);

  /* --- DB A: 构造源实体 + 导出 v3 文件 --- */
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbA), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_mac";
  stWsHooks.pcLocalOs = pcHostOs;
  bf_ws_wire_default_hooks(&stWsHooks);
  ASSERT_EQ_INT(bf_biz_workspace_init(&stWsHooks), DM_OK);
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_mac";
  ASSERT_EQ_INT(bf_biz_chat_init(&stChatHooks), DM_OK);
  ASSERT_EQ_INT(bf_biz_task_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stDbA, 0, sizeof(stDbA));
  stDbA.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf610_seed_src_db_job, bf610_ws_db_done, &stDbA), DM_OK);
  wait_until_done(&stDbA.iPending);
  ASSERT_EQ_INT(stDbA.iRc, DM_OK);

  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_export_snapshot(DM_TRUE, acExportFile, on_export_done, &stWsCtx), DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  ASSERT_TRUE(NULL != strstr(stWsCtx.acExportPayload, "\"manager_bot_uid\":\"bot_bf610_src\""));
  ASSERT_TRUE(NULL != strstr(stWsCtx.acExportPayload, "\"collapsed\":1"));
  ASSERT_TRUE(NULL != strstr(stWsCtx.acExportPayload, "\"conv_seq\":3"));
  ASSERT_TRUE(NULL != strstr(stWsCtx.acExportPayload, "\"finished_at_ms\":1700000005500"));

  drain_loop();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sched_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();

  /* --- DB B: 全新空库无损导入与 7 项验真 --- */
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDbB), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_win";
  stWsHooks.pcLocalOs = pcHostOs;
  stWsHooks.pcBackupDir = acBakB;
  bf_ws_wire_default_hooks(&stWsHooks);
  ASSERT_EQ_INT(bf_biz_workspace_init(&stWsHooks), DM_OK);
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_win";
  ASSERT_EQ_INT(bf_biz_chat_init(&stChatHooks), DM_OK);
  ASSERT_EQ_INT(bf_biz_task_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* TC-BF610-L1-01: 跨库往返 UID、视觉元数据、LWW/侧栏时序与管理 Bot 热缓存 */
  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_import_snapshot_file("tag_first", acExportFile, on_import_done, &stWsCtx),
                DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedProjs, 1);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedRoles, 1);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedGroups, 1);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedBots, 1);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedConvs, 2);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedMsgs, 1);

  memset(&stDbB, 0, sizeof(stDbB));
  stDbB.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf610_verify_l1_01_db_job, bf610_ws_db_done, &stDbB), DM_OK);
  wait_until_done(&stDbB.iPending);
  ASSERT_EQ_INT(stDbB.iRc, DM_OK);
  ASSERT_EQ_INT(bf_ws_manager_bot_id(stDbB.i64ProjID), stDbB.i64BotID);
  memcpy(ai64BaseCounts, stDbB.ai64Counts, sizeof(ai64BaseCounts));
  printf("[PASS] TC-BF610-L1-01: cross-DB UID, visual metadata, LWW/last_msg_ms & mgr hot cache\n");

  /* TC-BF610-L1-02: 异 source_tag 重导 0 重复 + 独立 bot_memories 按 bot_uid 落库 */
  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_import_snapshot_file("tag_second", acExportFile, on_import_done, &stWsCtx),
                DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedProjs, 0);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedRoles, 0);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedGroups, 0);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedBots, 0);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedConvs, 0);
  ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedMsgs, 0);
  ASSERT_TRUE(stWsCtx.stImport.u32SkippedDups >= 7u);

  {
    const char *pcMemOnly =
        "{\"version\":3,\"extra\":{\"bot_memories\":[{\"bot_uid\":\"bot_bf610_src\","
        "\"content\":\"bf610-mem-via-uid\"}]}}";
    memset(&stWsCtx, 0, sizeof(stWsCtx));
    stWsCtx.iPending = 1;
    ASSERT_EQ_INT(bf_ws_import_snapshot("tag_mem_only", pcMemOnly, strlen(pcMemOnly),
                                        on_import_done, &stWsCtx),
                  DM_OK);
    wait_until_done(&stWsCtx.iPending);
    ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedMems, 1);
  }
  memset(&stDbB, 0, sizeof(stDbB));
  stDbB.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf610_read_counts_and_mem_db_job, bf610_ws_db_done, &stDbB), DM_OK);
  wait_until_done(&stDbB.iPending);
  ASSERT_EQ_INT(stDbB.iRc, DM_OK);
  for (int iT = 0; iT < 6; iT++)
    ASSERT_EQ_INT(stDbB.ai64Counts[iT], ai64BaseCounts[iT]);
  ASSERT_TRUE(0 == strcmp(stDbB.acBotMem, "bf610-mem-via-uid"));
  printf("[PASS] TC-BF610-L1-02: diff source_tag 0-dup re-import & standalone bot_memories\n");

  /* TC-BF610-L1-03: 同账号跨机同步回放 pfApply 0 重复 + LWW 更新不被旧备份阻塞 */
  stDbA.iPending = 1;
  stDbA.iRc = DM_OK;
  ASSERT_EQ_INT(dm_db_submit(bf610_sync_replay_db_job, bf610_ws_db_done, &stDbA), DM_OK);
  wait_until_done(&stDbA.iPending);
  ASSERT_EQ_INT(stDbA.iRc, DM_OK);

  memset(&stDbB, 0, sizeof(stDbB));
  stDbB.iPending = 1;
  ASSERT_EQ_INT(dm_db_submit(bf610_read_counts_and_mem_db_job, bf610_ws_db_done, &stDbB), DM_OK);
  wait_until_done(&stDbB.iPending);
  ASSERT_EQ_INT(stDbB.iRc, DM_OK);
  for (int iT = 0; iT < 6; iT++)
    ASSERT_EQ_INT(stDbB.ai64Counts[iT], ai64BaseCounts[iT]);
  ASSERT_TRUE(0 == strcmp(stDbB.acProjName, "MacUpdated"));
  printf("[PASS] TC-BF610-L1-03: cross-device sync pfApply 0-dup & LWW MacUpdated win\n");

  /* TC-BF610-L1-04: 旧版无 UID 快照兼容 & 事务回滚绝不污染管理 Bot 热缓存 */
  {
    const char *pcLegV1 =
        "{\"projects\":[{\"legacy_id\":\"p1\",\"name\":\"OldV1Proj\"}],"
        "\"roles\":[{\"legacy_id\":\"r1\",\"proj_legacy_id\":\"p1\",\"name\":\"OldRole\"}],"
        "\"groups\":[{\"legacy_id\":\"g1\",\"proj_legacy_id\":\"p1\",\"name\":\"OldGrp\"}],"
        "\"bots\":[{\"legacy_id\":\"b1\",\"proj_legacy_id\":\"p1\",\"role_legacy_id\":\"r1\","
        "\"group_legacy_id\":\"g1\",\"name\":\"OldBot\"}],"
        "\"convs\":[{\"legacy_id\":\"c1\",\"proj_legacy_id\":\"p1\",\"kind\":\"dm_human\","
        "\"title\":\"OldConv\",\"member_bot_legacy_ids\":[\"b1\"]}],"
        "\"msgs\":[{\"legacy_id\":\"m1\",\"conv_legacy_id\":\"c1\",\"sender_bot_legacy_id\":\"b1\","
        "\"body\":\"hello v1\"}]}";
    memset(&stWsCtx, 0, sizeof(stWsCtx));
    stWsCtx.iPending = 1;
    ASSERT_EQ_INT(
        bf_ws_import_snapshot("leg_v1", pcLegV1, strlen(pcLegV1), on_import_done, &stWsCtx), DM_OK);
    wait_until_done(&stWsCtx.iPending);
    ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedProjs, 1);
    ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedMsgs, 1);

    memset(&stWsCtx, 0, sizeof(stWsCtx));
    stWsCtx.iPending = 1;
    ASSERT_EQ_INT(
        bf_ws_import_snapshot("leg_v1", pcLegV1, strlen(pcLegV1), on_import_done, &stWsCtx), DM_OK);
    wait_until_done(&stWsCtx.iPending);
    ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedProjs, 0);
    ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedMsgs, 0);
    ASSERT_TRUE(stWsCtx.stImport.u32SkippedDups >= 6u);
  }

  /* 事务中途在 Pass 2 触发 ABORT 回滚 -> 已解析但未提交的 proj_bf610_rb1 绝不污染热缓存 */
  i64MaxProjBeforeRb = stDbB.ai64Counts[0] + 1;
  {
    const char *pcRbSnap =
        "{\"version\":3,\"projects\":["
        "{\"proj_uid\":\"proj_bf610_rb1\",\"name\":\"Rb1\",\"manager_bot_uid\":\"bot_bf610_rb1\"},"
        "{\"proj_uid\":\"proj_bf610_rb2\",\"name\":\"Rb2\",\"manager_bot_uid\":\"bot_bf610_rb2\"}],"
        "\"extra\":{\"bots\":["
        "{\"bot_uid\":\"bot_bf610_rb1\",\"proj_uid\":\"proj_bf610_rb1\",\"name\":\"RbBot1\"},"
        "{\"bot_uid\":\"bot_bf610_rb2\",\"proj_uid\":\"proj_bf610_rb2\",\"name\":\"RbBot2\"}]}}";
    memset(&stDbB, 0, sizeof(stDbB));
    stDbB.iPending = 1;
    stDbB.i64ProjID = 1;
    ASSERT_EQ_INT(dm_db_submit(bf610_toggle_rb_trigger_db_job, bf610_ws_db_done, &stDbB), DM_OK);
    wait_until_done(&stDbB.iPending);
    ASSERT_EQ_INT(stDbB.iRc, DM_OK);

    memset(&stWsCtx, 0, sizeof(stWsCtx));
    stWsCtx.iPending = 1;
    ASSERT_EQ_INT(
        bf_ws_import_snapshot("rb_test", pcRbSnap, strlen(pcRbSnap), on_import_done, &stWsCtx),
        DM_OK);
    wait_until_done(&stWsCtx.iPending);
    ASSERT_TRUE(DM_OK != stWsCtx.iRc);

    memset(&stDbB, 0, sizeof(stDbB));
    stDbB.iPending = 1;
    stDbB.i64ProjID = 0;
    ASSERT_EQ_INT(dm_db_submit(bf610_toggle_rb_trigger_db_job, bf610_ws_db_done, &stDbB), DM_OK);
    wait_until_done(&stDbB.iPending);
    ASSERT_EQ_INT(stDbB.iRc, DM_OK);

    for (int64 i64Pid = i64MaxProjBeforeRb + 1; i64Pid <= i64MaxProjBeforeRb + 4; i64Pid++)
      ASSERT_EQ_INT(bf_ws_manager_bot_id(i64Pid), 0);
  }
  printf("[PASS] TC-BF610-L1-04: v1/v2 no-UID compat & rollback zero hot-cache pollution\n");

  /* TC-BF610-L1-05: >16 MiB src_path 通道 + 5000 条 msgs O(N) 性能 (<3s) + 内联 >16MiB 拒 */
  ASSERT_EQ_INT(
      bf_ws_import_snapshot("ovf", "{}", BF_WS_IMPORT_MAX_BYTES + 1u, on_import_done, &stWsCtx),
      DM_OVERFLOW);
  bf610_write_big_18mb_file(acBigFile);
  {
    int64 i64T0 = bf_now_mono_ms();
    int64 i64Elapsed = 0;
    memset(&stWsCtx, 0, sizeof(stWsCtx));
    stWsCtx.iPending = 1;
    ASSERT_EQ_INT(bf_ws_import_snapshot_file("big_18m", acBigFile, on_import_done, &stWsCtx),
                  DM_OK);
    wait_until_done(&stWsCtx.iPending);
    i64Elapsed = bf_now_mono_ms() - i64T0;
    ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedMsgs, 5000);
    ASSERT_TRUE(i64Elapsed < 3000LL);
    memset(&stDbB, 0, sizeof(stDbB));
    stDbB.iPending = 1;
    ASSERT_EQ_INT(dm_db_submit(bf610_read_counts_and_mem_db_job, bf610_ws_db_done, &stDbB), DM_OK);
    wait_until_done(&stDbB.iPending);
    ASSERT_EQ_INT(stDbB.i64BigConvID, 5000);
    printf("[PASS] TC-BF610-L1-05: >18MiB 5000-msg src_path O(N) import (%lld ms)\n",
           (long long)i64Elapsed);
  }

  /* TC-BF610-L1-06: 路径安全、0 字节空文件防漏、目录/不存在文件与符号链接拦截 */
  ASSERT_TRUE(DM_OK !=
              bf_ws_import_snapshot_file("p_rel", "backup.json", on_import_done, &stWsCtx));
  ASSERT_TRUE(DM_OK !=
              bf_ws_import_snapshot_file("p_dot", "/tmp/../escape.json", on_import_done, &stWsCtx));
  ASSERT_TRUE(DM_OK != bf_ws_import_snapshot_file("p_pct", "/tmp/%2e%2e/escape.json",
                                                  on_import_done, &stWsCtx));
  ASSERT_TRUE(DM_OK != bf_ws_import_snapshot_file("p_unc", "\\\\srv\\share\\a.json", on_import_done,
                                                  &stWsCtx));
  ASSERT_TRUE(DM_OK !=
              bf_ws_import_snapshot_file("p_con", "/tmp/CON.json", on_import_done, &stWsCtx));

  /* 目录拦截 */
  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  ASSERT_EQ_INT(bf_ws_import_snapshot_file("p_dir", acBaseB, on_import_done, &stWsCtx), DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_TRUE(DM_OK != stWsCtx.iRc);

  /* 不存在文件拦截 */
  {
    char acNoFile[340];
    (void)snprintf(acNoFile, sizeof(acNoFile), "%s/does_not_exist.json", acBaseB);
    memset(&stWsCtx, 0, sizeof(stWsCtx));
    stWsCtx.iPending = 1;
    ASSERT_EQ_INT(bf_ws_import_snapshot_file("p_nf", acNoFile, on_import_done, &stWsCtx), DM_OK);
    wait_until_done(&stWsCtx.iPending);
    ASSERT_TRUE(DM_OK != stWsCtx.iRc);
  }

  /* 0 字节空文件返 BF_CHAT_E_IMPORT_CORRUPT 且 0 SLUB 泄漏 */
  {
    FILE *pF = fopen(acEmptyFile, "wb");
    ASSERT_TRUE(NULL != pF);
    (void)fclose(pF);
    memset(&stWsCtx, 0, sizeof(stWsCtx));
    stWsCtx.iPending = 1;
    ASSERT_EQ_INT(bf_ws_import_snapshot_file("p_0b", acEmptyFile, on_import_done, &stWsCtx), DM_OK);
    wait_until_done(&stWsCtx.iPending);
    ASSERT_EQ_INT(stWsCtx.iRc, BF_CHAT_E_IMPORT_CORRUPT);
  }

  /* 符号链接拦截（若宿主权限允许建链则实测 BF_WS_E_PATH_FORBIDDEN） */
  {
    dm_fs_st stSym;
    int iSymRc = 0;
    memset(&stSym, 0, sizeof(stSym));
    iSymRc = dm_fs_symlink(NULL, &stSym, acExportFile, acSymFile, 0, NULL);
    dm_fs_req_cleanup(&stSym);
    if (0 == iSymRc)
    {
      memset(&stWsCtx, 0, sizeof(stWsCtx));
      stWsCtx.iPending = 1;
      ASSERT_EQ_INT(bf_ws_import_snapshot_file("p_sym", acSymFile, on_import_done, &stWsCtx),
                    DM_OK);
      wait_until_done(&stWsCtx.iPending);
      ASSERT_EQ_INT(stWsCtx.iRc, BF_WS_E_PATH_FORBIDDEN);
    }
  }
  printf("[PASS] TC-BF610-L1-06: src_path security, 0-byte leak guard & symlink/dir/missing\n");

  /* TC-BF610-L1-08: 含孤立 0x80 旧脏备份自动清洗成功；纯 ASCII {corrupt_json 严格拒 */
  {
    FILE *pF = fopen(acDirtyFile, "wb");
    const char *pcHead =
        "{\"version\":3,\"extra\":{\"msgs\":[{\"msg_uid\":\"msg_bf610_dirty_in\","
        "\"conv_uid\":\"conv_bf610_active\",\"sender_type\":\"human\",\"body_text\":\"dirty_";
    const char *pcTail = "_end\"}]}}";
    const unsigned char auBad[1] = {0x80u};
    ASSERT_TRUE(NULL != pF);
    (void)fwrite(pcHead, 1u, strlen(pcHead), pF);
    (void)fwrite(auBad, 1u, 1u, pF);
    (void)fwrite(pcTail, 1u, strlen(pcTail), pF);
    (void)fclose(pF);

    memset(&stWsCtx, 0, sizeof(stWsCtx));
    stWsCtx.iPending = 1;
    ASSERT_EQ_INT(bf_ws_import_snapshot_file("dirty_in", acDirtyFile, on_import_done, &stWsCtx),
                  DM_OK);
    wait_until_done(&stWsCtx.iPending);
    ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
    ASSERT_EQ_INT(stWsCtx.stImport.u32ImportedMsgs, 1);

    memset(&stDbB, 0, sizeof(stDbB));
    stDbB.iPending = 1;
    ASSERT_EQ_INT(dm_db_submit(bf610_read_counts_and_mem_db_job, bf610_ws_db_done, &stDbB), DM_OK);
    wait_until_done(&stDbB.iPending);
    ASSERT_TRUE(0 == strcmp(stDbB.acDirtyBody, "dirty_\xEF\xBF\xBD_end"));

    pF = fopen(acCorruptFile, "wb");
    ASSERT_TRUE(NULL != pF);
    (void)fputs("{corrupt_json", pF);
    (void)fclose(pF);
    memset(&stWsCtx, 0, sizeof(stWsCtx));
    stWsCtx.iPending = 1;
    ASSERT_EQ_INT(bf_ws_import_snapshot_file("corrupt_in", acCorruptFile, on_import_done, &stWsCtx),
                  DM_OK);
    wait_until_done(&stWsCtx.iPending);
    ASSERT_EQ_INT(stWsCtx.iRc, BF_CHAT_E_IMPORT_CORRUPT);
  }
  printf("[PASS] TC-BF610-L1-08: dirty UTF-8 legacy import recovery & corrupt ASCII rejection\n");

  if (NULL != stDbA.pcRoleJson)
    dm_free_tag(stDbA.pcRoleJson);
  if (NULL != stDbA.pcGroupJson)
    dm_free_tag(stDbA.pcGroupJson);
  if (NULL != stDbA.pcBotJson)
    dm_free_tag(stDbA.pcBotJson);
  if (NULL != stDbA.pcConv1Json)
    dm_free_tag(stDbA.pcConv1Json);
  if (NULL != stDbA.pcConv2Json)
    dm_free_tag(stDbA.pcConv2Json);
  if (NULL != stDbA.pcMsgJson)
    dm_free_tag(stDbA.pcMsgJson);

  drain_loop();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sched_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();
  (void)dm_fs_rm_rf(acBaseA);
  (void)dm_fs_rm_rf(acBaseB);
#undef stWsCtx
  dm_free_tag(pstWsCtx);
}

typedef struct b1new04_export_ctx
{
  int iPending;
  int iRc;
  uint32 u32Version;
  uint64 u64PayloadBytes;
  bool_t bSpilled;
  bool_t bPayloadWasNull;
  char acDstPath[BF_WS_PATH_CAP];
  char *pcPayloadCopy;
} b1new04_export_ctx_st;

static void on_b1new04_export_done(dm_in int iRc, dm_in const bf_ws_export_res_st *pstRes,
                                   dm_io void *pvUser)
{
  b1new04_export_ctx_st *pstC = (b1new04_export_ctx_st *)pvUser;
  pstC->iRc = iRc;
  if (NULL != pstRes)
  {
    pstC->u32Version = pstRes->u32Version;
    pstC->u64PayloadBytes = pstRes->u64PayloadBytes;
    pstC->bSpilled = pstRes->bSpilledToFile;
    pstC->bPayloadWasNull = (NULL == pstRes->pcPayloadJson) ? DM_TRUE : DM_FALSE;
    (void)snprintf(pstC->acDstPath, sizeof(pstC->acDstPath), "%s", pstRes->acDstPath);
    if (NULL != pstRes->pcPayloadJson)
    {
      size_t uLen = strlen(pstRes->pcPayloadJson);
      pstC->pcPayloadCopy = (char *)dm_malloc_tag(uLen + 1u, DM_MEM_TAG_SCENARIO);
      if (NULL != pstC->pcPayloadCopy)
      {
        memcpy(pstC->pcPayloadCopy, pstRes->pcPayloadJson, uLen + 1u);
      }
    }
  }
  pstC->iPending--;
}

typedef struct b1new04_seed_big_ctx
{
  int iPending;
  int iRc;
  int64 i64ConvID;
  int64 i64BotID;
} b1new04_seed_big_ctx_st;

static int b1new04_seed_big_msgs_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  b1new04_seed_big_ctx_st *pstC = (b1new04_seed_big_ctx_st *)pvUser;
  const size_t uChunkLen = 1024u * 1024u;
  char *pcChunk = (char *)dm_malloc_tag(uChunkLen + 1u, DM_MEM_TAG_SCENARIO);
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (NULL == pcChunk)
  {
    return DM_ALLOC;
  }
  memset(pcChunk, 'A', uChunkLen);
  pcChunk[uChunkLen] = '\0';

  iRc = dm_db_begin(pstDb);
  for (u32I = 0u; (DM_OK == iRc) && (u32I < 9u); u32I++)
  {
    dm_stmt_st *pstS = NULL;
    char acUid[64];
    (void)snprintf(acUid, sizeof(acUid), "msg_b1new04_big_%u", (unsigned)u32I);
    iRc = dm_db_prep(pstDb,
                     "INSERT INTO chat_msg(msg_uid, conv_id, conv_seq, client_msg_id, "
                     "sender_type, sender_bot_id, msg_kind, body_text, attachments_json, "
                     "queue_state, status, origin_device_id, created_ms, updated_ms) "
                     "VALUES(?1, ?2, ?3, ?4, 'human', ?5, 'text', ?6, '[]', 'SENT', 'done', "
                     "'dev_win', 1000, 1000);",
                     &pstS);
    if (DM_OK == iRc)
    {
      (void)dm_db_bind_text(pstS, 1, acUid, -1);
      (void)dm_db_bind_int64(pstS, 2, pstC->i64ConvID);
      (void)dm_db_bind_int64(pstS, 3, (int64)(100u + u32I));
      (void)dm_db_bind_text(pstS, 4, acUid, -1);
      (void)dm_db_bind_int64(pstS, 5, pstC->i64BotID);
      (void)dm_db_bind_text(pstS, 6, pcChunk, (int)uChunkLen);
      iRc = dm_db_step(pstS);
      dm_db_finalize(pstS);
    }
  }
  if (DM_OK == iRc)
  {
    iRc = dm_db_commit(pstDb);
  }
  else
  {
    dm_db_rollback(pstDb);
  }
  dm_free_tag(pcChunk);
  return iRc;
}

static void b1new04_seed_big_done(dm_in int iRc, dm_io void *pvUser)
{
  b1new04_seed_big_ctx_st *pstC = (b1new04_seed_big_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending--;
}

static int b1new04_db_barrier_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  (void)pstDb;
  (void)pvUser;
  return DM_OK;
}

static void b1new04_db_barrier_done(dm_in int iRc, dm_io void *pvUser)
{
  int *piPending = (int *)pvUser;
  (void)iRc;
  (*piPending)--;
}

static void on_co_msg_send(dm_in int iRc, dm_in const bf_chat_msg_send_out_st *pstOut,
                           dm_io void *pvUser)
{
  ws_closeout_wait_st *pstW = (ws_closeout_wait_st *)pvUser;
  (void)pstOut;
  pstW->iRc = iRc;
  pstW->iPending--;
}

static void test_tc_b1new04_export_filter_and_spill(void)
{
  char acBase[256];
  char acDb[320];
  char acBak[320];
  char acWorkA[320];
  char acWorkB[320];
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_biz_tool_opt_st stToolOpt;
  test_ws_ctx_st *pstWsCtx =
      (test_ws_ctx_st *)dm_calloc_tag(1u, sizeof(*pstWsCtx), DM_MEM_TAG_SCENARIO);
  ws_closeout_wait_st *pstW =
      (ws_closeout_wait_st *)dm_calloc_tag(1u, sizeof(*pstW), DM_MEM_TAG_SCENARIO);
#define stWsCtx (*pstWsCtx)
#define stW (*pstW)
  bf_ws_proj_create_req_st stCre;
  bf_ws_export_opt_st stOpt;
  b1new04_export_ctx_st stExp;
  int64 i64ProjA = 0;
  int64 i64ProjB = 0;
  int64 i64BotA = 0;
  int64 i64ConvA = 0;
  int64 i64BotB = 0;
  int64 i64ConvB = 0;
  const char *pcHostOs = dm_os_platform_tag();

  make_temp_dir("b1new04", acBase, sizeof(acBase));
  (void)snprintf(acDb, sizeof(acDb), "%s/b1new04.db", acBase);
  (void)snprintf(acBak, sizeof(acBak), "%s/bak", acBase);
  (void)snprintf(acWorkA, sizeof(acWorkA), "%s/work_a", acBase);
  (void)snprintf(acWorkB, sizeof(acWorkB), "%s/work_b", acBase);
  (void)dm_fs_mkdir_p(acBak, 0700);
  (void)dm_fs_mkdir_p(acWorkA, 0700);
  (void)dm_fs_mkdir_p(acWorkB, 0700);

  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(dm_db_open(acDb), DM_OK);
  ASSERT_EQ_INT(bf_svc_push_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  ASSERT_EQ_INT(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);

  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_win";
  stWsHooks.pcLocalOs = pcHostOs;
  stWsHooks.pcBackupDir = acBak;
  bf_ws_wire_default_hooks(&stWsHooks);
  ASSERT_EQ_INT(bf_biz_workspace_init(&stWsHooks), DM_OK);

  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_win";
  ASSERT_EQ_INT(bf_biz_chat_init(&stChatHooks), DM_OK);
  ASSERT_EQ_INT(bf_biz_task_init(NULL), DM_OK);
  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acBase;
  ASSERT_EQ_INT(bf_biz_tool_init(&stToolOpt), DM_OK);
  ASSERT_EQ_INT(bf_biz_tool_migrate_db(dm_db_init_handle()), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* 创建两个项目 A/B + 消息 + B 项目的任务与工具附件 */
  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  memset(&stCre, 0, sizeof(stCre));
  stCre.pcName = "B1New04ProjA";
  stCre.pcWorkDir = acWorkA;
  ASSERT_EQ_INT(bf_ws_proj_create(&stCre, on_create_done, &stWsCtx), DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  i64ProjA = stWsCtx.stCreate.i64ID;
  i64BotA = stWsCtx.stCreate.i64ManagerBotID;
  i64ConvA = stWsCtx.stCreate.i64DmConvID;

  memset(&stWsCtx, 0, sizeof(stWsCtx));
  stWsCtx.iPending = 1;
  memset(&stCre, 0, sizeof(stCre));
  stCre.pcName = "B1New04ProjB";
  stCre.pcWorkDir = acWorkB;
  ASSERT_EQ_INT(bf_ws_proj_create(&stCre, on_create_done, &stWsCtx), DM_OK);
  wait_until_done(&stWsCtx.iPending);
  ASSERT_EQ_INT(stWsCtx.iRc, DM_OK);
  i64ProjB = stWsCtx.stCreate.i64ID;
  i64BotB = stWsCtx.stCreate.i64ManagerBotID;
  i64ConvB = stWsCtx.stCreate.i64DmConvID;

  {
    bf_chat_msg_send_in_st stSend;
    bf_task_create_req_st stTReq;
    co_tool_seed_ctx_st stToolSeed;

    memset(&stSend, 0, sizeof(stSend));
    stSend.i64ConvID = i64ConvA;
    stSend.i64TargetBotID = i64BotA;
    stSend.pcClientMsgID = "cm_b1new04_a";
    stSend.pcBodyText = "B1NEW04_MSG_ONLY_A";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stSend, on_co_msg_send, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.iRc, DM_OK);
    drain_loop();

    memset(&stSend, 0, sizeof(stSend));
    stSend.i64ConvID = i64ConvB;
    stSend.i64TargetBotID = i64BotB;
    stSend.pcClientMsgID = "cm_b1new04_b";
    stSend.pcBodyText = "B1NEW04_MSG_ONLY_B";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_chat_msg_send(&stSend, on_co_msg_send, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.iRc, DM_OK);
    drain_loop();

    memset(&stTReq, 0, sizeof(stTReq));
    stTReq.i64ProjID = i64ProjB;
    stTReq.i64AssigneeBotID = i64BotB;
    stTReq.pcTitle = "CrossProjTaskB";
    memset(&stW, 0, sizeof(stW));
    stW.iPending = 1;
    ASSERT_EQ_INT(bf_task_create(&stTReq, on_co_task_create, &stW), DM_OK);
    wait_until_done(&stW.iPending);
    ASSERT_EQ_INT(stW.iRc, DM_OK);

    memset(&stToolSeed, 0, sizeof(stToolSeed));
    stToolSeed.iPending = 1;
    stToolSeed.i64ProjID = i64ProjB;
    stToolSeed.i64BotID = i64BotB;
    stToolSeed.i64ConvID = i64ConvB;
    (void)snprintf(stToolSeed.acDir, sizeof(stToolSeed.acDir), "%s", acWorkB);
    (void)snprintf(stToolSeed.acFile, sizeof(stToolSeed.acFile), "%s/b_att.txt", acWorkB);
    ASSERT_EQ_INT(dm_db_submit(co_tool_seed_db_job, co_tool_seed_done, &stToolSeed), DM_OK);
    wait_until_done(&stToolSeed.iPending);
    ASSERT_EQ_INT(stToolSeed.iRc, DM_OK);
  }

  /* 1. proj_id=ProjA 过滤导出：含 ProjA、无 ProjB、0 跨项目 task/tool 混入 */
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.bIncludeArchived = DM_TRUE;
  stOpt.i64ProjID = i64ProjA;
  stOpt.bIncludeMessages = DM_TRUE;
  memset(&stExp, 0, sizeof(stExp));
  stExp.iPending = 1;
  ASSERT_EQ_INT(bf_ws_export_snapshot_ex(&stOpt, on_b1new04_export_done, &stExp), DM_OK);
  wait_until_done(&stExp.iPending);
  ASSERT_EQ_INT(stExp.iRc, DM_OK);
  ASSERT_EQ_INT(stExp.bSpilled, DM_FALSE);
  ASSERT_TRUE(NULL != stExp.pcPayloadCopy);
  ASSERT_EQ_INT(stExp.u64PayloadBytes, (uint64)strlen(stExp.pcPayloadCopy));
  ASSERT_TRUE(NULL != strstr(stExp.pcPayloadCopy, "B1New04ProjA"));
  ASSERT_TRUE(NULL == strstr(stExp.pcPayloadCopy, "B1New04ProjB"));
  ASSERT_TRUE(NULL != strstr(stExp.pcPayloadCopy, "B1NEW04_MSG_ONLY_A"));
  ASSERT_TRUE(NULL == strstr(stExp.pcPayloadCopy, "B1NEW04_MSG_ONLY_B"));
  ASSERT_TRUE(NULL == strstr(stExp.pcPayloadCopy, "CrossProjTaskB"));
  ASSERT_TRUE(NULL == strstr(stExp.pcPayloadCopy, "\"tasks\":["));
  ASSERT_TRUE(NULL == strstr(stExp.pcPayloadCopy, "\"attachments\":["));
  dm_free_tag(stExp.pcPayloadCopy);

  /* 2. include_messages=false：跳过 chat_msg 扫描，msgs 为空数组，仍含全部项目与任务 */
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.bIncludeArchived = DM_TRUE;
  stOpt.i64ProjID = 0;
  stOpt.bIncludeMessages = DM_FALSE;
  memset(&stExp, 0, sizeof(stExp));
  stExp.iPending = 1;
  ASSERT_EQ_INT(bf_ws_export_snapshot_ex(&stOpt, on_b1new04_export_done, &stExp), DM_OK);
  wait_until_done(&stExp.iPending);
  ASSERT_EQ_INT(stExp.iRc, DM_OK);
  ASSERT_EQ_INT(stExp.bSpilled, DM_FALSE);
  ASSERT_TRUE(NULL != stExp.pcPayloadCopy);
  ASSERT_TRUE(NULL != strstr(stExp.pcPayloadCopy, "\"msgs\":[]"));
  ASSERT_TRUE(NULL == strstr(stExp.pcPayloadCopy, "B1NEW04_MSG_ONLY_A"));
  ASSERT_TRUE(NULL != strstr(stExp.pcPayloadCopy, "B1New04ProjA"));
  ASSERT_TRUE(NULL != strstr(stExp.pcPayloadCopy, "B1New04ProjB"));
  ASSERT_TRUE(NULL != strstr(stExp.pcPayloadCopy, "CrossProjTaskB"));
  dm_free_tag(stExp.pcPayloadCopy);

  /* 3. >8MiB 无 dst_path 自动落盘至 <acBackupDir>/exports/... 且返回 DM_OK + spilled_to_file=true
   */
  {
    b1new04_seed_big_ctx_st stBig;
    char acExpPrefix[360];
    char *pcDiskBuf = NULL;
    size_t uDiskLen = 0u;

    memset(&stBig, 0, sizeof(stBig));
    stBig.iPending = 1;
    stBig.i64ConvID = i64ConvA;
    stBig.i64BotID = i64BotA;
    ASSERT_EQ_INT(dm_db_submit(b1new04_seed_big_msgs_db_job, b1new04_seed_big_done, &stBig), DM_OK);
    wait_until_done(&stBig.iPending);
    ASSERT_EQ_INT(stBig.iRc, DM_OK);

    memset(&stOpt, 0, sizeof(stOpt));
    stOpt.bIncludeArchived = DM_TRUE;
    stOpt.i64ProjID = i64ProjA;
    stOpt.bIncludeMessages = DM_TRUE;
    memset(&stExp, 0, sizeof(stExp));
    stExp.iPending = 1;
    ASSERT_EQ_INT(bf_ws_export_snapshot_ex(&stOpt, on_b1new04_export_done, &stExp), DM_OK);
    wait_until_done(&stExp.iPending);
    ASSERT_EQ_INT(stExp.iRc, DM_OK);
    ASSERT_EQ_INT(stExp.bSpilled, DM_TRUE);
    ASSERT_EQ_INT(stExp.bPayloadWasNull, DM_TRUE);
    ASSERT_TRUE(stExp.u64PayloadBytes > (uint64)BF_WS_EXPORT_INLINE_MAX_BYTES);
    (void)snprintf(acExpPrefix, sizeof(acExpPrefix), "%s/exports/chat_export_", acBak);
    ASSERT_TRUE(0 == strncmp(stExp.acDstPath, acExpPrefix, strlen(acExpPrefix)));
    ASSERT_EQ_INT(dm_fs_read_file(stExp.acDstPath, BF_WS_EXPORT_MAX_BYTES, &pcDiskBuf, &uDiskLen),
                  DM_OK);
    ASSERT_EQ_INT((uint64)uDiskLen, stExp.u64PayloadBytes);
    ASSERT_TRUE(0 == strncmp(pcDiskBuf, "{\"version\":3,", 13u));
    dm_free(pcDiskBuf);
  }

  /* 4. acBackupDir 为空且 >8MiB 无 dst_path 确定性返回 DM_OVERFLOW（绝不写 cwd） */
  /* Stop sync debounce timer and drain in-flight DB worker jobs before main-thread re-init */
  {
    int iBarPending = 1;
    bf_svc_sync_fini();
    ASSERT_EQ_INT(dm_db_submit(b1new04_db_barrier_job, b1new04_db_barrier_done, &iBarPending),
                  DM_OK);
    wait_until_done(&iBarPending);
  }
  drain_loop();
  bf_biz_workspace_fini();
  dm_set_init_phase(DM_TRUE);
  ASSERT_EQ_INT(bf_svc_sync_init(NULL), DM_OK);
  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_win";
  stWsHooks.pcLocalOs = pcHostOs;
  stWsHooks.pcBackupDir = NULL;
  bf_ws_wire_default_hooks(&stWsHooks);
  ASSERT_EQ_INT(bf_biz_workspace_init(&stWsHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.bIncludeArchived = DM_TRUE;
  stOpt.i64ProjID = i64ProjA;
  stOpt.bIncludeMessages = DM_TRUE;
  memset(&stExp, 0, sizeof(stExp));
  stExp.iPending = 1;
  ASSERT_EQ_INT(bf_ws_export_snapshot_ex(&stOpt, on_b1new04_export_done, &stExp), DM_OK);
  wait_until_done(&stExp.iPending);
  ASSERT_EQ_INT(stExp.iRc, DM_OVERFLOW);
  ASSERT_TRUE('\0' == stExp.acDstPath[0]);
  ASSERT_EQ_INT(stExp.bPayloadWasNull, DM_TRUE);

  drain_loop();
  bf_biz_tool_fini();
  bf_biz_task_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_sched_fini();
  bf_svc_sync_fini();
  bf_svc_push_fini();
  dm_db_close();
  drain_loop();
  (void)dm_fs_rm_rf(acBase);
#undef stW
#undef stWsCtx
  dm_free_tag(pstW);
  dm_free_tag(pstWsCtx);
  printf("[PASS] TC-B1NEW-04 export proj_id filter + include_messages=false + >8MiB spill & "
         "empty backupDir DM_OVERFLOW\n");
}

int main(void)
{
  dm_set_loop_thread();
  dm_mem_tag_init();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  test_workspace_full_lifecycle();
  test_ws_sanitize_stages_compat();
  test_ws_real_hooks_copy_and_full_backup_v3();
  test_w2b_workspace_bot_work_dir();
  test_bf610_lossless_export_import_suite();
  test_tc_b1new04_export_filter_and_spill();

  (void)dm_loop_close(dm_default_loop());
  if (0u != dm_mem_leaked_bytes())
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] test_biz_workspace leaked: %zu bytes\n", dm_mem_leaked_bytes());
    return 1;
  }
  printf("[OK] test_biz_workspace all passed (leaked_bytes=0)\n");
  return 0;
}
