/**
 ******************************************************************************
 * @file    bf_svc_quota_claude.c
 * @brief   BF-401 Claude Code 实时 OAuth 额度探测子模块：
 *          - 安全读取本地 ~/.claude/.credentials.json（$CLAUDE_CONFIG_DIR / $HOME /
 *            $USERPROFILE）或跨平台零 OS 宏的 PATH 钥匙串工具只读查询；
 *          - 通过 0600 临时配置调 Anthropic OAuth usage 接口（Bearer 令牌绝不进 argv/日志）；
 *          - 全程敏感 JSON 解析 + dm_crypto_zero 擦零 + 临时配置覆零删除；
 *          - 未登录或无凭据时优雅降级返回 BF_ACCT_E_QUOTA_UNSUPPORTED。
 ******************************************************************************
 */

#define DM_LOG_MOD "svc.quota.claude"

#include "../proc/bf_svc_proc.h"
#include "bf_svc_usage_priv.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <math.h>
#include <stdio.h>
#include <string.h>

#define BF_QUOTA_CLAUDE_TIMEOUT_MS 8000u
#define BF_QUOTA_CLAUDE_OUT_CAP (64u * 1024u)

int64 quota__normalize_epoch_ms(dm_in int64 i64Raw)
{
  if (i64Raw <= 0)
  {
    return 0;
  }
  return (i64Raw < 100000000000LL) ? (i64Raw * 1000LL) : i64Raw;
}

double quota__clamp_ratio(dm_in double dVal)
{
  if ((!isfinite(dVal)) || (dVal < 0.0))
  {
    return 0.0;
  }
  return (dVal > 1.0) ? 1.0 : dVal;
}

static bool_t quota__parse_digits(dm_in const char *pcS, dm_in size_t uN, dm_out int *piOut)
{
  int iVal = 0;
  size_t uI = 0u;
  for (uI = 0u; uI < uN; uI++)
  {
    if ((pcS[uI] < '0') || (pcS[uI] > '9'))
    {
      return DM_FALSE;
    }
    iVal = (iVal * 10) + (int)(pcS[uI] - '0');
  }
  *piOut = iVal;
  return DM_TRUE;
}

int64 quota__parse_iso8601_ms(dm_in const char *pcIso)
{
  int iYear = 0, iMon = 0, iDay = 0, iHour = 0, iMin = 0, iSec = 0, iMillis = 0;
  int iTzOffset = 0;
  const char *pcP = pcIso;

  if ((NULL == pcIso) || (strlen(pcIso) < 19u))
  {
    return 0;
  }
  if ((DM_FALSE == quota__parse_digits(pcP, 4u, &iYear)) || ('-' != pcP[4]) ||
      (DM_FALSE == quota__parse_digits(pcP + 5, 2u, &iMon)) || ('-' != pcP[7]) ||
      (DM_FALSE == quota__parse_digits(pcP + 8, 2u, &iDay)) ||
      (('T' != pcP[10]) && (' ' != pcP[10])) ||
      (DM_FALSE == quota__parse_digits(pcP + 11, 2u, &iHour)) || (':' != pcP[13]) ||
      (DM_FALSE == quota__parse_digits(pcP + 14, 2u, &iMin)) || (':' != pcP[16]) ||
      (DM_FALSE == quota__parse_digits(pcP + 17, 2u, &iSec)))
  {
    return 0;
  }
  if ((iYear < 1970) || (iMon < 1) || (iMon > 12) || (iDay < 1) || (iDay > 31) || (iHour > 23) ||
      (iMin > 59) || (iSec > 60))
  {
    return 0;
  }
  pcP += 19;
  if ('.' == *pcP)
  {
    int iScale = 100;
    pcP++;
    while ((*pcP >= '0') && (*pcP <= '9'))
    {
      if (iScale > 0)
      {
        iMillis += (int)(*pcP - '0') * iScale;
        iScale /= 10;
      }
      pcP++;
    }
  }
  if (('+' == *pcP) || ('-' == *pcP))
  {
    int iSign = ('+' == *pcP) ? 1 : -1;
    int iTzH = 0, iTzM = 0;
    pcP++;
    if (DM_TRUE == quota__parse_digits(pcP, 2u, &iTzH))
    {
      pcP += 2;
      if (':' == *pcP)
      {
        pcP++;
      }
      (void)quota__parse_digits(pcP, 2u, &iTzM);
      iTzOffset = iSign * ((iTzH * 3600) + (iTzM * 60));
    }
  }
  {
    int64 i64Y = (int64)iYear - ((iMon <= 2) ? 1LL : 0LL);
    int64 i64Era = ((i64Y >= 0LL) ? i64Y : (i64Y - 399LL)) / 400LL;
    int64 i64Yoe = i64Y - (i64Era * 400LL);
    int64 i64Doy =
        ((153LL * (int64)(iMon + ((iMon > 2) ? -3 : 9)) + 2LL) / 5LL) + (int64)iDay - 1LL;
    int64 i64Doe = (i64Yoe * 365LL) + (i64Yoe / 4LL) - (i64Yoe / 100LL) + i64Doy;
    int64 i64Days = (i64Era * 146097LL) + i64Doe - 719468LL;
    int64 i64Sec = (i64Days * 86400LL) + ((int64)iHour * 3600LL) + ((int64)iMin * 60LL) +
                   (int64)iSec - (int64)iTzOffset;
    return (i64Sec * 1000LL) + (int64)iMillis;
  }
}

static void quota__parse_claude_bucket(dm_in const dm_json_val_t *pstRoot, dm_in const char *pcKey,
                                       dm_in const char *pcGroup, dm_in const char *pcWin,
                                       dm_io bf_quota_info_st *pstOut, dm_io double *pdMinRatio,
                                       dm_io int64 *pi64EarliestReset)
{
  char acPtr[96];
  double dUtil = -1.0;
  const char *pcResetStr = NULL;
  int64 i64Reset = 0;
  double dRemain = 0.0;
  bf_quota_bucket_st *pstB = NULL;

  if (pstOut->u32BucketCount >= BF_QUOTA_BUCKET_MAX)
  {
    return;
  }
  (void)snprintf(acPtr, sizeof(acPtr), "/%s/utilization", pcKey);
  dUtil = dm_json_double(pstRoot, acPtr, -1.0);
  if (dUtil < 0.0)
  {
    return;
  }
  (void)snprintf(acPtr, sizeof(acPtr), "/%s/resets_at", pcKey);
  pcResetStr = dm_json_str(pstRoot, acPtr, NULL);
  if ((NULL != pcResetStr) && ('\0' != pcResetStr[0]))
  {
    i64Reset = quota__parse_iso8601_ms(pcResetStr);
  }
  if (0 == i64Reset)
  {
    i64Reset = quota__normalize_epoch_ms(dm_json_int(pstRoot, acPtr, 0));
  }

  dRemain = quota__clamp_ratio((100.0 - dUtil) / 100.0);
  pstB = &pstOut->astBuckets[pstOut->u32BucketCount++];
  bf_str_copy(pstB->acGroup, sizeof(pstB->acGroup), pcGroup);
  bf_str_copy(pstB->acWindow, sizeof(pstB->acWindow), pcWin);
  pstB->dRemainingRatio = dRemain;
  pstB->i64ResetMs = i64Reset;
  if (dRemain < *pdMinRatio)
  {
    *pdMinRatio = dRemain;
  }
  if ((i64Reset > 0) && ((0 == *pi64EarliestReset) || (i64Reset < *pi64EarliestReset)))
  {
    *pi64EarliestReset = i64Reset;
  }
}

int usage_quota_parse_claude_json(dm_in const char *pcJson, dm_in size_t uLen,
                                  dm_in const char *pcPlanOpt, dm_out bf_quota_info_st *pstOut)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  double dMinRatio = 2.0;
  int64 i64EarliestReset = 0;

  if ((NULL == pcJson) || (0u == uLen) || (NULL == pstOut))
  {
    return DM_INVALID;
  }
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acVendor, sizeof(pstOut->acVendor), "claude");
  pstOut->dRemainingRatio = -1.0;

  pstDoc = dm_json_read(pcJson, uLen, BF_QUOTA_CLAUDE_OUT_CAP, NULL);
  if (NULL == pstDoc)
  {
    return DM_INVALID;
  }
  pstRoot = dm_json_doc_root(pstDoc);

  quota__parse_claude_bucket(pstRoot, "five_hour", "Claude", "5h", pstOut, &dMinRatio,
                             &i64EarliestReset);
  quota__parse_claude_bucket(pstRoot, "seven_day", "Claude", "7d", pstOut, &dMinRatio,
                             &i64EarliestReset);
  quota__parse_claude_bucket(pstRoot, "seven_day_opus", "Opus", "7d", pstOut, &dMinRatio,
                             &i64EarliestReset);
  quota__parse_claude_bucket(pstRoot, "seven_day_sonnet", "Sonnet", "7d", pstOut, &dMinRatio,
                             &i64EarliestReset);
  dm_json_doc_free(pstDoc);

  if (0u == pstOut->u32BucketCount)
  {
    return DM_INVALID;
  }
  bf_str_copy(pstOut->acPlan, sizeof(pstOut->acPlan),
              ((NULL != pcPlanOpt) && ('\0' != pcPlanOpt[0])) ? pcPlanOpt : "Claude");
  pstOut->bValid = DM_TRUE;
  pstOut->bStale = DM_FALSE;
  pstOut->dRemainingRatio = (dMinRatio <= 1.0) ? dMinRatio : 1.0;
  pstOut->i64ResetMs = i64EarliestReset;
  bf_str_copy(pstOut->acDataSource, sizeof(pstOut->acDataSource), "exact");
  pstOut->i64UpdatedMs = bf_now_utc_ms();
  pstOut->iLastErr = DM_OK;
  return DM_OK;
}

static bool_t quota__claude_extract_cred_json(dm_in const char *pcRaw, dm_in size_t uLen,
                                              dm_out char *pcTokOut, dm_in size_t uTokCap,
                                              dm_out char *pcPlanOut, dm_in size_t uPlanCap)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  const char *pcTok = NULL;
  const char *pcPlan = NULL;

  if ((NULL == pcRaw) || (0u == uLen))
  {
    return DM_FALSE;
  }
  pstDoc = dm_json_read_sensitive(pcRaw, uLen, 65536u, NULL);
  if (NULL == pstDoc)
  {
    return DM_FALSE;
  }
  pstRoot = dm_json_doc_root(pstDoc);
  pcTok = dm_json_str(pstRoot, "/claudeAiOauth/accessToken", NULL);
  if ((NULL == pcTok) || ('\0' == pcTok[0]))
  {
    pcTok = dm_json_str(pstRoot, "/accessToken", NULL);
  }
  pcPlan = dm_json_str(pstRoot, "/claudeAiOauth/subscriptionType", NULL);
  if ((NULL == pcPlan) || ('\0' == pcPlan[0]))
  {
    pcPlan = dm_json_str(pstRoot, "/subscriptionType", NULL);
  }
  if ((NULL != pcTok) && ('\0' != pcTok[0]))
  {
    bf_str_copy(pcTokOut, uTokCap, pcTok);
    if ((NULL != pcPlanOut) && (uPlanCap > 0u) && (NULL != pcPlan) && ('\0' != pcPlan[0]))
    {
      bf_str_copy(pcPlanOut, uPlanCap, pcPlan);
    }
    dm_json_doc_free(pstDoc);
    return DM_TRUE;
  }
  dm_json_doc_free(pstDoc);
  return DM_FALSE;
}

static bool_t quota__claude_read_cred_file(dm_in const char *pcPath, dm_out char *pcTokOut,
                                           dm_in size_t uTokCap, dm_out char *pcPlanOut,
                                           dm_in size_t uPlanCap)
{
  char *pcData = NULL;
  size_t uLen = 0u;
  bool_t bFound = DM_FALSE;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  if (DM_OK != dm_fs_read_file(pcPath, 65536u, &pcData, &uLen))
  {
    return DM_FALSE;
  }
  if ((NULL != pcData) && (uLen > 0u))
  {
    bFound = quota__claude_extract_cred_json(pcData, uLen, pcTokOut, uTokCap, pcPlanOut, uPlanCap);
    dm_crypto_zero(pcData, uLen);
  }
  dm_free(pcData);
  return bFound;
}

static bool_t quota__claude_read_oauth_token_work(dm_out char *pcTokOut, dm_in size_t uTokCap,
                                                  dm_out char *pcPlanOut, dm_in size_t uPlanCap)
{
  char acBase[512];
  char acPath[640];
  size_t uEnvLen = 0u;
  char acSecBin[512];

  if ((NULL == pcTokOut) || (0u == uTokCap))
  {
    return DM_FALSE;
  }
  pcTokOut[0] = '\0';
  if ((NULL != pcPlanOut) && (uPlanCap > 0u))
  {
    pcPlanOut[0] = '\0';
  }

  /* 1. 优先读 $CLAUDE_CONFIG_DIR/.credentials.json 与 ~/.claude/.credentials.json */
  uEnvLen = sizeof(acBase);
  if ((0 == dm_os_getenv("CLAUDE_CONFIG_DIR", acBase, &uEnvLen)) && ('\0' != acBase[0]))
  {
    (void)snprintf(acPath, sizeof(acPath), "%s/.credentials.json", acBase);
    if (DM_TRUE == quota__claude_read_cred_file(acPath, pcTokOut, uTokCap, pcPlanOut, uPlanCap))
    {
      return DM_TRUE;
    }
  }
  uEnvLen = sizeof(acBase);
  if ((0 != dm_os_getenv("HOME", acBase, &uEnvLen)) || ('\0' == acBase[0]))
  {
    uEnvLen = sizeof(acBase);
    (void)dm_os_getenv("USERPROFILE", acBase, &uEnvLen);
  }
  if ('\0' != acBase[0])
  {
    (void)snprintf(acPath, sizeof(acPath), "%s/.claude/.credentials.json", acBase);
    if (DM_TRUE == quota__claude_read_cred_file(acPath, pcTokOut, uTokCap, pcPlanOut, uPlanCap))
    {
      return DM_TRUE;
    }
  }

  /* 2. 跨平台零 OS 宏：若 PATH 含钥匙串工具 security（macOS），安全只读查询并立即擦零 */
  if (DM_TRUE == catalog_find_bin_in_path("security", acSecBin, sizeof(acSecBin)))
  {
    static const char *const s_apcSecArgs[] = {"find-generic-password", "-s",
                                               "Claude Code-credentials", "-w", NULL};
    char *pcOut = (char *)dm_calloc_tag(1u, 16384u, DM_MEM_TAG_SCENARIO);
    size_t uOutLen = 0u;
    dm_proc_opt_st stOpt;
    dm_proc_res_st stRes;
    bool_t bFound = DM_FALSE;

    if (NULL != pcOut)
    {
      memset(&stOpt, 0, sizeof(stOpt));
      memset(&stRes, 0, sizeof(stRes));
      stOpt.pcExe = acSecBin;
      stOpt.ppcArgs = s_apcSecArgs;
      stOpt.u32TimeoutMs = 3000u;
      stOpt.u32MaxOutBytes = 16383u;
      stOpt.bHideWindow = DM_TRUE;
      if ((DM_OK == proc_run_isolated(&stOpt, pcOut, 16383u, &uOutLen, &stRes)) &&
          (0 == stRes.iExitCode) && (uOutLen > 0u))
      {
        pcOut[uOutLen] = '\0';
        bFound =
            quota__claude_extract_cred_json(pcOut, uOutLen, pcTokOut, uTokCap, pcPlanOut, uPlanCap);
      }
      dm_crypto_zero(pcOut, 16384u);
      dm_free_tag(pcOut);
    }
    return bFound;
  }
  return DM_FALSE;
}

int quota__probe_claude_work(dm_in const bf_usage_proxy_cfg_st *pstProxy,
                             dm_out bf_quota_info_st *pstOut)
{
  char acToken[1024];
  char acPlan[64];
  char acCurlBin[512];
  char acTmpDir[384];
  char acCfgPath[512];
  char acCfgBuf[1536];
  uint8 au8Rand[8];
  size_t uTmpLen = sizeof(acTmpDir);
  char **ppcEnv = NULL;
  char *pcOut = NULL;
  size_t uOutLen = 0u;
  dm_proc_opt_st stOpt;
  dm_proc_res_st stRes;
  const char *apcArgs[10];
  int iRc = BF_ACCT_E_QUOTA_UNSUPPORTED;

  memset(acToken, 0, sizeof(acToken));
  memset(acPlan, 0, sizeof(acPlan));
  if (DM_FALSE ==
      quota__claude_read_oauth_token_work(acToken, sizeof(acToken), acPlan, sizeof(acPlan)))
  {
    dm_crypto_zero(acToken, sizeof(acToken));
    return BF_ACCT_E_QUOTA_UNSUPPORTED;
  }
  if (DM_FALSE == catalog_find_bin_in_path("curl", acCurlBin, sizeof(acCurlBin)))
  {
    dm_crypto_zero(acToken, sizeof(acToken));
    return BF_ACCT_E_QUOTA_UNSUPPORTED;
  }

  memset(acTmpDir, 0, sizeof(acTmpDir));
  if ((0 != dm_os_tmpdir(acTmpDir, &uTmpLen)) || ('\0' == acTmpDir[0]))
  {
    dm_crypto_zero(acToken, sizeof(acToken));
    return BF_ACCT_E_QUOTA_UNSUPPORTED;
  }
  memset(au8Rand, 0, sizeof(au8Rand));
  (void)dm_crypto_random(au8Rand, sizeof(au8Rand));
  (void)snprintf(acCfgPath, sizeof(acCfgPath), "%s/bf_cq_%02x%02x%02x%02x%02x%02x%02x%02x.cfg",
                 acTmpDir, au8Rand[0], au8Rand[1], au8Rand[2], au8Rand[3], au8Rand[4], au8Rand[5],
                 au8Rand[6], au8Rand[7]);
  memset(acCfgBuf, 0, sizeof(acCfgBuf));
  (void)snprintf(acCfgBuf, sizeof(acCfgBuf),
                 "header = \"Authorization: Bearer %s\"\n"
                 "header = \"anthropic-beta: oauth-2025-04-20\"\n"
                 "header = \"Accept: application/json\"\n"
                 "header = \"User-Agent: claude-code/2.1\"\n",
                 acToken);
  dm_crypto_zero(acToken, sizeof(acToken));

  iRc = dm_fs_write_atomic(acCfgPath, acCfgBuf, strlen(acCfgBuf), 0600);
  dm_crypto_zero(acCfgBuf, sizeof(acCfgBuf));
  if (DM_OK != iRc)
  {
    return BF_ACCT_E_QUOTA_UNSUPPORTED;
  }

  ppcEnv = quota__build_probe_env(pstProxy, DM_FALSE);
  pcOut = (char *)dm_calloc_tag(1u, BF_QUOTA_CLAUDE_OUT_CAP, DM_MEM_TAG_SCENARIO);
  if (NULL != pcOut)
  {
    apcArgs[0] = "-sS";
    apcArgs[1] = "--max-time";
    apcArgs[2] = "8";
    apcArgs[3] = "-K";
    apcArgs[4] = acCfgPath;
    apcArgs[5] = "https://api.anthropic.com/api/oauth/usage";
    apcArgs[6] = NULL;
    memset(&stOpt, 0, sizeof(stOpt));
    memset(&stRes, 0, sizeof(stRes));
    stOpt.pcExe = acCurlBin;
    stOpt.ppcArgs = apcArgs;
    stOpt.ppcEnv = (const char *const *)ppcEnv;
    stOpt.u32TimeoutMs = BF_QUOTA_CLAUDE_TIMEOUT_MS;
    stOpt.u32MaxOutBytes = BF_QUOTA_CLAUDE_OUT_CAP - 1u;
    stOpt.bHideWindow = DM_TRUE;
    iRc = proc_run_isolated(&stOpt, pcOut, BF_QUOTA_CLAUDE_OUT_CAP - 1u, &uOutLen, &stRes);
    if ((DM_OK == iRc) && (DM_FALSE == stRes.bTimedOut) && (0 == stRes.iExitCode) && (uOutLen > 0u))
    {
      pcOut[uOutLen] = '\0';
      iRc = usage_quota_parse_claude_json(pcOut, uOutLen, acPlan, pstOut);
      if (DM_OK != iRc)
      {
        iRc = BF_ACCT_E_QUOTA_UNSUPPORTED;
      }
    }
    else
    {
      iRc = (DM_TRUE == stRes.bTimedOut) ? DM_TIMEOUT : BF_ACCT_E_QUOTA_UNSUPPORTED;
    }
    dm_free_tag(pcOut);
  }
  else
  {
    iRc = DM_ALLOC;
  }

  /* 立即覆零并删除临时鉴权配置文件，绝不留盘 */
  {
    char acZero[64];
    memset(acZero, 0, sizeof(acZero));
    (void)dm_fs_write_atomic(acCfgPath, acZero, sizeof(acZero), 0600);
    (void)dm_fs_rm_rf(acCfgPath);
  }
  proc_env_free(ppcEnv);
  return iRc;
}
