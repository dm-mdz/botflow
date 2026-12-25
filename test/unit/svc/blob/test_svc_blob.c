/**
 ******************************************************************************
 * @file    test_svc_blob.c
 * @brief   M7 附件与大文件存储服务单元测试（覆盖 TC-SVC-024 ~ TC-SVC-026、
 *          TC-SVC-030 blob_index、TC-SVC-036 小写 SHA-256 与 0 内存泄漏）。
 ******************************************************************************
 */

#include "api/local_rpc/bf_rpc_gen.h"
#include "svc/blob/bf_svc_blob.h"

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int (*bf_svc_blob_dl_chunk_cb)(dm_in uint64 u64Offset, dm_in const uint8 *pu8Data,
                                       dm_in uint32 u32Len, dm_io void *pvUser);

extern int bf_svc_blob_migrate_db(dm_in dm_db_st *pstDb);
extern void bf_svc_blob_set_metered_cap(dm_in uint64 u64CapBytes);
extern int bf_svc_blob_download_stream(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                       dm_in bool_t bMeteredNet,
                                       dm_in bf_svc_blob_dl_chunk_cb pfChunk, dm_io void *pvUser,
                                       dm_out char **ppcAckJson);

#define T_CHECK(cond)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);    \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static void make_test_dir(char *pcOut, size_t uCap, const char *pcSuffix)
{
  int iN = snprintf(pcOut, uCap, "/tmp/bf_p3_test_blob_%s", pcSuffix);
  T_CHECK((iN > 0) && ((size_t)iN < uCap));
  (void)dm_fs_rm_rf(pcOut);
  T_CHECK(DM_OK == dm_fs_mkdir_p(pcOut, 0700));
}

static bool_t path_exists(const char *pcPath)
{
  dm_fs_st stReq;
  int iRc = 0;

  memset(&stReq, 0, sizeof(stReq));
  iRc = dm_fs_stat(NULL, &stReq, pcPath, NULL);
  dm_fs_req_cleanup(&stReq);
  return (0 == iRc) ? DM_TRUE : DM_FALSE;
}

static void fill_pattern(uint8 *pu8Buf, size_t uLen, uint8 u8Seed)
{
  size_t uI = 0u;

  for (uI = 0u; uI < uLen; uI++)
  {
    pu8Buf[uI] = (uint8)((uI * 131u + u8Seed) & 0xFFu);
  }
}

static void calc_sha256_hex(const uint8 *pu8Buf, size_t uLen, char acHex[DM_SHA256_HEX_SIZE])
{
  uint8 au8Digest[DM_SHA256_DIGEST_SIZE];
  T_CHECK(DM_OK == dm_sha256_buf(pu8Buf, uLen, au8Digest));
  T_CHECK(DM_OK == dm_sha256_to_hex(au8Digest, acHex, DM_SHA256_HEX_SIZE));
}

/* TC-SVC-024: 10MB 窗口 4 乱序上传、CAS 去重、磁盘篡改二次 SHA-256 拦截 */
static void test_cas_dedup_and_ooo_window4(void)
{
  const size_t uFileSize = 10u * 1024u * 1024u;
  const size_t uHalf = 5u * 1024u * 1024u;
  char acDir[256];
  char acExpectedCas[512];
  char acInitJson[256];
  char acCommitJson[256];
  char acSha[DM_SHA256_HEX_SIZE];
  bf_svc_blob_opt_st stOpt;
  bf_blob_upload_init_req_st stReq;
  uint8 *pu8Data = NULL;
  uint8 *pu8ReadBack = NULL;
  size_t uReadLen = 0u;
  char *pcAck = NULL;
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;
  size_t uOff = 0u;

  make_test_dir(acDir, sizeof(acDir), "tc024");
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcDataDir = acDir;
  T_CHECK(DM_OK == bf_svc_blob_init(&stOpt));

  pu8Data = (uint8 *)dm_malloc_tag(uFileSize, DM_MEM_TAG_SCENARIO);
  T_CHECK(NULL != pu8Data);
  fill_pattern(pu8Data, uFileSize, 0x37u);
  calc_sha256_hex(pu8Data, uFileSize, acSha);

  /* 首次乱序上传：先发 [5MB, 10MB) 再发 [0, 5MB)，每片 256KB */
  (void)snprintf(acInitJson, sizeof(acInitJson),
                 "{\"upload_id\":\"u1\",\"proj_id\":3,\"filename\":\"big_a.bin\","
                 "\"mime_type\":\"application/octet-stream\",\"size_bytes\":%zu}",
                 uFileSize);
  memset(&stReq, 0, sizeof(stReq));
  stReq.u32OwnerID = 11u;
  stReq.u32OwnerGen = 1u;
  stReq.pcRemoteDevID = "dev-phone-1";
  stReq.bMeteredNet = DM_FALSE;
  stReq.pcInitJson = acInitJson;
  stReq.uJsonLen = strlen(acInitJson);
  T_CHECK(DM_OK == blob_upload_init(&stReq, &pcAck));
  T_CHECK(NULL != pcAck);
  dm_json_free(pcAck);
  pcAck = NULL;

  for (uOff = uHalf; uOff < uFileSize; uOff += BF_BLOB_CHUNK_MAX)
  {
    T_CHECK(DM_OK == blob_upload_chunk(11u, (uint64)uOff, pu8Data + uOff, BF_BLOB_CHUNK_MAX));
  }
  for (uOff = 0u; uOff < uHalf; uOff += BF_BLOB_CHUNK_MAX)
  {
    T_CHECK(DM_OK == blob_upload_chunk(11u, (uint64)uOff, pu8Data + uOff, BF_BLOB_CHUNK_MAX));
  }

  (void)snprintf(acCommitJson, sizeof(acCommitJson), "{\"upload_id\":\"u1\",\"sha256\":\"%s\"}",
                 acSha);
  T_CHECK(DM_OK == blob_upload_commit(11u, acCommitJson, strlen(acCommitJson), &pcAck));
  T_CHECK(NULL != pcAck);
  pstDoc = dm_json_read(pcAck, strlen(pcAck), 4096u, &iErr);
  T_CHECK(NULL != pstDoc);
  T_CHECK(DM_TRUE == dm_json_bool(dm_json_doc_root(pstDoc), "/ok", DM_FALSE));
  T_CHECK(DM_FALSE == dm_json_bool(dm_json_doc_root(pstDoc), "/cas_dedup", DM_TRUE));
  T_CHECK(uFileSize == (size_t)dm_json_u64(dm_json_doc_root(pstDoc), "/size_bytes", 0u));
  dm_json_doc_free(pstDoc);
  dm_json_free(pcAck);
  pcAck = NULL;

  /* 断言 CAS 落盘路径精确匹配 files/blobs/sha256/<aa>/<bb>/<64hex> */
  (void)snprintf(acExpectedCas, sizeof(acExpectedCas), "%s/files/blobs/sha256/%c%c/%c%c/%s", acDir,
                 acSha[0], acSha[1], acSha[2], acSha[3], acSha);
  T_CHECK(DM_TRUE == path_exists(acExpectedCas));

  /* 二次上传同内容不同文件名 -> 命中 cas_dedup: true */
  (void)snprintf(acInitJson, sizeof(acInitJson),
                 "{\"upload_id\":\"u2\",\"proj_id\":3,\"filename\":\"big_b_copy.bin\","
                 "\"mime_type\":\"application/octet-stream\",\"size_bytes\":%zu}",
                 uFileSize);
  stReq.u32OwnerID = 12u;
  stReq.u32OwnerGen = 2u;
  stReq.pcInitJson = acInitJson;
  stReq.uJsonLen = strlen(acInitJson);
  T_CHECK(DM_OK == blob_upload_init(&stReq, &pcAck));
  dm_json_free(pcAck);
  pcAck = NULL;

  for (uOff = 0u; uOff < uFileSize; uOff += BF_BLOB_CHUNK_MAX)
  {
    T_CHECK(DM_OK == blob_upload_chunk(12u, (uint64)uOff, pu8Data + uOff, BF_BLOB_CHUNK_MAX));
  }
  (void)snprintf(acCommitJson, sizeof(acCommitJson), "{\"upload_id\":\"u2\",\"sha256\":\"%s\"}",
                 acSha);
  T_CHECK(DM_OK == blob_upload_commit(12u, acCommitJson, strlen(acCommitJson), &pcAck));
  pstDoc = dm_json_read(pcAck, strlen(pcAck), 4096u, &iErr);
  T_CHECK(NULL != pstDoc);
  T_CHECK(DM_TRUE == dm_json_bool(dm_json_doc_root(pstDoc), "/ok", DM_FALSE));
  T_CHECK(DM_TRUE == dm_json_bool(dm_json_doc_root(pstDoc), "/cas_dedup", DM_FALSE));
  dm_json_doc_free(pstDoc);
  dm_json_free(pcAck);
  pcAck = NULL;

  /* 正常读取通过二次 SHA-256 校验 */
  T_CHECK(DM_OK == blob_cas_get_buffer(acSha, 0u, &pu8ReadBack, &uReadLen));
  T_CHECK(uReadLen == uFileSize);
  T_CHECK(0 == memcmp(pu8ReadBack, pu8Data, uFileSize));
  dm_free_tag(pu8ReadBack);
  pu8ReadBack = NULL;

  /* 篡改 CAS 磁盘文件 1 字节 -> blob_cas_get_buffer 二次校验拦截返 DM_INVALID(-100001) */
  pu8Data[12345] ^= 0xFFu;
  T_CHECK(DM_OK == dm_fs_write_atomic(acExpectedCas, pu8Data, uFileSize, 0600));
  T_CHECK(DM_INVALID == blob_cas_get_buffer(acSha, 0u, &pu8ReadBack, &uReadLen));
  T_CHECK(NULL == pu8ReadBack);

  dm_free_tag(pu8Data);
  bf_svc_blob_fini();
  (void)dm_fs_rm_rf(acDir);
  (void)printf("[PASS] TC-SVC-024 cas_dedup_and_ooo_window4\n");
}

/* TC-SVC-025: 路径穿越/保留名、0B/50MB+1B/256KB+1B、篡改提交、断连清理、33 并发满槽 */
static void test_security_and_size_bounds(void)
{
  char acDir[256];
  char acTmpCheck[512];
  char acInitJson[256];
  char acCommitJson[256];
  char acSha[DM_SHA256_HEX_SIZE];
  bf_svc_blob_opt_st stOpt;
  bf_blob_upload_init_req_st stReq;
  char *pcAck = NULL;
  static const char *const s_apcBadNames[] = {"../../etc/passwd", "%2e%2e/a",  "CON.txt",     "nul",
                                              "CON .txt",         "NUL  .bin", ".upl_1_1.tmp"};
  uint32 u32I = 0u;
  uint8 *pu8OverChunk = NULL;
  uint8 au8Small[128];

  make_test_dir(acDir, sizeof(acDir), "tc025");
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcDataDir = acDir;
  T_CHECK(DM_OK == bf_svc_blob_init(&stOpt));

  /* 1. 非法文件名全部返 DM_INVALID(-100001) */
  for (u32I = 0u; u32I < ARRAY_SIZE(s_apcBadNames); u32I++)
  {
    (void)snprintf(acInitJson, sizeof(acInitJson),
                   "{\"upload_id\":\"bad\",\"proj_id\":1,\"filename\":\"%s\",\"size_bytes\":100}",
                   s_apcBadNames[u32I]);
    memset(&stReq, 0, sizeof(stReq));
    stReq.u32OwnerID = 1u;
    stReq.u32OwnerGen = 1u;
    stReq.pcInitJson = acInitJson;
    stReq.uJsonLen = strlen(acInitJson);
    T_CHECK(DM_INVALID == blob_upload_init(&stReq, &pcAck));
    T_CHECK((NULL != pcAck) && (NULL != strstr(pcAck, "-100001")));
    dm_json_free(pcAck);
    pcAck = NULL;
  }

  /* 2. size_bytes == 0 -> DM_INVALID(-100001) */
  (void)snprintf(acInitJson, sizeof(acInitJson),
                 "{\"upload_id\":\"z\",\"proj_id\":1,\"filename\":\"ok.txt\",\"size_bytes\":0}");
  stReq.pcInitJson = acInitJson;
  stReq.uJsonLen = strlen(acInitJson);
  T_CHECK(DM_INVALID == blob_upload_init(&stReq, &pcAck));
  dm_json_free(pcAck);
  pcAck = NULL;

  /* 3. size_bytes == 52428801 (50MB+1B) -> DM_OVERFLOW(-100010) */
  (void)snprintf(
      acInitJson, sizeof(acInitJson),
      "{\"upload_id\":\"big\",\"proj_id\":1,\"filename\":\"ok.bin\",\"size_bytes\":52428801}");
  stReq.pcInitJson = acInitJson;
  stReq.uJsonLen = strlen(acInitJson);
  T_CHECK(DM_OVERFLOW == blob_upload_init(&stReq, &pcAck));
  dm_json_free(pcAck);
  pcAck = NULL;

  /* 4. 256KB+1B 分片返 DM_OVERFLOW(-100010) */
  (void)snprintf(acInitJson, sizeof(acInitJson),
                 "{\"upload_id\":\"c1\",\"proj_id\":2,\"filename\":\"a.bin\",\"size_bytes\":128}");
  stReq.u32OwnerID = 20u;
  stReq.u32OwnerGen = 5u;
  stReq.pcInitJson = acInitJson;
  stReq.uJsonLen = strlen(acInitJson);
  T_CHECK(DM_OK == blob_upload_init(&stReq, &pcAck));
  dm_json_free(pcAck);
  pcAck = NULL;

  pu8OverChunk = (uint8 *)dm_malloc_tag(BF_BLOB_CHUNK_MAX + 1u, DM_MEM_TAG_SCENARIO);
  T_CHECK(NULL != pu8OverChunk);
  memset(pu8OverChunk, 0x5Au, BF_BLOB_CHUNK_MAX + 1u);
  T_CHECK(DM_OVERFLOW == blob_upload_chunk(20u, 0u, pu8OverChunk, BF_BLOB_CHUNK_MAX + 1u));
  dm_free_tag(pu8OverChunk);

  /* 5. 篡改 1B 后 commit 返 DM_INVALID(-100001) 且 .tmp 被删除 */
  fill_pattern(au8Small, sizeof(au8Small), 0x11u);
  calc_sha256_hex(au8Small, sizeof(au8Small), acSha);
  au8Small[0] ^= 0x01u;
  T_CHECK(DM_OK == blob_upload_chunk(20u, 0u, au8Small, (uint32)sizeof(au8Small)));
  (void)snprintf(acCommitJson, sizeof(acCommitJson), "{\"upload_id\":\"c1\",\"sha256\":\"%s\"}",
                 acSha);
  T_CHECK(DM_INVALID == blob_upload_commit(20u, acCommitJson, strlen(acCommitJson), &pcAck));
  T_CHECK((NULL != pcAck) && (NULL != strstr(pcAck, "-100001")));
  dm_json_free(pcAck);
  pcAck = NULL;
  (void)snprintf(acTmpCheck, sizeof(acTmpCheck), "%s/files/attachments/proj_2/.upl_20_5.tmp",
                 acDir);
  T_CHECK(DM_FALSE == path_exists(acTmpCheck));

  /* 5b. 错误 upload_id 提交必须拒绝返 DM_INVALID(-100001) 且 .tmp 被清理（P1-7） */
  (void)snprintf(
      acInitJson, sizeof(acInitJson),
      "{\"upload_id\":\"real-uid\",\"proj_id\":2,\"filename\":\"b.bin\",\"size_bytes\":128}");
  stReq.u32OwnerID = 22u;
  stReq.u32OwnerGen = 7u;
  stReq.pcInitJson = acInitJson;
  stReq.uJsonLen = strlen(acInitJson);
  T_CHECK(DM_OK == blob_upload_init(&stReq, &pcAck));
  dm_json_free(pcAck);
  pcAck = NULL;
  fill_pattern(au8Small, sizeof(au8Small), 0x22u);
  calc_sha256_hex(au8Small, sizeof(au8Small), acSha);
  T_CHECK(DM_OK == blob_upload_chunk(22u, 0u, au8Small, (uint32)sizeof(au8Small)));
  (void)snprintf(acCommitJson, sizeof(acCommitJson),
                 "{\"upload_id\":\"wrong-uid\",\"sha256\":\"%s\"}", acSha);
  T_CHECK(DM_INVALID == blob_upload_commit(22u, acCommitJson, strlen(acCommitJson), &pcAck));
  T_CHECK((NULL != pcAck) && (NULL != strstr(pcAck, "upload_id mismatch")));
  dm_json_free(pcAck);
  pcAck = NULL;
  (void)snprintf(acTmpCheck, sizeof(acTmpCheck), "%s/files/attachments/proj_2/.upl_22_7.tmp",
                 acDir);
  T_CHECK(DM_FALSE == path_exists(acTmpCheck));

  /* 6. 上传一半断连 -> blob_upload_cleanup 清理 .tmp 零残留 */
  stReq.u32OwnerID = 21u;
  stReq.u32OwnerGen = 6u;
  T_CHECK(DM_OK == blob_upload_init(&stReq, &pcAck));
  dm_json_free(pcAck);
  pcAck = NULL;
  T_CHECK(DM_OK == blob_upload_chunk(21u, 0u, au8Small, 64u));
  (void)snprintf(acTmpCheck, sizeof(acTmpCheck), "%s/files/attachments/proj_2/.upl_21_6.tmp",
                 acDir);
  T_CHECK(DM_TRUE == path_exists(acTmpCheck));
  blob_upload_cleanup(21u, DM_TRUE);
  T_CHECK(DM_FALSE == path_exists(acTmpCheck));

  /* 7. 并发 32 个上传会话成功，第 33 个返 DM_BUSY(-100005) */
  for (u32I = 1u; u32I <= BF_BLOB_SESS_MAX; u32I++)
  {
    stReq.u32OwnerID = 100u + u32I;
    stReq.u32OwnerGen = u32I;
    T_CHECK(DM_OK == blob_upload_init(&stReq, &pcAck));
    dm_json_free(pcAck);
    pcAck = NULL;
  }
  stReq.u32OwnerID = 200u;
  stReq.u32OwnerGen = 33u;
  T_CHECK(DM_BUSY == blob_upload_init(&stReq, &pcAck));
  T_CHECK((NULL != pcAck) && (NULL != strstr(pcAck, "-100005")));
  dm_json_free(pcAck);
  pcAck = NULL;

  bf_svc_blob_fini();
  (void)dm_fs_rm_rf(acDir);
  (void)printf("[PASS] TC-SVC-025 security_and_size_bounds\n");
}

typedef struct dl_capture
{
  uint8 *pu8Dst;
  size_t uCap;
  uint64 u64FirstOff;
  uint64 u64TotalBytes;
  uint32 u32Chunks;
} dl_capture_st;

static int on_dl_chunk(dm_in uint64 u64Offset, dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                       dm_io void *pvUser)
{
  dl_capture_st *pstC = (dl_capture_st *)pvUser;
  if (0u == pstC->u32Chunks)
  {
    pstC->u64FirstOff = u64Offset;
  }
  T_CHECK((u64Offset + (uint64)u32Len) <= (uint64)pstC->uCap);
  memcpy(pstC->pu8Dst + u64Offset, pu8Data, u32Len);
  pstC->u64TotalBytes += (uint64)u32Len;
  pstC->u32Chunks++;
  return DM_OK;
}

/* TC-SVC-026: 断点续传 offset=262144、计费网 512KB/s 限速与超限返 -209009 */
static void test_download_resume_and_metered(void)
{
  const size_t uSize = 1024u * 1024u; /* 1 MB -> 计费网 512KB/s 约 2.0s */
  char acDir[256];
  char acReqJson[256];
  bf_svc_blob_opt_st stOpt;
  bf_blob_cas_put_res_st stPut;
  uint8 *pu8Src = NULL;
  uint8 *pu8Dst = NULL;
  dl_capture_st stCap;
  char *pcAck = NULL;
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;
  uint64 u64T0 = 0u;
  uint64 u64ElapsedMs = 0u;
  double dBps = 0.0;

  make_test_dir(acDir, sizeof(acDir), "tc026");
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcDataDir = acDir;
  stOpt.u32MeteredRateBps = BF_BLOB_METERED_BPS;
  T_CHECK(DM_OK == bf_svc_blob_init(&stOpt));

  pu8Src = (uint8 *)dm_malloc_tag(uSize, DM_MEM_TAG_SCENARIO);
  pu8Dst = (uint8 *)dm_malloc_tag(uSize, DM_MEM_TAG_SCENARIO);
  T_CHECK((NULL != pu8Src) && (NULL != pu8Dst));
  fill_pattern(pu8Src, uSize, 0x99u);
  T_CHECK(DM_OK == blob_cas_put_buffer(pu8Src, uSize, &stPut));
  T_CHECK(DM_FALSE == stPut.bDedupHit);

  /* 1. 断点续传：offset = 262144 */
  memset(pu8Dst, 0, uSize);
  memcpy(pu8Dst, pu8Src, 262144u);
  memset(&stCap, 0, sizeof(stCap));
  stCap.pu8Dst = pu8Dst;
  stCap.uCap = uSize;
  (void)snprintf(acReqJson, sizeof(acReqJson),
                 "{\"sha256\":\"%s\",\"offset\":262144,\"max_bytes\":52428800}", stPut.acSha256Hex);
  T_CHECK(DM_OK == bf_svc_blob_download_stream(acReqJson, strlen(acReqJson), DM_FALSE, on_dl_chunk,
                                               &stCap, &pcAck));
  T_CHECK(262144u == stCap.u64FirstOff);
  T_CHECK((uSize - 262144u) == (size_t)stCap.u64TotalBytes);
  T_CHECK(0 == memcmp(pu8Dst, pu8Src, uSize));
  pstDoc = dm_json_read(pcAck, strlen(pcAck), 4096u, &iErr);
  T_CHECK(NULL != pstDoc);
  T_CHECK(DM_TRUE == dm_json_bool(dm_json_doc_root(pstDoc), "/ok", DM_FALSE));
  T_CHECK(DM_TRUE == dm_json_bool(dm_json_doc_root(pstDoc), "/eof", DM_FALSE));
  dm_json_doc_free(pstDoc);
  dm_json_free(pcAck);
  pcAck = NULL;

  /* 2. 计费网络令牌桶限速收敛于 512 KB/s ± 15% */
  memset(&stCap, 0, sizeof(stCap));
  stCap.pu8Dst = pu8Dst;
  stCap.uCap = uSize;
  (void)snprintf(acReqJson, sizeof(acReqJson),
                 "{\"sha256\":\"%s\",\"offset\":0,\"max_bytes\":52428800}", stPut.acSha256Hex);
  u64T0 = dm_hrtime();
  T_CHECK(DM_OK == bf_svc_blob_download_stream(acReqJson, strlen(acReqJson), DM_TRUE, on_dl_chunk,
                                               &stCap, &pcAck));
  u64ElapsedMs = (dm_hrtime() - u64T0) / 1000000ULL;
  dm_json_free(pcAck);
  pcAck = NULL;
  T_CHECK(u64ElapsedMs > 0u);
  dBps = ((double)uSize * 1000.0) / (double)u64ElapsedMs;
  T_CHECK((dBps >= (double)BF_BLOB_METERED_BPS * 0.85) &&
          (dBps <= (double)BF_BLOB_METERED_BPS * 1.15));

  /* 3. 超过计费网拦截上限 -> 精确返回 BF_CLUSTER_E_METERED_CAP(-209009) */
  bf_svc_blob_set_metered_cap(512u * 1024u);
  T_CHECK(BF_CLUSTER_E_METERED_CAP == bf_svc_blob_download_stream(acReqJson, strlen(acReqJson),
                                                                  DM_TRUE, on_dl_chunk, &stCap,
                                                                  &pcAck));
  T_CHECK((NULL != pcAck) && (NULL != strstr(pcAck, "-209009")));
  dm_json_free(pcAck);
  pcAck = NULL;

  dm_free_tag(pu8Dst);
  dm_free_tag(pu8Src);
  bf_svc_blob_fini();
  (void)dm_fs_rm_rf(acDir);
  (void)printf("[PASS] TC-SVC-026 download_resume_and_metered (rate=%.0f B/s)\n", dBps);
}

/* TC-SVC-036: 大写 SHA-256 与 63 位短串直接拦截返 DM_INVALID(-100001) */
static void test_sha256_strict_lowercase(void)
{
  char acDir[256];
  bf_svc_blob_opt_st stOpt;
  uint8 *pu8Out = NULL;
  size_t uLen = 0u;
  const char *pcUpper = "ABCDEF0123456789abcdef0123456789abcdef0123456789abcdef0123456789";
  const char *pcShort = "abcdef0123456789abcdef0123456789abcdef0123456789abcdef012345678";

  make_test_dir(acDir, sizeof(acDir), "tc036");
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcDataDir = acDir;
  T_CHECK(DM_OK == bf_svc_blob_init(&stOpt));

  T_CHECK(DM_INVALID == blob_cas_get_buffer(pcUpper, 0u, &pu8Out, &uLen));
  T_CHECK(NULL == pu8Out);
  T_CHECK(DM_INVALID == blob_cas_get_buffer(pcShort, 0u, &pu8Out, &uLen));
  T_CHECK(NULL == pu8Out);

  bf_svc_blob_fini();
  (void)dm_fs_rm_rf(acDir);
  (void)printf("[PASS] TC-SVC-036 sha256_strict_lowercase\n");
}

typedef struct db_check_ctx
{
  char acSha[DM_SHA256_HEX_SIZE];
  int iRowCnt;
  int64 i64LastAccess;
  bool_t bDone;
  int iRc;
} db_check_ctx_st;

static int test_blob_index_job(dm_in dm_db_st *pstDb, dm_io void *pvUser)
{
  db_check_ctx_st *pstC = (db_check_ctx_st *)pvUser;
  bf_blob_index_rec_st stRec;
  dm_stmt_st *pstStmt = NULL;
  int iRc = DM_OK;

  memset(&stRec, 0, sizeof(stRec));
  stRec.pcSha256Hex = pstC->acSha;
  stRec.pcOriginDeviceID = "dev-mac-01";
  stRec.i64SizeBytes = 4096;
  stRec.pcMimeType = "image/png";
  stRec.pcThumbRelPath = "thumb.png";
  stRec.pcLocalCachedPath = "/tmp/c";
  stRec.i64LastAccessMs = 1764820800000LL;
  iRc = blob_index_upsert(pstDb, &stRec);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  /* 幂等更新 last_access_ms */
  stRec.i64LastAccessMs = 1764820999000LL;
  iRc = blob_index_upsert(pstDb, &stRec);
  if (DM_OK != iRc)
  {
    return iRc;
  }

  iRc = dm_db_prep(pstDb, "SELECT COUNT(*), MAX(last_access_ms) FROM blob_index WHERE sha256 = ?1;",
                   &pstStmt);
  if (DM_OK != iRc)
  {
    return iRc;
  }
  (void)dm_db_bind_text(pstStmt, 1, pstC->acSha, -1);
  if (DM_DB_ROW == dm_db_step(pstStmt))
  {
    pstC->iRowCnt = dm_db_col_int(pstStmt, 0);
    pstC->i64LastAccess = dm_db_col_int64(pstStmt, 1);
  }
  dm_db_finalize(pstStmt);
  return DM_OK;
}

static void test_blob_index_done(dm_in int iRc, dm_io void *pvUser)
{
  db_check_ctx_st *pstC = (db_check_ctx_st *)pvUser;
  pstC->iRc = iRc;
  pstC->bDone = DM_TRUE;
}

/* TC-SVC-030: M7 独占表 blob_index 迁移建表与幂等 upsert 核验 */
static void test_blob_index_db_and_upsert(void)
{
  char acDir[256];
  char acDbPath[320];
  bf_svc_blob_opt_st stOpt;
  db_check_ctx_st stCtx;
  int iGuard = 0;

  make_test_dir(acDir, sizeof(acDir), "tc030");
  (void)snprintf(acDbPath, sizeof(acDbPath), "%s/blob.db", acDir);

  dm_set_init_phase(DM_TRUE);
  T_CHECK(DM_OK == dm_db_open(acDbPath));
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcDataDir = acDir;
  T_CHECK(DM_OK == bf_svc_blob_init(&stOpt));
  dm_set_init_phase(DM_FALSE);

  memset(&stCtx, 0, sizeof(stCtx));
  (void)snprintf(stCtx.acSha, sizeof(stCtx.acSha),
                 "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef");
  T_CHECK(DM_OK == dm_db_submit(test_blob_index_job, test_blob_index_done, &stCtx));
  while ((DM_FALSE == stCtx.bDone) && (iGuard < 200))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
    dm_sleep(5u);
    iGuard++;
  }
  T_CHECK(DM_TRUE == stCtx.bDone);
  T_CHECK(DM_OK == stCtx.iRc);
  T_CHECK(1 == stCtx.iRowCnt);
  T_CHECK(1764820999000LL == stCtx.i64LastAccess);

  dm_db_close();
  bf_svc_blob_fini();
  (void)dm_fs_rm_rf(acDir);
  (void)printf("[PASS] TC-SVC-030 blob_index_db_and_upsert\n");
}

int main(int argc, char **argv)
{
  const char *pcCase = NULL;
  int i = 0;

  dm_set_loop_thread();
  dm_mem_tag_init();

  for (i = 1; i < argc; i++)
  {
    if (0 == strncmp(argv[i], "--case=", 7))
    {
      pcCase = argv[i] + 7;
    }
  }

  if ((NULL == pcCase) || (0 == strcmp(pcCase, "cas_dedup_and_ooo_window4")))
  {
    test_cas_dedup_and_ooo_window4();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "security_and_size_bounds")))
  {
    test_security_and_size_bounds();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "download_resume_and_metered")))
  {
    test_download_resume_and_metered();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "sha256_strict_lowercase")))
  {
    test_sha256_strict_lowercase();
  }
  if ((NULL == pcCase) || (0 == strcmp(pcCase, "blob_index_db_and_upsert")))
  {
    test_blob_index_db_and_upsert();
  }

  (void)dm_loop_close(dm_default_loop());
  dm_mem_dump();
  T_CHECK(0u == dm_mem_leaked_bytes());
  (void)printf("[ALL PASS] test_svc_blob (leaked_bytes=0)\n");
  return 0;
}
