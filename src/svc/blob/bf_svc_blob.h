/**
 ******************************************************************************
 * @file    bf_svc_blob.h
 * @brief   M7 附件与大文件存储服务公开契约（SHA-256 CAS、50MB/256KB 上限与 0x10..0x15 分块流）。
 ******************************************************************************
 */
#ifndef BF_SVC_BLOB_H
#define BF_SVC_BLOB_H

#include <dm/db.h>
#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_BLOB_SESS_MAX 32u
#define BF_BLOB_FILE_MAX (50u * 1024u * 1024u)
#define BF_BLOB_CHUNK_MIN (64u * 1024u)
#define BF_BLOB_CHUNK_MAX (256u * 1024u)
#define BF_BLOB_WINDOW_MAX 4u
#define BF_BLOB_METERED_BPS (512u * 1024u)

#define BF_BLOB_FRAME_ATTACH_REQ 0x10u
#define BF_BLOB_FRAME_UPLOAD_INIT 0x12u
#define BF_BLOB_FRAME_UPLOAD_CHUNK 0x13u
#define BF_BLOB_FRAME_UPLOAD_COMMIT 0x14u
#define BF_BLOB_FRAME_UPLOAD_ACK 0x15u

typedef int (*bf_blob_send_frame_fn)(dm_in const char *pcPeerID, dm_in uint16 u16SubOp,
                                     dm_in const void *pvData, dm_in uint32 u32Len,
                                     dm_io void *pvUser);
typedef void (*bf_blob_committed_cb)(dm_in const char *pcSha256Hex, dm_in const char *pcLocalPath,
                                     dm_io void *pvUser);

typedef enum bf_blob_idx_state
{
  BF_BLOB_IDX_ERR = -1,
  BF_BLOB_IDX_ABSENT = 0,
  BF_BLOB_IDX_EXISTS = 1
} bf_blob_idx_state_et;

typedef struct bf_blob_cas_put_res
{
  char acSha256Hex[65];
  char acCasPath[512];
  bool_t bDedupHit;
} bf_blob_cas_put_res_st;

typedef struct bf_blob_upload_init_req
{
  uint32 u32OwnerID;
  uint32 u32OwnerGen;
  const char *pcRemoteDevID;
  bool_t bMeteredNet;
  const char *pcInitJson;
  size_t uJsonLen;
} bf_blob_upload_init_req_st;

typedef struct bf_blob_index_rec
{
  const char *pcSha256Hex;
  const char *pcOriginDeviceID;
  int64 i64SizeBytes;
  const char *pcMimeType;
  const char *pcThumbRelPath;
  const char *pcLocalCachedPath;
  int64 i64LastAccessMs;
} bf_blob_index_rec_st;

typedef struct bf_svc_blob_opt
{
  const char *pcDataDir;
  uint32 u32MeteredRateBps;
} bf_svc_blob_opt_st;

int bf_svc_blob_init(dm_in const bf_svc_blob_opt_st *pstOpt);
void bf_svc_blob_fini(void);
void bf_svc_blob_set_committed_cb(dm_in bf_blob_committed_cb pfCb, dm_io void *pvUser);

int blob_cas_put_buffer(dm_in const uint8 *pu8Data, dm_in size_t uLen,
                        dm_out bf_blob_cas_put_res_st *pstOut);
int blob_cas_get_buffer(dm_in const char *pcSha256Hex, dm_in size_t uMaxBytes,
                        dm_out uint8 **ppu8Out, dm_out size_t *puLenOut);
int blob_cas_commit_file(dm_in const char *pcTmpPath, dm_in const char *pcSha256Hex,
                         dm_out bf_blob_cas_put_res_st *pstOut);
int blob_cas_commit_file_pinned(dm_in const char *pcTmpPath, dm_in const char *pcSha256Hex,
                                dm_out bf_blob_cas_put_res_st *pstOut);
void blob_cas_pin_commit(dm_in const char *pcSha256Hex);
void blob_cas_pin_rollback_db(dm_in dm_db_st *pstDb, dm_in const char *pcSha256Hex,
                              dm_in const char *pcCasPath);
void blob_cas_pin_release_no_unlink(dm_in const char *pcSha256Hex);
int blob_upload_init(dm_in const bf_blob_upload_init_req_st *pstReq, dm_out char **ppcAckJson);
int blob_upload_chunk(dm_in uint32 u32OwnerID, dm_in uint64 u64Offset, dm_in const uint8 *pu8Data,
                      dm_in uint32 u32Len);
int blob_upload_commit(dm_in uint32 u32OwnerID, dm_in const char *pcCommitJson, dm_in size_t uLen,
                       dm_out char **ppcAckJson);
void blob_upload_cleanup(dm_in uint32 u32OwnerID, dm_in bool_t bUnlinkTmp);
int blob_index_upsert(dm_in dm_db_st *pstDb, dm_in const bf_blob_index_rec_st *pstRec);
bf_blob_idx_state_et blob_index_lookup_state_db(dm_in dm_db_st *pstDb,
                                                dm_in const char *pcSha256Hex);
bool_t blob_index_exists_db(dm_in dm_db_st *pstDb, dm_in const char *pcSha256Hex);
int blob_index_resolve_local_path_db(dm_in dm_db_st *pstDb, dm_in const char *pcSha256Hex,
                                     dm_out char *pcPathOut, dm_in size_t uPathCap,
                                     dm_out char *pcMimeOutOpt, dm_in size_t uMimeCap);
int blob_index_ensure_local_file_db(dm_in dm_db_st *pstDb, dm_in const char *pcLocalPath,
                                    dm_in const char *pcKnownSha256Opt, dm_in const char *pcMimeOpt,
                                    dm_in const char *pcOriginDevOpt, dm_out char *pcShaOutOpt,
                                    dm_in size_t uShaOutCap);
void blob_peer_on_frame(dm_in const char *pcPeerID, dm_in uint16 u16SubOp,
                        dm_in const uint8 *pu8Data, dm_in uint32 u32Len,
                        dm_in bf_blob_send_frame_fn pfSend, dm_io void *pvSendUser);
void blob_peer_sweep_idle(void);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_BLOB_H */
