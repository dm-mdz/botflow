/**
 ******************************************************************************
 * @file    bf_svc_blob_index.h
 * @brief   M7 blob_index & CAS pin 异步 DB 提交契约（供 L2/L3 复用，零 L3 dm_db_submit）。
 ******************************************************************************
 */
#ifndef BF_SVC_BLOB_INDEX_H
#define BF_SVC_BLOB_INDEX_H

#include "svc/blob/bf_svc_blob.h"

#ifdef __cplusplus
extern "C"
{
#endif

int bf_svc_blob_index_upsert_async(dm_in const char *pcSha256Hex, dm_in const char *pcOriginDev,
                                   dm_in int64 i64SizeBytes, dm_in const char *pcMimeOpt,
                                   dm_in const char *pcCasPath);

int bf_svc_blob_cas_pin_rollback_async(dm_in const char (*pacSha)[65],
                                       dm_in const char (*pacCasPath)[512], dm_in uint32 u32Count);

#ifdef __cplusplus
}
#endif

#endif /* BF_SVC_BLOB_INDEX_H */
