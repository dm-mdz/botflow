/**
 ******************************************************************************
 * @file    bf_test_rpc_sync.h
 * @brief   Pure test-side synchronous RPC wrapper over public
 *          bf_api_local_rpc_dispatch_async() + dm_default_loop() pump
 *          (BF-871: retires production bf_test_seams.h sync dispatch seam).
 ******************************************************************************
 */
#ifndef BF_TEST_RPC_SYNC_H
#define BF_TEST_RPC_SYNC_H

#include "api/local_rpc/bf_api_local_rpc.h"

#include <dm.h>
#include <dm/mem.h>
#include <string.h>

#ifdef __cplusplus
extern "C"
{
#endif

typedef struct bf_test_rpc__sync_wait
{
  bool_t bDone;
  int iRc;
  char *pcJson;
  size_t uLen;
} bf_test_rpc__sync_wait_st;

static inline void bf_test_rpc__on_sync_done(dm_in int iRc, dm_in const char *pcRespJson,
                                             dm_in size_t uRespLen, dm_io void *pvUser)
{
  bf_test_rpc__sync_wait_st *pstW = (bf_test_rpc__sync_wait_st *)pvUser;
  pstW->iRc = iRc;
  if ((NULL != pcRespJson) && (uRespLen > 0u))
  {
    pstW->pcJson = (char *)dm_malloc_tag(uRespLen + 1u, DM_MEM_TAG_SCENARIO);
    if (NULL != pstW->pcJson)
    {
      memcpy(pstW->pcJson, pcRespJson, uRespLen);
      pstW->pcJson[uRespLen] = '\0';
      pstW->uLen = uRespLen;
    }
  }
  pstW->bDone = DM_TRUE;
}

static inline int bf_test_rpc_dispatch(dm_in uint32 u32Role, dm_in uint8 u8Flags,
                                       dm_in uint32 u32LinkID, dm_in const char *pcReqJson,
                                       dm_in size_t uReqLen, dm_out bf_api_rpc_resp_st *pstRespOut)
{
  bf_test_rpc__sync_wait_st stWait;
  int iRc = DM_OK;
  uint32 u32Guard = 0u;

  memset(&stWait, 0, sizeof(stWait));
  if (NULL != pstRespOut)
  {
    memset(pstRespOut, 0, sizeof(*pstRespOut));
  }

  iRc = bf_api_local_rpc_dispatch_async(u32Role, u8Flags, u32LinkID, pcReqJson, uReqLen,
                                        bf_test_rpc__on_sync_done, &stWait);
  while ((DM_FALSE == stWait.bDone) && (u32Guard < 4096u))
  {
    int iAlive = dm_run(dm_default_loop(), DM_RUN_ONCE);
    u32Guard++;
    if ((0 == iAlive) && (DM_FALSE == stWait.bDone))
    {
      break;
    }
  }

  if (DM_FALSE == stWait.bDone)
  {
    stWait.iRc = (DM_OK != iRc) ? iRc : DM_TIMEOUT;
  }

  if (NULL != pstRespOut)
  {
    pstRespOut->iCode = stWait.iRc;
    pstRespOut->pcJson = stWait.pcJson;
    pstRespOut->uLen = stWait.uLen;
  }
  else if (NULL != stWait.pcJson)
  {
    dm_free_tag(stWait.pcJson);
  }
  return stWait.iRc;
}

static inline void bf_test_rpc_resp_free(dm_io bf_api_rpc_resp_st *pstResp)
{
  if (NULL == pstResp)
  {
    return;
  }
  if (NULL != pstResp->pcJson)
  {
    dm_free_tag(pstResp->pcJson);
    pstResp->pcJson = NULL;
  }
  pstResp->uLen = 0u;
  pstResp->iCode = DM_OK;
}

#ifndef bf_api_local_rpc_dispatch
#define bf_api_local_rpc_dispatch bf_test_rpc_dispatch
#endif

#ifndef bf_api_local_rpc_resp_free
#define bf_api_local_rpc_resp_free bf_test_rpc_resp_free
#endif

#ifdef __cplusplus
}
#endif

#endif /* BF_TEST_RPC_SYNC_H */
