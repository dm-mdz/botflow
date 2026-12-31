/**
 ******************************************************************************
 * @file    bf_biz_workspace.h
 * @brief   B1 项目与工作区管理模块公开契约（独占 chat_proj / dev_proj_workspace /
 *          bot_extra_dir / proj_ui_pref 四表；跨设备路径隔离与路径安全校验）。
 ******************************************************************************
 */
#ifndef BF_BIZ_WORKSPACE_H
#define BF_BIZ_WORKSPACE_H

#include "common/bf_common_util.h"

#include <dm/db.h>
#include <dm/errno.h>
#include <dm/type.h>

#ifdef __cplusplus
extern "C"
{
#endif

/* B1 错误码常量（与 schema/rpc_api.json 及 04 册 §4 对齐，严禁反向依赖 L4 头） */
#ifndef BF_WS_E_PATH_INVALID
#define BF_WS_E_PATH_INVALID (-207102)
#endif
#ifndef BF_WS_E_PATH_FORBIDDEN
#define BF_WS_E_PATH_FORBIDDEN (-207103)
#endif
#ifndef BF_WS_E_CROSS_OS_PATH
#define BF_WS_E_CROSS_OS_PATH (-207104)
#endif
#ifndef BF_CHAT_E_IMPORT_CORRUPT
#define BF_CHAT_E_IMPORT_CORRUPT (-207007)
#endif
#ifndef BF_CHAT_E_WORKER_DEPTH
#define BF_CHAT_E_WORKER_DEPTH (-207016)
#endif
#ifndef BF_PROC_E_BAD_CWD
#define BF_PROC_E_BAD_CWD (-201006)
#endif

/* 容量与业务边界常量（04 册 §1.3） */
#define BF_WS_PROJ_MAX 256u
#define BF_WS_EXTRA_DIR_MAX 8u
#define BF_WS_STAGES_MAX 24u
#define BF_WS_HOME_MOD_MAX 16u
#define BF_WS_PATH_CAP 1024u
#define BF_WS_UID_CAP 64u
#define BF_WS_DEV_ID_CAP 64u
#define BF_WS_NAME_MAX 120u
#define BF_WS_STAGE_MAX 120u
#define BF_WS_DESC_MAX 4000u
#define BF_WS_STAGES_JSON_CAP 8192u
#define BF_WS_HOME_MOD_JSON_CAP 512u
#define BF_WS_IMPORT_MAX_BYTES (16u * 1024u * 1024u)
#define BF_WS_IMPORT_FILE_MAX_BYTES BF_IMPORT_FILE_MAX_BYTES
#define BF_WS_EXPORT_MAX_BYTES (256u * 1024u * 1024u)
#define BF_WS_EXPORT_INLINE_MAX_BYTES (8u * 1024u * 1024u)

#define BF_WS_DEFAULT_HOME_MODULES "[\"stages\",\"active-bots\",\"bot-strip\",\"task-board\"]"

/* 项目更新掩码 */
#define BF_PROJ_PATCH_NAME (1u << 0u)
#define BF_PROJ_PATCH_STAGE (1u << 1u)
#define BF_PROJ_PATCH_DESC (1u << 2u)
#define BF_PROJ_PATCH_STAGES_JSON (1u << 3u)
#define BF_PROJ_PATCH_MANAGER_BOT (1u << 4u)
#define BF_PROJ_PATCH_EXT_DIRECTOR (1u << 5u)
#define BF_PROJ_PATCH_SORT_ORDER (1u << 6u)
#define BF_PROJ_PATCH_WORK_DIR (1u << 7u)
#define BF_PROJ_PATCH_HOME_MODULES (1u << 8u)
#define BF_PROJ_PATCH_ALLOWED_EXEC_DEVICES (1u << 9u)

typedef struct bf_proj_stage
{
  char acName[128];
  uint32 u32Done;
  uint32 u32Total;
  char acNextStep[256];
} bf_proj_stage_st;

typedef struct bf_proj
{
  int64 i64ID;
  char acProjUID[BF_WS_UID_CAP];
  char acName[128];
  char acStage[128];
  char acDesc[4096];
  char acStagesJson[BF_WS_STAGES_JSON_CAP];
  int64 i64ManagerBotID;
  bool_t bExtDirector;
  bool_t bArchived;
  int32 i32SortOrder;
  int64 i64CreatedMs;
  int64 i64UpdatedMs;
  /* 按当前设备联查的视图字段（绝不随 chat_proj 跨机同步） */
  char acLocalWorkDir[BF_WS_PATH_CAP];
  char acRepoRemoteUrl[512];
  char acSyncMode[16];
  bool_t bPathExists;
  char acHomeModulesJson[BF_WS_HOME_MOD_JSON_CAP];
  char acAllowedExecDevicesJson[512];
} bf_proj_st;

typedef struct bf_ws_check_res
{
  char acNormPath[BF_WS_PATH_CAP];
  bool_t bExists;
  bool_t bIsCrossOs;
  int iErr;
} bf_ws_check_res_st;

typedef struct bf_ws_dev_map
{
  char acProjUID[BF_WS_UID_CAP];
  char acDeviceID[BF_WS_DEV_ID_CAP];
  char acLocalWorkDir[BF_WS_PATH_CAP];
  char acRepoRemoteUrl[512];
  char acSyncMode[16];
  bool_t bPathExists;
  bool_t bCleared;
  int64 i64UpdatedMs;
} bf_ws_dev_map_st;

typedef struct bf_ws_bot_dir
{
  char acBotUID[BF_WS_UID_CAP];
  char acDeviceID[BF_WS_DEV_ID_CAP];
  char acLocalWorkDir[BF_WS_PATH_CAP];
  bool_t bPathExists;
  bool_t bCleared;
  int64 i64UpdatedMs;
} bf_ws_bot_dir_st;

typedef struct bf_ws_extra_dir_item
{
  char acDirPath[BF_WS_PATH_CAP];
  bool_t bExists;
} bf_ws_extra_dir_item_st;

typedef struct bf_ws_extra_dir_res
{
  int64 i64BotID;
  char acDeviceID[BF_WS_DEV_ID_CAP];
  uint32 u32Count;
  bf_ws_extra_dir_item_st astDirs[BF_WS_EXTRA_DIR_MAX];
} bf_ws_extra_dir_res_st;

typedef struct bf_ws_ui_pref
{
  char acProjUID[BF_WS_UID_CAP];
  char acHomeModulesJson[BF_WS_HOME_MOD_JSON_CAP];
  int64 i64UpdatedMs;
} bf_ws_ui_pref_st;

/* 跨模块解耦回调钩子（供 B2/B3/L4 注入，杜绝业务层平级循环依赖） */
typedef int (*bf_ws_on_proj_created_fn)(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                                        dm_in const char *pcVendor, dm_out int64 *pi64ManagerBotID,
                                        dm_out int64 *pi64DmConvID, dm_io void *pvUser);
typedef bool_t (*bf_ws_check_bot_in_proj_fn)(dm_in int64 i64ProjID, dm_in int64 i64BotID,
                                             dm_io void *pvUser);
typedef int (*bf_ws_check_proj_delete_fn)(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                                          dm_in bool_t bForce, dm_io void *pvUser);
typedef void (*bf_ws_on_proj_archived_fn)(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                                          dm_in bool_t bArchived, dm_io void *pvUser);
typedef void (*bf_ws_on_proj_deleted_fn)(dm_in int64 i64ProjID, dm_in const char *pcProjUID,
                                         dm_io void *pvUser);
typedef int (*bf_ws_on_proj_copy_fn)(dm_in int64 i64SrcProjID, dm_in int64 i64DstProjID,
                                     dm_in const char *pcDstProjUID, dm_in bool_t bDeepCopy,
                                     dm_in bool_t bCopyMemory, dm_in bool_t bExcludeSessionRef,
                                     dm_out int64 *pi64NewManagerBotID, dm_out int64 *pi64DmConvID,
                                     dm_io void *pvUser);
typedef int (*bf_ws_export_extra_fn)(dm_in bool_t bIncludeArchived, dm_out char **ppcExtraJsonOut,
                                     dm_out char **ppcRedactedJsonOut, dm_io void *pvUser);
typedef int (*bf_ws_import_extra_fn)(dm_in const char *pcSourceTag, dm_in const char *pcPayloadJson,
                                     dm_in size_t uPayloadLen, dm_out uint32 *pu32ImportedExtra,
                                     dm_out uint32 *pu32SkippedExtra, dm_io void *pvUser);
typedef struct bf_ws_id_pair
{
  int64 i64OldID;
  int64 i64NewID;
} bf_ws_id_pair_st;

typedef int (*bf_ws_on_proj_copy_db_fn)(
    dm_in dm_db_st *pstDb, dm_in int64 i64SrcProjID, dm_in int64 i64DstProjID,
    dm_in const char *pcDstProjUID, dm_in int64 i64SrcManagerBotID, dm_in bool_t bDeepCopy,
    dm_in bool_t bCopyMemory, dm_in bool_t bExcludeSessionRef, dm_out int64 *pi64NewManagerBotID,
    dm_out int64 *pi64DmConvID, dm_out bf_ws_id_pair_st *pastBotPairs, dm_in uint32 u32BotPairCap,
    dm_out uint32 *pu32BotPairCount, dm_io void *pvUser);

typedef void (*bf_ws_on_proj_copy_post_fn)(dm_in int64 i64DstProjID, dm_io void *pvUser);

typedef struct bf_ws_import_extra_counts
{
  uint32 u32Roles;
  uint32 u32Groups;
  uint32 u32Bots;
  uint32 u32Convs;
  uint32 u32Msgs;
  uint32 u32Mems;
  uint32 u32TaskBatches;
  uint32 u32Tasks;
  uint32 u32TaskDecisions;
  uint32 u32Schedules;
  uint32 u32Attachments;
  uint32 u32SkippedDups;
} bf_ws_import_extra_counts_st;
typedef int (*bf_ws_export_extra_db_fn)(dm_in dm_db_st *pstDb, dm_in bool_t bIncludeArchived,
                                        dm_out char **ppcExtraJsonOut,
                                        dm_out char **ppcRedactedJsonOut, dm_io void *pvUser);
typedef int (*bf_ws_export_extra_filtered_db_fn)(dm_in dm_db_st *pstDb,
                                                 dm_in bool_t bIncludeArchived,
                                                 dm_in int64 i64ProjID,
                                                 dm_in bool_t bIncludeMessages,
                                                 dm_out char **ppcExtraJsonOut,
                                                 dm_out char **ppcRedactedJsonOut,
                                                 dm_io void *pvUser);
typedef int (*bf_ws_import_extra_db_fn)(dm_in dm_db_st *pstDb, dm_in const char *pcSourceTag,
                                        dm_in const char *pcPayloadJson, dm_in size_t uPayloadLen,
                                        dm_in const char *pcBackupPathOpt,
                                        dm_out bf_ws_import_extra_counts_st *pstOut,
                                        dm_io void *pvUser);

typedef struct bf_biz_workspace_hooks
{
  const char *pcLocalDeviceID;
  const char *pcLocalOs; /* "mac" | "win" | "linux" */
  const char *pcBackupDir;
  bf_ws_on_proj_created_fn pfOnProjCreated;
  bf_ws_check_bot_in_proj_fn pfCheckBotInProj;
  bf_ws_check_proj_delete_fn pfCheckProjDelete;
  bf_ws_on_proj_archived_fn pfOnProjArchived;
  bf_ws_on_proj_deleted_fn pfOnProjDeleted;
  bf_ws_on_proj_copy_fn pfOnProjCopy;
  bf_ws_export_extra_fn pfExportExtra;
  bf_ws_import_extra_fn pfImportExtra;
  bf_ws_export_extra_db_fn pfExportExtraDb;
  bf_ws_import_extra_db_fn pfImportExtraDb;
  void *pvUser;
  bf_ws_on_proj_copy_db_fn pfOnProjCopyDb;
  bf_ws_on_proj_copy_post_fn pfOnProjCopyPost;
  bf_ws_export_extra_filtered_db_fn pfExportExtraFilteredDb;
} bf_biz_workspace_hooks_st;

/* 请求与结果结构体 */
typedef struct bf_ws_proj_create_req
{
  const char *pcName;
  const char *pcWorkDir;
  const char *pcStage;
  const char *pcDesc;
  const char *pcVendor;   /* 空默认 "agy" */
  const char *pcDeviceID; /* 空默认 local_device_id */
} bf_ws_proj_create_req_st;

typedef struct bf_ws_proj_create_res
{
  int64 i64ID;
  char acProjUID[BF_WS_UID_CAP];
  int64 i64ManagerBotID;
  int64 i64DmConvID;
  bool_t bPathExists;
} bf_ws_proj_create_res_st;

typedef struct bf_ws_proj_update_req
{
  uint32 u32Mask;
  int64 i64ID;
  const char *pcName;
  const char *pcStage;
  const char *pcDesc;
  const char *pcStagesJson;
  int64 i64ManagerBotID;
  bool_t bExtDirector;
  int32 i32SortOrder;
  const char *pcWorkDir;
  const char *pcDeviceID;
  const char *pcHomeModulesJson;
  const char *pcAllowedExecDevicesJson;
} bf_ws_proj_update_req_st;

typedef struct bf_ws_proj_list_res
{
  bf_proj_st *pstItems;
  uint32 u32Count;
} bf_ws_proj_list_res_st;

typedef struct bf_ws_proj_copy_req
{
  int64 i64SrcProjID;
  const char *pcName;
  const char *pcWorkDir;
  const char *pcDeviceID;
  bool_t bDeepCopy;
  bool_t bCopyMemory;
} bf_ws_proj_copy_req_st;

typedef struct bf_ws_export_opt
{
  bool_t bIncludeArchived;
  int64 i64ProjID;
  bool_t bIncludeMessages;
  const char *pcDstPath;
} bf_ws_export_opt_st;

typedef struct bf_ws_export_res
{
  uint32 u32Version;
  int64 i64ExportedMs;
  char acDstPath[BF_WS_PATH_CAP];
  char *pcPayloadJson; /* 回调内借用只读，返回后由模块释放 */
  char *pcRedactedSecretsJson;
  uint64 u64PayloadBytes;
  bool_t bSpilledToFile;
} bf_ws_export_res_st;

typedef struct bf_ws_import_res
{
  char acBackupPath[BF_WS_PATH_CAP];
  uint32 u32ImportedProjs;
  uint32 u32SkippedProjs;
  uint32 u32ImportedExtra;
  uint32 u32SkippedExtra;
  uint32 u32ImportedRoles;
  uint32 u32ImportedGroups;
  uint32 u32ImportedBots;
  uint32 u32ImportedConvs;
  uint32 u32ImportedMsgs;
  uint32 u32ImportedMems;
  uint32 u32ImportedTaskBatches;
  uint32 u32ImportedTasks;
  uint32 u32ImportedTaskDecisions;
  uint32 u32ImportedSchedules;
  uint32 u32ImportedAttachments;
  uint32 u32SkippedDups;
} bf_ws_import_res_st;

/* 异步回调原型 */
typedef void (*bf_ws_op_cb)(dm_in int iRc, dm_io void *pvUser);
typedef void (*bf_ws_proj_create_cb)(dm_in int iRc, dm_in const bf_ws_proj_create_res_st *pstRes,
                                     dm_io void *pvUser);
typedef void (*bf_ws_proj_get_cb)(dm_in int iRc, dm_in const bf_proj_st *pstProj,
                                  dm_io void *pvUser);
typedef void (*bf_ws_proj_list_cb)(dm_in int iRc, dm_in const bf_ws_proj_list_res_st *pstRes,
                                   dm_io void *pvUser);
typedef void (*bf_ws_dev_map_cb)(dm_in int iRc, dm_in const bf_ws_dev_map_st *pstRes,
                                 dm_io void *pvUser);
typedef void (*bf_ws_bot_dir_cb)(dm_in int iRc, dm_in const bf_ws_bot_dir_st *pstRes,
                                 dm_io void *pvUser);
typedef void (*bf_ws_extra_dirs_cb)(dm_in int iRc, dm_in const bf_ws_extra_dir_res_st *pstRes,
                                    dm_io void *pvUser);
typedef void (*bf_ws_ui_pref_cb)(dm_in int iRc, dm_in const bf_ws_ui_pref_st *pstRes,
                                 dm_io void *pvUser);
typedef void (*bf_ws_export_cb)(dm_in int iRc, dm_in const bf_ws_export_res_st *pstRes,
                                dm_io void *pvUser);
typedef void (*bf_ws_import_cb)(dm_in int iRc, dm_in const bf_ws_import_res_st *pstRes,
                                dm_io void *pvUser);

/* ======================== 生命周期管理 ======================== */

int bf_biz_workspace_init(dm_in const bf_biz_workspace_hooks_st *pstHooks);
void bf_biz_workspace_fini(void);
void bf_ws_wire_default_hooks(dm_io bf_biz_workspace_hooks_st *pstHooks);

/* ======================== 同步公开 C 接口（04 册 §1.3，主线程 0 DB 阻塞） ========================
 */

int bf_ws_resolve_local_dir(dm_in const char *pcProjUID, dm_in const char *pcDeviceID,
                            dm_out char *pcPath, dm_in size_t uCap, dm_out bool_t *pbExists);
int bf_ws_resolve_bot_dir(dm_in const char *pcBotUID, dm_in const char *pcDeviceID,
                          dm_out char *pcPath, dm_in size_t uCap, dm_out bool_t *pbExists);
void bf_ws_bot_work_dir_evict_cache(dm_in const char *pcBotUID, dm_in const char *pcDeviceIDOpt);
int bf_ws_list_extra_dirs(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                          dm_out char aacDirs[BF_WS_EXTRA_DIR_MAX][BF_WS_PATH_CAP],
                          dm_out uint32 *pu32Count);
int bf_ws_validate_and_norm_dir(dm_in const char *pcRawPath, dm_in const char *pcTargetOs,
                                dm_out bf_ws_check_res_st *pstRes);
int bf_ws_validate_and_norm_dir_n(dm_in const char *pcRawPath, dm_in size_t uRawLen,
                                  dm_in const char *pcTargetOs, dm_out bf_ws_check_res_st *pstRes);
int bf_ws_check_path_in_workspace(dm_in const char *pcProjUID, dm_in int64 i64BotID,
                                  dm_in const char *pcDeviceID, dm_in const char *pcCandidatePath,
                                  dm_out char *pcRealOut, dm_in size_t uCap);
bool_t bf_ws_is_manager_bot(dm_in int64 i64ProjIDOpt, dm_in int64 i64BotID);
int64 bf_ws_manager_bot_id(dm_in int64 i64ProjID);
void bf_ws_reconcile_pending_managers_async(void);

/* 阶段 JSON 与首页模块 JSON 纯内存校验清洗（供 RPC/MCP/UI 层复用） */
int bf_ws_sanitize_stages_json(dm_in const char *pcRawJson, dm_out char *pcOutJson,
                               dm_in size_t uOutCap, dm_out uint32 *pu32ValidCount);
int bf_ws_validate_home_modules_json(dm_in const char *pcRawJson, dm_out char *pcOutJson,
                                     dm_in size_t uOutCap);

/* ======================== 异步业务 API（全部经 dm_db_submit 后台串行执行）
 * ======================== */

int bf_ws_proj_create(dm_in const bf_ws_proj_create_req_st *pstReq,
                      dm_in bf_ws_proj_create_cb pfDone, dm_io void *pvUser);
int bf_ws_proj_list(dm_in bool_t bIncludeArchived, dm_in const char *pcDeviceID,
                    dm_in bf_ws_proj_list_cb pfDone, dm_io void *pvUser);
int bf_ws_proj_get(dm_in int64 i64ProjID, dm_in const char *pcProjUID, dm_in const char *pcDeviceID,
                   dm_in bf_ws_proj_get_cb pfDone, dm_io void *pvUser);
int bf_ws_proj_update(dm_in const bf_ws_proj_update_req_st *pstReq, dm_in bf_ws_proj_get_cb pfDone,
                      dm_io void *pvUser);
int bf_ws_proj_archive(dm_in int64 i64ProjID, dm_in bool_t bArchived, dm_in bf_ws_op_cb pfDone,
                       dm_io void *pvUser);
int bf_ws_proj_delete(dm_in int64 i64ProjID, dm_in bool_t bForce, dm_in bf_ws_op_cb pfDone,
                      dm_io void *pvUser);
int bf_ws_proj_copy(dm_in const bf_ws_proj_copy_req_st *pstReq, dm_in bf_ws_proj_create_cb pfDone,
                    dm_io void *pvUser);

int bf_ws_dev_workspace_get(dm_in const char *pcProjUID, dm_in const char *pcDeviceID,
                            dm_in bf_ws_dev_map_cb pfDone, dm_io void *pvUser);
int bf_ws_dev_workspace_set(dm_in const char *pcProjUID, dm_in const char *pcDeviceID,
                            dm_in const char *pcTargetOs, dm_in const char *pcLocalWorkDir,
                            dm_in const char *pcRepoRemoteUrl, dm_in const char *pcSyncMode,
                            dm_in bf_ws_dev_map_cb pfDone, dm_io void *pvUser);
int bf_ws_bot_work_dir_get(dm_in const char *pcBotUID, dm_in const char *pcDeviceID,
                           dm_in bf_ws_bot_dir_cb pfDone, dm_io void *pvUser);
int bf_ws_bot_work_dir_get_db(dm_in dm_db_st *pstDb, dm_in const char *pcBotUID,
                              dm_in const char *pcDeviceID, dm_out char *pcDirOut,
                              dm_in size_t uDirCap);
int bf_ws_bot_work_dir_set(dm_in const char *pcBotUID, dm_in const char *pcDeviceID,
                           dm_in const char *pcTargetOs, dm_in const char *pcLocalWorkDir,
                           dm_in bf_ws_bot_dir_cb pfDone, dm_io void *pvUser);

typedef void (*bf_ws_bot_dir_changed_fn)(dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                         dm_in const char *pcDeviceID,
                                         dm_in const char *pcNewWorkDir, dm_io void *pvUser);
void bf_ws_bot_dir_set_observer(dm_in bf_ws_bot_dir_changed_fn pfCb, dm_io void *pvUser);

int bf_ws_extra_dirs_set(dm_in int64 i64BotID, dm_in const char *pcDeviceID,
                         dm_in const char *pcTargetOs, dm_in bool_t bIsMobileCaller,
                         dm_in const char *const *ppcDirs, dm_in const size_t *puDirLens,
                         dm_in uint32 u32Count, dm_in bf_ws_extra_dirs_cb pfDone,
                         dm_io void *pvUser);

int bf_ws_ui_pref_get(dm_in const char *pcProjUID, dm_in bf_ws_ui_pref_cb pfDone,
                      dm_io void *pvUser);

int bf_ws_export_snapshot(dm_in bool_t bIncludeArchived, dm_in const char *pcDstPath,
                          dm_in bf_ws_export_cb pfDone, dm_io void *pvUser);
int bf_ws_export_snapshot_ex(dm_in const bf_ws_export_opt_st *pstOpt, dm_in bf_ws_export_cb pfDone,
                             dm_io void *pvUser);
int bf_ws_import_snapshot(dm_in const char *pcSourceTag, dm_in const char *pcPayloadJson,
                          dm_in size_t uPayloadLen, dm_in bf_ws_import_cb pfDone,
                          dm_io void *pvUser);
int bf_ws_import_snapshot_file(dm_in const char *pcSourceTag, dm_in const char *pcSrcPath,
                               dm_in bf_ws_import_cb pfDone, dm_io void *pvUser);

bool_t bf_ws_proj_get_uid_cached(dm_in int64 i64ProjID, dm_out char *pcUidOut, dm_in size_t uCap);
int64 bf_ws_proj_find_id_by_uid_cached(dm_in const char *pcProjUID);
bool_t bf_ws_is_proj_exec_dev_allowed_db(dm_in dm_db_st *pstDbOpt, dm_in int64 i64ProjID,
                                         dm_in const char *pcDeviceID);
struct bf_jbuf;
int bf_ws_append_projects_json_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjIDOpt,
                                  dm_in bool_t bIncludeArchived, dm_io struct bf_jbuf *pstOut);

#define BF_WS_UTIL_EXCL_ROLES_MAX 32u
#define BF_WS_UTIL_EXCL_ROLE_CAP 64u
#define BF_WS_UTIL_EXCL_BOTS_MAX 64u

typedef struct bf_ws_util_whitelist
{
  char acProjUID[BF_WS_UID_CAP];
  char aacExcludedRoles[BF_WS_UTIL_EXCL_ROLES_MAX][BF_WS_UTIL_EXCL_ROLE_CAP];
  uint32 u32ExcludedRoleCount;
  int64 ai64ExcludedBotIDs[BF_WS_UTIL_EXCL_BOTS_MAX];
  uint32 u32ExcludedBotCount;
  char aacExcludedBotUIDs[BF_WS_UTIL_EXCL_BOTS_MAX][BF_WS_UID_CAP];
  uint32 u32ExcludedBotUIDCount;
  bool_t bHasExcludedBotUIDs;
  int64 i64UpdatedAtMs;
} bf_ws_util_whitelist_st;

typedef void (*bf_ws_util_whitelist_cb)(dm_in int iRc, dm_in int64 i64ProjID,
                                        dm_in const bf_ws_util_whitelist_st *pstWl,
                                        dm_io void *pvUser);

int bf_ws_util_whitelist_read_db(dm_in dm_db_st *pstDb, dm_in int64 i64ProjID,
                                 dm_out bf_ws_util_whitelist_st *pstOut);
int bf_ws_util_whitelist_set(dm_in int64 i64ProjID, dm_in const bf_ws_util_whitelist_st *pstIn,
                             dm_in int64 i64ExpectedUpdatedAtMs,
                             dm_in bf_ws_util_whitelist_cb pfDone, dm_io void *pvUser);
int bf_ws_util_whitelist_set_ex(dm_in int64 i64ProjID, dm_in const char *pcProjUIDOpt,
                                dm_in const bf_ws_util_whitelist_st *pstIn,
                                dm_in int64 i64ExpectedUpdatedAtMs,
                                dm_in bf_ws_util_whitelist_cb pfDone, dm_io void *pvUser);
int bf_ws_util_whitelist_resolve_to_uids_async(dm_in int64 i64ProjID,
                                               dm_in const char *pcProjUIDOpt,
                                               dm_in const bf_ws_util_whitelist_st *pstIn,
                                               dm_in bf_ws_util_whitelist_cb pfDone,
                                               dm_io void *pvUser);
int bf_ws_util_whitelist_remap_uids_async(dm_in int64 i64LocalProjID,
                                          dm_in const char *pcProjUIDOpt,
                                          dm_in const bf_ws_util_whitelist_st *pstUidsIn,
                                          dm_in bf_ws_util_whitelist_cb pfDone, dm_io void *pvUser);
int bf_ws_util_wl_export_json_db(dm_in dm_db_st *pstDb, dm_in const char *pcProjUID,
                                 dm_in const char *pcStoredJson, dm_io struct bf_jbuf *pstOut);
int bf_ws_util_wl_sync_apply_json_db(dm_in dm_db_st *pstDb, dm_in const char *pcProjUID,
                                     dm_in const char *pcIncomingJson,
                                     dm_io struct bf_jbuf *pstOut);
int bf_ws_list_proj_ids_db(dm_in dm_db_st *pstDb, dm_in bool_t bIncludeArchived,
                           dm_out int64 *pi64Out, dm_in uint32 u32Cap, dm_out uint32 *pu32CountOut);

/* BF-1147: 跨设备项目分组同步文档（5942/5943 + Follower 代理改写/回填） */
typedef void (*bf_ws_raw_json_cb)(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen,
                                  dm_io void *pvUser);
int bf_ws_proj_groups_get_json(dm_in bf_ws_raw_json_cb pfDone, dm_io void *pvUser);
int bf_ws_proj_groups_set_json(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                               dm_in bf_ws_raw_json_cb pfDone, dm_io void *pvUser);
int bf_ws_proj_groups_rewrite_for_primary_async(dm_in const char *pcReqJson, dm_in size_t uReqLen,
                                                dm_in bf_ws_raw_json_cb pfDone, dm_io void *pvUser);
int bf_ws_proj_groups_remap_resp_async(dm_in const char *pcRespJson, dm_in size_t uRespLen,
                                       dm_in bf_ws_raw_json_cb pfDone, dm_io void *pvUser);

#ifdef __cplusplus
}
#endif

#endif /* BF_BIZ_WORKSPACE_H */
