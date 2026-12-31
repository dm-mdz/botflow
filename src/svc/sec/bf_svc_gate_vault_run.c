/**
 ******************************************************************************
 * @file    bf_svc_gate_vault_run.c
 * @brief   BF-683 4623 sec.vault.run 零回显代执引擎：
 *          - 全量 injections 鉴权 + 反射命令黑名单 + dm_queue_work 离环异步执行；
 *          - 便携 dm_fs 0x00 覆写+fsync 删除 @file 与启动期孤儿临时文件清扫。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.vault.run"

#include "bf_mem_tags.h"
#include "bf_svc_sec_priv.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>

#include <stdio.h>
#include <string.h>

#define BF_VAULT_RUN_OUT_CAP (256u * 1024u)

static int vault_run__prepare_injects(dm_in const bf_vault_run_req_st *pstReq,
                                      dm_io bf_vault_scrubber_st *pstScrub,
                                      dm_out char **ppcEnvEntries, dm_out uint32 *pu32EnvCnt,
                                      dm_out char (*paacFiles)[640], dm_out size_t *pauFileLens,
                                      dm_out uint32 *pu32FileCnt)
{
  char *pcSecBuf = (char *)dm_malloc_tag(BF_SEC_SECRET_LARGE_MAX + 1u, BF_MEM_TAG_CRYPTO);
  const char *pcDataDir = sec__vault_data_dir();
  char acTmpDir[576];
  uint32 u32I = 0u;
  int iRc = DM_OK;

  if (NULL == pcSecBuf)
    return DM_ALLOC;
  if ((NULL == pcDataDir) || ('\0' == pcDataDir[0]))
    pcDataDir = ".";
  (void)snprintf(acTmpDir, sizeof(acTmpDir), "%s/tmp", pcDataDir);

  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstReq->u32InjectCount); u32I++)
  {
    const bf_vault_run_inject_st *pstInj = &pstReq->pastInjects[u32I];
    const char *pcRef = ('\0' != pstInj->acRefID[0]) ? pstInj->acRefID : pstReq->pcRefID;
    size_t uSecLen = 0u;
    size_t uEnvLen = 0u;
    char *pcEntry = NULL;

    if (('\0' == pstInj->acEnvName[0]) || (NULL == pcRef) || ('\0' == pcRef[0]))
    {
      iRc = DM_INVALID;
      break;
    }
    if ((NULL != pstReq->pu8TicketEnv) && (pstReq->uTicketEnvLen > 0u) && (0u == u32I))
      iRc = gate_vault_open_ephemeral_ticket(pstReq->u8TicketFrameFlag, pstReq->pu8TicketEnv,
                                             pstReq->uTicketEnvLen, bf_now_utc_ms(), pcSecBuf,
                                             BF_SEC_SECRET_LARGE_MAX, &uSecLen);
    else
      iRc = gate_vault_fetch_for_fill(pcRef, pcSecBuf, BF_SEC_SECRET_LARGE_MAX, &uSecLen);
    if (DM_OK != iRc)
      break;
    iRc = sec__vault_scrub_add_secret(pstScrub, pcSecBuf, uSecLen);
    if (DM_OK != iRc)
      break;
    if (DM_TRUE == pstInj->bAsFile)
    {
      uint8 au8Rand[16];
      char acHex[33];
      (void)dm_fs_mkdir_p(acTmpDir, 0700);
      memset(au8Rand, 0, sizeof(au8Rand));
      if (DM_OK != dm_crypto_random(au8Rand, sizeof(au8Rand)))
      {
        iRc = DM_IO;
        break;
      }
      sec__bytes_to_hex(au8Rand, sizeof(au8Rand), acHex);
      (void)snprintf(paacFiles[*pu32FileCnt], 640u, "%s/bf_vr_%s.tmp", acTmpDir, acHex);
      iRc = dm_fs_write_atomic(paacFiles[*pu32FileCnt], pcSecBuf, uSecLen, 0600);
      if (DM_OK != iRc)
        break;
      pauFileLens[*pu32FileCnt] = uSecLen;
      uEnvLen = strlen(pstInj->acEnvName) + 1u + strlen(paacFiles[*pu32FileCnt]) + 1u;
      pcEntry = (char *)dm_malloc_tag(uEnvLen, BF_MEM_TAG_CRYPTO);
      if (NULL == pcEntry)
        iRc = DM_ALLOC;
      else
      {
        (void)snprintf(pcEntry, uEnvLen, "%s=%s", pstInj->acEnvName, paacFiles[*pu32FileCnt]);
        ppcEnvEntries[(*pu32EnvCnt)++] = pcEntry;
      }
      (*pu32FileCnt)++;
    }
    else
    {
      uEnvLen = strlen(pstInj->acEnvName) + 1u + uSecLen + 1u;
      pcEntry = (char *)dm_malloc_tag(uEnvLen, BF_MEM_TAG_CRYPTO);
      if (NULL == pcEntry)
        iRc = DM_ALLOC;
      else
      {
        (void)snprintf(pcEntry, uEnvLen, "%s=%s", pstInj->acEnvName, pcSecBuf);
        ppcEnvEntries[(*pu32EnvCnt)++] = pcEntry;
      }
    }
    dm_crypto_zero(pcSecBuf, uSecLen + 1u);
  }
  dm_crypto_zero(pcSecBuf, BF_SEC_SECRET_LARGE_MAX + 1u);
  dm_free_tag(pcSecBuf);
  return iRc;
}

typedef struct vault_run_job
{
  dm_work_st stWork;
  int64 i64ProjID;
  int64 i64BotID;
  char acRefID[65];
  char acExe[512];
  char acExeBase[128];
  char acCwd[512];
  uint32 u32TimeoutMs;
  bf_vault_scrubber_st stScrub;
  char *apcEnv[BF_VAULT_RUN_INJECT_MAX + 4u];
  uint32 u32EnvCnt;
  char aacFiles[BF_VAULT_RUN_INJECT_MAX][640];
  size_t auFileLens[BF_VAULT_RUN_INJECT_MAX];
  uint32 u32FileCnt;
  char *apcArgsOwned[BF_VAULT_RUN_ARGS_MAX];
  const char *apcArgs[BF_VAULT_RUN_ARGS_MAX + 1u];
  uint32 u32ArgCnt;
  char *pcRawOut;
  bf_vault_run_res_st stRes;
  int iRc;
  bf_vault_run_done_cb pfDone;
  void *pvUser;
} vault_run_job_st;

static void vault_run__job_wipe_secrets(dm_io vault_run_job_st *pstJ)
{
  uint32 u32I = 0u;
  for (u32I = 0u; u32I < pstJ->u32FileCnt; u32I++)
    sec__vault_run_secure_wipe_file(pstJ->aacFiles[u32I], pstJ->auFileLens[u32I]);
  pstJ->u32FileCnt = 0u;
  for (u32I = 0u; u32I < pstJ->u32EnvCnt; u32I++)
  {
    if (NULL != pstJ->apcEnv[u32I])
    {
      dm_crypto_zero(pstJ->apcEnv[u32I], strlen(pstJ->apcEnv[u32I]) + 1u);
      dm_free_tag(pstJ->apcEnv[u32I]);
      pstJ->apcEnv[u32I] = NULL;
    }
  }
  pstJ->u32EnvCnt = 0u;
  if (NULL != pstJ->pcRawOut)
  {
    dm_crypto_zero(pstJ->pcRawOut, BF_VAULT_RUN_OUT_CAP);
    dm_free_tag(pstJ->pcRawOut);
    pstJ->pcRawOut = NULL;
  }
}

static void vault_run__res_free(dm_io bf_vault_run_res_st *pstRes)
{
  if ((NULL != pstRes) && (NULL != pstRes->pcOutput))
  {
    dm_free_tag(pstRes->pcOutput);
    pstRes->pcOutput = NULL;
    pstRes->uOutputLen = 0u;
  }
}

static void vault_run__job_free(dm_io vault_run_job_st *pstJ)
{
  uint32 u32I = 0u;
  if (NULL == pstJ)
    return;
  vault_run__job_wipe_secrets(pstJ);
  for (u32I = 0u; u32I < pstJ->u32ArgCnt; u32I++)
    dm_free_tag(pstJ->apcArgsOwned[u32I]);
  bf_vault_scrubber_fini(&pstJ->stScrub);
  vault_run__res_free(&pstJ->stRes);
  dm_free_tag(pstJ);
}

static int vault_run__job_create(dm_in const bf_vault_run_req_st *pstReq,
                                 dm_out vault_run_job_st **ppstOut)
{
  vault_run_job_st *pstJ = NULL;
  uint32 u32I = 0u;
  int iRc = DM_OK;

  *ppstOut = NULL;
  if ((NULL == pstReq) || (NULL == pstReq->pcExe) || ('\0' == pstReq->pcExe[0]) ||
      (pstReq->u32InjectCount > BF_VAULT_RUN_INJECT_MAX) ||
      (pstReq->u32ArgCount > BF_VAULT_RUN_ARGS_MAX))
    return DM_INVALID;
  if (DM_FALSE == gate_vault_run_cmd_allowed(pstReq->pcExe, pstReq->ppcArgs, pstReq->u32ArgCount))
    return BF_SEC_E_FORBIDDEN_CMD;

  pstJ = (vault_run_job_st *)dm_calloc_tag(1u, sizeof(*pstJ), BF_MEM_TAG_CRYPTO);
  if (NULL == pstJ)
    return DM_ALLOC;
  (void)bf_vault_scrubber_init(&pstJ->stScrub, NULL, 0u);
  pstJ->i64ProjID = pstReq->i64ProjID;
  pstJ->i64BotID = pstReq->i64BotID;
  bf_str_copy(pstJ->acRefID, sizeof(pstJ->acRefID),
              (NULL != pstReq->pcRefID) ? pstReq->pcRefID : "");
  bf_str_copy(pstJ->acExe, sizeof(pstJ->acExe), pstReq->pcExe);
  gate_vault_run_exe_basename_lower(pstReq->pcExe, pstJ->acExeBase, sizeof(pstJ->acExeBase));
  bf_str_copy(pstJ->acCwd, sizeof(pstJ->acCwd), (NULL != pstReq->pcCwd) ? pstReq->pcCwd : "");
  pstJ->u32TimeoutMs = (pstReq->u32TimeoutMs > 0u) ? pstReq->u32TimeoutMs : 30000u;

  iRc = sec__vault_run_authorize_all(pstReq, pstJ->acExeBase);
  if (DM_OK == iRc)
    iRc = vault_run__prepare_injects(pstReq, &pstJ->stScrub, pstJ->apcEnv, &pstJ->u32EnvCnt,
                                     pstJ->aacFiles, pstJ->auFileLens, &pstJ->u32FileCnt);
  for (u32I = 0u; (DM_OK == iRc) && (u32I < pstReq->u32ArgCount); u32I++)
  {
    const char *pcA = (NULL != pstReq->ppcArgs[u32I]) ? pstReq->ppcArgs[u32I] : "";
    size_t uALen = strlen(pcA);
    pstJ->apcArgsOwned[u32I] = (char *)dm_malloc_tag(uALen + 1u, BF_MEM_TAG_CRYPTO);
    if (NULL == pstJ->apcArgsOwned[u32I])
      iRc = DM_ALLOC;
    else
    {
      memcpy(pstJ->apcArgsOwned[u32I], pcA, uALen + 1u);
      pstJ->apcArgs[u32I] = pstJ->apcArgsOwned[u32I];
      pstJ->u32ArgCnt++;
    }
  }
  if (DM_OK == iRc)
  {
    pstJ->apcArgs[pstJ->u32ArgCnt] = NULL;
    pstJ->apcEnv[pstJ->u32EnvCnt] = NULL;
    pstJ->pcRawOut = (char *)dm_malloc_tag(BF_VAULT_RUN_OUT_CAP, BF_MEM_TAG_CRYPTO);
    if (NULL == pstJ->pcRawOut)
      iRc = DM_ALLOC;
  }
  if (DM_OK != iRc)
  {
    vault_run__job_free(pstJ);
    return iRc;
  }
  *ppstOut = pstJ;
  return DM_OK;
}

static void vault_run__job_audit(dm_in const vault_run_job_st *pstJ)
{
  char acActor[32];
  char acNote[224];
  (void)snprintf(acActor, sizeof(acActor), "%lld", (long long)pstJ->i64BotID);
  (void)snprintf(acNote, sizeof(acNote), "exe=%s exit=%d redacted=%u rc=%d", pstJ->acExeBase,
                 pstJ->stRes.iExitCode, (unsigned)pstJ->stRes.u32RedactedHits, pstJ->iRc);
  (void)gate_audit_record_ex(pstJ->i64ProjID, pstJ->i64BotID, 0, "vault_run",
                             (DM_OK == pstJ->iRc) ? "vault_run_ok" : "vault_run_err",
                             (pstJ->i64BotID > 0) ? "bot" : "human", acActor, pstJ->acRefID,
                             acNote);
}

static void vault_run__work_cb(dm_io dm_work_st *pstWork)
{
  vault_run_job_st *pstJ = (vault_run_job_st *)pstWork->data;
  dm_proc_opt_st stOpt;
  dm_proc_res_st stProcRes;
  size_t uRawLen = 0u;
  bf_jbuf_st stClean;

  if (NULL == pstJ)
    return;
  memset(&stOpt, 0, sizeof(stOpt));
  memset(&stProcRes, 0, sizeof(stProcRes));
  stOpt.pcExe = pstJ->acExe;
  stOpt.ppcArgs = pstJ->apcArgs;
  stOpt.ppcEnv = (pstJ->u32EnvCnt > 0u) ? (const char *const *)pstJ->apcEnv : NULL;
  stOpt.pcCwd = ('\0' != pstJ->acCwd[0]) ? pstJ->acCwd : NULL;
  stOpt.u32TimeoutMs = pstJ->u32TimeoutMs;
  stOpt.u32MaxOutBytes = (uint32)(BF_VAULT_RUN_OUT_CAP - 1u);
  stOpt.bHideWindow = DM_TRUE;
  stOpt.bMergeStderr = DM_TRUE;

  pstJ->iRc =
      dm_proc_run_isolated(&stOpt, pstJ->pcRawOut, BF_VAULT_RUN_OUT_CAP, &uRawLen, &stProcRes);
  if ((DM_OK == pstJ->iRc) || (DM_TIMEOUT == pstJ->iRc))
  {
    (void)bf_jbuf_init(&stClean, 0u, BF_MEM_TAG_CRYPTO);
    (void)bf_vault_scrubber_feed(&pstJ->stScrub, pstJ->pcRawOut, uRawLen, &stClean);
    (void)bf_vault_scrubber_flush(&pstJ->stScrub, &stClean);
    pstJ->stRes.iExitCode = stProcRes.iExitCode;
    pstJ->stRes.bTimedOut = stProcRes.bTimedOut;
    pstJ->stRes.u32RedactedHits = pstJ->stScrub.u32HitCount;
    pstJ->stRes.pcOutput = stClean.pcBuf;
    pstJ->stRes.uOutputLen = stClean.uLen;
  }
  vault_run__job_wipe_secrets(pstJ);
}

static void vault_run__after_cb(dm_io dm_work_st *pstWork, dm_in int iStatus)
{
  vault_run_job_st *pstJ = (vault_run_job_st *)pstWork->data;
  if (NULL == pstJ)
    return;
  if (0 != iStatus)
    pstJ->iRc = DM_CANCELLED;
  vault_run__job_audit(pstJ);
  if (NULL != pstJ->pfDone)
    pstJ->pfDone(pstJ->iRc, &pstJ->stRes, pstJ->pvUser);
  vault_run__job_free(pstJ);
}

int gate_vault_run_exec_async(dm_in const bf_vault_run_req_st *pstReq,
                              dm_in bf_vault_run_done_cb pfDone, dm_io void *pvUser)
{
  vault_run_job_st *pstJ = NULL;
  int iRc = DM_OK;

  if (NULL == pfDone)
    return DM_INVALID;
  iRc = vault_run__job_create(pstReq, &pstJ);
  if (DM_OK != iRc)
    return iRc;
  pstJ->pfDone = pfDone;
  pstJ->pvUser = pvUser;
  pstJ->stWork.data = pstJ;
  if (0 != dm_queue_work(dm_default_loop(), &pstJ->stWork, vault_run__work_cb, vault_run__after_cb))
  {
    vault_run__job_free(pstJ);
    return DM_IO;
  }
  return DM_OK;
}
