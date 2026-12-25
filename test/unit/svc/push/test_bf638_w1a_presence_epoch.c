/**
 ******************************************************************************
 * @file    test_bf638_w1a_presence_epoch.c
 * @brief   BF-638 W1-A M2 Presence (boot_epoch, seq) 权威在席单测：
 *          1. boot_epoch 跨重启严格单调递增；
 *          2. 对端重启（boot_epoch 升级）后 seq=1 必须被接受，旧 epoch 必须被丢弃；
 *          3. push_presence_clear_peer 连同 IDLE 槽一并清空远端水位（P0-10）；
 *          4. u64RemoteBootEpoch==0 内部转移（leave_wait/reconcile）不被丢弃且不覆写水位（R-5）；
 *          5. bf_wire_presence_is_busy 精确覆盖 1..7 且 TOPIC_BOT 序列化含
 * boot_epoch/UIDs（P0-5）。
 ******************************************************************************
 */

#include "svc/push/bf_svc_push.h"
#include "svc/sync/bf_wire_gen.h"

#include <dm.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void bf_svc_push_set_mono_ms(dm_in uint64 u64NowMonoMs);
extern int bf_svc_push_sub_add(dm_in dm_conn_id_t u64ConnID, dm_in uint32 u32TopicMask);

#define T_CHECK(expr)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(expr))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

typedef struct push_cap
{
  uint32 u32Count;
  char acLastJson[1024];
} push_cap_st;

static int cap_send_cb(dm_in dm_conn_id_t u64ConnID, dm_in uint16 u16TopicID,
                       dm_in const void *pvJson, dm_in uint32 u32Len, dm_io void *pvUser)
{
  push_cap_st *pstC = (push_cap_st *)pvUser;
  (void)u64ConnID;
  (void)u16TopicID;
  if (NULL != pstC)
  {
    uint32 u32Copy = (u32Len < (sizeof(pstC->acLastJson) - 1u))
                         ? u32Len
                         : (uint32)(sizeof(pstC->acLastJson) - 1u);
    if ((NULL != pvJson) && (u32Copy > 0u))
    {
      memcpy(pstC->acLastJson, pvJson, u32Copy);
    }
    pstC->acLastJson[u32Copy] = '\0';
    pstC->u32Count++;
  }
  return DM_OK;
}

static void test_monotonic_boot_epoch_and_wire_busy(void)
{
  uint64 u64E1 = 0u;
  uint64 u64E2 = 0u;

  T_CHECK(DM_OK == bf_svc_push_init(NULL));
  u64E1 = push_get_boot_epoch();
  T_CHECK(u64E1 > 0u);
  bf_svc_push_fini();

  T_CHECK(DM_OK == bf_svc_push_init(NULL));
  u64E2 = push_get_boot_epoch();
  T_CHECK(u64E2 > u64E1);
  bf_svc_push_fini();

  /* P0-5: bf_wire_presence_is_busy 严格覆盖 1..7 */
  T_CHECK(DM_FALSE == bf_wire_presence_is_busy(BF_WIRE_PRES_IDLE));
  T_CHECK(DM_TRUE == bf_wire_presence_is_busy(BF_WIRE_PRES_QUEUED));
  T_CHECK(DM_TRUE == bf_wire_presence_is_busy(BF_WIRE_PRES_STARTING));
  T_CHECK(DM_TRUE == bf_wire_presence_is_busy(BF_WIRE_PRES_STREAMING));
  T_CHECK(DM_TRUE == bf_wire_presence_is_busy(BF_WIRE_PRES_CANCELLING));
  T_CHECK(DM_TRUE == bf_wire_presence_is_busy(BF_WIRE_PRES_THINKING));
  T_CHECK(DM_TRUE == bf_wire_presence_is_busy(BF_WIRE_PRES_TOOL_CALLING));
  T_CHECK(DM_TRUE == bf_wire_presence_is_busy(BF_WIRE_PRES_WAITING_USER));
  T_CHECK(DM_FALSE == bf_wire_presence_is_busy(BF_WIRE_PRES_PAUSED));
  T_CHECK(DM_FALSE == bf_wire_presence_is_busy(BF_WIRE_PRES_ERROR));
  T_CHECK(DM_FALSE == bf_wire_presence_is_busy(BF_WIRE_PRES_OFFLINE));
  (void)printf("[PASS] TC-W1A-PRES-01 monotonic boot_epoch & wire busy 1..7\n");
}

static void test_peer_restart_epoch_r5_and_idle_clear_p0_10(void)
{
  push_cap_st stCap;
  bf_svc_push_hooks_st stHooks;
  bf_push_presence_set_st stSet;
  bf_push_presence_st stGot;

  memset(&stCap, 0, sizeof(stCap));
  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfSend = cap_send_cb;
  stHooks.pvUser = &stCap;

  bf_svc_push_set_mono_ms(100000u);
  T_CHECK(DM_OK == bf_svc_push_init(&stHooks));
  T_CHECK(DM_OK == bf_svc_push_sub_add(1u, 0u));

  /* 1. 远端 epoch=1000, seq=50 -> 接受并序列化 boot_epoch/bot_uid/conv_uid/turn_uid */
  memset(&stSet, 0, sizeof(stSet));
  stSet.i64BotID = 701;
  stSet.eState = BF_BOT_ST_THINKING;
  stSet.i64ActiveConvID = 801;
  stSet.pcBotUID = "bot_uid_701";
  stSet.pcActiveConvUID = "conv_uid_801";
  stSet.pcActiveTurnUID = "turn_uid_701_a";
  stSet.pcExecDeviceID = "dev_win";
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 1000u, 50u, &stSet));
  T_CHECK(NULL != strstr(stCap.acLastJson, "\"boot_epoch\":1000"));
  T_CHECK(NULL != strstr(stCap.acLastJson, "\"bot_uid\":\"bot_uid_701\""));
  T_CHECK(NULL != strstr(stCap.acLastJson, "\"conv_uid\":\"conv_uid_801\""));
  T_CHECK(NULL != strstr(stCap.acLastJson, "\"turn_uid\":\"turn_uid_701_a\""));

  /* 2. 同 epoch=1000 旧 seq=49 或更小 epoch=999 seq=999 -> 丢弃 */
  stSet.eState = BF_BOT_ST_IDLE;
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 1000u, 49u, &stSet));
  T_CHECK(DM_OK == push_presence_get(701, &stGot));
  T_CHECK(BF_BOT_ST_THINKING == stGot.eState);
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 999u, 999u, &stSet));
  T_CHECK(DM_OK == push_presence_get(701, &stGot));
  T_CHECK(BF_BOT_ST_THINKING == stGot.eState);

  /* 3. R-5: u64RemoteBootEpoch==0 内部转移（leave_wait/reconcile）必须放行且不破坏 (1000,50) */
  stSet.eState = BF_BOT_ST_STREAMING;
  stSet.pcActiveTurnUID = "turn_uid_701_a";
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 0u, 0u, &stSet));
  T_CHECK(DM_OK == push_presence_get(701, &stGot));
  T_CHECK(BF_BOT_ST_STREAMING == stGot.eState);
  /* 确认 (1000,50) 水位完好：同 epoch=1000 seq=50 仍被丢弃 */
  stSet.eState = BF_BOT_ST_IDLE;
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 1000u, 50u, &stSet));
  T_CHECK(DM_OK == push_presence_get(701, &stGot));
  T_CHECK(BF_BOT_ST_STREAMING == stGot.eState);

  /* 4. 对端重启 epoch=2000, seq=1 -> 必须接受并重置 seq 水位 */
  stSet.eState = BF_BOT_ST_TOOL_CALLING;
  stSet.pcActiveTurnUID = "turn_uid_701_b";
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 2000u, 1u, &stSet));
  T_CHECK(DM_OK == push_presence_get(701, &stGot));
  T_CHECK(BF_BOT_ST_TOOL_CALLING == stGot.eState);
  T_CHECK(2000u == stGot.u64BootEpoch);
  T_CHECK(0 == strcmp(stGot.acActiveTurnUID, "turn_uid_701_b"));

  /* 5. P0-10: Bot 已归位 IDLE (epoch=2000, seq=80)，断线 clear_peer 须连同 IDLE 槽一并清零水位，
   *    不发冗余 IDLE 推送，随后同 epoch=2000 seq=1 必须被接受！ */
  stSet.eState = BF_BOT_ST_IDLE;
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 2000u, 80u, &stSet));
  T_CHECK(DM_OK == push_presence_get(701, &stGot));
  T_CHECK(BF_BOT_ST_IDLE == stGot.eState);

  {
    uint32 u32BeforeEmit = stCap.u32Count;
    T_CHECK(0u == push_presence_clear_peer("dev_win"));
    T_CHECK(u32BeforeEmit == stCap.u32Count);
  }

  stSet.eState = BF_BOT_ST_THINKING;
  stSet.pcActiveTurnUID = "turn_uid_701_c";
  T_CHECK(DM_OK == push_presence_set_remote("dev_win", 2000u, 1u, &stSet));
  T_CHECK(DM_OK == push_presence_get(701, &stGot));
  T_CHECK(BF_BOT_ST_THINKING == stGot.eState);
  T_CHECK(0 == strcmp(stGot.acActiveTurnUID, "turn_uid_701_c"));

  bf_svc_push_fini();
  (void)printf("[PASS] TC-W1A-PRES-02 peer restart epoch, R-5 internal guard & P0-10 IDLE clear\n");
}

int main(void)
{
  dm_set_loop_thread();
  dm_mem_tag_init();
  test_monotonic_boot_epoch_and_wire_busy();
  test_peer_restart_epoch_r5_and_idle_clear_p0_10();
  dm_mem_dump();
  T_CHECK(0u == dm_mem_leaked_bytes());
  (void)printf("[ALL PASS] test_bf638_w1a_presence_epoch (leaked_bytes=0)\n");
  return 0;
}
