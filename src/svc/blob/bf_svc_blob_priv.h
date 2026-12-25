/**
 ******************************************************************************
 * @file    bf_svc_blob_priv.h
 * @brief   M7 附件与大文件存储服务模块私有头（仅 src/svc/blob/ 内部共享）
 ******************************************************************************
 */

#ifndef BF_SVC_BLOB_PRIV_H
#define BF_SVC_BLOB_PRIV_H

#include "bf_svc_blob.h"
#include "common/bf_common_util.h"

#include <dm.h>

/* M7 错误码常量（L2 严禁包含 api/bf_rpc_gen.h，本地对齐 schema/rpc_api.json） */
#define BF_BLOB__E_METERED_CAP (-209009)

#define BF_BLOB__DATA_DIR_CAP 384u
#define BF_BLOB__PATH_CAP 512u
#define BF_BLOB__FILENAME_MAX 127u
#define BF_BLOB__UPLOAD_ID_CAP 64u
#define BF_BLOB__MIME_CAP 96u
#define BF_BLOB__RANGE_MAX 1024u
#define BF_BLOB__INFLIGHT_MAX 64u
#define BF_BLOB__DEFAULT_METERED_CAP (8u * 1024u * 1024u)

typedef struct bf__blob_inflight
{
  char acSha256Hex[65];
  uint32 u32RefCount;
  bool_t bCreatedUncommitted;
} bf__blob_inflight_st;

typedef struct bf__blob_range
{
  uint64 u64Start;
  uint64 u64End;
} bf__blob_range_st;

typedef struct bf__blob_upload_sess
{
  bool_t bUsed;
  uint32 u32OwnerID;
  uint32 u32OwnerGen;
  int64 i64ProjID;
  uint64 u64ExpectedSize;
  bool_t bMeteredNet;
  dm_file iFd;
  bool_t bFdOpen;
  char acUploadID[BF_BLOB__UPLOAD_ID_CAP];
  char acFileName[BF_BLOB__FILENAME_MAX + 1u];
  char acMimeType[BF_BLOB__MIME_CAP];
  char acRemoteDevID[64];
  char acTmpPath[BF_BLOB__PATH_CAP];
  char acAttachDir[BF_BLOB__PATH_CAP];
  bf__blob_range_st astRanges[BF_BLOB__RANGE_MAX];
  uint32 u32RangeCnt;
} bf__blob_upload_sess_st;

typedef struct bf__blob_mgr
{
  bool_t bInit;
  dm_mutex_t stLock;
  char acDataDir[BF_BLOB__DATA_DIR_CAP];
  uint32 u32MeteredRateBps;
  uint64 u64MeteredCapBytes;
  bf_blob_committed_cb pfCommittedCb;
  void *pvCommittedUser;
  bf__blob_inflight_st astInflight[BF_BLOB__INFLIGHT_MAX];
  bf__blob_upload_sess_st astSess[BF_BLOB_SESS_MAX];
} bf__blob_mgr_st;

extern bf__blob_mgr_st g_stBlob;

bool_t bf__blob_sha256_valid(dm_in const char *pcHex);
bool_t bf__blob_filename_valid(dm_in const char *pcName);
bool_t bf__blob_file_exists(dm_in const char *pcPath, dm_out uint64 *pu64SizeOut);
void bf__blob_unlink_quiet(dm_in const char *pcPath);
int bf__blob_build_cas_paths(dm_in const char *pcSha256Hex, dm_out char *pcDirBuf,
                             dm_in size_t uDirCap, dm_out char *pcFileBuf, dm_in size_t uFileCap);
int bf__blob_copy_atomic(dm_in const char *pcSrcPath, dm_in const char *pcDstDir,
                         dm_in const char *pcDstPath, dm_in const char *pcTag);
void bf__blob_inflight_promote(dm_in const char *pcSha256Hex);

#endif /* BF_SVC_BLOB_PRIV_H */
