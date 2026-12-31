/**
 ******************************************************************************
 * @file    bf_sync_ref_resolver.h
 * @brief   L1/L2 inverted-control FK/UID resolver vtable (Option A decoupling).
 *
 * Allows L1 services (src/svc/sec, src/svc/usage) to resolve and verify L2
 * business entity foreign keys (chat_proj, chat_conv, chat_bot, task_item)
 * without embedding L2 SQL queries or depending on src/svc/sync.
 ******************************************************************************
 */
#ifndef BF_SYNC_REF_RESOLVER_H
#define BF_SYNC_REF_RESOLVER_H

#include <dm/db.h>
#include <dm/type.h>

#include <stddef.h>

#ifdef __cplusplus
extern "C"
{
#endif

typedef enum bf_sync_ref_kind
{
  BF_SYNC_REF_PROJ = 1,
  BF_SYNC_REF_CONV = 2,
  BF_SYNC_REF_BOT = 3,
  BF_SYNC_REF_TASK = 4
} bf_sync_ref_kind_et;

typedef struct bf_sync_ref_resolver_vtbl
{
  bool_t (*pfTableReadyDb)(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind);
  bool_t (*pfUidByIdDb)(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                        dm_in int64 i64LocalID, dm_out char *pcUidOut, dm_in size_t uCap);
  bool_t (*pfIdByUidDb)(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                        dm_in const char *pcUid, dm_out int64 *pi64LocalIdOut);
  bool_t (*pfExistsByIdDb)(dm_in dm_db_st *pstDb, dm_in bf_sync_ref_kind_et eKind,
                           dm_in int64 i64LocalID);
} bf_sync_ref_resolver_vtbl_st;

#ifdef __cplusplus
}
#endif

#endif /* BF_SYNC_REF_RESOLVER_H */
