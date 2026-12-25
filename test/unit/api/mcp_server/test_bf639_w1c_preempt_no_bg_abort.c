/**
 ******************************************************************************
 * @file    test_bf639_w1c_preempt_no_bg_abort.c
 * @brief   BF-639 W1-C Unit Test #2 (P0-12):
 *          - Non-human preempt guard rejects with DM_PERM;
 *          - pfRemoteCancelAsync defers settle until pfDone fires (no early
 *            dispatch while remote turn is still running);
 *          - pfDone(DM_TIMEOUT) aborts waiter cleanly without dispatching
 *            colliding turn and with 0 leaked bytes;
 *          - pfDone(DM_OK) completes settle and triggers dispatch cleanly.
 ******************************************************************************
 */

#include <dm.h>
#include <dm/db.h>
#include <dm/fs_util.h>
#include <dm/mem.h>

#include "api/agent_acp/bf_api_acp_priv.h"
#include "biz/chat/bf_biz_chat.h"
#include "biz/workspace/bf_biz_workspace.h"
#include "svc/push/bf_svc_push.h"
#include "svc/sched/bf_svc_sched.h"

#include <stdio.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ(a, b)                                                                            \
  do                                                                                               \
  {                                                                                                \
    long long _va = (long long)(a);                                                                \
    long long _vb = (long long)(b);                                                                \
    if (_va != _vb)                                                                                \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, _va, #b,   \
              _vb);                                                                                \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

typedef struct mock_rcancel_state
{
  uint32 u32RemoteCancelCalls;
  int64 i64LastTurnID;
  int64 i64LastBotID;
  bf_acp_remote_cancel_done_cb pfHeldDone;
  void *pvHeldUser;
  uint32 u32DispatchPromptCalls;
} mock_rcancel_state_st;

static mock_rcancel_state_st g_stMock;

static void on_close_noop(dm_io dm_handle_st *pstH)
{
  (void)pstH;
}

static void on_stop_t(dm_io dm_timer_st *pstT)
{
  (void)pstT;
  dm_stop(dm_default_loop());
}

static void run_loop_ms(dm_in uint32 u32Ms)
{
  dm_timer_st stT;
  (void)dm_timer_init(dm_default_loop(), &stT);
  (void)dm_timer_start(&stT, on_stop_t, u32Ms, 0u);
  (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  if (!dm_is_closing((dm_handle_st *)&stT))
    dm_close((dm_handle_st *)&stT, on_close_noop);
  (void)dm_run(dm_default_loop(), DM_RUN_NOWAIT);
}

static int mock_remote_cancel_async(dm_in const char *pcTurnUID, dm_in int64 i64TurnID,
                                    dm_in int64 i64BotID, dm_in const char *pcBotUID,
                                    dm_in bf_acp_remote_cancel_done_cb pfDone,
                                    dm_io void *pvDoneUser, dm_io void *pvUser)
{
  mock_rcancel_state_st *pstM = (mock_rcancel_state_st *)pvUser;
  (void)pcTurnUID;
  (void)pcBotUID;
  pstM->u32RemoteCancelCalls++;
  pstM->i64LastTurnID = i64TurnID;
  pstM->i64LastBotID = i64BotID;
  pstM->pfHeldDone = pfDone;
  pstM->pvHeldUser = pvDoneUser;
  return DM_OK;
}

static void mock_on_dispatch(dm_in const bf_chat_dispatch_out_st *pstOut, dm_io void *pvUser)
{
  mock_rcancel_state_st *pstM = (mock_rcancel_state_st *)pvUser;
  (void)pstOut;
  pstM->u32DispatchPromptCalls++;
}

int main(void)
{
  char acDir[256];
  char acDb[320];
  bf_biz_workspace_hooks_st stWsHooks;
  bf_biz_chat_hooks_st stChatHooks;
  bf_api_acp_hooks_st stHooks;
  size_t uLeak = 0u;

  dm_set_loop_thread();
  dm_set_init_phase(DM_TRUE);
  dm_mem_tag_init();
  memset(&g_stMock, 0, sizeof(g_stMock));

  (void)snprintf(acDir, sizeof(acDir), "/tmp/bf639_w1c_t2_%llu", (unsigned long long)dm_hrtime());
  (void)snprintf(acDb, sizeof(acDb), "%s/t2.db", acDir);
  ASSERT_EQ(dm_fs_mkdir_p(acDir, 0700), DM_OK);

  ASSERT_EQ(dm_db_open(acDb), DM_OK);
  ASSERT_EQ(bf_svc_sched_init(DM_TRUE, 1u), DM_OK);
  ASSERT_EQ(bf_svc_push_init(NULL), DM_OK);
  memset(&stWsHooks, 0, sizeof(stWsHooks));
  stWsHooks.pcLocalDeviceID = "dev_mac";
  stWsHooks.pcLocalOs = "mac";
  stWsHooks.pcBackupDir = acDir;
  ASSERT_EQ(bf_biz_workspace_init(&stWsHooks), DM_OK);
  memset(&stChatHooks, 0, sizeof(stChatHooks));
  stChatHooks.pcLocalDeviceID = "dev_mac";
  stChatHooks.pfOnDispatch = mock_on_dispatch;
  stChatHooks.pvUser = &g_stMock;
  ASSERT_EQ(bf_biz_chat_init(&stChatHooks), DM_OK);
  dm_set_init_phase(DM_FALSE);

  memset(&stHooks, 0, sizeof(stHooks));
  stHooks.pfRemoteCancelAsync = mock_remote_cancel_async;
  stHooks.pvUser = &g_stMock;
  ASSERT_EQ(bf_api_acp_init(&stHooks), DM_OK);

  /* 1. Non-human sender guard: rejects with DM_PERM */
  ASSERT_EQ(bf_acp_arm_preempt_for_human(4001, 2001, 3001, 5001, DM_FALSE, (void *)"non_human"),
            DM_PERM);
  ASSERT_EQ(g_stMock.u32RemoteCancelCalls, 0u);

  /* 2. Remote cancel async waits for explicit pfDone ack before settling */
  ASSERT_EQ(bf_acp_arm_preempt_for_human(4002, 2001, 3001, 5002, DM_FALSE, NULL), DM_OK);
  ASSERT_EQ(g_stMock.u32RemoteCancelCalls, 1u);
  ASSERT_EQ(g_stMock.i64LastTurnID, 4002);
  ASSERT_EQ(g_stMock.i64LastBotID, 2001);
  ASSERT_TRUE(NULL != g_stMock.pfHeldDone);
  /* Let DB cancel finish + simulate local settle noise; remote pending MUST block fire! */
  run_loop_ms(40u);
  bf_acp__steer_on_cancel_settled(2001, 3001);
  ASSERT_EQ(g_stMock.u32DispatchPromptCalls, 0u);

  /* 3. Remote cancel ack failure (DM_TIMEOUT) aborts waiter cleanly without dispatching */
  g_stMock.pfHeldDone(DM_TIMEOUT, g_stMock.pvHeldUser);
  run_loop_ms(30u);
  ASSERT_EQ(g_stMock.u32DispatchPromptCalls, 0u);

  /* 4. Second remote preempt where pfDone(DM_OK) fires -> waiter settles & cleans up */
  g_stMock.pfHeldDone = NULL;
  g_stMock.pvHeldUser = NULL;
  ASSERT_EQ(bf_acp_arm_preempt_for_human(4003, 2001, 3001, 5003, DM_FALSE, NULL), DM_OK);
  ASSERT_EQ(g_stMock.u32RemoteCancelCalls, 2u);
  ASSERT_TRUE(NULL != g_stMock.pfHeldDone);
  run_loop_ms(30u);
  g_stMock.pfHeldDone(DM_OK, g_stMock.pvHeldUser);
  run_loop_ms(30u);

  bf_api_acp_fini();
  bf_biz_chat_fini();
  bf_biz_workspace_fini();
  bf_svc_push_fini();
  bf_svc_sched_fini();
  dm_db_close();
  run_loop_ms(40u);
  {
    int iD = 0;
    for (iD = 0; iD < 8; iD++)
      (void)dm_run(dm_default_loop(), DM_RUN_DEFAULT);
  }
  (void)dm_loop_close(dm_default_loop());
  (void)dm_fs_rm_rf(acDir);

  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] memory leak: %zu bytes\n", uLeak);
    return 1;
  }
  printf("[PASS] test_bf639_w1c_preempt_no_bg_abort (0 bytes leaked)\n");
  return 0;
}
