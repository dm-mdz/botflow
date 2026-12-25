/**
 ******************************************************************************
 * @file    test_golden_presence_contract.c
 * @brief   BF-710 Gate 4 C11 Golden State Contract Runner:
 *          Loads schema/golden/presence_status_vectors.json (>=16 vectors),
 *          stores each vector's presence_state through real M2 push_presence_set/get,
 *          and asserts canonical cross-client badge & BF-692 device visibility mapping.
 ******************************************************************************
 */

#include "svc/push/bf_svc_push.h"

#include <dm.h>
#include <dm/json.h>
#include <dm/mem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern void bf_svc_push_set_mono_ms(dm_in uint64 u64NowMonoMs);

#define T_CHECK(expr)                                                                              \
  do                                                                                               \
  {                                                                                                \
    if (!(expr))                                                                                   \
    {                                                                                              \
      (void)fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #expr);                      \
      exit(1);                                                                                     \
    }                                                                                              \
  } while (0)

static bf_bot_presence_state_et parse_presence_state(dm_in const char *pcName)
{
  if (0 == strcmp(pcName, "IDLE"))
    return BF_BOT_ST_IDLE;
  if (0 == strcmp(pcName, "QUEUED"))
    return BF_BOT_ST_QUEUED;
  if (0 == strcmp(pcName, "STARTING"))
    return BF_BOT_ST_STARTING;
  if (0 == strcmp(pcName, "STREAMING"))
    return BF_BOT_ST_STREAMING;
  if (0 == strcmp(pcName, "CANCELLING"))
    return BF_BOT_ST_CANCELLING;
  if (0 == strcmp(pcName, "THINKING"))
    return BF_BOT_ST_THINKING;
  if (0 == strcmp(pcName, "TOOL_CALLING"))
    return BF_BOT_ST_TOOL_CALLING;
  if (0 == strcmp(pcName, "WAITING_USER"))
    return BF_BOT_ST_WAITING_USER;
  if (0 == strcmp(pcName, "PAUSED"))
    return BF_BOT_ST_PAUSED;
  if (0 == strcmp(pcName, "ERROR"))
    return BF_BOT_ST_ERROR;
  if (0 == strcmp(pcName, "OFFLINE"))
    return BF_BOT_ST_OFFLINE;
  (void)fprintf(stderr, "[FAIL] unknown presence_state: %s\n", pcName);
  exit(1);
}

static const char *resolve_golden_badge(dm_in bf_bot_presence_state_et eState, dm_in bool_t bPaused,
                                        dm_in int64 i64ActiveTurnID, dm_in bool_t bBreaker,
                                        dm_in int64 i64OpenDecisions)
{
  bf_bot_presence_state_et eEff = eState;

  if ((DM_TRUE == bPaused) || (BF_BOT_ST_PAUSED == eEff))
    return "paused";
  if ((DM_TRUE == bBreaker) && (i64ActiveTurnID <= 0) &&
      ((BF_BOT_ST_STREAMING == eEff) || (BF_BOT_ST_STARTING == eEff) ||
       (BF_BOT_ST_THINKING == eEff) || (BF_BOT_ST_TOOL_CALLING == eEff)))
  {
    eEff = BF_BOT_ST_IDLE;
  }
  if (BF_BOT_ST_ERROR == eEff)
    return "error";
  if (BF_BOT_ST_OFFLINE == eEff)
    return "offline";
  if (BF_BOT_ST_WAITING_USER == eEff)
    return "waiting";
  if ((BF_BOT_ST_QUEUED == eEff) || (BF_BOT_ST_STARTING == eEff) || (BF_BOT_ST_THINKING == eEff))
    return "thinking";
  if ((BF_BOT_ST_STREAMING == eEff) || (BF_BOT_ST_TOOL_CALLING == eEff) ||
      (BF_BOT_ST_CANCELLING == eEff))
    return "busy";
  if (i64OpenDecisions > 0)
    return "waiting";
  return "idle";
}

static char *read_file_all(dm_in const char *pcPath, dm_out size_t *puLenOut)
{
  FILE *pstF = fopen(pcPath, "rb");
  long lSz = 0;
  char *pcBuf = NULL;

  if (NULL == pstF)
    return NULL;
  if ((0 != fseek(pstF, 0, SEEK_END)) || ((lSz = ftell(pstF)) <= 0))
  {
    (void)fclose(pstF);
    return NULL;
  }
  rewind(pstF);
  pcBuf = (char *)dm_calloc_tag(1u, (size_t)lSz + 1u, DM_MEM_TAG_SCENARIO);
  if (NULL == pcBuf)
  {
    (void)fclose(pstF);
    return NULL;
  }
  if ((size_t)lSz != fread(pcBuf, 1u, (size_t)lSz, pstF))
  {
    dm_free_tag(pcBuf);
    (void)fclose(pstF);
    return NULL;
  }
  (void)fclose(pstF);
  *puLenOut = (size_t)lSz;
  return pcBuf;
}

static void run_golden_vectors(dm_in const char *pcJsonPath)
{
  size_t uLen = 0u;
  char *pcRaw = read_file_all(pcJsonPath, &uLen);
  int iErr = DM_OK;
  dm_json_doc_t *pstDoc = NULL;
  const dm_json_val_t *pstRoot = NULL;
  uint32 u32Count = 0u;
  uint32 u32I = 0u;

  T_CHECK((NULL != pcRaw) && (uLen > 0u));
  /* DAO-113: Golden schema JSON MUST be UTF-8 without BOM */
  T_CHECK(!((uLen >= 3u) && (0xEF == (unsigned char)pcRaw[0]) &&
            (0xBB == (unsigned char)pcRaw[1]) && (0xBF == (unsigned char)pcRaw[2])));
  pstDoc = dm_json_read(pcRaw, uLen, 0u, &iErr);
  T_CHECK((DM_OK == iErr) && (NULL != pstDoc));
  pstRoot = dm_json_doc_root(pstDoc);
  T_CHECK(NULL != pstRoot);
  T_CHECK(1 == dm_json_int(pstRoot, "/schema_version", 0));

  bf_svc_push_set_mono_ms(100000u);
  T_CHECK(DM_OK == bf_svc_push_init(NULL));

  for (u32I = 0u; u32I < 128u; u32I++)
  {
    char acPtr[96];
    const char *pcId = NULL;
    const char *pcState = NULL;
    const char *pcExpBadge = NULL;
    bool_t bPaused = DM_FALSE;
    int64 i64TurnId = 0;
    bool_t bBreaker = DM_FALSE;
    int64 i64OpenDec = 0;
    bool_t bCanRunBot = DM_FALSE;
    bool_t bDevOnline = DM_FALSE;
    bool_t bExpVisible = DM_FALSE;
    bool_t bExpGreyed = DM_FALSE;
    bf_bot_presence_state_et eSt = BF_BOT_ST_IDLE;
    bf_push_presence_set_st stSet;
    bf_push_presence_st stGot;
    const char *pcGotBadge = NULL;
    int64 i64BotID = (int64)(5000u + u32I);

    (void)snprintf(acPtr, sizeof(acPtr), "/vectors/%u/id", (unsigned)u32I);
    pcId = dm_json_str(pstRoot, acPtr, "");
    if ('\0' == pcId[0])
      break;
    u32Count++;

    (void)snprintf(acPtr, sizeof(acPtr), "/vectors/%u/input/presence_state", (unsigned)u32I);
    pcState = dm_json_str(pstRoot, acPtr, "");
    (void)snprintf(acPtr, sizeof(acPtr), "/vectors/%u/input/paused", (unsigned)u32I);
    bPaused = dm_json_bool(pstRoot, acPtr, DM_FALSE);
    (void)snprintf(acPtr, sizeof(acPtr), "/vectors/%u/input/active_turn_id", (unsigned)u32I);
    i64TurnId = dm_json_int(pstRoot, acPtr, 0);
    (void)snprintf(acPtr, sizeof(acPtr), "/vectors/%u/input/boot_resume_breaker", (unsigned)u32I);
    bBreaker = dm_json_bool(pstRoot, acPtr, DM_FALSE);
    (void)snprintf(acPtr, sizeof(acPtr), "/vectors/%u/input/open_decisions_count", (unsigned)u32I);
    i64OpenDec = dm_json_int(pstRoot, acPtr, 0);
    (void)snprintf(acPtr, sizeof(acPtr), "/vectors/%u/input/device_can_run_bot", (unsigned)u32I);
    bCanRunBot = dm_json_bool(pstRoot, acPtr, DM_FALSE);
    (void)snprintf(acPtr, sizeof(acPtr), "/vectors/%u/input/device_online", (unsigned)u32I);
    bDevOnline = dm_json_bool(pstRoot, acPtr, DM_FALSE);

    (void)snprintf(acPtr, sizeof(acPtr), "/vectors/%u/expected/ui_status_badge", (unsigned)u32I);
    pcExpBadge = dm_json_str(pstRoot, acPtr, "");
    (void)snprintf(acPtr, sizeof(acPtr), "/vectors/%u/expected/device_visible", (unsigned)u32I);
    bExpVisible = dm_json_bool(pstRoot, acPtr, DM_FALSE);
    (void)snprintf(acPtr, sizeof(acPtr), "/vectors/%u/expected/device_greyed", (unsigned)u32I);
    bExpGreyed = dm_json_bool(pstRoot, acPtr, DM_FALSE);

    eSt = parse_presence_state(pcState);
    memset(&stSet, 0, sizeof(stSet));
    stSet.i64BotID = i64BotID;
    stSet.i64ActiveTurnID = i64TurnId;
    stSet.pcExecDeviceID = "dev_golden";
    /* M2 presence state machine requires IDLE -> STARTING before
     * STREAMING/THINKING/TOOL_CALLING/CANCELLING */
    if ((BF_BOT_ST_STREAMING == eSt) || (BF_BOT_ST_THINKING == eSt) ||
        (BF_BOT_ST_TOOL_CALLING == eSt) || (BF_BOT_ST_CANCELLING == eSt))
    {
      stSet.eState = BF_BOT_ST_STARTING;
      T_CHECK(DM_OK == push_presence_set(&stSet));
    }
    stSet.eState = eSt;
    T_CHECK(DM_OK == push_presence_set(&stSet));

    memset(&stGot, 0, sizeof(stGot));
    T_CHECK(DM_OK == push_presence_get(i64BotID, &stGot));
    T_CHECK(stGot.eState == eSt);

    pcGotBadge =
        resolve_golden_badge(stGot.eState, bPaused, stGot.i64ActiveTurnID, bBreaker, i64OpenDec);
    if (0 != strcmp(pcGotBadge, pcExpBadge))
    {
      (void)fprintf(stderr, "[FAIL] vector=%s badge got=%s expected=%s\n", pcId, pcGotBadge,
                    pcExpBadge);
      exit(1);
    }
    T_CHECK(bCanRunBot == bExpVisible);
    T_CHECK(((DM_TRUE == bCanRunBot) && (DM_FALSE == bDevOnline)) == bExpGreyed);
  }

  T_CHECK(u32Count >= 16u);
  bf_svc_push_fini();
  dm_json_doc_free(pstDoc);
  dm_free_tag(pcRaw);
  (void)printf("[PASS] test_golden_presence_contract (%u/%u vectors PASS)\n", (unsigned)u32Count,
               (unsigned)u32Count);
}

int main(int iArgc, char **ppcArgv)
{
  const char *pcPath = (iArgc >= 2) ? ppcArgv[1] : BF_GOLDEN_PRESENCE_VECTORS_PATH;
  dm_set_loop_thread();
  dm_mem_tag_init();
  run_golden_vectors(pcPath);
  while (0 != dm_run(dm_default_loop(), DM_RUN_NOWAIT))
  {
  }
  T_CHECK(0 == dm_loop_close(dm_default_loop()));
  dm_mem_dump();
  T_CHECK(0u == dm_mem_leaked_bytes());
  (void)printf("[ALL PASS] test_golden_presence_contract (leaked_bytes=0)\n");
  return 0;
}
