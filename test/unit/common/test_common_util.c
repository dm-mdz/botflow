/**
 ******************************************************************************
 * @file    test_common_util.c
 * @brief   BotFlow L1 src/common 公共工具单元测试（BF-319）：
 *          - bf_str_copy（正常/空串/NULL/零容量/截断/重叠）；
 *          - bf_now_utc_ms / bf_now_mono_ms（有效范围与单调不减）；
 *          - bf_jbuf_*（惰性初始化/预分配/自定义 tag/整数与 JSON 转义/
 *            倍增扩容/上限与 SIZE_MAX 溢出保护/重复 fini/0 泄漏）。
 ******************************************************************************
 */

#include "bf_mem_tags.h"
#include "common/bf_common_util.h"
#include "common/bf_jbuf.h"

#include <dm/mem.h>

#include <limits.h>
#include <stdio.h>
#include <string.h>

#define ASSERT_TRUE(cond)                                                                          \
  do                                                                                               \
  {                                                                                                \
    if (!(cond))                                                                                   \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: assertion failed: %s\n", __FILE__, __LINE__, #cond);          \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

#define ASSERT_EQ_INT(a, b)                                                                        \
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

#define ASSERT_EQ_STR(a, b)                                                                        \
  do                                                                                               \
  {                                                                                                \
    const char *_sa = (a);                                                                         \
    const char *_sb = (b);                                                                         \
    if ((NULL == _sa) || (NULL == _sb) || (0 != strcmp(_sa, _sb)))                                 \
    {                                                                                              \
      fprintf(stderr, "[FAIL] %s:%d: '%s' != '%s'\n", __FILE__, __LINE__,                          \
              (NULL != _sa) ? _sa : "(null)", (NULL != _sb) ? _sb : "(null)");                     \
      return 1;                                                                                    \
    }                                                                                              \
  } while (0)

static int test_str_copy_and_clocks(void)
{
  char acBuf[8];
  char acOverlap[16] = "abcdef123456";
  int64 i64Utc = 0;
  int64 i64Mono1 = 0;
  int64 i64Mono2 = 0;

  /* 正常拷贝、空串、NULL、零容量、截断、重叠 */
  bf_str_copy(NULL, 8u, "abc");
  memset(acBuf, 'X', sizeof(acBuf));
  bf_str_copy(acBuf, 0u, "abc");
  ASSERT_EQ_INT(acBuf[0], 'X');

  bf_str_copy(acBuf, sizeof(acBuf), NULL);
  ASSERT_EQ_STR(acBuf, "");

  bf_str_copy(acBuf, sizeof(acBuf), "");
  ASSERT_EQ_STR(acBuf, "");

  bf_str_copy(acBuf, sizeof(acBuf), "hello");
  ASSERT_EQ_STR(acBuf, "hello");

  bf_str_copy(acBuf, sizeof(acBuf), "0123456789");
  ASSERT_EQ_STR(acBuf, "0123456");

  bf_str_copy(acOverlap, sizeof(acOverlap), acOverlap + 3);
  ASSERT_EQ_STR(acOverlap, "def123456");

  /* UTC 与单调时钟 */
  i64Utc = bf_now_utc_ms();
  i64Mono1 = bf_now_mono_ms();
  i64Mono2 = bf_now_mono_ms();
  ASSERT_TRUE(i64Utc > 1700000000000LL);
  ASSERT_TRUE(i64Mono1 >= 0);
  ASSERT_TRUE(i64Mono2 >= i64Mono1);
  return 0;
}

static int test_jbuf_basic_and_json_escape(void)
{
  bf_jbuf_st stB;
  const char acCtrl[] = {'a', '"', '\\', '\b', '\f', '\n', '\r', '\t', 0x01, 0x1F, 'z', '\0'};

  ASSERT_EQ_INT(bf_jbuf_init(&stB, 0u, BF_MEM_TAG_HTTP), DM_OK);
  ASSERT_TRUE(NULL == stB.pcBuf);
  ASSERT_EQ_INT(stB.iMemTag, BF_MEM_TAG_HTTP);

  ASSERT_EQ_INT(bf_jbuf_append_c(&stB, '{'), DM_OK);
  ASSERT_EQ_INT(bf_jbuf_append_json_str(&stB, "k"), DM_OK);
  ASSERT_EQ_INT(bf_jbuf_append_s(&stB, ":"), DM_OK);
  ASSERT_EQ_INT(bf_jbuf_append_json_str(&stB, acCtrl), DM_OK);
  ASSERT_EQ_INT(bf_jbuf_append_s(&stB, ",\"nil\":"), DM_OK);
  ASSERT_EQ_INT(bf_jbuf_append_json_str(&stB, NULL), DM_OK);
  ASSERT_EQ_INT(bf_jbuf_append_s(&stB, ",\"min\":"), DM_OK);
  ASSERT_EQ_INT(bf_jbuf_append_i64(&stB, (-9223372036854775807LL - 1LL)), DM_OK);
  ASSERT_EQ_INT(bf_jbuf_append_s(&stB, ",\"max\":"), DM_OK);
  ASSERT_EQ_INT(bf_jbuf_append_u64(&stB, 18446744073709551615ULL), DM_OK);
  ASSERT_EQ_INT(bf_jbuf_append_n(&stB, NULL, 0u), DM_OK);
  ASSERT_EQ_INT(bf_jbuf_append_s(&stB, NULL), DM_OK);
  ASSERT_EQ_INT(bf_jbuf_append_c(&stB, '}'), DM_OK);

  ASSERT_EQ_STR(stB.pcBuf, "{\"k\":\"a\\\"\\\\\\b\\f\\n\\r\\t\\u0001\\u001fz\","
                           "\"nil\":\"\",\"min\":-9223372036854775808,"
                           "\"max\":18446744073709551615}");
  ASSERT_EQ_INT(stB.uLen, strlen(stB.pcBuf));
  ASSERT_TRUE(DM_FALSE == stB.bOom);

  bf_jbuf_fini(&stB);
  bf_jbuf_fini(&stB); /* 重复释放安全 */
  return 0;
}

static int test_jbuf_growth_and_overflow_guards(void)
{
  bf_jbuf_st stB;
  uint32 u32I = 0u;

  /* 多轮倍增扩容 */
  ASSERT_EQ_INT(bf_jbuf_init(&stB, 16u, 0), DM_OK);
  ASSERT_TRUE(stB.uCap >= 16u);
  for (u32I = 0u; u32I < 256u; u32I++)
  {
    ASSERT_EQ_INT(bf_jbuf_append_n(&stB, "0123456789abcdef", 16u), DM_OK);
  }
  ASSERT_EQ_INT(stB.uLen, 256u * 16u);
  ASSERT_EQ_INT(stB.pcBuf[stB.uLen], '\0');
  bf_jbuf_fini(&stB);

  /* uMaxCap 上限拦截与粘性 bOom */
  ASSERT_EQ_INT(bf_jbuf_init(&stB, 0u, 0), DM_OK);
  stB.uMaxCap = 32u;
  ASSERT_EQ_INT(bf_jbuf_append_s(&stB, "01234567890123456789"), DM_OK);
  ASSERT_EQ_INT(bf_jbuf_append_s(&stB, "overflow_beyond_32_bytes"), DM_OVERFLOW);
  ASSERT_TRUE(DM_TRUE == stB.bOom);
  ASSERT_EQ_INT(bf_jbuf_append_s(&stB, "x"), DM_ALLOC);
  bf_jbuf_fini(&stB);

  /* SIZE_MAX 整数溢出保护 */
  ASSERT_EQ_INT(bf_jbuf_init(&stB, 8u, 0), DM_OK);
  ASSERT_EQ_INT(bf_jbuf_reserve(&stB, SIZE_MAX), DM_OVERFLOW);
  ASSERT_TRUE(DM_TRUE == stB.bOom);
  bf_jbuf_fini(&stB);

  /* NULL 参数保护 */
  ASSERT_EQ_INT(bf_jbuf_init(NULL, 8u, 0), DM_INVALID);
  ASSERT_EQ_INT(bf_jbuf_reserve(NULL, 8u), DM_INVALID);
  ASSERT_EQ_INT(bf_jbuf_append_n(NULL, "a", 1u), DM_INVALID);
  bf_jbuf_fini(NULL);
  return 0;
}

int main(void)
{
  size_t uLeak = 0u;

  dm_mem_tag_init();
  bf_mem_tags_init();

  if (0 != test_str_copy_and_clocks())
  {
    return 1;
  }
  if (0 != test_jbuf_basic_and_json_escape())
  {
    return 1;
  }
  if (0 != test_jbuf_growth_and_overflow_guards())
  {
    return 1;
  }

  uLeak = dm_mem_leaked_bytes();
  if (0u != uLeak)
  {
    dm_mem_dump();
    fprintf(stderr, "[FAIL] test_common_util leaked %llu bytes\n", (unsigned long long)uLeak);
    return 1;
  }
  printf("[PASS] test_common_util (0 bytes leaked)\n");
  return 0;
}
