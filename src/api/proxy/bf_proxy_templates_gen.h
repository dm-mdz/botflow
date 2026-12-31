/* GENERATED FROM schema/proxy_templates.json sha256:5e5977ec6736e07cbc85eda5c8ea765e89c94db2e8820a896b1a2900816f7553 DO NOT EDIT */
/**
 ******************************************************************************
 * @file    bf_proxy_templates_gen.h
 * @brief   Auto-generated read-only proxy pool preset templates (BF-794):
 *          8 families / 14 single-protocol pure variants derived solely from
 *          schema/proxy_templates.json (zero hardcoded secrets).
 ******************************************************************************
 */
#ifndef BF_PROXY_TEMPLATES_GEN_H
#define BF_PROXY_TEMPLATES_GEN_H

#include <dm/type.h>
#include <string.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BF_PROXY_TEMPLATES_SCHEMA_VERSION 1u
#define BF_PROXY_TEMPLATE_COUNT 14u
#define BF_PROXY_TEMPLATE_FAMILY_COUNT 8u
#define BF_PROXY_TEMPLATE_ALT_URLS_MAX 4u
#define BF_PROXY_TEMPLATE_MODEL_MAX 4u
#define BF_PROXY_TEMPLATE_HEADERS_MAX 4u

typedef struct bf_proxy_tpl_model
{
  const char *pcID;
  const char *pcName;
  uint32 u32ContextWindow;
  uint32 u32MaxOutputTokens;
  bool_t bReasoning;
} bf_proxy_tpl_model_st;

typedef struct bf_proxy_tpl_header
{
  const char *pcKey;
  const char *pcValue;
} bf_proxy_tpl_header_st;

typedef struct bf_proxy_template_def
{
  const char *pcID;
  const char *pcGroup;
  const char *pcLabel;
  const char *pcProtocol;
  const char *pcWireApi;
  const char *pcDefaultVendor;
  const char *pcBaseUrl;
  const char *apcAltBaseUrls[BF_PROXY_TEMPLATE_ALT_URLS_MAX];
  uint32 u32AltBaseUrlCount;
  const char *pcAuthMode;
  bool_t bAllowXApiKey;
  const char *pcProbePath;
  const char *pcOpencodeNpm;
  bool_t bSetCacheKey;
  const char *pcDefaultModelMapJson;
  bf_proxy_tpl_header_st astExtraHeaders[BF_PROXY_TEMPLATE_HEADERS_MAX];
  uint32 u32ExtraHeaderCount;
  bf_proxy_tpl_model_st astModels[BF_PROXY_TEMPLATE_MODEL_MAX];
  uint32 u32ModelCount;
  bool_t bEditableBaseUrl;
  bool_t bRequiresExplicitUrl;
  bool_t bRequiresExplicitModels;
  bool_t bAllowSelfSigned;
} bf_proxy_template_def_st;

static const bf_proxy_template_def_st g_astBfProxyTemplates[BF_PROXY_TEMPLATE_COUNT] = {
  {"zhipu-glm-anthropic", "zhipu", "智谱 GLM（Anthropic 兼容）", "anthropic_compat", "anthropic_messages", "claude", "https://open.bigmodel.cn/api/anthropic", {"https://api.z.ai/api/anthropic", NULL, NULL, NULL}, 1u, "bearer", DM_TRUE, "/v1/models", "@ai-sdk/anthropic", DM_TRUE, "{\"*\":\"glm-5.4\"}", {{NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}}, 0u, {{"glm-5.4", "GLM-5.4", 1048576u, 131072u, DM_TRUE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}}, 1u, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE},
  {"zhipu-glm-openai", "zhipu", "智谱 GLM（OpenAI 兼容）", "openai_compat", "responses_or_chat", "opencode", "https://open.bigmodel.cn/api/coding/paas/v4", {"https://open.bigmodel.cn/api/paas/v4", "https://open.bigmodel.cn/api/v1", "https://api.z.ai/api/coding/paas/v4", NULL}, 3u, "bearer", DM_FALSE, "/models", "@ai-sdk/openai-compatible", DM_TRUE, "{}", {{NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}}, 0u, {{"glm-5.4", "GLM-5.4", 1048576u, 131072u, DM_TRUE}, {"glm-5.3-flash", "GLM-5.3 Flash", 1000000u, 128000u, DM_TRUE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}}, 2u, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE},
  {"minimax-anthropic", "minimax", "MiniMax（Anthropic 兼容）", "anthropic_compat", "anthropic_messages", "claude", "https://api.minimax.cn/anthropic", {"https://api.minimax.io/anthropic", NULL, NULL, NULL}, 1u, "bearer", DM_TRUE, "/v1/models", "@ai-sdk/anthropic", DM_TRUE, "{\"*\":\"MiniMax-M4\"}", {{NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}}, 0u, {{"MiniMax-M4", "MiniMax M4", 1000000u, 128000u, DM_TRUE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}}, 1u, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE},
  {"minimax-openai", "minimax", "MiniMax（OpenAI 兼容）", "openai_compat", "responses_or_chat", "opencode", "https://api.minimax.cn/v1", {"https://api.minimax.io/v1", NULL, NULL, NULL}, 1u, "bearer", DM_FALSE, "/models", "@ai-sdk/openai-compatible", DM_TRUE, "{}", {{NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}}, 0u, {{"MiniMax-M4", "MiniMax M4", 1000000u, 128000u, DM_TRUE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}}, 1u, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE},
  {"doubao-coding-anthropic", "doubao", "字节豆包 / 火山方舟 Ark（Anthropic 兼容）", "anthropic_compat", "anthropic_messages", "claude", "https://ark.cn-beijing.volces.com/api/coding", {"https://ark.cn-beijing.volces.com/api/compatible", "https://ark.cn-beijing.volces.com/api/plan", NULL, NULL}, 2u, "bearer", DM_TRUE, "/v1/models", "@ai-sdk/anthropic", DM_TRUE, "{\"*\":\"ark-code-latest\"}", {{NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}}, 0u, {{"ark-code-latest", "Ark Code Latest", 256000u, 32768u, DM_TRUE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}}, 1u, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE},
  {"doubao-ark-openai", "doubao", "字节豆包 / 火山方舟 Ark（OpenAI 兼容）", "openai_compat", "responses_or_chat", "opencode", "https://ark.cn-beijing.volces.com/api/coding/v3", {"https://ark.cn-beijing.volces.com/api/v3", "https://ark.cn-beijing.volces.com/api/plan/v3", NULL, NULL}, 2u, "bearer", DM_FALSE, "/models", "@ai-sdk/openai-compatible", DM_TRUE, "{}", {{NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}}, 0u, {{"ark-code-latest", "Ark Code Latest", 256000u, 32768u, DM_TRUE}, {"doubao-seed-2-1-pro-260915", "Doubao Seed 2.1 Pro", 262144u, 32768u, DM_TRUE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}}, 2u, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE},
  {"xai-grok", "xai", "xAI Grok（OpenAI 兼容）", "openai_compat", "responses_or_chat", "opencode", "https://api.x.ai/v1", {NULL, NULL, NULL, NULL}, 0u, "bearer", DM_FALSE, "/models", "@ai-sdk/openai-compatible", DM_TRUE, "{}", {{NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}}, 0u, {{"grok-4.7", "Grok 4.7", 500000u, 65536u, DM_TRUE}, {"grok-4.5", "Grok 4.5", 500000u, 65536u, DM_TRUE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}}, 2u, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE},
  {"dashscope-qwen-anthropic", "dashscope", "阿里云百炼 / DashScope Qwen（Anthropic 兼容）", "anthropic_compat", "anthropic_messages", "claude", "https://dashscope.aliyuncs.com/apps/anthropic", {"https://maas.qianwenaiapi.com/apps/anthropic", "https://coding-intl.dashscope.aliyuncs.com/apps/anthropic", NULL, NULL}, 2u, "bearer", DM_TRUE, "/v1/models", "@ai-sdk/anthropic", DM_TRUE, "{\"*\":\"qwen3.8-max\"}", {{NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}}, 0u, {{"qwen3.8-max", "Qwen3.8 Max", 983616u, 65536u, DM_TRUE}, {"qwen3.7-plus", "Qwen3.7 Plus", 1000000u, 65536u, DM_TRUE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}}, 2u, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE},
  {"dashscope-qwen-openai", "dashscope", "阿里云百炼 / DashScope Qwen（OpenAI 兼容）", "openai_compat", "responses_or_chat", "opencode", "https://dashscope.aliyuncs.com/compatible-mode/v1", {"https://maas.qianwenaiapi.com/compatible-mode/v1", "https://dashscope-intl.aliyuncs.com/compatible-mode/v1", NULL, NULL}, 2u, "bearer", DM_FALSE, "/models", "@ai-sdk/openai-compatible", DM_TRUE, "{}", {{NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}}, 0u, {{"qwen3.8-max", "Qwen3.8 Max", 983616u, 65536u, DM_TRUE}, {"qwen3-coder-plus", "Qwen3 Coder Plus", 262144u, 65536u, DM_TRUE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}}, 2u, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE},
  {"moonshot-kimi-anthropic", "kimi", "月之暗面 Moonshot / Kimi（Anthropic 兼容）", "anthropic_compat", "anthropic_messages", "claude", "https://api.kimi.com/coding", {"https://api.kimi.ai/coding", "https://api.moonshot.cn/anthropic", "https://api.moonshot.ai/anthropic", NULL}, 3u, "bearer", DM_TRUE, "/v1/models", "@ai-sdk/anthropic", DM_TRUE, "{\"*\":\"kimi-for-coding\"}", {{NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}}, 0u, {{"kimi-for-coding", "Kimi for Coding", 1048576u, 131072u, DM_TRUE}, {"kimi-k3.1-pro", "Kimi K3.1 Pro", 1048576u, 131072u, DM_TRUE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}}, 2u, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE},
  {"moonshot-kimi-openai", "kimi", "月之暗面 Moonshot / Kimi（OpenAI 兼容）", "openai_compat", "responses_or_chat", "opencode", "https://api.moonshot.cn/v1", {"https://api.moonshot.ai/v1", "https://api.kimi.com/coding/v1", "https://api.kimi.ai/coding/v1", NULL}, 3u, "bearer", DM_FALSE, "/models", "@ai-sdk/openai-compatible", DM_TRUE, "{}", {{NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}}, 0u, {{"kimi-k3.1-pro", "Kimi K3.1 Pro", 1048576u, 131072u, DM_TRUE}, {"kimi-k3.1-pro-highspeed", "Kimi K3.1 Pro Highspeed", 1048576u, 131072u, DM_TRUE}, {"kimi-for-coding", "Kimi for Coding", 1048576u, 131072u, DM_TRUE}, {NULL, NULL, 0u, 0u, DM_FALSE}}, 3u, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE},
  {"openrouter-openai", "openrouter", "OpenRouter（OpenAI 兼容）", "openai_compat", "responses_or_chat", "opencode", "https://openrouter.ai/api/v1", {NULL, NULL, NULL, NULL}, 0u, "bearer", DM_FALSE, "/models", "@ai-sdk/openai-compatible", DM_TRUE, "{}", {{"X-Title", "BotFlow"}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}}, 1u, {{"anthropic/claude-sonnet-5.5", "Claude Sonnet 5.5 (OpenRouter)", 1000000u, 128000u, DM_TRUE}, {"openai/gpt-5", "GPT-5 (OpenRouter)", 400000u, 128000u, DM_TRUE}, {"google/gemini-2.5-pro", "Gemini 2.5 Pro (OpenRouter)", 1048576u, 65536u, DM_TRUE}, {NULL, NULL, 0u, 0u, DM_FALSE}}, 3u, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE},
  {"openrouter-anthropic", "openrouter", "OpenRouter（Anthropic 兼容）", "anthropic_compat", "anthropic_messages", "claude", "https://openrouter.ai/api", {NULL, NULL, NULL, NULL}, 0u, "bearer", DM_TRUE, "/v1/models", "@ai-sdk/anthropic", DM_TRUE, "{\"*\":\"anthropic/claude-sonnet-5.5\"}", {{"X-Title", "BotFlow"}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}}, 1u, {{"anthropic/claude-sonnet-5.5", "Claude Sonnet 5.5 (OpenRouter)", 1000000u, 128000u, DM_TRUE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}}, 1u, DM_TRUE, DM_FALSE, DM_FALSE, DM_FALSE},
  {"newapi-oneapi", "newapi", "NewAPI / OneAPI 自定义聚合网关", "openai_compat", "responses_or_chat", "opencode", "", {NULL, NULL, NULL, NULL}, 0u, "bearer", DM_TRUE, "/models", "@ai-sdk/openai-compatible", DM_TRUE, "{}", {{NULL, NULL}, {NULL, NULL}, {NULL, NULL}, {NULL, NULL}}, 0u, {{NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}, {NULL, NULL, 0u, 0u, DM_FALSE}}, 0u, DM_TRUE, DM_TRUE, DM_TRUE, DM_TRUE}
};

/* Inline readonly lookup helpers (also prevents -Wunused-const-variable) */
static inline const bf_proxy_template_def_st *
bf_proxy_template_by_id(dm_in const char *pcTemplateID)
{
  uint32 u32I = 0u;
  if (NULL == pcTemplateID)
  {
    return NULL;
  }
  for (u32I = 0u; u32I < BF_PROXY_TEMPLATE_COUNT; u32I++)
  {
    if (0 == strcmp(g_astBfProxyTemplates[u32I].pcID, pcTemplateID))
    {
      return &g_astBfProxyTemplates[u32I];
    }
  }
  return NULL;
}

static inline const bf_proxy_template_def_st *bf_proxy_template_at(dm_in uint32 u32Idx)
{
  if (u32Idx >= BF_PROXY_TEMPLATE_COUNT)
  {
    return NULL;
  }
  return &g_astBfProxyTemplates[u32Idx];
}

#ifdef __cplusplus
}
#endif

#endif /* BF_PROXY_TEMPLATES_GEN_H */
