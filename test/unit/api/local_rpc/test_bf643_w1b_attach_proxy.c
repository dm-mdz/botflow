/**
 ******************************************************************************
 * @file    test_bf643_w1b_attach_proxy.c
 * @brief   BF-643-N7 (W1-B) 跨机 5700 tool.attachment.save 单帧与分片 Channel 2 代理单测：
 *          1. 目标解析优先级：/target_device_id -> bot.exec_device_id -> Primary；
 *          2. 单帧快速路径 (<= BF_CHAN_MAX_FRAME_RPC) 经 Channel 2 送达目标主机并返回绝对路径；
 *          3. DM_ROLE_PEER 零环路守卫（不再二次转发）；
 *          4. 2 MiB 大附件自动切片 <= 768 KiB Base64 分片经 Channel 2 传输并在目标主机重组落盘，
 *             校验每帧 < 1 MiB、目标磁盘文件与原始 2 MiB 字节及 SHA-256 完全一致；
 *          5. 目标主机离线直接返回 BF_CLUSTER_E_DEVICE_OFFLINE（绝不静默落 Follower 本地）+ 0
 * 泄漏。
 ******************************************************************************
 */

#include "api/local_rpc/bf_api_local_rpc.h"
#include "api/local_rpc/bf_rpc_gen.h"
#include "api/local_rpc/bf_rpc_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/cluster/bf_biz_cluster.h"
#include "biz/cluster/bf_biz_cluster_priv.h"
#include "biz/tool/bf_biz_tool.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/blob/bf_svc_blob.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sec/bf_svc_sec_ext.h"
#include "svc/sync/bf_svc_sync.h"
#include "svc/sync/bf_svc_sync_priv.h"
#include "svc/sync/bf_wire_gen.h"

#include <dm.h>
#include <dm/crypto.h>
#include <dm/db.h>
#include <dm/frame.h>
#include <dm/fs_util.h>
#include <dm/json.h>
#include <dm/mem.h>
#include <dm/sha256.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define A_CHECK(cond)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

#define A_CHECK_EQ(a, b)                                                                           \
  do                                                                                               \
  {                                                                                                \
    int64 _va = (int64)(a);                                                                        \
    int64 _vb = (int64)(b);                                                                        \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a,      \
                    (long long)_va, #b, (long long)_vb);                                           \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct attach_rpc_cap
{
  bool_t bDone;
  int iRc;
  char acJson[4096];
} attach_rpc_cap_st;

static uint32 g_u32AttachTxCount = 0u;
static uint32 g_u32MaxFrameSeen = 0u;
static char g_acLastTargetPeer[64];

static uint32 a__get_u32_be(dm_in const uint8 au8[4])
{
  return ((uint32)au8[0] << 24u) | ((uint32)au8[1] << 16u) | ((uint32)au8[2] << 8u) |
         (uint32)au8[3];
}

static void a__on_rpc(dm_in int iRc, dm_in const char *pcJson, dm_in size_t uLen, dm_io void *pvU)
{
  attach_rpc_cap_st *pstC = (attach_rpc_cap_st *)pvU;
  size_t uCopy = (uLen < sizeof(pstC->acJson)) ? uLen : (sizeof(pstC->acJson) - 1u);
  pstC->iRc = iRc;
  if ((NULL != pcJson) && (uCopy > 0u))
  {
    memcpy(pstC->acJson, pcJson, uCopy);
  }
  pstC->acJson[uCopy] = '\0';
  pstC->bDone = DM_TRUE;
}

static void a__wait(dm_in const attach_rpc_cap_st *pstC)
{
  int iLim = 0;
  while ((DM_FALSE == pstC->bDone) && (iLim < 4000))
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
    iLim++;
  }
  A_CHECK(DM_TRUE == pstC->bDone);
}

static void a__drain(void)
{
  int iI = 0;
  for (iI = 0; iI < 12; iI++)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
  }
}

static char *a__b64_encode_alloc(dm_in const uint8 *pu8In, dm_in size_t uLen,
                                 dm_out size_t *puOutLen)
{
  static const char s_acTbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t uCap = (((uLen + 2u) / 3u) * 4u) + 1u;
  char *pcOut = (char *)dm_malloc_tag(uCap, DM_MEM_TAG_SCENARIO);
  size_t uI = 0u;
  size_t uO = 0u;

  A_CHECK(NULL != pcOut);
  for (uI = 0u; uI < uLen; uI += 3u)
  {
    uint32 u32A = pu8In[uI];
    uint32 u32B = ((uI + 1u) < uLen) ? pu8In[uI + 1u] : 0u;
    uint32 u32C = ((uI + 2u) < uLen) ? pu8In[uI + 2u] : 0u;
    uint32 u32Tri = (u32A << 16u) | (u32B << 8u) | u32C;
    pcOut[uO++] = s_acTbl[(u32Tri >> 18u) & 0x3Fu];
    pcOut[uO++] = s_acTbl[(u32Tri >> 12u) & 0x3Fu];
    pcOut[uO++] = ((uI + 1u) < uLen) ? s_acTbl[(u32Tri >> 6u) & 0x3Fu] : '=';
    pcOut[uO++] = ((uI + 2u) < uLen) ? s_acTbl[u32Tri & 0x3Fu] : '=';
  }
  pcOut[uO] = '\0';
  if (NULL != puOutLen)
  {
    *puOutLen = uO;
  }
  return pcOut;
}

static int a__mock_peer_tx(dm_in const char *pcPeerID, dm_in uint8 u8ChanID,
                           dm_in const uint8 *pu8Frame, dm_in uint32 u32Len, dm_io void *pvU)
{
  dm_frame_head_st stHead;
  const uint8 *pu8Pay = NULL;
  uint32 u32PayLen = 0u;

  (void)pvU;
  if ((BF_CHAN_ID_RPC != u8ChanID) || (u32Len < DM_FRAME_HEAD))
  {
    return DM_OK;
  }
  memset(&stHead, 0, sizeof(stHead));
  if (DM_OK != dm_frame_get(pu8Frame, &stHead))
  {
    return DM_OK;
  }
  pu8Pay = pu8Frame + DM_FRAME_HEAD;
  u32PayLen = stHead.u32Len;
  if ((u32PayLen < 10u) || ((DM_FRAME_HEAD + u32PayLen) > u32Len))
  {
    return DM_OK;
  }

  if (BF_SYNC_RPC_OP_REQ == stHead.u.stNotify.u16TopicID)
  {
    uint32 u32ReqID = a__get_u32_be(pu8Pay);
    uint32 u32LinkID = a__get_u32_be(pu8Pay + 4u);
    uint32 u32Off = 10u + (uint32)pu8Pay[8] + (uint32)pu8Pay[9];
    A_CHECK(u32Off <= u32PayLen);
    A_CHECK(u32Len <= BF_CHAN_MAX_FRAME_RPC);
    g_u32AttachTxCount++;
    if (u32Len > g_u32MaxFrameSeen)
    {
      g_u32MaxFrameSeen = u32Len;
    }
    bf_str_copy(g_acLastTargetPeer, sizeof(g_acLastTargetPeer), pcPeerID);

    /* Deliver straight into target host handler with DM_ROLE_PEER (verifies 0-loop guard!) */
    bf_api_local_rpc_on_peer_req("dev-follower", u32ReqID, u32LinkID, stHead.u8Flag,
                                 (const char *)(pu8Pay + u32Off), (size_t)(u32PayLen - u32Off),
                                 NULL);
  }
  else if (BF_SYNC_RPC_OP_RESP == stHead.u.stNotify.u16TopicID)
  {
    sync__rpc_on_frame(g_acLastTargetPeer, BF_SYNC_RPC_OP_RESP, 0u, pu8Pay, u32PayLen);
  }
  return DM_OK;
}

typedef struct a_sql_job
{
  const char *pcSql;
  int iPending;
} a_sql_job_st;

static int a__exec_fn(dm_in dm_db_st *pstDb, dm_io void *pvU)
{
  a_sql_job_st *pstJ = (a_sql_job_st *)pvU;
  return dm_db_exec(pstDb, pstJ->pcSql);
}

static void a__exec_done(dm_in int iRc, dm_io void *pvU)
{
  a_sql_job_st *pstJ = (a_sql_job_st *)pvU;
  A_CHECK_EQ(iRc, DM_OK);
  pstJ->iPending--;
}

static void a__exec_sql(dm_in const char *pcSql)
{
  a_sql_job_st stJ = {pcSql, 1};
  A_CHECK_EQ(dm_db_submit(a__exec_fn, a__exec_done, &stJ), DM_OK);
  while (stJ.iPending > 0)
  {
    (void)dm_run(dm_default_loop(), DM_RUN_ONCE);
  }
}

static void a__make_tmpdir(dm_out char *pcOut, dm_in size_t uCap)
{
  char acTmp[256];
  size_t uLen = sizeof(acTmp);
  uint8 au8R[4];

  memset(acTmp, 0, sizeof(acTmp));
  A_CHECK_EQ(dm_os_tmpdir(acTmp, &uLen), 0);
  memset(au8R, 0, sizeof(au8R));
  A_CHECK_EQ(dm_crypto_random(au8R, sizeof(au8R)), DM_OK);
  (void)snprintf(pcOut, uCap, "%s/bf643_att_px_%u_%02x%02x%02x%02x", acTmp,
                 (unsigned)dm_os_getpid(), (unsigned)au8R[0], (unsigned)au8R[1], (unsigned)au8R[2],
                 (unsigned)au8R[3]);
  A_CHECK_EQ(dm_fs_mkdir_p(pcOut, 0700), DM_OK);
}

int main(void)
{
  char acDir[512];
  char acDb[576];
  char acBlobDir[576];
  bf_svc_sync_opt_st stSyncOpt;
  bf_biz_cluster_opt_st stClOpt;
  bf_api_local_rpc_opt_st stRpcOpt;
  bf_biz_tool_opt_st stToolOpt;
  bf_svc_blob_opt_st stBlobOpt;
  attach_rpc_cap_st stCap;
  dm_json_doc_t *pstDoc = NULL;

  a__make_tmpdir(acDir, sizeof(acDir));
  (void)snprintf(acDb, sizeof(acDb), "%s/att_px.db", acDir);
  (void)snprintf(acBlobDir, sizeof(acBlobDir), "%s/blobs", acDir);
  A_CHECK_EQ(dm_fs_mkdir_p(acBlobDir, 0700), DM_OK);

  A_CHECK_EQ(dm_db_open(acDb), DM_OK);
  dm_set_init_phase(DM_TRUE);
  A_CHECK_EQ(bf_svc_push_init(NULL), DM_OK);
  A_CHECK_EQ(bf_svc_sec_init(NULL), DM_OK);

  memset(&stBlobOpt, 0, sizeof(stBlobOpt));
  stBlobOpt.pcDataDir = acBlobDir;
  A_CHECK_EQ(bf_svc_blob_init(&stBlobOpt), DM_OK);

  memset(&stSyncOpt, 0, sizeof(stSyncOpt));
  stSyncOpt.pcLocalDeviceID = "dev-follower";
  A_CHECK_EQ(bf_svc_sync_init(&stSyncOpt), DM_OK);
  bf_svc_sync_set_epoch(1u, DM_FALSE);
  bf_svc_sync_set_primary("dev-primary");
  {
    bf_svc_sync_transport_hooks_st stTrH;
    memset(&stTrH, 0, sizeof(stTrH));
    stTrH.pfOnRpcReq = bf_api_local_rpc_on_peer_req;
    A_CHECK_EQ(bf_svc_sync_transport_start(0u, &stTrH), DM_OK);
  }

  memset(&stClOpt, 0, sizeof(stClOpt));
  stClOpt.pcLocalDeviceID = "dev-follower";
  stClOpt.pcLocalName = "follower-mac";
  A_CHECK_EQ(bf_biz_cluster_init(&stClOpt), DM_OK);
  g_stCluster.stStatus.eRole = BF_CROLE_FOLLOWER_SYNCED;
  bf_str_copy(g_stCluster.stStatus.acPrimaryDeviceID,
              sizeof(g_stCluster.stStatus.acPrimaryDeviceID), "dev-primary");

  A_CHECK_EQ(bf_biz_chat_init(NULL), DM_OK);
  A_CHECK_EQ(bf_biz_workspace_init(NULL), DM_OK);

  memset(&stToolOpt, 0, sizeof(stToolOpt));
  stToolOpt.pcDataDir = acDir;
  A_CHECK_EQ(bf_biz_tool_init(&stToolOpt), DM_OK);

  memset(&stRpcOpt, 0, sizeof(stRpcOpt));
  stRpcOpt.pcDataDir = acDir;
  stRpcOpt.pcLocalDeviceID = "dev-follower";
  A_CHECK_EQ(bf_api_local_rpc_init(&stRpcOpt), DM_OK);
  dm_set_init_phase(DM_FALSE);

  /* Seed bot 55 bound to remote exec host dev-exec-win */
  a__exec_sql("INSERT INTO chat_proj(id, proj_uid, name, created_ms, updated_ms) "
              "VALUES(50, 'prj_att_50', 'AttProj', 1000, 1000);"
              "INSERT INTO chat_bot(id, bot_uid, proj_id, name, exec_device_id, "
              "created_ms, updated_ms) "
              "VALUES(55, 'bot_att_55', 50, 'WinBot', 'dev-exec-win', 1000, 1000);");
  bf_biz_chat_fini();
  dm_set_init_phase(DM_TRUE);
  A_CHECK_EQ(bf_biz_chat_init(NULL), DM_OK);
  dm_set_init_phase(DM_FALSE);

  A_CHECK_EQ(sync_peer_register("dev-primary", NULL, DM_TRUE, a__mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-primary", DM_TRUE);
  A_CHECK_EQ(sync_peer_register("dev-exec-win", NULL, DM_TRUE, a__mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-exec-win", DM_TRUE);
  A_CHECK_EQ(sync_peer_register("dev-follower", NULL, DM_TRUE, a__mock_peer_tx, NULL), DM_OK);
  sync_peer_set_authed("dev-follower", DM_TRUE);

  /* 1. Single-frame proxy: explicit /target_device_id beats bot exec_device_id */
  g_u32AttachTxCount = 0u;
  g_acLastTargetPeer[0] = '\0';
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"target_device_id\":\"dev-primary\",\"bot_id\":55,"
                        "\"file_name\":\"hello.txt\",\"mime_type\":\"text/plain\","
                        "\"content_b64\":\"SGVsbG8gQkYtNjQzIQ==\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_ATTACHMENT_SAVE, pcReq,
                                          strlen(pcReq), a__on_rpc, &stCap);
    a__wait(&stCap);
  }
  A_CHECK_EQ(stCap.iRc, DM_OK);
  A_CHECK_EQ(g_u32AttachTxCount, 1u);
  A_CHECK(0 == strcmp(g_acLastTargetPeer, "dev-primary"));
  pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 4096u, NULL);
  A_CHECK(NULL != pstDoc);
  A_CHECK(NULL != strstr(dm_json_str(dm_json_doc_root(pstDoc), "/path", ""), acDir));
  dm_json_doc_free(pstDoc);

  /* 2. Target priority #2: no /target_device_id -> resolves bot 55 exec_device_id (dev-exec-win) */
  g_u32AttachTxCount = 0u;
  g_acLastTargetPeer[0] = '\0';
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"bot_id\":55,\"file_name\":\"bot.txt\",\"mime_type\":\"text/plain\","
                        "\"content_b64\":\"V2luQm90\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_ATTACHMENT_SAVE, pcReq,
                                          strlen(pcReq), a__on_rpc, &stCap);
    a__wait(&stCap);
  }
  A_CHECK_EQ(stCap.iRc, DM_OK);
  A_CHECK_EQ(g_u32AttachTxCount, 1u);
  A_CHECK(0 == strcmp(g_acLastTargetPeer, "dev-exec-win"));

  /* 3. Target priority #3: no /target_device_id & no bot -> Follower defaults to Primary */
  g_u32AttachTxCount = 0u;
  g_acLastTargetPeer[0] = '\0';
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"file_name\":\"pri.txt\",\"mime_type\":\"text/plain\","
                        "\"content_b64\":\"UHJpbWFyeQ==\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_ATTACHMENT_SAVE, pcReq,
                                          strlen(pcReq), a__on_rpc, &stCap);
    a__wait(&stCap);
  }
  A_CHECK_EQ(stCap.iRc, DM_OK);
  A_CHECK_EQ(g_u32AttachTxCount, 1u);
  A_CHECK(0 == strcmp(g_acLastTargetPeer, "dev-primary"));

  /* 4. Chunked Channel 2 transfer: 2 MiB binary payload (> BF_CHAN_MAX_FRAME_RPC) */
  {
    const size_t uRawLen = 2u * 1024u * 1024u;
    uint8 *pu8Raw = (uint8 *)dm_malloc_tag(uRawLen, DM_MEM_TAG_SCENARIO);
    size_t uI = 0u;
    size_t uB64Len = 0u;
    char *pcB64 = NULL;
    char *pcBigReq = NULL;
    size_t uBigReqLen = 0u;
    uint8 au8ExpSha[DM_SHA256_DIGEST_SIZE];
    char acExpHex[65];

    A_CHECK(NULL != pu8Raw);
    for (uI = 0u; uI < uRawLen; uI++)
    {
      pu8Raw[uI] = (uint8)((uI * 131u + 17u) & 0xFFu);
    }
    (void)dm_sha256_buf(pu8Raw, uRawLen, au8ExpSha);
    (void)dm_sha256_to_hex(au8ExpSha, acExpHex, sizeof(acExpHex));

    pcB64 = a__b64_encode_alloc(pu8Raw, uRawLen, &uB64Len);
    pcBigReq = (char *)dm_malloc_tag(uB64Len + 256u, DM_MEM_TAG_SCENARIO);
    A_CHECK(NULL != pcBigReq);
    uBigReqLen =
        (size_t)snprintf(pcBigReq, uB64Len + 256u,
                         "{\"target_device_id\":\"dev-exec-win\",\"file_name\":\"big_2mb.png\","
                         "\"mime_type\":\"image/png\",\"content_b64\":\"%s\"}",
                         pcB64);

    g_u32AttachTxCount = 0u;
    g_u32MaxFrameSeen = 0u;
    memset(&stCap, 0, sizeof(stCap));
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_ATTACHMENT_SAVE, pcBigReq,
                                          uBigReqLen, a__on_rpc, &stCap);
    a__wait(&stCap);
    A_CHECK_EQ(stCap.iRc, DM_OK);
    /* 2 MiB raw -> ~2.79 MiB b64 -> >= 4 chunks of <= 768 KiB, every frame < 1 MiB */
    A_CHECK(g_u32AttachTxCount >= 4u);
    A_CHECK(g_u32MaxFrameSeen < BF_CHAN_MAX_FRAME_RPC);

    pstDoc = dm_json_read(stCap.acJson, strlen(stCap.acJson), 4096u, NULL);
    A_CHECK(NULL != pstDoc);
    {
      const dm_json_val_t *pstR = dm_json_doc_root(pstDoc);
      const char *pcPath = dm_json_str(pstR, "/path", "");
      const char *pcSha = dm_json_str(pstR, "/sha256", "");
      char *pcDisk = NULL;
      size_t uDiskLen = 0u;

      A_CHECK('\0' != pcPath[0]);
      A_CHECK(0 == strcmp(pcSha, acExpHex));
      A_CHECK_EQ(dm_fs_read_file(pcPath, uRawLen + 64u, &pcDisk, &uDiskLen), DM_OK);
      A_CHECK_EQ((int64)uDiskLen, (int64)uRawLen);
      A_CHECK_EQ(memcmp(pcDisk, pu8Raw, uRawLen), 0);
      dm_free(pcDisk);
    }
    dm_json_doc_free(pstDoc);
    dm_free_tag(pcBigReq);
    dm_free_tag(pcB64);
    dm_free_tag(pu8Raw);
  }

  /* 5. Offline target fails fast with BF_CLUSTER_E_DEVICE_OFFLINE (never saves locally) */
  sync_peer_disconnect("dev-exec-win");
  sync_peer_disconnect("dev-primary");
  memset(&stCap, 0, sizeof(stCap));
  {
    const char *pcReq = "{\"target_device_id\":\"dev-exec-win\",\"file_name\":\"off.txt\","
                        "\"content_b64\":\"T2ZmbGluZQ==\"}";
    (void)bf_api_local_rpc_dispatch_async(DM_ROLE_UI, 0u, BF_RPC_TOOL_ATTACHMENT_SAVE, pcReq,
                                          strlen(pcReq), a__on_rpc, &stCap);
    a__wait(&stCap);
  }
  A_CHECK_EQ(stCap.iRc, BF_CLUSTER_E_DEVICE_OFFLINE);

  /* Teardown + 0B leak check */
  bf_api_local_rpc_fini();
  bf_biz_tool_fini();
  bf_biz_workspace_fini();
  bf_biz_chat_fini();
  bf_biz_cluster_fini();
  bf_svc_sync_transport_stop();
  bf_svc_sync_fini();
  bf_svc_blob_fini();
  bf_svc_sec_fini();
  bf_svc_push_fini();
  a__drain();
  dm_db_close();
  a__drain();
  (void)dm_fs_rm_rf(acDir);
  (void)dm_loop_close(dm_default_loop());

  A_CHECK_EQ(dm_mem_leaked_bytes(), 0u);
  (void)printf("test_bf643_w1b_attach_proxy: ALL PASSED (leaked_bytes=0)\n");
  return 0;
}
