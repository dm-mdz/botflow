/**
 ******************************************************************************
 * @file    bf_test_db_fixture.h
 * @brief   BotFlow C11 单元测试共享 SQLite 临时目录与建库/退场清理夹具
 *          （纯 DM 跨平台原语，零 OS 头文件，失败与退场均保证清理临时目录防 /tmp 泄漏）。
 ******************************************************************************
 */
#ifndef BF_TEST_DB_FIXTURE_H
#define BF_TEST_DB_FIXTURE_H

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>

#include <stdio.h>
#include <string.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_TEST_DB_PATH_CAP 512u

typedef struct bf_test_db_fixture
{
  char acDir[BF_TEST_DB_PATH_CAP];
  char acDbPath[BF_TEST_DB_PATH_CAP];
  bool_t bDirCreated;
  bool_t bDbOpened;
} bf_test_db_fixture_st;

static inline bool_t bf_test_db_fixture_path_exists(dm_in const char *pcPath)
{
  dm_fs_st stFs;
  int iRc = 0;

  if ((NULL == pcPath) || ('\0' == pcPath[0]))
  {
    return DM_FALSE;
  }
  memset(&stFs, 0, sizeof(stFs));
  iRc = dm_fs_stat(NULL, &stFs, pcPath, NULL);
  dm_fs_req_cleanup(&stFs);
  return (0 == iRc) ? DM_TRUE : DM_FALSE;
}

static inline int bf_test_db_fixture_make_dir(dm_in const char *pcTag, dm_out char *pcDirOut,
                                              dm_in size_t uCap)
{
  char acTmp[256];
  size_t uTmpLen = sizeof(acTmp);
  uint8 au8Rand[4];
  const char *pcSafeTag = ((NULL != pcTag) && ('\0' != pcTag[0])) ? pcTag : "db";
  int iWritten = 0;
  int iRc = DM_OK;

  if ((NULL == pcDirOut) || (uCap < 32u))
  {
    return DM_INVALID;
  }
  memset(acTmp, 0, sizeof(acTmp));
  if (0 != dm_os_tmpdir(acTmp, &uTmpLen))
  {
    return DM_IO;
  }
  memset(au8Rand, 0, sizeof(au8Rand));
  iRc = dm_crypto_random(au8Rand, sizeof(au8Rand));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iWritten = snprintf(pcDirOut, uCap, "%s/bf_ut_%s_%u_%02x%02x%02x%02x", acTmp, pcSafeTag,
                      (unsigned)dm_os_getpid(), (unsigned)au8Rand[0], (unsigned)au8Rand[1],
                      (unsigned)au8Rand[2], (unsigned)au8Rand[3]);
  if ((iWritten <= 0) || ((size_t)iWritten >= uCap))
  {
    pcDirOut[0] = '\0';
    return DM_OVERFLOW;
  }
  return dm_fs_mkdir_p(pcDirOut, 0700);
}

static inline int bf_test_db_fixture_open_ex(dm_out bf_test_db_fixture_st *pstFix,
                                             dm_in const char *pcTag, dm_in const char *pcDbNameOpt,
                                             dm_in bool_t bKeepInitPhase)
{
  const char *pcDbName =
      ((NULL != pcDbNameOpt) && ('\0' != pcDbNameOpt[0])) ? pcDbNameOpt : "test.db";
  int iWritten = 0;
  int iRc = DM_OK;

  if (NULL == pstFix)
  {
    return DM_INVALID;
  }
  memset(pstFix, 0, sizeof(*pstFix));
  iRc = bf_test_db_fixture_make_dir(pcTag, pstFix->acDir, sizeof(pstFix->acDir));
  if (DM_OK != iRc)
  {
    return iRc;
  }
  pstFix->bDirCreated = DM_TRUE;
  iWritten = snprintf(pstFix->acDbPath, sizeof(pstFix->acDbPath), "%s/%s", pstFix->acDir, pcDbName);
  if ((iWritten <= 0) || ((size_t)iWritten >= sizeof(pstFix->acDbPath)))
  {
    (void)dm_fs_rm_rf(pstFix->acDir);
    pstFix->bDirCreated = DM_FALSE;
    return DM_OVERFLOW;
  }
  dm_set_init_phase(DM_TRUE);
  iRc = dm_db_open(pstFix->acDbPath);
  if (DM_OK != iRc)
  {
    dm_set_init_phase(DM_FALSE);
    (void)dm_fs_rm_rf(pstFix->acDir);
    pstFix->bDirCreated = DM_FALSE;
    return iRc;
  }
  pstFix->bDbOpened = DM_TRUE;
  if (DM_FALSE == bKeepInitPhase)
  {
    dm_set_init_phase(DM_FALSE);
  }
  return DM_OK;
}

static inline int bf_test_db_fixture_open(dm_out bf_test_db_fixture_st *pstFix,
                                          dm_in const char *pcTag, dm_in const char *pcDbNameOpt)
{
  return bf_test_db_fixture_open_ex(pstFix, pcTag, pcDbNameOpt, DM_FALSE);
}

static inline void bf_test_db_fixture_close(dm_io bf_test_db_fixture_st *pstFix)
{
  if (NULL == pstFix)
  {
    return;
  }
  if (DM_TRUE == pstFix->bDbOpened)
  {
    int iSpin = 0;
    dm_db_close();
    for (iSpin = 0; iSpin < 8; iSpin++)
    {
      (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    }
    pstFix->bDbOpened = DM_FALSE;
  }
  if ((DM_TRUE == pstFix->bDirCreated) && ('\0' != pstFix->acDir[0]))
  {
    (void)dm_fs_rm_rf(pstFix->acDir);
    pstFix->bDirCreated = DM_FALSE;
  }
}

#ifdef __cplusplus
}
#endif

#endif /* BF_TEST_DB_FIXTURE_H */
