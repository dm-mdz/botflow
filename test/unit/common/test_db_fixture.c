/**
 ******************************************************************************
 * @file    test_db_fixture.c
 * @brief   DE-S3A 共享测试数据库夹具（bf_test_db_fixture.h）专项单元测试：
 *          - 创建隔离临时目录并打开独立 SQLite 库；
 *          - 建表/读写隔离校验与二次独立夹具路径不碰撞；
 *          - 退场关闭后临时目录与 DB 文件彻底清除（零 /tmp 残留）且双次关闭幂等；
 *          - 退出零内存泄漏校验（dm_mem_leaked_bytes() == 0）。
 ******************************************************************************
 */

#include "bf_test_db_fixture.h"

#include <dm/log.h>
#include <dm/mem.h>

#include <stdio.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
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
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct fixture_probe_ctx
{
  int iPending;
  int iRc;
  int64 i64Val;
} fixture_probe_ctx_st;

static int probe_db_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  fixture_probe_ctx_st *pstC = (fixture_probe_ctx_st *)pvUser;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  iRc = dm_db_exec(pstDb, "CREATE TABLE IF NOT EXISTS ut_probe(id INTEGER PRIMARY KEY, val INT);");
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_exec(pstDb, "INSERT INTO ut_probe(id, val) VALUES(1, 42);");
  if (DM_OK != iRc)
  {
    return iRc;
  }
  iRc = dm_db_prep(pstDb, "SELECT val FROM ut_probe WHERE id=1;", &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    pstC->i64Val = dm_db_col_int64(pstStmt, 0);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static void probe_db_done(dm_in int iRc, dm_io void *pvUser)
{
  fixture_probe_ctx_st *pstC = (fixture_probe_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->iPending = 0;
}

static int test_fixture_lifecycle_and_isolation(void)
{
  bf_test_db_fixture_st stFix1;
  bf_test_db_fixture_st stFix2;
  fixture_probe_ctx_st stProbe;
  char acSavedDir1[BF_TEST_DB_PATH_CAP];
  char acSavedDir2[BF_TEST_DB_PATH_CAP];

  ASSERT_EQ(bf_test_db_fixture_open(&stFix1, "de3a_iso1", "iso1.db"), DM_OK);
  ASSERT_EQ(stFix1.bDirCreated, DM_TRUE);
  ASSERT_EQ(stFix1.bDbOpened, DM_TRUE);
  ASSERT_EQ(bf_test_db_fixture_path_exists(stFix1.acDir), DM_TRUE);
  ASSERT_EQ(bf_test_db_fixture_path_exists(stFix1.acDbPath), DM_TRUE);
  snprintf(acSavedDir1, sizeof(acSavedDir1), "%s", stFix1.acDir);

  memset(&stProbe, 0, sizeof(stProbe));
  stProbe.iPending = 1;
  ASSERT_EQ(dm_db_submit(probe_db_job, probe_db_done, &stProbe), DM_OK);
  while (stProbe.iPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
  ASSERT_EQ(stProbe.iRc, DM_OK);
  ASSERT_EQ(stProbe.i64Val, 42);

  bf_test_db_fixture_close(&stFix1);
  ASSERT_EQ(stFix1.bDbOpened, DM_FALSE);
  ASSERT_EQ(stFix1.bDirCreated, DM_FALSE);
  ASSERT_EQ(bf_test_db_fixture_path_exists(acSavedDir1), DM_FALSE);

  /* 二次关闭必须幂等无副作用 */
  bf_test_db_fixture_close(&stFix1);
  ASSERT_EQ(bf_test_db_fixture_path_exists(acSavedDir1), DM_FALSE);

  /* 再次建库获得独立路径（keepInitPhase 模式验证） */
  ASSERT_EQ(bf_test_db_fixture_open_ex(&stFix2, "de3a_iso2", NULL, DM_TRUE), DM_OK);
  ASSERT_TRUE(NULL != dm_db_init_handle());
  dm_set_init_phase(DM_FALSE);
  ASSERT_TRUE(0 != strcmp(acSavedDir1, stFix2.acDir));
  ASSERT_EQ(bf_test_db_fixture_path_exists(stFix2.acDir), DM_TRUE);
  snprintf(acSavedDir2, sizeof(acSavedDir2), "%s", stFix2.acDir);

  bf_test_db_fixture_close(&stFix2);
  ASSERT_EQ(bf_test_db_fixture_path_exists(acSavedDir2), DM_FALSE);
  printf("  [PASS] TC-DE-S3A-FIX-01: isolated DB open/query/teardown & 0 /tmp leaks\n");
  return 0;
}

int main(void)
{
  size_t uLeaked = 0u;

  dm_mem_tag_init();
  dm_set_loop_thread();
  dm_log_set_level(DM_LOG_LEVEL_WARN);

  printf("[test_db_fixture] starting DE-S3A fixture suite...\n");
  if (0 != test_fixture_lifecycle_and_isolation())
  {
    return 1;
  }

  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  (void)dm_loop_close(dm_default_loop());
  uLeaked = dm_mem_leaked_bytes();
  if (0u != uLeaked)
  {
    fprintf(stderr, "[FAIL] memory leak detected: %zu bytes\n", uLeaked);
    return 1;
  }
  printf("[test_db_fixture] ALL PASS (0 bytes leaked)\n");
  return 0;
}
