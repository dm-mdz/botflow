/**
 ******************************************************************************
 * @file    bf_rpc_plugin.c
 * @brief   BF-693 插件发现、授信校验、plugin-config.json 持久化、loopback
 * 进程与票据表（5730..5732）。
 ******************************************************************************
 */

#define DM_LOG_MOD "api.rpc.plugin"

#include "bf_rpc_priv.h"
#include "common/bf_dfx_log.h"
#include "svc/sched/bf_svc_sched.h"
#include "svc/usage/bf_svc_usage_ext.h"

#include <dm/fs_util.h>
#include <dm/proc_ext.h>

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BF_PLUGIN_MAX 32u
#define BF_PLUGIN_TICKET_MAX 64u
#define BF_PLUGIN_TICKET_TTL_MS (1800LL * 1000LL)
#define BF_PLUGIN_ARGS_MAX 16u
#define BF_PLUGIN_WAITERS_MAX 8u
#define BF_PLUGIN_POLL_MS 100u
#define BF_PLUGIN_POLL_MAX 25u
#define BF_PLUGIN_ENV_VAL_MAX (32u * 1024u)

typedef struct bf__plug_seen
{
  char aacIDs[BF_PLUGIN_MAX][65];
  uint32 u32Count;
} bf__plug_seen_st;

typedef struct bf__plug_waiter
{
  bf_api_rpc_done_cb pfDone;
  void *pvUser;
} bf__plug_waiter_st;

typedef struct bf__plug_slot
{
  bool_t bUsed, bBuiltin, bTrusted, bDefaultEnabled, bEnabled, bLaunching, bProbeInFlight;
  char acID[65], acName[128], acVersion[32], acDesc[256], acIcon[64], acMode[16], acEntry[256];
  char acHealthPath[128], acPortMode[16], acRootDir[512], acPermsJson[256], acCmd[256], acCwd[256];
  char aacArgs[BF_PLUGIN_ARGS_MAX][128], acDaoToken[128];
  uint32 u32ArgCnt, u32PollTicks, u32WaiterCnt;
  uint16 u16FixedPort, u16Port;
  dm_proc_st *pstProc;
  bf__plug_waiter_st astWaiters[BF_PLUGIN_WAITERS_MAX];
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
  bool_t bInited, bDiscovered, bPollArmed;
  bf__plug_slot_st astSlots[BF_PLUGIN_MAX];
  bf__plug_ticket_st astTickets[BF_PLUGIN_TICKET_MAX];
} g_stPlug;

static void bf__plug_hex(dm_in const uint8 *pu8In, dm_in size_t uN, dm_out char *pcOut)
{
  static const char s_acH[] = "0123456789abcdef";
  size_t uI = 0u;
  for (uI = 0u; uI < uN; uI++)
  {
    pcOut[uI * 2u] = s_acH[(pu8In[uI] >> 4u) & 0x0Fu];
    pcOut[uI * 2u + 1u] = s_acH[pu8In[uI] & 0x0Fu];
  }
  pcOut[uN * 2u] = '\0';
}

static bool_t bf__plug_id_ok(dm_in const char *pcID)
{
  size_t uI = 0u, uL = (NULL != pcID) ? strlen(pcID) : 0u;
  if ((0u == uL) || (uL > 64u) ||
      !(((pcID[0] >= 'a') && (pcID[0] <= 'z')) || ((pcID[0] >= '0') && (pcID[0] <= '9'))))
    return DM_FALSE;
  for (uI = 1u; uI < uL; uI++)
  {
    char c = pcID[uI];
    if (!(((c >= 'a') && (c <= 'z')) || ((c >= '0') && (c <= '9')) || ('.' == c) || ('_' == c) ||
          ('-' == c)))
      return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf__plug_bad_path(dm_in const char *pcP)
{
  const char *pcQ = pcP;
  while ((NULL != pcQ) && ('\0' != *pcQ))
  {
    if (('\r' == *pcQ) || ('\n' == *pcQ) || ('\\' == *pcQ) ||
        (('.' == pcQ[0]) && ('.' == pcQ[1]) && ((pcQ == pcP) || ('/' == pcQ[-1])) &&
         (('\0' == pcQ[2]) || ('/' == pcQ[2]))))
      return DM_TRUE;
    pcQ++;
  }
  return DM_FALSE;
}

static bool_t bf__plug_port_reserved(dm_in uint16 u16P, dm_in const bf__plug_slot_st *pstIgn)
{
  uint32 uI = 0u;
  if ((0u == u16P) || ((u16P >= 41689u) && (u16P <= 41692u)) ||
      ((g_stLocalRpc.stOpt.u16HttpPort > 0u) && (g_stLocalRpc.stOpt.u16HttpPort == u16P)))
    return DM_TRUE;
  for (uI = 0u; uI < BF_PLUGIN_MAX; uI++)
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
  for (uI = 0u; (NULL != pcID) && ('\0' != pcID[0]) && (uI < BF_PLUGIN_MAX); uI++)
    if ((DM_TRUE == g_stPlug.astSlots[uI].bUsed) && (0 == strcmp(g_stPlug.astSlots[uI].acID, pcID)))
      return &g_stPlug.astSlots[uI];
  return NULL;
}

static bool_t bf__plug_exists(dm_in const char *pcPath)
{
  dm_fs_st stR;
  int iRc = -1;
  if ((NULL == pcPath) || ('\0' == pcPath[0]))
    return DM_FALSE;
  memset(&stR, 0, sizeof(stR));
  iRc = dm_fs_stat(NULL, &stR, pcPath, NULL);
  dm_fs_req_cleanup(&stR);
  return (0 == iRc) ? DM_TRUE : DM_FALSE;
}

static void bf__plug_refresh_dao_token(dm_io bf__plug_slot_st *pstS)
{
  char acHome[384], acPath[512], *pcRaw = NULL;
  size_t uCap = sizeof(acHome), uLen = 0u;
  dm_json_doc_t *pstDoc = NULL;
  int iErr = DM_OK;
  if ((NULL == pstS) || (0u == pstS->u16Port) || (0 != dm_os_homedir(acHome, &uCap)))
    return;
  (void)snprintf(acPath, sizeof(acPath), "%s/.dao-local/serve-%u.json", acHome,
                 (unsigned)pstS->u16Port);
  if ((DM_OK != dm_fs_read_file(acPath, 32768u, &pcRaw, &uLen)) || (NULL == pcRaw))
    return;
  pstDoc = dm_json_read_sensitive(pcRaw, uLen, 32768u, &iErr);
  dm_crypto_zero(pcRaw, uLen);
  dm_free(pcRaw);
  if (NULL != pstDoc)
  {
    const char *pcT = dm_json_str(dm_json_doc_root(pstDoc), "/token", "");
    if ('\0' != pcT[0])
      bf_str_copy(pstS->acDaoToken, sizeof(pstS->acDaoToken), pcT);
    dm_json_doc_free(pstDoc);
  }
}

static void bf__plug_revoke_tickets(dm_in const char *pcID)
{
  uint32 uI = 0u;
  for (uI = 0u; uI < BF_PLUGIN_TICKET_MAX; uI++)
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
  for (uI = 0u; uI < BF_PLUGIN_TICKET_MAX; uI++)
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
  bf__plug_hex(au8R, sizeof(au8R), pstT->acTicket);
  dm_crypto_zero(au8R, sizeof(au8R));
  bf_str_copy(pstT->acPluginID, sizeof(pstT->acPluginID), pcID);
  pstT->i64ExpireMs = i64Now + BF_PLUGIN_TICKET_TTL_MS;
  pstT->bUsed = DM_TRUE;
  bf_str_copy(acOut, 33u, pstT->acTicket);
  return DM_OK;
}

static void bf__plug_parse_arrays(dm_in const dm_json_val_t *pstR, dm_io bf__plug_slot_st *pstS)
{
  char acPtr[48];
  bf_jbuf_st stP;
  uint32 uI = 0u;
  bf__jbuf_init(&stP, 64u);
  bf__jbuf_append(&stP, "[");
  for (uI = 0u; uI < 16u; uI++)
  {
    const char *pcV = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/permissions/%u", (unsigned)uI);
    pcV = dm_json_str(pstR, acPtr, NULL);
    if (NULL == pcV)
      break;
    if (uI > 0u)
      bf__jbuf_append(&stP, ",");
    bf__jbuf_append_jstr(&stP, pcV);
  }
  bf__jbuf_append(&stP, "]");
  bf_str_copy(pstS->acPermsJson, sizeof(pstS->acPermsJson), (NULL != stP.pcBuf) ? stP.pcBuf : "[]");
  bf__jbuf_fini(&stP);
  for (pstS->u32ArgCnt = 0u, uI = 0u; uI < BF_PLUGIN_ARGS_MAX; uI++)
  {
    const char *pcA = NULL;
    (void)snprintf(acPtr, sizeof(acPtr), "/runtime/args/%u", (unsigned)uI);
    pcA = dm_json_str(pstR, acPtr, NULL);
    if (NULL == pcA)
    {
      (void)snprintf(acPtr, sizeof(acPtr), "/loopbackArgs/%u", (unsigned)uI);
      pcA = dm_json_str(pstR, acPtr, NULL);
    }
    if (NULL == pcA)
      break;
    bf_str_copy(pstS->aacArgs[pstS->u32ArgCnt++], sizeof(pstS->aacArgs[0]), pcA);
  }
}

static bool_t bf__plug_seen_has(dm_in const bf__plug_seen_st *pstSeen, dm_in const char *pcID)
{
  uint32 uI = 0u;
  for (uI = 0u; (NULL != pstSeen) && (uI < pstSeen->u32Count); uI++)
    if (0 == strcmp(pstSeen->aacIDs[uI], pcID))
      return DM_TRUE;
  return DM_FALSE;
}

static void bf__plug_seen_add(dm_io bf__plug_seen_st *pstSeen, dm_in const char *pcID)
{
  if ((NULL != pstSeen) && (pstSeen->u32Count < BF_PLUGIN_MAX) && !bf__plug_seen_has(pstSeen, pcID))
    bf_str_copy(pstSeen->aacIDs[pstSeen->u32Count++], sizeof(pstSeen->aacIDs[0]), pcID);
}

static void bf__plug_load_dir(dm_in const char *pcDir, dm_in bool_t bBuiltin,
                              dm_in const dm_json_val_t *pstCfg, dm_io bf__plug_seen_st *pstSeen)
{
  char acP[640], acEnPtr[96], *pcRaw = NULL;
  size_t uLen = 0u;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  const char *pcID = NULL, *pcMode = NULL, *pcEntry = NULL, *pcCsp = NULL, *pcCwd = NULL;
  const char *pcEp = NULL;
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
  pstDoc = dm_json_read(pcRaw, uLen, 128u * 1024u, &iErr);
  dm_free(pcRaw);
  if (NULL == pstDoc)
    return;
  pstR = dm_json_doc_root(pstDoc);
  pcID = dm_json_str(pstR, "/id", "");
  pcMode = dm_json_str(pstR, "/mode", "static");
  pcEntry = dm_json_str(pstR, "/entry", "index.html");
  pcCsp = dm_json_str(pstR, "/csp", "");
  pcCwd = dm_json_str(pstR, "/runtime/cwd", ".");
  if (!bf__plug_id_ok(pcID) || !dm_json_bool(pstR, "/trusted", bBuiltin) ||
      (NULL != strstr(pcCsp, "unsafe-eval")) || (NULL != strstr(pcCsp, "http://*")) ||
      (NULL != strstr(pcCsp, "https://*")) || (NULL != strstr(pcCsp, "default-src *")) ||
      (NULL != strstr(pcCsp, "script-src *")) || (NULL != strchr(pcCsp, '\r')) ||
      (NULL != strchr(pcCsp, '\n')) || bf__plug_bad_path(pcCwd) ||
      ((0 != strcmp(pcMode, "static")) && (0 != strcmp(pcMode, "loopback"))) ||
      ((0 == strcmp(pcMode, "static")) &&
       (bf__plug_bad_path(pcEntry) || ('/' == pcEntry[0]) || (NULL != strstr(pcEntry, "://")))))
  {
    dm_json_doc_free(pstDoc);
    return;
  }
  if (bf__plug_seen_has(pstSeen, pcID))
  {
    dm_json_doc_free(pstDoc);
    return;
  }
  pstS = bf__plug_find(pcID);
  if ((NULL != pstS) && (DM_TRUE == pstS->bBuiltin) && (DM_FALSE == bBuiltin))
  {
    bf__plug_seen_add(pstSeen, pcID);
    dm_json_doc_free(pstDoc);
    return;
  }
  if ((NULL != pstS) &&
      (bf__plug_alive(pstS) || (DM_TRUE == pstS->bLaunching) || (pstS->u16Port > 0u)))
  {
    bf__plug_seen_add(pstSeen, pcID);
    dm_json_doc_free(pstDoc);
    return;
  }
  for (uI = 0u; (NULL == pstS) && (uI < BF_PLUGIN_MAX); uI++)
    if (DM_FALSE == g_stPlug.astSlots[uI].bUsed)
    {
      pstS = &g_stPlug.astSlots[uI];
      memset(pstS, 0, sizeof(*pstS));
      pstS->bUsed = bNew = DM_TRUE;
    }
  if (NULL == pstS)
  {
    dm_json_doc_free(pstDoc);
    return;
  }
  i64Port = dm_json_int(pstR, "/loopbackPort", 0);
  if (i64Port <= 0)
  {
    pcEp = strstr(pcEntry, "127.0.0.1:");
    if (NULL == pcEp)
      pcEp = strstr(pcEntry, "localhost:");
    if (NULL != pcEp)
      i64Port = strtol(pcEp + 10, NULL, 10);
  }
  pstS->u16FixedPort = ((i64Port > 0) && (i64Port <= 65535)) ? (uint16)i64Port : 0u;
  bf_str_copy(pstS->acPortMode, sizeof(pstS->acPortMode),
              dm_json_str(pstR, "/portMode", "dynamic"));
  if ((0 == strcmp(pstS->acPortMode, "fixed")) && bf__plug_port_reserved(pstS->u16FixedPort, pstS))
  {
    if (DM_TRUE == bNew)
      pstS->bUsed = DM_FALSE;
    dm_json_doc_free(pstDoc);
    return;
  }
  bf__plug_seen_add(pstSeen, pcID);
  pstS->bBuiltin = bBuiltin;
  pstS->bTrusted = DM_TRUE;
  pstS->bDefaultEnabled = dm_json_bool(pstR, "/enabled", DM_TRUE);
  pstS->bEnabled = pstS->bDefaultEnabled;
  if (NULL != pstCfg)
  {
    (void)snprintf(acEnPtr, sizeof(acEnPtr), "/enabled/%s", pcID);
    if (bf__json_has_bool(pstCfg, acEnPtr))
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
  if ('\0' != g_stLocalRpc.acDataDir[0])
  {
    (void)snprintf(acDir, sizeof(acDir), "%s/plugin-config.json", g_stLocalRpc.acDataDir);
    if ((DM_OK == dm_fs_read_file(acDir, 65536u, &pcRaw, &uLen)) && (NULL != pcRaw))
    {
      pstDoc = dm_json_read(pcRaw, uLen, 65536u, &iErr);
      dm_free(pcRaw);
      pstCfg = (NULL != pstDoc) ? dm_json_doc_root(pstDoc) : NULL;
    }
  }
  uSz = sizeof(acEnv);
  if ((0 == dm_os_getenv("BOTFLOW_PLUGIN_DIRS", acEnv, &uSz)) && ('\0' != acEnv[0]))
  {
    char *pcC = acEnv;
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
      bf__plug_scan_root(pcC, DM_TRUE, pstCfg, &stSeen);
      *pcS = cSav;
      pcC = ('\0' != cSav) ? (pcS + 1) : pcS;
    }
  }
  uSz = sizeof(acEnv);
  if ((0 == dm_os_getenv("BOTFLOW_RESOURCES_DIR", acEnv, &uSz)) && ('\0' != acEnv[0]))
  {
    (void)snprintf(acDir, sizeof(acDir), "%s/plugins", acEnv);
    bf__plug_scan_root(acDir, DM_TRUE, pstCfg, &stSeen);
  }
  uSz = sizeof(acExe);
  if ((0 == dm_exepath(acExe, &uSz)) && ('\0' != acExe[0]))
  {
    char *pcS = strrchr(acExe, '/'), *pcB = strrchr(acExe, '\\');
    if ((NULL != pcB) && ((NULL == pcS) || (pcB > pcS)))
      pcS = pcB;
    for (uI = 0u; (NULL != pcS) && (uI < 3u); uI++)
    {
      *pcS = '\0';
      (void)snprintf(acDir, sizeof(acDir), "%s/%s", acExe, s_apcExeRel[uI]);
      bf__plug_scan_root(acDir, DM_TRUE, pstCfg, &stSeen);
    }
  }
  if ('\0' != g_stLocalRpc.acDataDir[0])
  {
    (void)snprintf(acDir, sizeof(acDir), "%s/plugins", g_stLocalRpc.acDataDir);
    bf__plug_scan_root(acDir, DM_FALSE, pstCfg, &stSeen);
  }
  if (NULL != pstDoc)
    dm_json_doc_free(pstDoc);
  g_stPlug.bDiscovered = DM_TRUE;
}

static int bf__plug_save_config(void)
{
  char acPath[600];
  bf_jbuf_st stB;
  uint32 uI = 0u;
  bool_t bFirst = DM_TRUE;
  int iRc = DM_OK;
  if ('\0' == g_stLocalRpc.acDataDir[0])
    return DM_OK;
  (void)dm_fs_mkdir_p(g_stLocalRpc.acDataDir, 0700);
  (void)snprintf(acPath, sizeof(acPath), "%s/plugin-config.json", g_stLocalRpc.acDataDir);
  bf__jbuf_init(&stB, 256u);
  bf__jbuf_append(&stB, "{\"version\":1,\"enabled\":{");
  for (uI = 0u; uI < BF_PLUGIN_MAX; uI++)
    if (DM_TRUE == g_stPlug.astSlots[uI].bUsed)
    {
      bf__jbuf_kv_bool(&stB, !bFirst, g_stPlug.astSlots[uI].acID, g_stPlug.astSlots[uI].bEnabled);
      bFirst = DM_FALSE;
    }
  bf__jbuf_append(&stB, "}}\n");
  iRc = dm_fs_write_atomic(acPath, stB.pcBuf, stB.uLen, 0600);
  bf__jbuf_fini(&stB);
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
  }
  else
  {
    acOrig[0] = '\0';
    (void)snprintf(acEntry, 352u, "bfplugin://%s/%s", pstS->acID, pstS->acEntry);
  }
}

static void bf__plug_emit_launch(dm_in bf__plug_slot_st *pstS, dm_in bool_t bReused,
                                 dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  char acTik[33], acProxy[160], acEntryP[384], acOrig[64], acEntryU[352];
  bf_jbuf_st stB;
  int iPid = (NULL != pstS->pstProc) ? dm_proc_pid(pstS->pstProc) : 0;
  if (DM_OK != bf__plug_issue_ticket(pstS->acID, acTik))
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_IO, "ticket generation failed");
    return;
  }
  bf__plug_fmt_urls(pstS, pstS->u16Port, acOrig, acEntryU);
  (void)snprintf(acProxy, sizeof(acProxy), "/plugin/%s/%s/", acTik, pstS->acID);
  if (0 == strcmp(pstS->acMode, "loopback"))
    bf_str_copy(acEntryP, sizeof(acEntryP), acProxy);
  else
    (void)snprintf(acEntryP, sizeof(acEntryP), "/plugin/%s/%s/%s", acTik, pstS->acID,
                   pstS->acEntry);
  bf__jbuf_init(&stB, 512u);
  bf__jbuf_append(&stB, "{");
  bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
  bf__jbuf_kv_str(&stB, DM_TRUE, "plugin_id", pstS->acID);
  bf__jbuf_kv_str(&stB, DM_TRUE, "mode", pstS->acMode);
  bf__jbuf_kv_bool(&stB, DM_TRUE, "reused", bReused);
  bf__jbuf_kv_i64(&stB, DM_TRUE, "pid", (int64)iPid);
  bf__jbuf_kv_u64(&stB, DM_TRUE, "port", (uint64)pstS->u16Port);
  bf__jbuf_kv_str(&stB, DM_TRUE, "origin", acOrig);
  bf__jbuf_kv_str(&stB, DM_TRUE, "entryUrl", acEntryU);
  bf__jbuf_kv_str(&stB, DM_TRUE, "proxy_ticket", acTik);
  bf__jbuf_kv_str(&stB, DM_TRUE, "proxy_path", acProxy);
  bf__jbuf_kv_str(&stB, DM_TRUE, "proxy_entry_path", acEntryP);
  bf__jbuf_append(&stB, "}");
  bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
  dm_crypto_zero(acTik, sizeof(acTik));
}

static void bf__plug_poll_sync(void);

static void bf__plug_finish_waiters(dm_io bf__plug_slot_st *pstS, dm_in int iRc,
                                    dm_in const char *pcErr, dm_in bool_t bReused)
{
  uint32 uI = 0u, uCnt = pstS->u32WaiterCnt;
  bf__plug_waiter_st astW[BF_PLUGIN_WAITERS_MAX];
  memcpy(astW, pstS->astWaiters, (size_t)uCnt * sizeof(astW[0]));
  pstS->u32WaiterCnt = 0u;
  pstS->bLaunching = DM_FALSE;
  bf__plug_poll_sync();
  for (uI = 0u; uI < uCnt; uI++)
  {
    if (DM_OK == iRc)
      bf__plug_emit_launch(pstS, bReused, astW[uI].pfDone, astW[uI].pvUser);
    else
      bf__rpc_emit_err(astW[uI].pfDone, astW[uI].pvUser, iRc, pcErr);
  }
}

static void bf__plug_free_h(dm_io dm_handle_st *pstH)
{
  dm_free_tag(pstH);
}

static void bf__plug_on_exit(dm_in int iCode, dm_in int iSig, dm_io void *pvUser)
{
  bf__plug_slot_st *pstS = (bf__plug_slot_st *)pvUser;
  bool_t bLaunching = DM_FALSE;
  if ((NULL == pstS) || (DM_FALSE == g_stPlug.bInited))
    return;
  bLaunching = pstS->bLaunching;
  BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PLUGIN_PROC_EXIT", .i32Rc = DM_IO}),
              "plugin=%s code=%d sig=%d launching=%d", pstS->acID, iCode, iSig, bLaunching ? 1 : 0);
  dm_crypto_zero(pstS->acDaoToken, sizeof(pstS->acDaoToken));
  pstS->u16Port = 0u;
  if (DM_TRUE == bLaunching)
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
  if ((NULL == pstS) || (DM_FALSE == g_stPlug.bInited))
    return;
  pstS->bProbeInFlight = DM_FALSE;
  if ((DM_FALSE == pstS->bEnabled) || (DM_FALSE == pstS->bLaunching))
    return;
  if (0 == iSt)
  {
    pstS->u16Port = u16Port;
    bf__plug_refresh_dao_token(pstS);
    bf__plug_finish_waiters(pstS, DM_OK, NULL, bExt);
    return;
  }
  if (DM_TRUE == bExt)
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
  if ((DM_TRUE == pstS->bProbeInFlight) || (0u == u16Port))
    return DM_FALSE;
  pstP = (bf__plug_probe_ctx_st *)dm_calloc_tag(1u, sizeof(*pstP), BF_RPC_MEM_TAG);
  if (NULL == pstP)
    return DM_FALSE;
  pstP->pstSlot = pstS;
  pstP->u16Port = u16Port;
  pstP->bExt = bExt;
  if (0 != dm_tcp_init(dm_default_loop(), &pstP->stTcp))
  {
    dm_free_tag(pstP);
    return DM_FALSE;
  }
  (void)dm_ip4_addr("127.0.0.1", (int)u16Port, &stA);
  pstS->bProbeInFlight = DM_TRUE;
  if (0 !=
      dm_tcp_connect(&pstP->stConn, &pstP->stTcp, (const struct sockaddr *)&stA, bf__plug_probe_cb))
  {
    pstS->bProbeInFlight = DM_FALSE;
    dm_close((dm_handle_st *)&pstP->stTcp, bf__plug_free_h);
    return DM_FALSE;
  }
  return DM_TRUE;
}

static bool_t bf__plug_has_launching(void)
{
  uint32 uI = 0u;
  for (uI = 0u; uI < BF_PLUGIN_MAX; uI++)
  {
    const bf__plug_slot_st *pstS = &g_stPlug.astSlots[uI];
    if ((DM_TRUE == pstS->bUsed) && (DM_TRUE == pstS->bLaunching))
      return DM_TRUE;
  }
  return DM_FALSE;
}

static void bf__plug_on_sched_tick(dm_in const bf_sched_fire_ctx_st *pstCtx, dm_io void *pvUser)
{
  uint32 uI = 0u;
  (void)pstCtx;
  (void)pvUser;
  if (DM_FALSE == g_stPlug.bInited)
  {
    bf__plug_poll_sync();
    return;
  }
  for (uI = 0u; uI < BF_PLUGIN_MAX; uI++)
  {
    bf__plug_slot_st *pstS = &g_stPlug.astSlots[uI];
    if ((DM_FALSE == pstS->bUsed) || (DM_FALSE == pstS->bLaunching))
      continue;
    if ((NULL != pstS->pstProc) && !bf__plug_alive(pstS))
    {
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PLUGIN_PROC_EXIT", .i32Rc = DM_IO}),
                  "plugin=%s stage=startup", pstS->acID);
      bf__plug_finish_waiters(pstS, DM_IO, "plugin exited during startup", DM_FALSE);
    }
    else if (++pstS->u32PollTicks > BF_PLUGIN_POLL_MAX)
    {
      BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PLUGIN_READY_TIMEOUT", .i32Rc = DM_TIMEOUT}),
                  "plugin=%s port=%u ticks=%u", pstS->acID, (unsigned)pstS->u16Port,
                  (unsigned)pstS->u32PollTicks);
      bf__plug_finish_waiters(pstS, DM_TIMEOUT, "plugin readiness probe timeout", DM_FALSE);
    }
    else
      (void)bf__plug_start_probe(pstS, pstS->u16Port, DM_FALSE);
  }
  bf__plug_poll_sync();
}

static void bf__plug_poll_sync(void)
{
  if ((DM_FALSE == g_stPlug.bInited) || (DM_FALSE == bf__plug_has_launching()))
  {
    if (DM_TRUE == g_stPlug.bPollArmed)
    {
      g_stPlug.bPollArmed = DM_FALSE;
      (void)sched_cancel_key("rpc.plugin.poll");
    }
    return;
  }
  if (DM_TRUE == g_stPlug.bPollArmed)
    return;
  {
    bf_sched_job_req_st stReq;
    memset(&stReq, 0, sizeof(stReq));
    stReq.pcKey = "rpc.plugin.poll";
    stReq.eScope = BF_SCHED_SCOPE_LOCAL_ONLY;
    stReq.u32DelayMs = BF_PLUGIN_POLL_MS;
    stReq.u32RepeatMs = BF_PLUGIN_POLL_MS;
    stReq.pfCb = bf__plug_on_sched_tick;
    if (DM_OK == sched_schedule(&stReq, NULL))
      g_stPlug.bPollArmed = DM_TRUE;
  }
}

static uint16 bf__plug_alloc_port(void)
{
  uint32 uI = 0u;
  for (uI = 0u; uI < 8u; uI++)
  {
    dm_tcp_st *pstT = (dm_tcp_st *)dm_calloc_tag(1u, sizeof(*pstT), BF_RPC_MEM_TAG);
    struct sockaddr_in stB;
    struct sockaddr_storage stG;
    int iGL = (int)sizeof(stG);
    uint16 u16P = 0u;
    if ((NULL == pstT) || (0 != dm_tcp_init(dm_default_loop(), pstT)))
    {
      if (NULL != pstT)
        dm_free_tag(pstT);
      return 0u;
    }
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

bool_t bf__rpc_plugin_resolve_exe(dm_in const char *pcCmd, dm_out char *pcOut, dm_in size_t uCap)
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
        if (bf__plug_exists(acTry))
        {
          bf_str_copy(pcOut, uCap, acTry);
          return DM_TRUE;
        }
      }
  }
  return catalog_find_bin_in_path(pcCmd, pcOut, uCap);
}

static char *bf__plug_getenv_alloc(dm_in const char *pcKey)
{
  size_t uCap = 512u, uSz = uCap;
  char *pcBuf = (char *)dm_malloc_tag(uCap, BF_RPC_MEM_TAG);
  int iRc = 0;

  if (NULL == pcBuf)
    return NULL;
  iRc = dm_os_getenv(pcKey, pcBuf, &uSz);
  if ((0 != iRc) && (uSz > uCap) && (uSz <= BF_PLUGIN_ENV_VAL_MAX))
  {
    char *pcBig = (char *)dm_realloc_tag(pcBuf, uSz);
    if (NULL == pcBig)
    {
      dm_free_tag(pcBuf);
      return NULL;
    }
    pcBuf = pcBig;
    uCap = uSz;
    iRc = dm_os_getenv(pcKey, pcBuf, &uSz);
  }
  if ((0 != iRc) || ('\0' == pcBuf[0]))
  {
    dm_free_tag(pcBuf);
    return NULL;
  }
  return pcBuf;
}

static bool_t bf__plug_env_push(dm_io bf__rpc_plugin_env_st *pstOut, dm_in const char *pcKey,
                                dm_in const char *pcVal)
{
  size_t uKL = strlen(pcKey), uVL = strlen(pcVal);
  char *pcEnt = NULL;

  if ((pstOut->u32Count + 1u) >= BF_PLUGIN_ENV_MAX)
    return DM_FALSE;
  pcEnt = (char *)dm_malloc_tag(uKL + uVL + 2u, BF_RPC_MEM_TAG);
  if (NULL == pcEnt)
    return DM_FALSE;
  memcpy(pcEnt, pcKey, uKL);
  pcEnt[uKL] = '=';
  memcpy(pcEnt + uKL + 1u, pcVal, uVL + 1u);
  pstOut->apcEntries[pstOut->u32Count++] = pcEnt;
  pstOut->apcEntries[pstOut->u32Count] = NULL;
  return DM_TRUE;
}

void bf__rpc_plugin_free_env(dm_io bf__rpc_plugin_env_st *pstEnv)
{
  uint32 uI = 0u;
  if (NULL == pstEnv)
    return;
  for (uI = 0u; uI < pstEnv->u32Count; uI++)
  {
    if (NULL != pstEnv->apcEntries[uI])
    {
      dm_crypto_zero(pstEnv->apcEntries[uI], strlen(pstEnv->apcEntries[uI]));
      dm_free_tag(pstEnv->apcEntries[uI]);
      pstEnv->apcEntries[uI] = NULL;
    }
  }
  memset(pstEnv, 0, sizeof(*pstEnv));
}

int bf__rpc_plugin_build_env(dm_in uint16 u16Port, dm_out bf__rpc_plugin_env_st *pstOut)
{
  static const char *const s_apcEnvK[] = {
      "HOME",   "USERPROFILE", "LOCALAPPDATA", "APPDATA", "SystemRoot", "COMSPEC",  "PATH",
      "TMPDIR", "TEMP",        "TMP",          "USER",    "LANG",       "DAO_ROOT",
  };
  char acPort[16], acHex[65];
  uint8 au8R[32];
  uint32 uI = 0u;
  bool_t bDaoRoot = DM_FALSE, bSysRoot = DM_FALSE;

  if (NULL == pstOut)
    return DM_INVALID;
  memset(pstOut, 0, sizeof(*pstOut));
  for (uI = 0u; uI < 13u; uI++)
  {
    char *pcVal = bf__plug_getenv_alloc(s_apcEnvK[uI]);
    if (NULL != pcVal)
    {
      bool_t bOk = bf__plug_env_push(pstOut, s_apcEnvK[uI], pcVal);
      dm_free_tag(pcVal);
      if (!bOk)
      {
        bf__rpc_plugin_free_env(pstOut);
        return DM_ALLOC;
      }
      bDaoRoot = bDaoRoot || (0 == strcmp(s_apcEnvK[uI], "DAO_ROOT"));
      bSysRoot = bSysRoot || (0 == strcmp(s_apcEnvK[uI], "SystemRoot"));
    }
  }
  if (DM_FALSE == bSysRoot)
  {
    char *pcVal = bf__plug_getenv_alloc("SYSTEMROOT");
    if (NULL != pcVal)
    {
      bool_t bOk = bf__plug_env_push(pstOut, "SystemRoot", pcVal);
      dm_free_tag(pcVal);
      if (!bOk)
      {
        bf__rpc_plugin_free_env(pstOut);
        return DM_ALLOC;
      }
    }
  }
  if (DM_FALSE == bDaoRoot)
  {
    char acH[384], acDao[448];
    size_t uSz = sizeof(acH);
    if (0 == dm_os_homedir(acH, &uSz))
    {
      (void)snprintf(acDao, sizeof(acDao), "%s/.dao-local/root", acH);
      if (!bf__plug_env_push(pstOut, "DAO_ROOT", acDao))
      {
        bf__rpc_plugin_free_env(pstOut);
        return DM_ALLOC;
      }
    }
  }
  (void)snprintf(acPort, sizeof(acPort), "%u", (unsigned)u16Port);
  if (!bf__plug_env_push(pstOut, "BOTFLOW_PLUGIN_BIND", "127.0.0.1") ||
      !bf__plug_env_push(pstOut, "BOTFLOW_PLUGIN_PORT", acPort))
  {
    bf__rpc_plugin_free_env(pstOut);
    return DM_ALLOC;
  }
  if (DM_OK == dm_crypto_random(au8R, sizeof(au8R)))
  {
    bool_t bOk = DM_FALSE;
    bf__plug_hex(au8R, sizeof(au8R), acHex);
    dm_crypto_zero(au8R, sizeof(au8R));
    bOk = bf__plug_env_push(pstOut, "BOTFLOW_PLUGIN_AUTH_TOKEN", acHex);
    dm_crypto_zero(acHex, sizeof(acHex));
    if (!bOk)
    {
      bf__rpc_plugin_free_env(pstOut);
      return DM_ALLOC;
    }
  }
  return DM_OK;
}

static int bf__plug_spawn(dm_io bf__plug_slot_st *pstS)
{
  char acExe[512], acCwd[784], aacArgs[BF_PLUGIN_ARGS_MAX][160];
  const char *apcArgs[BF_PLUGIN_ARGS_MAX + 1u], *apcEnv[BF_PLUGIN_ENV_MAX];
  bf__rpc_plugin_env_st stEnv;
  uint32 uI = 0u;
  dm_proc_opt_st stOpt;
  int iRc = DM_OK;

  if ('\0' == pstS->acCmd[0])
    return DM_NOT_FOUND;
  pstS->u16Port = ((0 == strcmp(pstS->acPortMode, "fixed")) && (pstS->u16FixedPort > 0u))
                      ? pstS->u16FixedPort
                      : bf__plug_alloc_port();
  if (0u == pstS->u16Port)
    return DM_BUSY;
  if (!bf__rpc_plugin_resolve_exe(pstS->acCmd, acExe, sizeof(acExe)))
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
  apcArgs[pstS->u32ArgCnt] = NULL;
  iRc = bf__rpc_plugin_build_env(pstS->u16Port, &stEnv);
  if (DM_OK != iRc)
  {
    pstS->u16Port = 0u;
    return iRc;
  }
  for (uI = 0u; uI < stEnv.u32Count; uI++)
    apcEnv[uI] = stEnv.apcEntries[uI];
  apcEnv[stEnv.u32Count] = NULL;
  (void)snprintf(acCwd, sizeof(acCwd), "%s/%s", pstS->acRootDir,
                 ('\0' != pstS->acCwd[0]) ? pstS->acCwd : ".");
  memset(&stOpt, 0, sizeof(stOpt));
  stOpt.pcExe = acExe;
  stOpt.ppcArgs = apcArgs;
  stOpt.ppcEnv = apcEnv;
  stOpt.pcCwd = acCwd;
  stOpt.bHideWindow = stOpt.bMergeStderr = DM_TRUE;
  if (NULL != pstS->pstProc)
  {
    (void)dm_proc_stop(pstS->pstProc, 500u);
    dm_proc_free(pstS->pstProc);
    pstS->pstProc = NULL;
  }
  iRc = dm_proc_spawn(&stOpt, NULL, bf__plug_on_exit, pstS, &pstS->pstProc);
  bf__rpc_plugin_free_env(&stEnv);
  if (DM_OK != iRc)
  {
    BF_DFX_WARN((&(bf_dfx_ctx_st){.pcOp = "PLUGIN_SPAWN_FAIL", .i32Rc = iRc}), "plugin=%s",
                pstS->acID);
    pstS->u16Port = 0u;
    return iRc;
  }
  pstS->u32PollTicks = 0u;
  bf__plug_poll_sync();
  return DM_OK;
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
  bf__jbuf_append(pstB, (DM_TRUE == bComma) ? ",{" : "{");
  bf__jbuf_kv_str(pstB, DM_FALSE, "id", pstS->acID);
  bf__jbuf_kv_str(pstB, DM_TRUE, "name", pstS->acName);
  bf__jbuf_kv_str(pstB, DM_TRUE, "version", pstS->acVersion);
  bf__jbuf_kv_str(pstB, DM_TRUE, "description", pstS->acDesc);
  bf__jbuf_kv_str(pstB, DM_TRUE, "entry", pstS->acEntry);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "trusted", pstS->bTrusted);
  bf__jbuf_kv_str(pstB, DM_TRUE, "mode", pstS->acMode);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "hasCommand", ('\0' != pstS->acCmd[0]));
  bf__jbuf_kv_str(pstB, DM_TRUE, "origin", acOrig);
  bf__jbuf_kv_str(pstB, DM_TRUE, "entryUrl", acEntryU);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "enabled", pstS->bEnabled);
  bf__jbuf_kv_str(pstB, DM_TRUE, "healthPath", pstS->acHealthPath);
  bf__jbuf_kv_str(pstB, DM_TRUE, "portMode", pstS->acPortMode);
  bf__jbuf_kv_str(pstB, DM_TRUE, "icon", pstS->acIcon);
  bf__jbuf_kv_raw(pstB, DM_TRUE, "permissions", pstS->acPermsJson);
  bf__jbuf_kv_u64(pstB, DM_TRUE, "loopbackPort", (uint64)pstS->u16Port);
  bf__jbuf_kv_bool(pstB, DM_TRUE, "running", bRun);
  bf__jbuf_kv_str(pstB, DM_TRUE, "proxyBasePath", acProxyB);
  bf__jbuf_append(pstB, "}");
}

void bf__rpc_plugin_init(void)
{
  memset(&g_stPlug, 0, sizeof(g_stPlug));
  g_stPlug.bInited = DM_TRUE;
}

void bf__rpc_plugin_fini(void)
{
  uint32 uI = 0u;
  bf__rpc_plugin_http_fini();
  if (DM_FALSE == g_stPlug.bInited)
    return;
  g_stPlug.bInited = DM_FALSE;
  if (DM_TRUE == g_stPlug.bPollArmed)
  {
    g_stPlug.bPollArmed = DM_FALSE;
    (void)sched_cancel_key("rpc.plugin.poll");
  }
  for (uI = 0u; uI < BF_PLUGIN_MAX; uI++)
  {
    bf__plug_slot_st *pstS = &g_stPlug.astSlots[uI];
    if (DM_FALSE == pstS->bUsed)
      continue;
    if ((DM_TRUE == pstS->bLaunching) || (pstS->u32WaiterCnt > 0u))
      bf__plug_finish_waiters(pstS, DM_IO, "plugin manager shutting down", DM_FALSE);
    if (NULL != pstS->pstProc)
    {
      (void)dm_proc_stop(pstS->pstProc, 1000u);
      dm_proc_free(pstS->pstProc);
      pstS->pstProc = NULL;
    }
    dm_crypto_zero(pstS->acDaoToken, sizeof(pstS->acDaoToken));
  }
  bf__plug_revoke_tickets(NULL);
  memset(&g_stPlug, 0, sizeof(g_stPlug));
}

bool_t bf__rpc_plugin_resolve_direct(dm_in const char *pcID,
                                     dm_out bf__rpc_plugin_proxy_target_st *pstOut)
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
  bf_str_copy(pstOut->acPluginID, sizeof(pstOut->acPluginID), pstS->acID);
  bf_str_copy(pstOut->acMode, sizeof(pstOut->acMode), pstS->acMode);
  bf_str_copy(pstOut->acRootDir, sizeof(pstOut->acRootDir), pstS->acRootDir);
  bf_str_copy(pstOut->acEntry, sizeof(pstOut->acEntry), pstS->acEntry);
  pstOut->u16Port = pstS->u16Port;
  bf_str_copy(pstOut->acDaoToken, sizeof(pstOut->acDaoToken), pstS->acDaoToken);
  return DM_TRUE;
}

bool_t bf__rpc_plugin_resolve_ticket(dm_in const char *pcTik, dm_in const char *pcID,
                                     dm_out bf__rpc_plugin_proxy_target_st *pstOut)
{
  int64 i64Now = bf_now_utc_ms();
  uint32 uI = 0u;
  if ((NULL == pcTik) || (32u != strlen(pcTik)) || (NULL == pcID) || (NULL == pstOut))
    return DM_FALSE;
  for (uI = 0u; uI < BF_PLUGIN_TICKET_MAX; uI++)
  {
    bf__plug_ticket_st *pstT = &g_stPlug.astTickets[uI];
    if (pstT->bUsed && (pstT->i64ExpireMs > i64Now) &&
        dm_crypto_const_eq(pstT->acTicket, pcTik, 32u) && (0 == strcmp(pstT->acPluginID, pcID)))
    {
      pstT->i64ExpireMs = i64Now + BF_PLUGIN_TICKET_TTL_MS;
      return bf__rpc_plugin_resolve_direct(pcID, pstOut);
    }
  }
  return DM_FALSE;
}

int bf__rpc_dispatch_plugin(dm_in uint32 u32Role, dm_in uint8 u8Flags, dm_in uint32 u32LinkID,
                            dm_in const char *pcReqJson, dm_in size_t uReqLen,
                            dm_in bf_api_rpc_done_cb pfDone, dm_io void *pvUser)
{
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstR = NULL;
  bf__plug_slot_st *pstS = NULL;
  int iErr = DM_OK;
  (void)u32Role;
  (void)u8Flags;
  pstDoc = bf__rpc_parse_json(pcReqJson, uReqLen, &iErr);
  if (NULL == pstDoc)
  {
    bf__rpc_emit_err(pfDone, pvUser, iErr, "invalid json");
    return iErr;
  }
  pstR = dm_json_doc_root(pstDoc);
  if (BF_RPC_TOOL_PLUGIN_LIST == u32LinkID)
  {
    bf_jbuf_st stB;
    uint32 uI = 0u;
    bool_t bFirst = DM_TRUE;
    if (!g_stPlug.bDiscovered || dm_json_bool(pstR, "/refresh", DM_FALSE))
      bf__plug_discover();
    bf__jbuf_init(&stB, 1024u);
    bf__jbuf_append(&stB, "{\"plugins\":[");
    for (uI = 0u; uI < BF_PLUGIN_MAX; uI++)
      if (g_stPlug.astSlots[uI].bUsed)
      {
        bf__plug_append_item(&stB, &g_stPlug.astSlots[uI], !bFirst);
        bFirst = DM_FALSE;
      }
    bf__jbuf_append(&stB, "]}");
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  if (!g_stPlug.bDiscovered)
    bf__plug_discover();
  pstS = bf__plug_find(dm_json_str(pstR, "/plugin_id", dm_json_str(pstR, "/id", "")));
  if (NULL == pstS)
  {
    dm_json_doc_free(pstDoc);
    bf__rpc_emit_err(pfDone, pvUser, DM_NOT_FOUND, "plugin not found");
    return DM_NOT_FOUND;
  }
  if (BF_RPC_TOOL_PLUGIN_ENABLE == u32LinkID)
  {
    bf_jbuf_st stB;
    pstS->bEnabled = dm_json_bool(pstR, "/enabled", DM_TRUE);
    BF_DFX_INFO((&(bf_dfx_ctx_st){.pcOp = "PLUGIN_ENABLE_CHANGE", .i32Rc = DM_OK}),
                "plugin=%s enabled=%d", pstS->acID, pstS->bEnabled ? 1 : 0);
    if (!pstS->bEnabled)
    {
      if ((DM_TRUE == pstS->bLaunching) || (pstS->u32WaiterCnt > 0u))
        bf__plug_finish_waiters(pstS, DM_PERM, "plugin disabled", DM_FALSE);
      if (NULL != pstS->pstProc)
      {
        (void)dm_proc_stop(pstS->pstProc, 2000u);
        dm_proc_free(pstS->pstProc);
        pstS->pstProc = NULL;
      }
      pstS->u16Port = 0u;
      dm_crypto_zero(pstS->acDaoToken, sizeof(pstS->acDaoToken));
      bf__plug_revoke_tickets(pstS->acID);
    }
    iErr = bf__plug_save_config();
    dm_json_doc_free(pstDoc);
    if (DM_OK != iErr)
    {
      bf__rpc_emit_err(pfDone, pvUser, iErr, "save plugin-config failed");
      return iErr;
    }
    bf__jbuf_init(&stB, 128u);
    bf__jbuf_append(&stB, "{");
    bf__jbuf_kv_bool(&stB, DM_FALSE, "ok", DM_TRUE);
    bf__jbuf_kv_str(&stB, DM_TRUE, "plugin_id", pstS->acID);
    bf__jbuf_kv_bool(&stB, DM_TRUE, "enabled", pstS->bEnabled);
    bf__jbuf_append(&stB, "}");
    bf__rpc_emit_jbuf(pfDone, pvUser, DM_OK, &stB);
    return DM_OK;
  }
  dm_json_doc_free(pstDoc);
  if (!pstS->bEnabled)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_PERM, "plugin is disabled");
    return DM_PERM;
  }
  if (0 == strcmp(pstS->acMode, "static"))
  {
    bf__plug_emit_launch(pstS, DM_TRUE, pfDone, pvUser);
    return DM_OK;
  }
  if (bf__plug_alive(pstS) && (pstS->u16Port > 0u))
  {
    bf__plug_refresh_dao_token(pstS);
    bf__plug_emit_launch(pstS, DM_TRUE, pfDone, pvUser);
    return DM_OK;
  }
  if (pstS->u32WaiterCnt >= BF_PLUGIN_WAITERS_MAX)
  {
    bf__rpc_emit_err(pfDone, pvUser, DM_BUSY, "too many concurrent launches");
    return DM_BUSY;
  }
  pstS->astWaiters[pstS->u32WaiterCnt].pfDone = pfDone;
  pstS->astWaiters[pstS->u32WaiterCnt++].pvUser = pvUser;
  if (pstS->bLaunching)
    return DM_OK;
  pstS->bLaunching = DM_TRUE;
  if ((0 == strcmp(pstS->acPortMode, "fixed")) && (pstS->u16FixedPort > 0u) &&
      bf__plug_start_probe(pstS, pstS->u16FixedPort, DM_TRUE))
    return DM_OK;
  iErr = bf__plug_spawn(pstS);
  if (DM_OK != iErr)
    bf__plug_finish_waiters(pstS, iErr, "failed to launch plugin", DM_FALSE);
  return iErr;
}
