/**
 ******************************************************************************
 * @file    bf_biz_voice_pool.c
 * @brief   BF-628 语音 ASR HTTP/1.1 Keep-Alive 暖连接池（<=320L，0 OS 宏）：
 *          - 每端点最多保活 2 条暖 TCP 连接，全局上限 4 条，空闲 TTL 30s；
 *          - 空闲期挂 dm_read_start 哨兵，远端 EOF/意外数据立即驱逐防半开僵死；
 *          - 单例延迟截止定时器按需启撤，fini 时零句柄/零内存泄漏。
 ******************************************************************************
 */

#define DM_LOG_MOD "biz.voice.pool"

#include "bf_biz_voice_priv.h"
#include "bf_mem_tags.h"
#include "common/bf_common_util.h"
#include "svc/sched/bf_svc_sched.h"

#include <dm.h>
#include <dm/mem.h>

#include <string.h>

#define BF_VOICE_POOL_MAX_IDLE 4u
#define BF_VOICE_POOL_PER_HOST_MAX 2u
#define BF_VOICE_POOL_IDLE_TTL_MS 30000ULL

typedef struct voice_pool_ent
{
  bool_t bUsed;
  char acHost[256];
  uint16 u16Port;
  uint64 u64ExpireMonoMs;
  dm_tcp_st *pstTcp;
} voice_pool_ent_st;

static voice_pool_ent_st g_astPool[BF_VOICE_POOL_MAX_IDLE];
static bf_voice_pool_stats_st g_stPoolStats;
static bf_sched_deadline_st g_stPoolDl;

static void voice_pool__rearm_dl(void)
{
  uint32 u32I = 0u;
  uint32 u32Idle = 0u;
  bool_t bHas = DM_FALSE;
  uint64 u64Min = 0u;

  for (u32I = 0u; u32I < BF_VOICE_POOL_MAX_IDLE; u32I++)
  {
    if ((DM_FALSE == g_astPool[u32I].bUsed) || (NULL == g_astPool[u32I].pstTcp))
      continue;
    u32Idle++;
    if ((DM_FALSE == bHas) || ((int64)(g_astPool[u32I].u64ExpireMonoMs - u64Min) < 0))
    {
      u64Min = g_astPool[u32I].u64ExpireMonoMs;
      bHas = DM_TRUE;
    }
  }
  g_stPoolStats.u32IdleCount = u32Idle;
  bf_sched_deadline_rearm(&g_stPoolDl, bHas, u64Min);
}

static void voice_pool__on_close_free(dm_io dm_handle_st *pstH)
{
  if (NULL != pstH)
  {
    dm_free_tag(pstH);
  }
}

static void voice_pool__close_tcp(dm_io dm_tcp_st *pstTcp)
{
  if (NULL == pstTcp)
    return;
  (void)dm_read_stop((dm_stream_st *)pstTcp);
  dm_handle_set_data((dm_handle_st *)pstTcp, NULL);
  dm_close((dm_handle_st *)pstTcp, voice_pool__on_close_free);
}

static void voice_pool__evict_idx(dm_in uint32 u32Idx)
{
  dm_tcp_st *pstTcp = NULL;
  if ((u32Idx >= BF_VOICE_POOL_MAX_IDLE) || (DM_FALSE == g_astPool[u32Idx].bUsed))
    return;
  pstTcp = g_astPool[u32Idx].pstTcp;
  memset(&g_astPool[u32Idx], 0, sizeof(g_astPool[u32Idx]));
  g_stPoolStats.u64Evictions++;
  voice_pool__close_tcp(pstTcp);
}

static void voice_pool__on_idle_alloc(dm_io dm_handle_st *pstH, dm_in size_t uSug,
                                      dm_out dm_buf_st *pstBuf)
{
  char *pcMem = (char *)dm_malloc_tag(256u, BF_MEM_TAG_HTTP);
  (void)pstH;
  (void)uSug;
  *pstBuf = dm_buf_init(pcMem, (NULL != pcMem) ? 256u : 0u);
}

static void voice_pool__on_idle_read(dm_io dm_stream_st *pstStream, dm_in ssize_t nRead,
                                     dm_in const dm_buf_st *pstBuf)
{
  uint32 u32I = 0u;
  if (NULL != pstBuf->base)
    dm_free_tag(pstBuf->base);
  if (0 == nRead)
    return;
  /* 空闲连接收到 EOF/错误/意外未读字节：立即踢出并关闭防污染下次请求 */
  for (u32I = 0u; u32I < BF_VOICE_POOL_MAX_IDLE; u32I++)
  {
    if ((DM_TRUE == g_astPool[u32I].bUsed) && ((dm_stream_st *)g_astPool[u32I].pstTcp == pstStream))
    {
      voice_pool__evict_idx(u32I);
      voice_pool__rearm_dl();
      return;
    }
  }
}

static void voice_pool__on_dl_due(dm_io void *pvUser)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();
  uint32 u32I = 0u;
  (void)pvUser;

  for (u32I = 0u; u32I < BF_VOICE_POOL_MAX_IDLE; u32I++)
  {
    if ((DM_TRUE == g_astPool[u32I].bUsed) &&
        ((int64)(u64Now - g_astPool[u32I].u64ExpireMonoMs) >= 0))
    {
      voice_pool__evict_idx(u32I);
    }
  }
  voice_pool__rearm_dl();
}

static int voice_pool__host_cmp(dm_in const char *pcA, dm_in const char *pcB)
{
  size_t uI = 0u;
  while (('\0' != pcA[uI]) && ('\0' != pcB[uI]))
  {
    char cA = pcA[uI];
    char cB = pcB[uI];
    if ((cA >= 'A') && (cA <= 'Z'))
      cA = (char)(cA + ('a' - 'A'));
    if ((cB >= 'A') && (cB <= 'Z'))
      cB = (char)(cB + ('a' - 'A'));
    if (cA != cB)
      return (int)(unsigned char)cA - (int)(unsigned char)cB;
    uI++;
  }
  return (int)(unsigned char)pcA[uI] - (int)(unsigned char)pcB[uI];
}

dm_tcp_st *bf_voice_pool_take(dm_in const char *pcHost, dm_in uint16 u16Port)
{
  uint64 u64Now = (uint64)bf_now_mono_ms();
  uint32 u32I = 0u;
  uint32 u32Best = BF_VOICE_POOL_MAX_IDLE;

  if ((NULL == pcHost) || ('\0' == pcHost[0]) || (0u == u16Port))
  {
    g_stPoolStats.u64Misses++;
    return NULL;
  }
  for (u32I = 0u; u32I < BF_VOICE_POOL_MAX_IDLE; u32I++)
  {
    if ((DM_FALSE == g_astPool[u32I].bUsed) || (NULL == g_astPool[u32I].pstTcp))
      continue;
    if ((int64)(u64Now - g_astPool[u32I].u64ExpireMonoMs) >= 0)
    {
      voice_pool__evict_idx(u32I);
      continue;
    }
    if ((g_astPool[u32I].u16Port == u16Port) &&
        (0 == voice_pool__host_cmp(g_astPool[u32I].acHost, pcHost)))
    {
      if ((BF_VOICE_POOL_MAX_IDLE == u32Best) ||
          ((int64)(g_astPool[u32I].u64ExpireMonoMs - g_astPool[u32Best].u64ExpireMonoMs) > 0))
      {
        u32Best = u32I;
      }
    }
  }
  if (u32Best < BF_VOICE_POOL_MAX_IDLE)
  {
    dm_tcp_st *pstTcp = g_astPool[u32Best].pstTcp;
    memset(&g_astPool[u32Best], 0, sizeof(g_astPool[u32Best]));
    (void)dm_read_stop((dm_stream_st *)pstTcp);
    dm_handle_set_data((dm_handle_st *)pstTcp, NULL);
    g_stPoolStats.u64Hits++;
    voice_pool__rearm_dl();
    return pstTcp;
  }
  g_stPoolStats.u64Misses++;
  voice_pool__rearm_dl();
  return NULL;
}

void bf_voice_pool_put(dm_in const char *pcHost, dm_in uint16 u16Port, dm_io dm_tcp_st *pstTcp)
{
  uint32 u32I = 0u;
  uint32 u32HostCnt = 0u;
  uint32 u32OldestHost = BF_VOICE_POOL_MAX_IDLE;
  uint32 u32Free = BF_VOICE_POOL_MAX_IDLE;
  uint32 u32OldestAll = 0u;
  uint32 u32Slot = BF_VOICE_POOL_MAX_IDLE;

  if (NULL == pstTcp)
    return;
  if ((NULL == pcHost) || ('\0' == pcHost[0]) || (0u == u16Port))
  {
    voice_pool__close_tcp(pstTcp);
    return;
  }
  for (u32I = 0u; u32I < BF_VOICE_POOL_MAX_IDLE; u32I++)
  {
    if (DM_FALSE == g_astPool[u32I].bUsed)
    {
      if (BF_VOICE_POOL_MAX_IDLE == u32Free)
        u32Free = u32I;
      continue;
    }
    if ((g_astPool[u32I].u16Port == u16Port) &&
        (0 == voice_pool__host_cmp(g_astPool[u32I].acHost, pcHost)))
    {
      u32HostCnt++;
      if ((BF_VOICE_POOL_MAX_IDLE == u32OldestHost) ||
          ((int64)(g_astPool[u32I].u64ExpireMonoMs - g_astPool[u32OldestHost].u64ExpireMonoMs) < 0))
        u32OldestHost = u32I;
    }
    if ((int64)(g_astPool[u32I].u64ExpireMonoMs - g_astPool[u32OldestAll].u64ExpireMonoMs) < 0)
      u32OldestAll = u32I;
  }
  if ((u32HostCnt >= BF_VOICE_POOL_PER_HOST_MAX) && (u32OldestHost < BF_VOICE_POOL_MAX_IDLE))
  {
    voice_pool__evict_idx(u32OldestHost);
    u32Slot = u32OldestHost;
  }
  else if (u32Free < BF_VOICE_POOL_MAX_IDLE)
  {
    u32Slot = u32Free;
  }
  else
  {
    voice_pool__evict_idx(u32OldestAll);
    u32Slot = u32OldestAll;
  }

  g_astPool[u32Slot].bUsed = DM_TRUE;
  bf_str_copy(g_astPool[u32Slot].acHost, sizeof(g_astPool[u32Slot].acHost), pcHost);
  g_astPool[u32Slot].u16Port = u16Port;
  g_astPool[u32Slot].u64ExpireMonoMs = (uint64)bf_now_mono_ms() + BF_VOICE_POOL_IDLE_TTL_MS;
  g_astPool[u32Slot].pstTcp = pstTcp;
  dm_handle_set_data((dm_handle_st *)pstTcp, &g_astPool[u32Slot]);
  if (0 !=
      dm_read_start((dm_stream_st *)pstTcp, voice_pool__on_idle_alloc, voice_pool__on_idle_read))
  {
    voice_pool__evict_idx(u32Slot);
  }
  if ((NULL == g_stPoolDl.pfOnDue) || (DM_TRUE == g_stPoolDl.bStopping))
  {
    bf_sched_deadline_init(&g_stPoolDl, voice_pool__on_dl_due, NULL);
  }
  voice_pool__rearm_dl();
}

void bf_voice_pool_note_stale_retry(void)
{
  g_stPoolStats.u64StaleRetries++;
}

void bf_voice_pool_stats_get(dm_out bf_voice_pool_stats_st *pstOut)
{
  if (NULL != pstOut)
    *pstOut = g_stPoolStats;
}

void bf_voice_pool_fini(void)
{
  uint32 u32I = 0u;
  bf_sched_deadline_fini(&g_stPoolDl);
  for (u32I = 0u; u32I < BF_VOICE_POOL_MAX_IDLE; u32I++)
  {
    if (DM_TRUE == g_astPool[u32I].bUsed)
    {
      dm_tcp_st *pstTcp = g_astPool[u32I].pstTcp;
      memset(&g_astPool[u32I], 0, sizeof(g_astPool[u32I]));
      voice_pool__close_tcp(pstTcp);
    }
  }
  memset(&g_stPoolStats, 0, sizeof(g_stPoolStats));
}
