/**
 ******************************************************************************
 * @file    bf_biz_workspace_priv.h
 * @brief   B1 项目与工作区管理模块内部私有声明。
 ******************************************************************************
 */
#ifndef BF_BIZ_WORKSPACE_PRIV_H
#define BF_BIZ_WORKSPACE_PRIV_H

#include "bf_biz_workspace.h"
#include "common/bf_common_util.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/log.h>
#include <dm/mem.h>

#define BF_WS__TOPIC_PROJ 1u
#define BF_WS__CACHE_WS_MAX 512u
#define BF_WS__CACHE_BOT_DIR_MAX 512u
#define BF_WS__CACHE_EXTRA_MAX 1024u
#define BF_WS__PENDING_MGR_MAX 64u

typedef struct bf__ws_dir_cache_ent
{
  bool_t bUsed;
  char acProjUID[BF_WS_UID_CAP];
  char acDeviceID[BF_WS_DEV_ID_CAP];
  char acLocalWorkDir[BF_WS_PATH_CAP];
  bool_t bPathExists;
} bf__ws_dir_cache_ent_st;

typedef struct bf__ws_bot_dir_cache_ent
{
  bool_t bUsed;
  int64 i64BotID;
  char acBotUID[BF_WS_UID_CAP];
  char acDeviceID[BF_WS_DEV_ID_CAP];
  char acLocalWorkDir[BF_WS_PATH_CAP];
  bool_t bPathExists;
} bf__ws_bot_dir_cache_ent_st;

typedef struct bf__ws_extra_cache_ent
{
  bool_t bUsed;
  int64 i64BotID;
  char acDeviceID[BF_WS_DEV_ID_CAP];
  char acDirPath[BF_WS_PATH_CAP];
  int32 i32SortOrder;
} bf__ws_extra_cache_ent_st;

typedef struct bf__ws_mgr_cache_ent
{
  bool_t bUsed;
  int64 i64ProjID;
  int64 i64ManagerBotID;
} bf__ws_mgr_cache_ent_st;

typedef struct bf__ws_proj_uid_ent
{
  bool_t bUsed;
  int64 i64ProjID;
  char acProjUID[BF_WS_UID_CAP];
} bf__ws_proj_uid_ent_st;

typedef struct bf__ws_pending_mgr_ent
{
  bool_t bUsed;
  char acProjUID[BF_WS_UID_CAP];
  char acBotUID[BF_WS_UID_CAP];
} bf__ws_pending_mgr_ent_st;

typedef struct bf__ws_exec_dev_cache_ent
{
  bool_t bUsed;
  int64 i64ProjID;
  char acAllowedJson[512];
} bf__ws_exec_dev_cache_ent_st;

typedef struct bf__ws_mgr
{
  bool_t bInited;
  bool_t bCacheMuInited;
  bool_t bMgrReconcileInFlight;
  dm_mutex_t stCacheMu;
  bf_biz_workspace_hooks_st stHooks;
  char acLocalDeviceID[BF_WS_DEV_ID_CAP];
  char acLocalOs[16];
  char acBackupDir[BF_WS_PATH_CAP];
  bf__ws_dir_cache_ent_st astWsCache[BF_WS__CACHE_WS_MAX];
  bf__ws_bot_dir_cache_ent_st astBotDirCache[BF_WS__CACHE_BOT_DIR_MAX];
  bf__ws_extra_cache_ent_st astExtraCache[BF_WS__CACHE_EXTRA_MAX];
  bf__ws_mgr_cache_ent_st astMgrCache[BF_WS__CACHE_WS_MAX];
  bf__ws_proj_uid_ent_st astProjUidCache[BF_WS__CACHE_WS_MAX];
  bf__ws_pending_mgr_ent_st astPendingMgrs[BF_WS__PENDING_MGR_MAX];
  bf__ws_exec_dev_cache_ent_st astExecDevCache[128];
} bf__ws_mgr_st;

extern bf__ws_mgr_st g_stWsMgr;

/* 公共内部工具 */
size_t ws__trim_copy(dm_out char *pcDst, dm_in size_t uCap, dm_in const char *pcSrc);
void ws__gen_uuid_v4(dm_out char *pcOut, dm_in size_t uCap);
bool_t ws__str_ieq(dm_in const char *pcA, dm_in const char *pcB);
bool_t ws__is_mobile_os(dm_in const char *pcOs);
const char *ws__effective_dev(dm_in const char *pcDeviceID);
int ws__read_proj_one_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                         dm_in const char *pcDeviceID, dm_out bf_proj_st *pstOut);
bool_t ws__append_str(dm_io char *pcBuf, dm_in size_t uCap, dm_io size_t *puPos,
                      dm_in const char *pcText);
bool_t ws__append_json_escaped(dm_io char *pcBuf, dm_in size_t uCap, dm_io size_t *puPos,
                               dm_in const char *pcText);

/* 缓存更新（主线程唯一读写） */
void ws__cache_ws_upsert(dm_in const char *pcProjUID, dm_in const char *pcDeviceID,
                         dm_in const char *pcDir, dm_in bool_t bExists);
void ws__cache_ws_remove_proj(dm_in const char *pcProjUID);
void ws__cache_extra_replace(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                             dm_in const bf_ws_extra_dir_item_st *pstDirs, dm_in uint32 u32Count);
void ws__cache_extra_remove_bot(dm_in int64 i64BotID);
void ws__cache_mgr_upsert(dm_in int64 i64ProjID, dm_in int64 i64ManagerBotID);
void ws__cache_mgr_remove(dm_in int64 i64ProjID);

/* 路径工具（bf_biz_workspace_path.c） */
bool_t ws__is_local_target_os(dm_in const char *pcTargetOs);
bool_t ws__path_is_under_root(dm_in const char *pcRoot, dm_in const char *pcCandidate);

/* 同步与导入导出（bf_biz_workspace_sync.c / bf_biz_workspace_snapshot.c） */
void ws__sync_register(void);
void ws__emit_proj_event(dm_in const char *pcAction, dm_in int64 i64ProjID,
                         dm_in const char *pcProjUID);
void ws__sync_lookup_bot_uid_db(dm_in dm_db_st *pstDb, dm_in int64 i64BotID, dm_out char *pcOut,
                                dm_in size_t uCap);

bool_t ws__is_managed_workspaces_path(dm_in const char *pcPath);
bool_t ws__ensure_demo_dir(dm_out char *pcOut, dm_in size_t uCap);
bool_t ws__is_legacy_tmp_demo_dir(dm_in const char *pcWorkDir);

/* Bot 独立工作目录与启动预载（bf_biz_workspace_botdir.c） */
int ws__init_migrate_and_preload(dm_in dm_db_st *pstDb);
void ws__cache_botdir_upsert(dm_in const char *pcBotUID, dm_in int64 i64BotID,
                             dm_in const char *pcDeviceID, dm_in const char *pcDir,
                             dm_in bool_t bExists);
void ws__cache_proj_uid_upsert(dm_in int64 i64ProjID, dm_in const char *pcProjUID);
void ws__cache_proj_uid_remove(dm_in int64 i64ProjID);
void ws__cache_proj_uid_remove_uid(dm_in const char *pcProjUID);
void ws__cache_exec_devs_upsert(dm_in int64 i64ProjID, dm_in const char *pcAllowedJson);
void ws__cache_exec_devs_remove(dm_in int64 i64ProjID);
int ws__botdir_resolve_by_id(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                             dm_out char *pcPath, dm_in size_t uCap, dm_out bool_t *pbExists);

/* 默认 Tier-1 一级项目管理 Bot 异步原子建连与 DB 辅助（bf_biz_workspace_wiring.c） */
typedef void (*bf_ws_tier1_bot_cb)(dm_in int iRc, dm_in int64 i64ManagerBotID,
                                   dm_in int64 i64DmConvID, dm_io void *pvUser);
bool_t bf__ws_is_default_proj_created_hook(dm_in bf_ws_on_proj_created_fn pfFn);
int bf__ws_create_tier1_bot_async(dm_in int64 i64ProjID, dm_in const char *pcVendor,
                                  dm_in const char *pcDeviceID, dm_in bf_ws_tier1_bot_cb pfDone,
                                  dm_io void *pvUser);
int ws__proj_rollback_tx_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                            dm_in const char *pcProjUID);
int ws__proj_set_mgr_tx_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                           dm_in int64 i64ManagerBotID);
int ws__proj_apply_mgr_patch_db(dm_in dm_db_st *pstDb, dm_in int64 i64ReqMgrBotID,
                                dm_io int64 *pi64CurMgrBotID);
int ws__proj_update_workdir_db(dm_in dm_db_st *pstDb, dm_in const bf_proj_st *pstCur,
                               dm_in const char *pcDeviceID, dm_in const char *pcWorkDir,
                               dm_in bool_t bPathExists, dm_in int64 i64NowMs);

/* BF-1147 项目分组文档 DDL 与 M3 同步回调（bf_biz_workspace_groups.c） */
struct bf_sync_digest;
int ws__groups_init_ddl_db(dm_in dm_db_st *pstDb);
int ws__sync_serialize_proj_groups_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                      dm_out char **ppcJsonOut, dm_io void *pvCtx);
int ws__sync_apply_proj_groups_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                  dm_in const char *pcJson, dm_io void *pvCtx);
int bf_ws__sync_delete_proj_groups_db(dm_in dm_db_st *pstDb, dm_in const char *pcUid,
                                      dm_io void *pvCtx);
int ws__sync_digest_proj_groups_db(dm_in dm_db_st *pstDb, dm_out struct bf_sync_digest *pstOut,
                                   dm_io void *pvCtx);
void ws__sync_after_commit_proj_groups(dm_in uint32 u32AppliedCount, dm_io void *pvCtx);

#endif /* BF_BIZ_WORKSPACE_PRIV_H */
