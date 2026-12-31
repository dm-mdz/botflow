/**
 ******************************************************************************
 * @file    bf_biz_tool_plugin.c
 * @brief   B4 插件发现、授信校验、plugin-config.json 持久化、loopback 进程与票据引擎。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.tool.plugin"

#include "bf_biz_tool_plugin.h"
#include "bf_biz_tool_priv.h"
#include "common/bf_common_util.h"
#include "common/bf_dfx_log.h"
#include "common/bf_jbuf.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm.h>
#include <dm/codec.h>
#include <dm/crypto.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/proc_ext.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_PLUG_MEM_TAG DM_MEM_TAG_SCENARIO
#define BF_PLUG_MAX 32u
#define BF_PLUG_TICKET_MAX 64u
#define BF_PLUG_TICKET_TTL_MS (1800LL * 1000LL)
#define BF_PLUG_ARGS_MAX 16u
#define BF_PLUG_SLOT_ENV_MAX 8u
#define BF_PLUG_WAITERS_MAX 8u
#define BF_PLUG_POLL_MAX 25u
#define BF_PLUG_ENV_VAL_MAX (32u * 1024u)

typedef struct bf__plug_slot_env
{
  char acKey[64];
  char acVal[512];
  bool_t bFromCfg;
} bf__plug_slot_env_st;

typedef struct bf__plug_seen
{
  char aacIDs[BF_PLUG_MAX][65];
  uint32 u32Count;
} bf__plug_seen_st;

typedef struct bf__plug_waiter
{
  bf_tool_plugin_rpc_cb pfDone;
  void *pvUser;
} bf__plug_waiter_st;

typedef struct bf__plug_slot
{
  bool_t bUsed, bBuiltin, bTrusted, bDefaultEnabled, bEnabled, bLaunching, bProbeInFlight;
  char acID[65], acName[128], acVersion[32], acDesc[256], acIcon[64], acMode[16], acEntry[256];
  char acHealthPath[128], acPortMode[16], acRootDir[512], acPermsJson[256], acCmd[256], acCwd[256];
  char aacArgs[BF_PLUG_ARGS_MAX][128], acDaoToken[128];
  bf__plug_slot_env_st astEnv[BF_PLUG_SLOT_ENV_MAX];
  uint32 u32ArgCnt, u32EnvCnt, u32PollTicks, u32WaiterCnt;
  uint16 u16FixedPort, u16Port;
  dm_proc_st *pstProc;
  bf__plug_waiter_st astWaiters[BF_PLUG_WAITERS_MAX];
} bf__plug_slot_st;

typedef struct bf__plug_ticket
{
  bool_t bUsed;
  char acTicket[33], acPluginID[65];
  int64 i64ExpireMs;
} bf__plug_ticket_st;

typedef struct bf__plug_probe_ctx
{
  dm_tcp_st stTcp;
  dm_connect_st stConn;
  bf__plug_slot_st *pstSlot;
  uint16 u16Port;
  bool_t bExt;
} bf__plug_probe_ctx_st;

static struct
{
  bool_t bInited, bDiscovered;
  char acDataDir[512];
  uint16 u16HttpPort;
  bf_tool_plugin_poll_sync_cb pfPollSync;
  bf_tool_plugin_emit_err_cb pfEmitErr;
  bf_tool_plugin_resolve_exe_cb pfResolveExe;
  bf_tool_plugin_build_env_cb pfBuildEnv;
  bf_tool_plugin_free_env_cb pfFreeEnv;
  const bf__plug_slot_st *pstBuildEnvSlot;
  bf__plug_slot_st astSlots[BF_PLUG_MAX];
  bf__plug_ticket_st astTickets[BF_PLUG_TICKET_MAX];
} g_stPlug;

static void bf__jb_k(dm_io bf_jbuf_st *pstB, dm_in bool_t bC, dm_in const char *pcK)
{
  if (bC)
    (void)bf_jbuf_append_c(pstB, ',');
  (void)bf_jbuf_append_json_str(pstB, pcK);
  (void)bf_jbuf_append_c(pstB, ':');
}
static void bf__jb_kv_s(dm_io bf_jbuf_st *pstB, dm_in bool_t bC, dm_in const char *pcK,
                        dm_in const char *pcV, dm_in bool_t bRaw)
{
  bf__jb_k(pstB, bC, pcK);
  if (bRaw)
    (void)bf_jbuf_append_s(pstB, (NULL != pcV) ? pcV : "null");
  else
    (void)bf_jbuf_append_json_str(pstB, (NULL != pcV) ? pcV : "");
}
static void bf__jb_kv_b(dm_io bf_jbuf_st *pstB, dm_in bool_t bC, dm_in const char *pcK,
                        dm_in bool_t bV)
{
  bf__jb_kv_s(pstB, bC, pcK, bV ? "true" : "false", DM_TRUE);
}
static void bf__jb_kv_n(dm_io bf_jbuf_st *pstB, dm_in bool_t bC, dm_in const char *pcK,
                        dm_in int64 i64V)
{
  bf__jb_k(pstB, bC, pcK);
  (void)bf_jbuf_append_i64(pstB, i64V);
}

static int bf__plug_emit_err(dm_in bf_tool_plugin_rpc_cb pfDone, dm_io void *pvUser, dm_in int iRc,
                             dm_in const char *pcMsg)
{
  if (NULL != g_stPlug.pfEmitErr)
    g_stPlug.pfEmitErr(pfDone, pvUser, iRc, pcMsg);
  else if (NULL != pfDone)
    pfDone(iRc, "{}", 2u, pvUser);
  return iRc;
}

static void bf__plug_emit_jbuf(dm_in bf_tool_plugin_rpc_cb pfDone, dm_io void *pvUser,
                               dm_io bf_jbuf_st *pstB)
{
  if ((DM_TRUE == pstB->bOom) || (NULL == pstB->pcBuf))
    (void)bf__plug_emit_err(pfDone, pvUser, DM_ALLOC, "oom");
  else if (NULL != pfDone)
    pfDone(DM_OK, pstB->pcBuf, pstB->uLen, pvUser);
  bf_jbuf_fini(pstB);
}

static bool_t bf__plug_json_has_bool(dm_in const dm_json_val_t *pstR, dm_in const char *pcPtr)
{
  return (dm_json_bool(pstR, pcPtr, DM_FALSE) == dm_json_bool(pstR, pcPtr, DM_TRUE));
}

static bool_t bf__plug_id_ok(dm_in const char *pcID)
{
  size_t uI = 0u, uL = (NULL != pcID) ? strlen(pcID) : 0u;
  if ((0u == uL) || (uL > 64u) ||
      !(((pcID[0] >= 'a') && (pcID[0] <= 'z')) || ((pcID[0] >= '0') && (pcID[0] <= '9'))))
    return DM_FALSE;
  for (uI = 1u; uI < uL; uI++)
    if (!(((pcID[uI] >= 'a') && (pcID[uI] <= 'z')) || ((pcID[uI] >= '0') && (pcID[uI] <= '9')) ||
          ('.' == pcID[uI]) || ('_' == pcID[uI]) || ('-' == pcID[uI])))
      return DM_FALSE;
  return DM_TRUE;
}

static bool_t bf__plug_bad_path(dm_in const char *pcP)
{
  const char *pcQ = pcP;
  for (; (NULL != pcQ) && ('\0' != *pcQ); pcQ++)
    if (('\r' == *pcQ) || ('\n' == *pcQ) || ('\\' == *pcQ) ||
        (('.' == pcQ[0]) && ('.' == pcQ[1]) && ((pcQ == pcP) || ('/' == pcQ[-1])) &&
         (('\0' == pcQ[2]) || ('/' == pcQ[2]))))
      return DM_TRUE;
  return DM_FALSE;
}

static bool_t bf__plug_port_reserved(dm_in uint16 u16P, dm_in const bf__plug_slot_st *pstIgn)
{
  uint32 uI = 0u;
  if ((0u == u16P) || ((u16P >= 41689u) && (u16P <= 41692u)) ||
      ((g_stPlug.u16HttpPort > 0u) && (g_stPlug.u16HttpPort == u16P)))
    return DM_TRUE;
  for (uI = 0u; uI < BF_PLUG_MAX; uI++)
    if ((&g_stPlug.astSlots[uI] != pstIgn) && (DM_TRUE == g_stPlug.astSlots[uI].bUsed) &&
        (g_stPlug.astSlots[uI].u16Port == u16P))
      return DM_TRUE;
  return DM_FALSE;
}

static bool_t bf__plug_alive(dm_in const bf__plug_slot_st *pstS)
{
  int iPid = ((NULL != pstS) && (NULL != pstS->pstProc)) ? dm_proc_pid(pstS->pstProc) : 0;
  return ((iPid > 0) && (DM_TRUE == dm_proc_is_alive(iPid))) ? DM_TRUE : DM_FALSE;
}

static bf__plug_slot_st *bf__plug_find(dm_in const char *pcID)
{
  uint32 uI = 0u;
  for (uI = 0u; (NULL != pcID) && ('\0' != pcID[0]) && (uI < BF_PLUG_MAX); uI++)
    if ((DM_TRUE == g_stPlug.astSlots[uI].bUsed) && (0 == strcmp(g_stPlug.astSlots[uI].acID, pcID)))
      return &g_stPlug.astSlots[uI];
  return NULL;
}

static bool_t bf__plug_stat_ok(dm_in const char *pcPath, dm_in bool_t bRegOnly)
{
  dm_fs_st stR;
  bool_t bOk = DM_FALSE;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return DM_FALSE;
  memset(&stR, 0, sizeof(stR));
  if (0 == dm_fs_stat(NULL, &stR, pcPath, NULL))
    bOk = bRegOnly ? (0100000u == ((uint64)stR.statbuf.st_mode & 0170000u)) : DM_TRUE;
  return dm_fs_req_cleanup(&stR), bOk;
}

static const char *bf__plug_slot_env_get(dm_in const bf__plug_slot_st *pstS,
                                         dm_in const char *pcKey)
{
  uint32 uI = 0u;
  for (uI = 0u; (NULL != pstS) && (NULL != pcKey) && (uI < pstS->u32EnvCnt); uI++)
    if (0 == strcmp(pstS->astEnv[uI].acKey, pcKey))
      return pstS->astEnv[uI].acVal;
  return NULL;
}

static void bf__plug_refresh_dao_token(dm_io bf__plug_slot_st *pstS)
{
  char acTok[128];
  if ((NULL == pstS) || (0u == pstS->u16Port))
    return;
  memset(acTok, 0, sizeof(acTok));
  if (bf__plug_dao_read_token(pstS->u16Port, bf__plug_slot_env_get(pstS, "DAO_LOCAL_DIR"), acTok,
                              sizeof(acTok)))
    bf_str_copy(pstS->acDaoToken, sizeof(pstS->acDaoToken), acTok);
  dm_crypto_zero(acTok, sizeof(acTok));
}

static void bf__plug_revoke_tickets(dm_in const char *pcID)
{
  uint32 uI = 0u;
  for (uI = 0u; uI < BF_PLUG_TICKET_MAX; uI++)
    if ((DM_TRUE == g_stPlug.astTickets[uI].bUsed) &&
        ((NULL == pcID) || (0 == strcmp(g_stPlug.astTickets[uI].acPluginID, pcID))))
      dm_crypto_zero(&g_stPlug.astTickets[uI], sizeof(g_stPlug.astTickets[uI]));
}

static int bf__plug_issue_ticket(dm_in const char *pcID, dm_out char acOut[33])
{
  int64 i64Now = bf_now_utc_ms();
  uint8 au8R[16];
  uint32 uI = 0u;
  bf__plug_ticket_st *pstT = NULL;
  for (uI = 0u; uI < BF_PLUG_TICKET_MAX; uI++)
  {
    if ((DM_TRUE == g_stPlug.astTickets[uI].bUsed) &&
        (g_stPlug.astTickets[uI].i64ExpireMs <= i64Now))
      dm_crypto_zero(&g_stPlug.astTickets[uI], sizeof(g_stPlug.astTickets[uI]));
    if ((DM_FALSE == g_stPlug.astTickets[uI].bUsed) && (NULL == pstT))
      pstT = &g_stPlug.astTickets[uI];
  }
  if (NULL == pstT)
    pstT = &g_stPlug.astTickets[0];
  dm_crypto_zero(pstT, sizeof(*pstT));
  if (DM_OK != dm_crypto_random(au8R, sizeof(au8R)))
    return DM_IO;
  (void)dm_hex_encode(au8R, sizeof(au8R), pstT->acTicket, sizeof(pstT->acTicket),
                      DM_HEX_FLAG_LOWER);
  dm_crypto_zero(au8R, sizeof(au8R));
  bf_str_copy(pstT->acPluginID, sizeof(pstT->acPluginID), pcID);
  pstT->i64ExpireMs = i64Now + BF_PLUG_TICKET_TTL_MS;
  pstT->bUsed = DM_TRUE;
  bf_str_copy(acOut, 33u, pstT->acTicket);
  return DM_OK;
}

static void bf__plug_parse_arrays(dm_in const dm_json_val_t *pstR, dm_io bf__plug_slot_st *pstS)
{
  char acPtr[48];
  bf_jbuf_st stP;
  uint32 uI = 0u;
  (void)bf_jbuf_init(&stP, 64u, BF_PLUG_MEM_TAG), (void)bf_jbuf_append_c(&stP, '[');
  for (uI = 0u; uI < 16u; uI++)
  {
    const char *pcV = ((void)snprintf(acPtr, sizeof(acPtr), "/permissions/%u", (unsigned)uI),
                       dm_json_str(pstR, acPtr, NULL));
    if (NULL == pcV)
      break;
    if (uI > 0u)
      (void)bf_jbuf_append_c(&stP, ',');
    (void)bf_jbuf_append_json_str(&stP, pcV);
  }
  (void)bf_jbuf_append_c(&stP, ']');
  bf_str_copy(pstS->acPermsJson, sizeof(pstS->acPermsJson), (NULL != stP.pcBuf) ? stP.pcBuf : "[]");
  bf_jbuf_fini(&stP);
  for (pstS->u32ArgCnt = 0u, uI = 0u; uI < BF_PLUG_ARGS_MAX; uI++)
  {
    const char *pcA = ((void)snprintf(acPtr, sizeof(acPtr), "/runtime/args/%u", (unsigned)uI),
                       dm_json_str(pstR, acPtr, NULL));
    if (NULL == pcA)
      (void)snprintf(acPtr, sizeof(acPtr), "/loopbackArgs/%u", (unsigned)uI),
          pcA = dm_json_str(pstR, acPtr, NULL);
    if (NULL == pcA)
      break;
    bf_str_copy(pstS->aacArgs[pstS->u32ArgCnt++], sizeof(pstS->aacArgs[0]), pcA);
  }
}

static bool_t bf__plug_seen_has(dm_in const bf__plug_seen_st *pstS, dm_in const char *pcID)
{
  uint32 uI = 0u;
  for (uI = 0u; (NULL != pstS) && (uI < pstS->u32Count); uI++)
    if (0 == strcmp(pstS->aacIDs[uI], pcID))
      return DM_TRUE;
  return DM_FALSE;
}
static void bf__plug_seen_add(dm_io bf__plug_seen_st *pstS, dm_in const char *pcID)
{
  if ((NULL != pstS) && (pstS->u32Count < BF_PLUG_MAX) && !bf__plug_seen_has(pstS, pcID))
    bf_str_copy(pstS->aacIDs[pstS->u32Count++], sizeof(pstS->aacIDs[0]), pcID);
}

static bool_t bf__plug_manifest_valid(dm_in const dm_json_val_t *pstR, dm_in bool_t bBuiltin,
                                      dm_in const char *pcID, dm_in const char *pcMode,
                                      dm_in const char *pcEntry, dm_in const char *pcCwd)
{
  const char *pcCsp = dm_json_str(pstR, "/csp", "");
  if (!bf__plug_id_ok(pcID) || !dm_json_bool(pstR, "/trusted", bBuiltin) ||
      (NULL != strstr(pcCsp, "unsafe-eval")) || (NULL != strstr(pcCsp, "http://*")) ||
      (NULL != strstr(pcCsp, "https://*")) || (NULL != strstr(pcCsp, "default-src *")) ||
      (NULL != strstr(pcCsp, "script-src *")) || (NULL != strchr(pcCsp, '\r')) ||
      (NULL != strchr(pcCsp, '\n')) || bf__plug_bad_path(pcCwd))
    return DM_FALSE;
  if ((0 != strcmp(pcMode, "static")) && (0 != strcmp(pcMode, "loopback")))
    return DM_FALSE;
  return ((0 == strcmp(pcMode, "static")) &&
          (bf__plug_bad_path(pcEntry) || ('/' == pcEntry[0]) || (NULL != strstr(pcEntry, "://"))))
             ? DM_FALSE
             : DM_TRUE;
}

static bool_t bf__plug_ci_match(dm_in const char *pcS, dm_in const char *pcPat, dm_in bool_t bPfx)
{
  if ((NULL == pcS) || (NULL == pcPat))
    return DM_FALSE;
  for (; '\0' != *pcPat; pcS++, pcPat++)
    if (bf_ascii_lower(*pcS) != bf_ascii_lower(*pcPat))
      return DM_FALSE;
  return bPfx ? DM_TRUE : ('\0' == *pcS);
}

static bool_t bf__plug_env_key_blocked(dm_in const char *pcKey)
{
  static const char *const s_apcBlk[] = {"LD_PRELOAD",
                                         "LD_LIBRARY_PATH",
                                         "DYLD_INSERT_LIBRARIES",
                                         "DYLD_LIBRARY_PATH",
                                         "DYLD_FRAMEWORK_PATH",
                                         "DYLD_FALLBACK_LIBRARY_PATH",
                                         "IFS",
                                         "ENV",
                                         "BASH_ENV",
                                         "PROMPT_COMMAND"};
  uint32 uI = 0u;
  if ((NULL == pcKey) || ('\0' == pcKey[0]) || bf__plug_ci_match(pcKey, "BOTFLOW_PLUGIN_", DM_TRUE))
    return DM_TRUE;
  for (uI = 0u; uI < (uint32)ARRAY_SIZE(s_apcBlk); uI++)
    if (bf__plug_ci_match(pcKey, s_apcBlk[uI], DM_FALSE))
      return DM_TRUE;
  return DM_FALSE;
}

static bool_t bf__plug_env_kv_ok(dm_in const char *pcKey, dm_in const char *pcVal)
{
  size_t uI = 0u, uKL = (NULL != pcKey) ? strlen(pcKey) : 0u;
  if ((0u == uKL) || (uKL >= 64u) || (NULL == pcVal) || (strlen(pcVal) >= 512u) ||
      !(isalpha((unsigned char)pcKey[0]) || ('_' == pcKey[0])) || bf__plug_env_key_blocked(pcKey))
    return DM_FALSE;
  for (uI = 1u; uI < uKL; uI++)
    if (!(isalnum((unsigned char)pcKey[uI]) || ('_' == pcKey[uI])))
      return DM_FALSE;
  return (NULL == strchr(pcVal, '\r')) && (NULL == strchr(pcVal, '\n'));
}

static void bf__plug_load_env_obj(dm_io bf__plug_slot_st *pstS, dm_in const dm_json_val_t *pstObj,
                                  dm_in bool_t bFromCfg)
{
  dm_json_obj_iter_st stIt;
  const char *pcK = NULL;
  size_t uKL = 0u, uVL = 0u;
  const dm_json_val_t *pstV = NULL;
  if ((NULL == pstS) || (NULL == pstObj) || (DM_JSON_OBJ != dm_json_val_type(pstObj)))
    return;
  dm_json_obj_iter_init(pstObj, &stIt);
  while (DM_TRUE == dm_json_obj_iter_next(&stIt, &pcK, &uKL, &pstV))
  {
    char acK[64], acV[512];
    const char *pcS = dm_json_val_str(pstV, &uVL);
    uint32 uI = 0u;
    if ((NULL == pcK) || (0u == uKL) || (uKL >= sizeof(acK)) || (NULL == pcS) ||
        (uVL >= sizeof(acV)))
      continue;
    memcpy(acK, pcK, uKL), acK[uKL] = '\0';
    memcpy(acV, pcS, uVL), acV[uVL] = '\0';
    if (!bf__plug_env_kv_ok(acK, acV))
      continue;
    for (uI = 0u; uI < pstS->u32EnvCnt; uI++)
      if (0 == strcmp(pstS->astEnv[uI].acKey, acK))
        break;
    if ((uI < pstS->u32EnvCnt) || (pstS->u32EnvCnt < BF_PLUG_SLOT_ENV_MAX))
    {
      bf__plug_slot_env_st *pstE = &pstS->astEnv[(uI < pstS->u32EnvCnt) ? uI : pstS->u32EnvCnt++];
      bf_str_copy(pstE->acKey, sizeof(pstE->acKey), acK);
      bf_str_copy(pstE->acVal, sizeof(pstE->acVal), acV);
      pstE->bFromCfg = bFromCfg;
    }
  }
}

static void bf__plug_fill_slot(dm_io bf__plug_slot_st *pstS, dm_in const char *pcDir,
                               dm_in bool_t bBuiltin, dm_in const dm_json_val_t *pstR,
                               dm_in const dm_json_val_t *pstCfg, dm_in const char *pcID,
                               dm_in const char *pcMode, dm_in const char *pcEntry,
                               dm_in const char *pcCwd)
{
  char acEnPtr[96];
  pstS->bBuiltin = bBuiltin;
  pstS->bTrusted = DM_TRUE;
  pstS->bDefaultEnabled = dm_json_bool(pstR, "/enabled", DM_TRUE);
  pstS->bEnabled = pstS->bDefaultEnabled;
  if (NULL != pstCfg)
  {
    (void)snprintf(acEnPtr, sizeof(acEnPtr), "/enabled/%s", pcID);
    if (bf__plug_json_has_bool(pstCfg, acEnPtr))
      pstS->bEnabled = dm_json_bool(pstCfg, acEnPtr, pstS->bDefaultEnabled);
  }
  bf_str_copy(pstS->acID, sizeof(pstS->acID), pcID);
  bf_str_copy(pstS->acName, sizeof(pstS->acName), dm_json_str(pstR, "/name", pcID));
  bf_str_copy(pstS->acVersion, sizeof(pstS->acVersion), dm_json_str(pstR, "/version", "1.0.0"));
  bf_str_copy(pstS->acDesc, sizeof(pstS->acDesc), dm_json_str(pstR, "/description", ""));
  bf_str_copy(pstS->acIcon, sizeof(pstS->acIcon), dm_json_str(pstR, "/icon", ""));
  bf_str_copy(pstS->acMode, sizeof(pstS->acMode), pcMode);
  bf_str_copy(pstS->acEntry, sizeof(pstS->acEntry), pcEntry);
  bf_str_copy(pstS->acHealthPath, sizeof(pstS->acHealthPath),
              dm_json_str(pstR, "/healthPath", "/"));
  bf_str_copy(pstS->acRootDir, sizeof(pstS->acRootDir), pcDir);
  bf_str_copy(pstS->acCmd, sizeof(pstS->acCmd),
              dm_json_str(pstR, "/runtime/command", dm_json_str(pstR, "/loopbackCommand", "")));
  bf_str_copy(pstS->acCwd, sizeof(pstS->acCwd), pcCwd);
  bf__plug_parse_arrays(pstR, pstS);
  pstS->u32EnvCnt = 0u;
  memset(pstS->astEnv, 0, sizeof(pstS->astEnv));
  bf__plug_load_env_obj(pstS, dm_json_obj_get(dm_json_obj_get(pstR, "runtime"), "env"), DM_FALSE);
  if (NULL != pstCfg)
    bf__plug_load_env_obj(pstS, dm_json_obj_get(dm_json_obj_get(pstCfg, "env"), pcID), DM_TRUE);
}

static void bf__plug_load_dir(dm_in const char *pcDir, dm_in bool_t bBuiltin,
                              dm_in const dm_json_val_t *pstCfg, dm_io bf__plug_seen_st *pstSeen)
{
  char acP[640], *pcRaw = NULL;
  size_t uLen = 0u;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcID, *pcMode, *pcEntry, *pcCwd, *pcEp = NULL;
  bf__plug_slot_st *pstS = NULL;
  bool_t bNew = DM_FALSE;
  uint32 uI = 0u;
  int iErr = DM_OK;
  int64 i64Port = 0;

  (void)snprintf(acP, sizeof(acP), "%s/manifest.json", pcDir);
  if (DM_OK != dm_fs_read_file(acP, 128u * 1024u, &pcRaw, &uLen))
  {
    (void)snprintf(acP, sizeof(acP), "%s/plugin.json", pcDir);
    if (DM_OK != dm_fs_read_file(acP, 128u * 1024u, &pcRaw, &uLen))
      return;
  }
  pstDoc = dm_json_read(pcRaw, uLen, 128u * 1024u, &iErr), dm_free(pcRaw);
  if (NULL == pstDoc)
    return;
  pstR = dm_json_doc_root(pstDoc);
  pcID = dm_json_str(pstR, "/id", ""), pcMode = dm_json_str(pstR, "/mode", "static");
  pcEntry = dm_json_str(pstR, "/entry", "index.html"),
  pcCwd = dm_json_str(pstR, "/runtime/cwd", ".");
  if (!bf__plug_manifest_valid(pstR, bBuiltin, pcID, pcMode, pcEntry, pcCwd) ||
      bf__plug_seen_has(pstSeen, pcID))
    goto out;
  pstS = bf__plug_find(pcID);
  if ((NULL != pstS) && (((DM_TRUE == pstS->bBuiltin) && (DM_FALSE == bBuiltin)) ||
                         bf__plug_alive(pstS) || pstS->bLaunching || (pstS->u16Port > 0u)))
  {
    bf__plug_seen_add(pstSeen, pcID);
    goto out;
  }
  for (uI = 0u; (NULL == pstS) && (uI < BF_PLUG_MAX); uI++)
    if (!g_stPlug.astSlots[uI].bUsed)
      pstS = &g_stPlug.astSlots[uI], memset(pstS, 0, sizeof(*pstS)), pstS->bUsed = bNew = DM_TRUE;
  if (NULL == pstS)
    goto out;
  i64Port = dm_json_int(pstR, "/loopbackPort", 0);
  if ((i64Port <= 0) &&
      (NULL != (pcEp = strstr(pcEntry, "127.0.0.1:") ? strstr(pcEntry, "127.0.0.1:")
                                                     : strstr(pcEntry, "localhost:"))))
    i64Port = strtol(pcEp + 10, NULL, 10);
  pstS->u16FixedPort = ((i64Port > 0) && (i64Port <= 65535)) ? (uint16)i64Port : 0u;
  bf_str_copy(pstS->acPortMode, sizeof(pstS->acPortMode),
              dm_json_str(pstR, "/portMode", "dynamic"));
  if ((0 == strcmp(pstS->acPortMode, "fixed")) && bf__plug_port_reserved(pstS->u16FixedPort, pstS))
  {
    if (bNew)
      pstS->bUsed = DM_FALSE;
    goto out;
  }
  bf__plug_seen_add(pstSeen, pcID);
  bf__plug_fill_slot(pstS, pcDir, bBuiltin, pstR, pstCfg, pcID, pcMode, pcEntry, pcCwd);
out:
  dm_json_doc_free(pstDoc);
}

static void bf__plug_scan_root(dm_in const char *pcDir, dm_in bool_t bBuiltin,
                               dm_in const dm_json_val_t *pstCfg, dm_io bf__plug_seen_st *pstSeen)
{
  dm_fs_st stSc;
  dm_dirent_st stEnt;
  if ((NULL == pcDir) || ('\0' == pcDir[0]))
    return;
  memset(&stSc, 0, sizeof(stSc));
  if (dm_fs_scandir(NULL, &stSc, pcDir, 0, NULL) >= 0)
    while (0 == dm_fs_scandir_next(&stSc, &stEnt))
      if ((NULL != stEnt.name) && ('.' != stEnt.name[0]))
      {
        char acSub[600];
        (void)snprintf(acSub, sizeof(acSub), "%s/%s", pcDir, stEnt.name);
        bf__plug_load_dir(acSub, bBuiltin, pstCfg, pstSeen);
      }
  dm_fs_req_cleanup(&stSc);
}

static void bf__plug_scan_env_list(dm_io char *pcEnv, dm_in const dm_json_val_t *pstCfg,
                                   dm_io bf__plug_seen_st *pstSeen)
{
  char *pcC = pcEnv;
  while ('\0' != *pcC)
  {
    char *pcS = pcC, cSav = '\0';
    while (('\0' != *pcS) && (':' != *pcS) && (';' != *pcS))
      pcS++;
    if ((':' == *pcS) && (pcS == (pcC + 1)) && isalpha((unsigned char)pcC[0]))
      for (pcS++; ('\0' != *pcS) && (':' != *pcS) && (';' != *pcS); pcS++)
        ;
    cSav = *pcS;
    *pcS = '\0';
    bf__plug_scan_root(pcC, DM_TRUE, pstCfg, pstSeen);
    *pcS = cSav;
    pcC = ('\0' != cSav) ? (pcS + 1) : pcS;
  }
}

static void bf__plug_discover(void)
{
  static const char *const s_apcExeRel[] = {"../plugins", "../../plugins",
                                            "../../clients/desktop/plugins"};
  char acEnv[1024], acExe[512], acDir[1040], *pcRaw = NULL;
  bf__plug_seen_st stSeen;
  size_t uSz = 0u, uLen = 0u;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstCfg = NULL;
  uint32 uI = 0u;
  int iErr = DM_OK;

  memset(&stSeen, 0, sizeof(stSeen));
  if ('\0' != g_stPlug.acDataDir[0])
  {
    (void)snprintf(acDir, sizeof(acDir), "%s/plugin-config.json", g_stPlug.acDataDir);
    if ((DM_OK == dm_fs_read_file(acDir, 65536u, &pcRaw, &uLen)) && (NULL != pcRaw))
    {
      pstDoc = dm_json_read(pcRaw, uLen, 65536u, &iErr);
      dm_free(pcRaw);
      pstCfg = (NULL != pstDoc) ? dm_json_doc_root(pstDoc) : NULL;
    }
  }
  if (bf_env_get("BOTFLOW_PLUGIN_DIRS", acEnv, sizeof(acEnv)))
    bf__plug_scan_env_list(acEnv, pstCfg, &stSeen);
  if (bf_env_get("BOTFLOW_RESOURCES_DIR", acEnv, sizeof(acEnv)))
    (void)snprintf(acDir, sizeof(acDir), "%s/plugins", acEnv),
        bf__plug_scan_root(acDir, DM_TRUE, pstCfg, &stSeen);
  uSz = sizeof(acExe);
  if ((0 == dm_exepath(acExe, &uSz)) && ('\0' != acExe[0]))
  {
    char *pcS = strrchr(acExe, '/'), *pcB = strrchr(acExe, '\\');
    if ((NULL != pcB) && ((NULL == pcS) || (pcB > pcS)))
      pcS = pcB;
    for (uI = 0u; (NULL != pcS) && (uI < 3u); uI++)
      *pcS = '\0', (void)snprintf(acDir, sizeof(acDir), "%s/%s", acExe, s_apcExeRel[uI]),
      bf__plug_scan_root(acDir, DM_TRUE, pstCfg, &stSeen);
  }
  if ('\0' != g_stPlug.acDataDir[0])
    (void)snprintf(acDir, sizeof(acDir), "%s/plugins", g_stPlug.acDataDir),
        bf__plug_scan_root(acDir, DM_FALSE, pstCfg, &stSeen);
  if (NULL != pstDoc)
    dm_json_doc_free(pstDoc);
  g_stPlug.bDiscovered = DM_TRUE;
}

static void bf__plug_append_slot_cfg_env(dm_io bf_jbuf_st *pstB, dm_in const bf__plug_slot_st *pstS,
                                         dm_io bool_t *pbAnyEnv)
{
  uint32 uJ = 0u;
  bool_t bOpen = DM_FALSE;
  for (uJ = 0u; uJ < pstS->u32EnvCnt; uJ++)
  {
    if (!pstS->astEnv[uJ].bFromCfg)
      continue;
    if (!bOpen)
      (void)bf_jbuf_append_s(pstB, *pbAnyEnv ? "," : ",\"env\":{"),
          *pbAnyEnv = bOpen = DM_TRUE, bf__jb_k(pstB, DM_FALSE, pstS->acID),
          (void)bf_jbuf_append_c(pstB, '{'),
          bf__jb_kv_s(pstB, DM_FALSE, pstS->astEnv[uJ].acKey, pstS->astEnv[uJ].acVal, DM_FALSE);
    else
      bf__jb_kv_s(pstB, DM_TRUE, pstS->astEnv[uJ].acKey, pstS->astEnv[uJ].acVal, DM_FALSE);
  }
  if (bOpen)
    (void)bf_jbuf_append_c(pstB, '}');
}

static int bf__plug_save_config(void)
{
  char acPath[600];
  bf_jbuf_st stB;
  uint32 uI = 0u;
  bool_t bFirst = DM_TRUE, bAnyEnv = DM_FALSE;
  int iRc = DM_OK;
  if ('\0' == g_stPlug.acDataDir[0])
    return DM_OK;
  (void)dm_fs_mkdir_p(g_stPlug.acDataDir, 0700);
  (void)snprintf(acPath, sizeof(acPath), "%s/plugin-config.json", g_stPlug.acDataDir);
  (void)bf_jbuf_init(&stB, 256u, BF_PLUG_MEM_TAG);
  (void)bf_jbuf_append_s(&stB, "{\"version\":1,\"enabled\":{");
  for (uI = 0u; uI < BF_PLUG_MAX; uI++)
    if (DM_TRUE == g_stPlug.astSlots[uI].bUsed)
      bf__jb_kv_b(&stB, !bFirst, g_stPlug.astSlots[uI].acID, g_stPlug.astSlots[uI].bEnabled),
          bFirst = DM_FALSE;
  (void)bf_jbuf_append_c(&stB, '}');
  for (uI = 0u; uI < BF_PLUG_MAX; uI++)
    if (DM_TRUE == g_stPlug.astSlots[uI].bUsed)
      bf__plug_append_slot_cfg_env(&stB, &g_stPlug.astSlots[uI], &bAnyEnv);
  if (DM_TRUE == bAnyEnv)
    (void)bf_jbuf_append_c(&stB, '}');
  (void)bf_jbuf_append_s(&stB, "}\n");
  iRc = dm_fs_write_atomic(acPath, stB.pcBuf, stB.uLen, 0600);
  bf_jbuf_fini(&stB);
  return iRc;
}

static void bf__plug_fmt_urls(dm_in const bf__plug_slot_st *pstS, dm_in uint16 u16P,
                              dm_out char acOrig[64], dm_out char acEntry[352])
{
  if (0 == strcmp(pstS->acMode, "loopback"))
  {
    (void)snprintf(acOrig, 64u, "http://127.0.0.1:%u", (unsigned)u16P);
    (void)snprintf(acEntry, 352u, "http://127.0.0.1:%u%s", (unsigned)u16P,
                   ('/' == pstS->acHealthPath[0]) ? pstS->acHealthPath : "/");
    return;
  }
  acOrig[0] = '\0';
  (void)snprintf(acEntry, 352u, "bfplugin://%s/%s", pstS->acID, pstS->acEntry);
}

static void bf__plug_emit_launch(dm_in bf__plug_slot_st *pstS, dm_in bool_t bReused,
                                 dm_in bf_tool_plugin_rpc_cb pfDone, dm_io void *pvUser)
{
  char acTik[33], acProxy[160], acEntryP[384], acOrig[64], acEntryU[352];
  bf_jbuf_st stB;
  int iPid = (NULL != pstS->pstProc) ? dm_proc_pid(pstS->pstProc) : 0;
  if (DM_OK != bf__plug_issue_ticket(pstS->acID, acTik))
  {
    bf__plug_emit_err(pfDone, pvUser, DM_IO, "ticket generation failed");
    return;
  }
  bf__plug_fmt_urls(pstS, pstS->u16Port, acOrig, acEntryU);
  (void)snprintf(acProxy, sizeof(acProxy), "/plugin/%s/%s/", acTik, pstS->acID);
  if (0 == strcmp(pstS->acMode, "loopback"))
    bf_str_copy(acEntryP, sizeof(acEntryP), acProxy);
  else
    (void)snprintf(acEntryP, sizeof(acEntryP), "/plugin/%s/%s/%s", acTik, pstS->acID,
                   pstS->acEntry);
  (void)bf_jbuf_init(&stB, 512u, BF_PLUG_MEM_TAG), (void)bf_jbuf_append_c(&stB, '{');
  bf__jb_kv_b(&stB, DM_FALSE, "ok", DM_TRUE),
      bf__jb_kv_s(&stB, DM_TRUE, "plugin_id", pstS->acID, DM_FALSE);
  bf__jb_kv_s(&stB, DM_TRUE, "mode", pstS->acMode, DM_FALSE),
      bf__jb_kv_b(&stB, DM_TRUE, "reused", bReused);
  bf__jb_kv_n(&stB, DM_TRUE, "pid", (int64)iPid),
      bf__jb_kv_n(&stB, DM_TRUE, "port", (int64)pstS->u16Port);
  bf__jb_kv_s(&stB, DM_TRUE, "origin", acOrig, DM_FALSE),
      bf__jb_kv_s(&stB, DM_TRUE, "entryUrl", acEntryU, DM_FALSE);
  bf__jb_kv_s(&stB, DM_TRUE, "proxy_ticket", acTik, DM_FALSE),
      bf__jb_kv_s(&stB, DM_TRUE, "proxy_path", acProxy, DM_FALSE);
  bf__jb_kv_s(&stB, DM_TRUE, "proxy_entry_path", acEntryP, DM_FALSE),
      (void)bf_jbuf_append_c(&stB, '}');
  bf__plug_emit_jbuf(pfDone, pvUser, &stB), dm_crypto_zero(acTik, sizeof(acTik));
}

static void bf__plug_sync_poll(void)
{
  uint32 uI = 0u;
  bool_t bNeed = DM_FALSE;
  for (uI = 0u; (DM_TRUE == g_stPlug.bInited) && (uI < BF_PLUG_MAX); uI++)
    if (g_stPlug.astSlots[uI].bUsed && g_stPlug.astSlots[uI].bLaunching)
      bNeed = DM_TRUE;
  if (NULL != g_stPlug.pfPollSync)
    g_stPlug.pfPollSync(bNeed);
}

static void bf__plug_finish_waiters(dm_io bf__plug_slot_st *pstS, dm_in int iRc,
                                    dm_in const char *pcErr, dm_in bool_t bReused)
{
  uint32 uI = 0u, uCnt = pstS->u32WaiterCnt;
  bf__plug_waiter_st astW[BF_PLUG_WAITERS_MAX];
  memcpy(astW, pstS->astWaiters, (size_t)uCnt * sizeof(astW[0]));
  pstS->u32WaiterCnt = 0u;
  pstS->bLaunching = DM_FALSE;
  bf__plug_sync_poll();
  for (uI = 0u; uI < uCnt; uI++)
    if (DM_OK == iRc)
      bf__plug_emit_launch(pstS, bReused, astW[uI].pfDone, astW[uI].pvUser);
    else
      (void)bf__plug_emit_err(astW[uI].pfDone, astW[uI].pvUser, iRc, pcErr);
}

static void bf__plug_free_h(dm_io dm_handle_st *pstH)
{
  dm_free_tag(pstH);
}

static void bf__plug_on_exit(dm_in int iCode, dm_in int iSig, dm_io void *pvUser)
{
  bf__plug_slot_st *pstS = (bf__plug_slot_st *)pvUser;
  if ((NULL == pstS) || !g_stPlug.bInited)
    return;
  BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PLUGIN_PROC_EXIT", .i32Rc = DM_IO}),
              "plugin=%s code=%d sig=%d launching=%d", pstS->acID, iCode, iSig,
              pstS->bLaunching ? 1 : 0);
  dm_crypto_zero(pstS->acDaoToken, sizeof(pstS->acDaoToken));
  pstS->u16Port = 0u;
  if (pstS->bLaunching)
    bf__plug_finish_waiters(pstS, DM_IO, "plugin exited before ready", DM_FALSE);
}

static int bf__plug_spawn(dm_io bf__plug_slot_st *pstS);

static void bf__plug_probe_cb(dm_io dm_connect_st *pstC, dm_in int iSt)
{
  bf__plug_probe_ctx_st *pstP = container_of(pstC, bf__plug_probe_ctx_st, stConn);
  bf__plug_slot_st *pstS = pstP->pstSlot;
  bool_t bExt = pstP->bExt;
  uint16 u16Port = pstP->u16Port;
  dm_close((dm_handle_st *)&pstP->stTcp, bf__plug_free_h);
  if ((NULL == pstS) || !g_stPlug.bInited)
    return;
  pstS->bProbeInFlight = DM_FALSE;
  if (!pstS->bEnabled || !pstS->bLaunching)
    return;
  if (0 == iSt)
    pstS->u16Port = u16Port, bf__plug_refresh_dao_token(pstS),
    bf__plug_finish_waiters(pstS, DM_OK, NULL, bExt);
  else if (bExt)
  {
    int iRc = bf__plug_spawn(pstS);
    if (DM_OK != iRc)
      bf__plug_finish_waiters(pstS, iRc, "failed to launch plugin", DM_FALSE);
  }
}

static bool_t bf__plug_start_probe(dm_io bf__plug_slot_st *pstS, dm_in uint16 u16Port,
                                   dm_in bool_t bExt)
{
  bf__plug_probe_ctx_st *pstP = NULL;
  struct sockaddr_in stA;
  if (pstS->bProbeInFlight || (0u == u16Port) ||
      (NULL == (pstP = (bf__plug_probe_ctx_st *)dm_calloc_tag(1u, sizeof(*pstP), BF_PLUG_MEM_TAG))))
    return DM_FALSE;
  pstP->pstSlot = pstS, pstP->u16Port = u16Port, pstP->bExt = bExt;
  if (0 != dm_tcp_init(dm_default_loop(), &pstP->stTcp))
    return dm_free_tag(pstP), DM_FALSE;
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stA), pstS->bProbeInFlight = DM_TRUE;
  if (0 !=
      dm_tcp_connect(&pstP->stConn, &pstP->stTcp, (const struct sockaddr *)&stA, bf__plug_probe_cb))
    return pstS->bProbeInFlight = DM_FALSE, dm_close((dm_handle_st *)&pstP->stTcp, bf__plug_free_h),
           DM_FALSE;
  return DM_TRUE;
}

void bf_biz_tool_plugin_poll_tick(void)
{
  uint32 uI = 0u;
  for (uI = 0u; g_stPlug.bInited && (uI < BF_PLUG_MAX); uI++)
  {
    bf__plug_slot_st *pstS = &g_stPlug.astSlots[uI];
    if (!pstS->bUsed || !pstS->bLaunching)
      continue;
    if ((NULL != pstS->pstProc) && !bf__plug_alive(pstS))
    {
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PLUGIN_PROC_EXIT", .i32Rc = DM_IO}),
                  "plugin=%s stage=startup", pstS->acID);
      bf__plug_finish_waiters(pstS, DM_IO, "plugin exited during startup", DM_FALSE);
    }
    else if (++pstS->u32PollTicks > BF_PLUG_POLL_MAX)
    {
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PLUGIN_READY_TIMEOUT", .i32Rc = DM_TIMEOUT}),
                  "plugin=%s port=%u ticks=%u", pstS->acID, (unsigned)pstS->u16Port,
                  (unsigned)pstS->u32PollTicks);
      bf__plug_finish_waiters(pstS, DM_TIMEOUT, "plugin readiness probe timeout", DM_FALSE);
    }
    else
      (void)bf__plug_start_probe(pstS, pstS->u16Port, DM_FALSE);
  }
  bf__plug_sync_poll();
}

static uint16 bf__plug_alloc_port(void)
{
  uint32 uI = 0u;
  for (uI = 0u; uI < 8u; uI++)
  {
    dm_tcp_st *pstT = (dm_tcp_st *)dm_calloc_tag(1u, sizeof(*pstT), BF_PLUG_MEM_TAG);
    struct sockaddr_in stB;
    struct sockaddr_storage stG;
    int iGL = (int)sizeof(stG);
    uint16 u16P = 0u;
    if ((NULL == pstT) || (0 != dm_tcp_init(dm_default_loop(), pstT)))
      return (NULL != pstT) ? (dm_free_tag(pstT), (uint16)0u) : (uint16)0u;
    (void)dm_ip4_addr("127.0.0.1", 0, &stB);
    if ((0 == dm_tcp_bind(pstT, (const struct sockaddr *)&stB, 0u)) &&
        (0 == dm_tcp_getsockname(pstT, (struct sockaddr *)&stG, &iGL)))
      u16P = ntohs(((const struct sockaddr_in *)&stG)->sin_port);
    dm_close((dm_handle_st *)pstT, bf__plug_free_h);
    if ((u16P > 0u) && !bf__plug_port_reserved(u16P, NULL))
      return u16P;
  }
  return 0u;
}

bool_t bf_biz_tool_plugin_resolve_exe(dm_in const char *pcCmd, dm_out char *pcOut,
                                      dm_in size_t uCap)
{
  char acB[512], acTry[832];
  size_t uSz = sizeof(acB);
  if ((NULL == pcCmd) || ('\0' == pcCmd[0]) || (NULL == pcOut) || (0u == uCap))
    return DM_FALSE;
  if ((NULL != strchr(pcCmd, '/')) || (NULL != strchr(pcCmd, '\\')))
    return catalog_find_bin_in_path(pcCmd, pcOut, uCap);
  if ((0 == strcmp(pcCmd, "dao")) && (0 == dm_os_getenv("DAO_BIN", acB, &uSz)) &&
      ('\0' != acB[0]) && (DM_TRUE == catalog_find_bin_in_path(acB, pcOut, uCap)))
    return DM_TRUE;
  uSz = sizeof(acB);
  if (0 == dm_os_homedir(acB, &uSz))
  {
    static const char *const s_apcHomeRel[] = {".local/bin", "bin"};
    static const char *const s_apcExt[] = {".exe", ""};
    uint32 uI = 0u, uJ = 0u;
    for (uI = 0u; uI < 2u; uI++)
      for (uJ = 0u; uJ < 2u; uJ++)
      {
        (void)snprintf(acTry, sizeof(acTry), "%s/%s/%s%s", acB, s_apcHomeRel[uI], pcCmd,
                       s_apcExt[uJ]);
        if (bf__plug_stat_ok(acTry, DM_FALSE))
          return bf_str_copy(pcOut, uCap, acTry), DM_TRUE;
      }
  }
  return catalog_find_bin_in_path(pcCmd, pcOut, uCap);
}

static char *bf__plug_getenv_alloc(dm_in const char *pcKey)
{
  size_t uCap = 512u, uSz = uCap;
  char *pcBuf = (char *)dm_malloc_tag(uCap, BF_PLUG_MEM_TAG), *pcBig = NULL;
  int iRc = (NULL != pcBuf) ? dm_os_getenv(pcKey, pcBuf, &uSz) : -1;
  if ((NULL != pcBuf) && (0 != iRc) && (uSz > uCap) && (uSz <= BF_PLUG_ENV_VAL_MAX))
  {
    if (NULL == (pcBig = (char *)dm_realloc_tag(pcBuf, uSz)))
      return dm_free_tag(pcBuf), NULL;
    pcBuf = pcBig, iRc = dm_os_getenv(pcKey, pcBuf, &uSz);
  }
  if ((NULL == pcBuf) || (0 != iRc) || ('\0' == pcBuf[0]))
    return (NULL != pcBuf) ? (dm_free_tag(pcBuf), (char *)NULL) : NULL;
  return pcBuf;
}

static bool_t bf__plug_env_set(dm_io bf_tool_plugin_env_st *pstOut, dm_in const char *pcKey,
                               dm_in const char *pcVal)
{
  size_t uKL = strlen(pcKey), uVL = strlen(pcVal);
  uint32 uI = 0u, uPos = pstOut->u32Count;
  char *pcEnt = NULL;

  for (uI = 0u; uI < pstOut->u32Count; uI++)
    if ((NULL != pstOut->apcEntries[uI]) && (0 == strncmp(pstOut->apcEntries[uI], pcKey, uKL)) &&
        ('=' == pstOut->apcEntries[uI][uKL]))
    {
      uPos = uI;
      break;
    }
  if ((uPos == pstOut->u32Count) && ((pstOut->u32Count + 1u) >= BF_TOOL_PLUGIN_ENV_MAX))
    return DM_FALSE;
  if (NULL == (pcEnt = (char *)dm_malloc_tag(uKL + uVL + 2u, BF_PLUG_MEM_TAG)))
    return DM_FALSE;
  memcpy(pcEnt, pcKey, uKL), pcEnt[uKL] = '=', memcpy(pcEnt + uKL + 1u, pcVal, uVL + 1u);
  if (uPos < pstOut->u32Count)
  {
    dm_crypto_zero(pstOut->apcEntries[uPos], strlen(pstOut->apcEntries[uPos]));
    dm_free_tag(pstOut->apcEntries[uPos]);
    pstOut->apcEntries[uPos] = pcEnt;
  }
  else
    pstOut->apcEntries[pstOut->u32Count++] = pcEnt, pstOut->apcEntries[pstOut->u32Count] = NULL;
  return DM_TRUE;
}

static int bf__plug_env_push_from_os(dm_io bf_tool_plugin_env_st *pstOut, dm_in const char *pcOsKey,
                                     dm_in const char *pcDstKey, dm_out bool_t *pbFoundOpt)
{
  char *pcVal = bf__plug_getenv_alloc(pcOsKey);
  bool_t bOk = (NULL != pcVal) ? bf__plug_env_set(pstOut, pcDstKey, pcVal) : DM_TRUE;
  if (NULL == pcVal)
    return DM_OK;
  if (NULL != pbFoundOpt)
    *pbFoundOpt = bOk;
  return dm_free_tag(pcVal), bOk ? DM_OK : DM_ALLOC;
}

void bf_biz_tool_plugin_free_env(dm_io bf_tool_plugin_env_st *pstEnv)
{
  uint32 uI = 0u;
  if (NULL == pstEnv)
    return;
  for (uI = 0u; uI < pstEnv->u32Count; uI++)
    if (NULL != pstEnv->apcEntries[uI])
      dm_crypto_zero(pstEnv->apcEntries[uI], strlen(pstEnv->apcEntries[uI])),
          dm_free_tag(pstEnv->apcEntries[uI]);
  memset(pstEnv, 0, sizeof(*pstEnv));
}

static int bf__plug_build_env_for_slot(dm_in const bf__plug_slot_st *pstS, dm_in uint16 u16Port,
                                       dm_out bf_tool_plugin_env_st *pstOut)
{
  static const char *const s_apcEnvK[] = {
      "HOME",   "USERPROFILE", "LOCALAPPDATA", "APPDATA", "SystemRoot", "COMSPEC",      "PATH",
      "TMPDIR", "TEMP",        "TMP",          "USER",    "LANG",       "DAO_LOCAL_DIR"};
  char acPort[16], acHex[65], acDao[512];
  uint8 au8R[32];
  uint32 uI = 0u;
  bool_t bSysRoot = DM_FALSE;

  if (NULL == pstOut)
    return DM_INVALID;
  memset(pstOut, 0, sizeof(*pstOut));
  for (uI = 0u; uI < (uint32)ARRAY_SIZE(s_apcEnvK); uI++)
  {
    bool_t bHit = DM_FALSE;
    if (DM_OK != bf__plug_env_push_from_os(pstOut, s_apcEnvK[uI], s_apcEnvK[uI], &bHit))
      goto fail;
    bSysRoot = bSysRoot || (bHit && (0 == strcmp(s_apcEnvK[uI], "SystemRoot")));
  }
  if ((DM_FALSE == bSysRoot) &&
      (DM_OK != bf__plug_env_push_from_os(pstOut, "SYSTEMROOT", "SystemRoot", NULL)))
    goto fail;
  for (uI = 0u; (NULL != pstS) && (uI < pstS->u32EnvCnt); uI++)
    if ((0 != strcmp(pstS->astEnv[uI].acKey, "DAO_ROOT")) &&
        !bf__plug_env_key_blocked(pstS->astEnv[uI].acKey) &&
        !bf__plug_env_set(pstOut, pstS->astEnv[uI].acKey, pstS->astEnv[uI].acVal))
      goto fail;
  if (bf__plug_dao_resolve_root(bf__plug_slot_env_get(pstS, "DAO_ROOT"), acDao, sizeof(acDao)))
  {
    if (!bf__plug_env_set(pstOut, "DAO_ROOT", acDao))
      goto fail;
  }
  else
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PLUGIN_DAO_ROOT_MISSING", .i32Rc = DM_NOT_FOUND}),
                "plugin=%s", (NULL != pstS) ? pstS->acID : "default");
  (void)snprintf(acPort, sizeof(acPort), "%u", (unsigned)u16Port);
  if (!bf__plug_env_set(pstOut, "BOTFLOW_PLUGIN_BIND", "127.0.0.1") ||
      !bf__plug_env_set(pstOut, "BOTFLOW_PLUGIN_PORT", acPort))
    goto fail;
  if (DM_OK == dm_crypto_random(au8R, sizeof(au8R)))
  {
    bool_t bOk = ((void)dm_hex_encode(au8R, sizeof(au8R), acHex, sizeof(acHex), DM_HEX_FLAG_LOWER),
                  dm_crypto_zero(au8R, sizeof(au8R)),
                  bf__plug_env_set(pstOut, "BOTFLOW_PLUGIN_AUTH_TOKEN", acHex));
    dm_crypto_zero(acHex, sizeof(acHex));
    if (!bOk)
      goto fail;
  }
  return DM_OK;
fail:
  return bf_biz_tool_plugin_free_env(pstOut), DM_ALLOC;
}

int bf_biz_tool_plugin_build_env(dm_in uint16 u16Port, dm_out bf_tool_plugin_env_st *pstOut)
{
  return bf__plug_build_env_for_slot(g_stPlug.pstBuildEnvSlot, u16Port, pstOut);
}

static int bf__plug_spawn(dm_io bf__plug_slot_st *pstS)
{
  char acExe[512], acCwd[784], aacArgs[BF_PLUG_ARGS_MAX][160];
  const char *apcArgs[BF_PLUG_ARGS_MAX + 1u], *apcEnv[BF_TOOL_PLUGIN_ENV_MAX];
  bf_tool_plugin_env_st stEnv;
  uint32 uI = 0u;
  dm_proc_opt_st stOpt;
  int iRc = DM_OK;

  if ('\0' == pstS->acCmd[0])
    return DM_NOT_FOUND;
  dm_crypto_zero(pstS->acDaoToken, sizeof(pstS->acDaoToken));
  pstS->u16Port = ((0 == strcmp(pstS->acPortMode, "fixed")) && (pstS->u16FixedPort > 0u))
                      ? pstS->u16FixedPort
                      : bf__plug_alloc_port();
  if (0u == pstS->u16Port)
    return DM_BUSY;
  if (!(g_stPlug.pfResolveExe ? g_stPlug.pfResolveExe(pstS->acCmd, acExe, sizeof(acExe))
                              : bf_biz_tool_plugin_resolve_exe(pstS->acCmd, acExe, sizeof(acExe))))
    return DM_NOT_FOUND;
  for (uI = 0u; uI < pstS->u32ArgCnt; uI++)
  {
    const char *pcP = strstr(pstS->aacArgs[uI], "${PORT}");
    if (NULL != pcP)
      (void)snprintf(aacArgs[uI], sizeof(aacArgs[0]), "%.*s%u%s", (int)(pcP - pstS->aacArgs[uI]),
                     pstS->aacArgs[uI], (unsigned)pstS->u16Port, pcP + 7);
    else
      bf_str_copy(aacArgs[uI], sizeof(aacArgs[0]), pstS->aacArgs[uI]);
    apcArgs[uI] = aacArgs[uI];
  }
  apcArgs[pstS->u32ArgCnt] = NULL, g_stPlug.pstBuildEnvSlot = pstS;
  iRc = g_stPlug.pfBuildEnv ? g_stPlug.pfBuildEnv(pstS->u16Port, &stEnv)
                            : bf__plug_build_env_for_slot(pstS, pstS->u16Port, &stEnv);
  g_stPlug.pstBuildEnvSlot = NULL;
  if (DM_OK != iRc)
    return (pstS->u16Port = 0u), iRc;
  for (uI = 0u; uI < stEnv.u32Count; uI++)
    apcEnv[uI] = stEnv.apcEntries[uI];
  apcEnv[stEnv.u32Count] = NULL;
  (void)snprintf(acCwd, sizeof(acCwd), "%s/%s", pstS->acRootDir,
                 ('\0' != pstS->acCwd[0]) ? pstS->acCwd : ".");
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcExe = acExe, stOpt.ppcArgs = apcArgs, stOpt.ppcEnv = apcEnv, stOpt.pcCwd = acCwd;
  stOpt.bHideWindow = stOpt.bMergeStderr = DM_TRUE;
  if (NULL != pstS->pstProc)
    (void)dm_proc_stop(pstS->pstProc, 500u), dm_proc_free(pstS->pstProc), pstS->pstProc = NULL;
  iRc = dm_proc_spawn(&stOpt, NULL, bf__plug_on_exit, pstS, &pstS->pstProc);
  g_stPlug.pfFreeEnv ? g_stPlug.pfFreeEnv(&stEnv) : bf_biz_tool_plugin_free_env(&stEnv);
  if (DM_OK != iRc)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PLUGIN_SPAWN_FAIL", .i32Rc = iRc}), "plugin=%s",
                pstS->acID);
    return (pstS->u16Port = 0u), iRc;
  }
  return (pstS->u32PollTicks = 0u), bf__plug_sync_poll(), DM_OK;
}

static void bf__plug_append_item(dm_io bf_jbuf_st *pstB, dm_in const bf__plug_slot_st *pstS,
                                 dm_in bool_t bComma)
{
  bool_t bRun = (0 == strcmp(pstS->acMode, "loopback"))
                    ? (bf__plug_alive(pstS) || (pstS->u16Port > 0u))
                    : pstS->bEnabled;
  char acOrig[64], acEntryU[352], acProxyB[96];
  bf__plug_fmt_urls(pstS, (pstS->u16Port > 0u) ? pstS->u16Port : pstS->u16FixedPort, acOrig,
                    acEntryU);
  (void)snprintf(acProxyB, sizeof(acProxyB), "/plugin/direct/%s/", pstS->acID);
  (void)bf_jbuf_append_s(pstB, (DM_TRUE == bComma) ? ",{" : "{");
  bf__jb_kv_s(pstB, DM_FALSE, "id", pstS->acID, DM_FALSE),
      bf__jb_kv_s(pstB, DM_TRUE, "name", pstS->acName, DM_FALSE);
  bf__jb_kv_s(pstB, DM_TRUE, "version", pstS->acVersion, DM_FALSE),
      bf__jb_kv_s(pstB, DM_TRUE, "description", pstS->acDesc, DM_FALSE);
  bf__jb_kv_s(pstB, DM_TRUE, "entry", pstS->acEntry, DM_FALSE),
      bf__jb_kv_b(pstB, DM_TRUE, "trusted", pstS->bTrusted);
  bf__jb_kv_s(pstB, DM_TRUE, "mode", pstS->acMode, DM_FALSE),
      bf__jb_kv_b(pstB, DM_TRUE, "hasCommand", ('\0' != pstS->acCmd[0]));
  bf__jb_kv_s(pstB, DM_TRUE, "origin", acOrig, DM_FALSE),
      bf__jb_kv_s(pstB, DM_TRUE, "entryUrl", acEntryU, DM_FALSE);
  bf__jb_kv_b(pstB, DM_TRUE, "enabled", pstS->bEnabled),
      bf__jb_kv_s(pstB, DM_TRUE, "healthPath", pstS->acHealthPath, DM_FALSE);
  bf__jb_kv_s(pstB, DM_TRUE, "portMode", pstS->acPortMode, DM_FALSE),
      bf__jb_kv_s(pstB, DM_TRUE, "icon", pstS->acIcon, DM_FALSE);
  bf__jb_kv_s(pstB, DM_TRUE, "permissions", pstS->acPermsJson, DM_TRUE),
      bf__jb_kv_n(pstB, DM_TRUE, "loopbackPort", (int64)pstS->u16Port);
  bf__jb_kv_b(pstB, DM_TRUE, "running", bRun),
      bf__jb_kv_s(pstB, DM_TRUE, "proxyBasePath", acProxyB, DM_FALSE);
  (void)bf_jbuf_append_c(pstB, '}');
}

static void bf__plug_stop_slot_proc(dm_io bf__plug_slot_st *pstS, dm_in uint32 u32Ms)
{
  if (NULL != pstS->pstProc)
    (void)dm_proc_stop(pstS->pstProc, u32Ms), dm_proc_free(pstS->pstProc), pstS->pstProc = NULL;
  pstS->u16Port = 0u;
  dm_crypto_zero(pstS->acDaoToken, sizeof(pstS->acDaoToken));
}

void bf_biz_tool_plugin_init(dm_in const bf_tool_plugin_opt_st *pstOpt)
{
  memset(&g_stPlug, 0, sizeof(g_stPlug)), g_stPlug.bInited = DM_TRUE;
  if (NULL == pstOpt)
    return;
  if (NULL != pstOpt->pcDataDir)
    bf_str_copy(g_stPlug.acDataDir, sizeof(g_stPlug.acDataDir), pstOpt->pcDataDir);
  g_stPlug.u16HttpPort = pstOpt->u16HttpPort, g_stPlug.pfPollSync = pstOpt->pfPollSync;
  g_stPlug.pfEmitErr = pstOpt->pfEmitErr, g_stPlug.pfResolveExe = pstOpt->pfResolveExe;
  g_stPlug.pfBuildEnv = pstOpt->pfBuildEnv, g_stPlug.pfFreeEnv = pstOpt->pfFreeEnv;
}

void bf_biz_tool_plugin_set_runtime(dm_in const char *pcDataDir, dm_in uint16 u16HttpPort)
{
  if (NULL != pcDataDir)
    bf_str_copy(g_stPlug.acDataDir, sizeof(g_stPlug.acDataDir), pcDataDir);
  g_stPlug.u16HttpPort = u16HttpPort;
}

void bf_biz_tool_plugin_reset_all(void)
{
  uint32 uI = 0u;
  if (!g_stPlug.bInited)
    return;
  for (uI = 0u; uI < BF_PLUG_MAX; uI++)
  {
    bf__plug_slot_st *pstS = &g_stPlug.astSlots[uI];
    if (!pstS->bUsed)
      continue;
    if (pstS->bLaunching || (pstS->u32WaiterCnt > 0u))
      bf__plug_finish_waiters(pstS, DM_CANCELLED, "account_switch", DM_FALSE);
    dm_crypto_zero(pstS->acDaoToken, sizeof(pstS->acDaoToken));
  }
  bf__plug_revoke_tickets(NULL);
}

void bf_biz_tool_plugin_fini(void)
{
  uint32 uI = 0u;
  if (!g_stPlug.bInited)
    return;
  g_stPlug.bInited = DM_FALSE, bf__plug_sync_poll();
  for (uI = 0u; uI < BF_PLUG_MAX; uI++)
  {
    bf__plug_slot_st *pstS = &g_stPlug.astSlots[uI];
    if (!pstS->bUsed)
      continue;
    if (pstS->bLaunching || (pstS->u32WaiterCnt > 0u))
      bf__plug_finish_waiters(pstS, DM_IO, "plugin manager shutting down", DM_FALSE);
    bf__plug_stop_slot_proc(pstS, 1000u);
  }
  bf__plug_revoke_tickets(NULL), memset(&g_stPlug, 0, sizeof(g_stPlug));
}

bool_t bf_biz_tool_plugin_resolve_direct(dm_in const char *pcID,
                                         dm_out bf_tool_plugin_proxy_target_st *pstOut)
{
  bf__plug_slot_st *pstS = NULL;
  if ((DM_FALSE == g_stPlug.bInited) || (NULL == pstOut) || !bf__plug_id_ok(pcID))
    return DM_FALSE;
  if (DM_FALSE == g_stPlug.bDiscovered)
    bf__plug_discover();
  pstS = bf__plug_find(pcID);
  if ((NULL == pstS) || !pstS->bTrusted || !pstS->bEnabled)
    return DM_FALSE;
  if (0 == strcmp(pstS->acMode, "loopback"))
    bf__plug_refresh_dao_token(pstS);
  memset(pstOut, 0, sizeof(*pstOut));
  bf_str_copy(pstOut->acPluginID, sizeof(pstOut->acPluginID), pstS->acID),
      bf_str_copy(pstOut->acMode, sizeof(pstOut->acMode), pstS->acMode);
  bf_str_copy(pstOut->acRootDir, sizeof(pstOut->acRootDir), pstS->acRootDir),
      bf_str_copy(pstOut->acEntry, sizeof(pstOut->acEntry), pstS->acEntry);
  pstOut->u16Port = pstS->u16Port;
  return bf_str_copy(pstOut->acDaoToken, sizeof(pstOut->acDaoToken), pstS->acDaoToken), DM_TRUE;
}

bool_t bf_biz_tool_plugin_resolve_ticket(dm_in const char *pcTik, dm_in const char *pcID,
                                         dm_out bf_tool_plugin_proxy_target_st *pstOut)
{
  int64 i64Now = bf_now_utc_ms();
  uint32 uI = 0u;
  if ((NULL == pcTik) || (32u != strlen(pcTik)) || (NULL == pcID) || (NULL == pstOut))
    return DM_FALSE;
  for (uI = 0u; uI < BF_PLUG_TICKET_MAX; uI++)
  {
    bf__plug_ticket_st *pstT = &g_stPlug.astTickets[uI];
    if (pstT->bUsed && (pstT->i64ExpireMs > i64Now) &&
        dm_crypto_const_eq(pstT->acTicket, pcTik, 32u) && (0 == strcmp(pstT->acPluginID, pcID)))
    {
      pstT->i64ExpireMs = i64Now + BF_PLUG_TICKET_TTL_MS;
      return bf_biz_tool_plugin_resolve_direct(pcID, pstOut);
    }
  }
  return DM_FALSE;
}

bool_t bf_biz_tool_plugin_is_port_in_use(dm_in uint16 u16Port)
{
  uint32 uI = 0u;
  if ((DM_FALSE == g_stPlug.bInited) || (0u == u16Port))
    return DM_FALSE;
  for (uI = 0u; uI < BF_PLUG_MAX; uI++)
  {
    const bf__plug_slot_st *pstS = &g_stPlug.astSlots[uI];
    if ((DM_TRUE == pstS->bUsed) && ((pstS->u16Port == u16Port) || (pstS->u16FixedPort == u16Port)))
      return DM_TRUE;
  }
  return DM_FALSE;
}

int bf_biz_tool_plugin_list(dm_in bool_t bRefresh, dm_in bf_tool_plugin_rpc_cb pfDone,
                            dm_io void *pvUser)
{
  bf_jbuf_st stB;
  uint32 uI = 0u;
  bool_t bFirst = DM_TRUE;
  if (!g_stPlug.bDiscovered || (DM_TRUE == bRefresh))
    bf__plug_discover();
  (void)bf_jbuf_init(&stB, 1024u, BF_PLUG_MEM_TAG);
  (void)bf_jbuf_append_s(&stB, "{\"plugins\":[");
  for (uI = 0u; uI < BF_PLUG_MAX; uI++)
    if (g_stPlug.astSlots[uI].bUsed)
      bf__plug_append_item(&stB, &g_stPlug.astSlots[uI], !bFirst), bFirst = DM_FALSE;
  (void)bf_jbuf_append_s(&stB, "]}");
  return bf__plug_emit_jbuf(pfDone, pvUser, &stB), DM_OK;
}

int bf_biz_tool_plugin_enable(dm_in const char *pcID, dm_in bool_t bEnabled,
                              dm_in bf_tool_plugin_rpc_cb pfDone, dm_io void *pvUser)
{
  bf__plug_slot_st *pstS = NULL;
  bf_jbuf_st stB;
  int iRc = DM_OK;
  if (!g_stPlug.bDiscovered)
    bf__plug_discover();
  if (NULL == (pstS = bf__plug_find(pcID)))
    return bf__plug_emit_err(pfDone, pvUser, DM_NOT_FOUND, "plugin not found");
  pstS->bEnabled = bEnabled;
  BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "PLUGIN_ENABLE_CHANGE", .i32Rc = DM_OK}),
              "plugin=%s enabled=%d", pstS->acID, pstS->bEnabled ? 1 : 0);
  if (!pstS->bEnabled)
  {
    if (pstS->bLaunching || (pstS->u32WaiterCnt > 0u))
      bf__plug_finish_waiters(pstS, DM_PERM, "plugin disabled", DM_FALSE);
    bf__plug_stop_slot_proc(pstS, 2000u);
    bf__plug_revoke_tickets(pstS->acID);
  }
  if (DM_OK != (iRc = bf__plug_save_config()))
    return bf__plug_emit_err(pfDone, pvUser, iRc, "save plugin-config failed");
  (void)bf_jbuf_init(&stB, 128u, BF_PLUG_MEM_TAG), (void)bf_jbuf_append_c(&stB, '{');
  bf__jb_kv_b(&stB, DM_FALSE, "ok", DM_TRUE),
      bf__jb_kv_s(&stB, DM_TRUE, "plugin_id", pstS->acID, DM_FALSE);
  bf__jb_kv_b(&stB, DM_TRUE, "enabled", pstS->bEnabled), (void)bf_jbuf_append_c(&stB, '}');
  return bf__plug_emit_jbuf(pfDone, pvUser, &stB), DM_OK;
}

int bf_biz_tool_plugin_launch(dm_in const char *pcID, dm_in bf_tool_plugin_rpc_cb pfDone,
                              dm_io void *pvUser)
{
  bf__plug_slot_st *pstS = NULL;
  int iRc = DM_OK;
  if (!g_stPlug.bDiscovered)
    bf__plug_discover();
  if (NULL == (pstS = bf__plug_find(pcID)))
    return bf__plug_emit_err(pfDone, pvUser, DM_NOT_FOUND, "plugin not found");
  if (!pstS->bEnabled)
    return bf__plug_emit_err(pfDone, pvUser, DM_PERM, "plugin is disabled");
  if (0 == strcmp(pstS->acMode, "static"))
    return bf__plug_emit_launch(pstS, DM_TRUE, pfDone, pvUser), DM_OK;
  if (bf__plug_alive(pstS) && (pstS->u16Port > 0u))
    return bf__plug_refresh_dao_token(pstS), bf__plug_emit_launch(pstS, DM_TRUE, pfDone, pvUser),
           DM_OK;
  if (pstS->u32WaiterCnt >= BF_PLUG_WAITERS_MAX)
    return bf__plug_emit_err(pfDone, pvUser, DM_BUSY, "too many concurrent launches");
  pstS->astWaiters[pstS->u32WaiterCnt].pfDone = pfDone;
  pstS->astWaiters[pstS->u32WaiterCnt++].pvUser = pvUser;
  if (pstS->bLaunching)
    return DM_OK;
  pstS->bLaunching = DM_TRUE;
  if ((0 == strcmp(pstS->acPortMode, "fixed")) && (pstS->u16FixedPort > 0u) &&
      bf__plug_start_probe(pstS, pstS->u16FixedPort, DM_TRUE))
    return DM_OK;
  if (DM_OK != (iRc = bf__plug_spawn(pstS)))
    bf__plug_finish_waiters(pstS, iRc, "failed to launch plugin", DM_FALSE);
  return iRc;
}
