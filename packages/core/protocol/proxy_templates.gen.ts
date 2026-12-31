// GENERATED FROM schema/proxy_templates.json sha256:5e5977ec6736e07cbc85eda5c8ea765e89c94db2e8820a896b1a2900816f7553 DO NOT EDIT

export const PROXY_TEMPLATES_SCHEMA_VERSION = 1 as const;
export const PROXY_TEMPLATES_VERSION = "3.0.0" as const;

export type ProxyTemplateProtocol = "anthropic_compat" | "openai_compat";

export interface ProxyTemplateSuggestedModel {
  readonly id: string;
  readonly name: string;
  readonly context_window: number;
  readonly max_output_tokens: number;
  readonly reasoning: boolean;
}

export interface ProxyTemplateItem {
  readonly id: string;
  readonly group: string;
  readonly label: string;
  readonly protocol: ProxyTemplateProtocol;
  readonly wire_api: string;
  readonly default_vendor: string;
  readonly compatible_clis: readonly string[];
  readonly base_url: string;
  readonly alt_base_urls: readonly string[];
  readonly auth_mode: string;
  readonly allow_x_api_key: boolean;
  readonly probe_path: string;
  readonly opencode_npm: string;
  readonly set_cache_key: boolean;
  readonly extra_headers: Readonly<Record<string, string>>;
  readonly default_model_map: Readonly<Record<string, string>>;
  readonly suggested_models: readonly ProxyTemplateSuggestedModel[];
  readonly key_hint: string;
  readonly editable_base_url: boolean;
  readonly requires_explicit_url: boolean;
  readonly requires_explicit_models: boolean;
  readonly allow_self_signed: boolean;
  readonly proposed_opencode_adapter: boolean;
  readonly allowed_protocols?: readonly ProxyTemplateProtocol[];
  readonly base_url_placeholder?: string;
}

export const PROXY_TEMPLATES: readonly ProxyTemplateItem[] = [
  {
    "id": "zhipu-glm-anthropic",
    "group": "zhipu",
    "label": "智谱 GLM（Anthropic 兼容）",
    "protocol": "anthropic_compat",
    "wire_api": "anthropic_messages",
    "default_vendor": "claude",
    "compatible_clis": [
      "claude",
      "opencode"
    ],
    "base_url": "https://open.bigmodel.cn/api/anthropic",
    "alt_base_urls": [
      "https://api.z.ai/api/anthropic"
    ],
    "auth_mode": "bearer",
    "allow_x_api_key": true,
    "probe_path": "/v1/models",
    "opencode_npm": "@ai-sdk/anthropic",
    "set_cache_key": true,
    "extra_headers": {},
    "default_model_map": {
      "*": "glm-5.4"
    },
    "suggested_models": [
      {
        "id": "glm-5.4",
        "name": "GLM-5.4",
        "context_window": 1048576,
        "max_output_tokens": 131072,
        "reasoning": true
      }
    ],
    "key_hint": "智谱 BigModel / Z.AI API Key",
    "editable_base_url": true,
    "requires_explicit_url": false,
    "requires_explicit_models": false,
    "allow_self_signed": false,
    "proposed_opencode_adapter": false
  },
  {
    "id": "zhipu-glm-openai",
    "group": "zhipu",
    "label": "智谱 GLM（OpenAI 兼容）",
    "protocol": "openai_compat",
    "wire_api": "responses_or_chat",
    "default_vendor": "opencode",
    "compatible_clis": [
      "opencode",
      "codex"
    ],
    "base_url": "https://open.bigmodel.cn/api/coding/paas/v4",
    "alt_base_urls": [
      "https://open.bigmodel.cn/api/paas/v4",
      "https://open.bigmodel.cn/api/v1",
      "https://api.z.ai/api/coding/paas/v4"
    ],
    "auth_mode": "bearer",
    "allow_x_api_key": false,
    "probe_path": "/models",
    "opencode_npm": "@ai-sdk/openai-compatible",
    "set_cache_key": true,
    "extra_headers": {},
    "default_model_map": {},
    "suggested_models": [
      {
        "id": "glm-5.4",
        "name": "GLM-5.4",
        "context_window": 1048576,
        "max_output_tokens": 131072,
        "reasoning": true
      },
      {
        "id": "glm-5.3-flash",
        "name": "GLM-5.3 Flash",
        "context_window": 1000000,
        "max_output_tokens": 128000,
        "reasoning": true
      }
    ],
    "key_hint": "智谱 BigModel / Z.AI API Key",
    "editable_base_url": true,
    "requires_explicit_url": false,
    "requires_explicit_models": false,
    "allow_self_signed": false,
    "proposed_opencode_adapter": false
  },
  {
    "id": "minimax-anthropic",
    "group": "minimax",
    "label": "MiniMax（Anthropic 兼容）",
    "protocol": "anthropic_compat",
    "wire_api": "anthropic_messages",
    "default_vendor": "claude",
    "compatible_clis": [
      "claude",
      "opencode"
    ],
    "base_url": "https://api.minimax.cn/anthropic",
    "alt_base_urls": [
      "https://api.minimax.io/anthropic"
    ],
    "auth_mode": "bearer",
    "allow_x_api_key": true,
    "probe_path": "/v1/models",
    "opencode_npm": "@ai-sdk/anthropic",
    "set_cache_key": true,
    "extra_headers": {},
    "default_model_map": {
      "*": "MiniMax-M4"
    },
    "suggested_models": [
      {
        "id": "MiniMax-M4",
        "name": "MiniMax M4",
        "context_window": 1000000,
        "max_output_tokens": 128000,
        "reasoning": true
      }
    ],
    "key_hint": "MiniMax API Key",
    "editable_base_url": true,
    "requires_explicit_url": false,
    "requires_explicit_models": false,
    "allow_self_signed": false,
    "proposed_opencode_adapter": false
  },
  {
    "id": "minimax-openai",
    "group": "minimax",
    "label": "MiniMax（OpenAI 兼容）",
    "protocol": "openai_compat",
    "wire_api": "responses_or_chat",
    "default_vendor": "opencode",
    "compatible_clis": [
      "opencode",
      "codex"
    ],
    "base_url": "https://api.minimax.cn/v1",
    "alt_base_urls": [
      "https://api.minimax.io/v1"
    ],
    "auth_mode": "bearer",
    "allow_x_api_key": false,
    "probe_path": "/models",
    "opencode_npm": "@ai-sdk/openai-compatible",
    "set_cache_key": true,
    "extra_headers": {},
    "default_model_map": {},
    "suggested_models": [
      {
        "id": "MiniMax-M4",
        "name": "MiniMax M4",
        "context_window": 1000000,
        "max_output_tokens": 128000,
        "reasoning": true
      }
    ],
    "key_hint": "MiniMax API Key",
    "editable_base_url": true,
    "requires_explicit_url": false,
    "requires_explicit_models": false,
    "allow_self_signed": false,
    "proposed_opencode_adapter": false
  },
  {
    "id": "doubao-coding-anthropic",
    "group": "doubao",
    "label": "字节豆包 / 火山方舟 Ark（Anthropic 兼容）",
    "protocol": "anthropic_compat",
    "wire_api": "anthropic_messages",
    "default_vendor": "claude",
    "compatible_clis": [
      "claude",
      "opencode"
    ],
    "base_url": "https://ark.cn-beijing.volces.com/api/coding",
    "alt_base_urls": [
      "https://ark.cn-beijing.volces.com/api/compatible",
      "https://ark.cn-beijing.volces.com/api/plan"
    ],
    "auth_mode": "bearer",
    "allow_x_api_key": true,
    "probe_path": "/v1/models",
    "opencode_npm": "@ai-sdk/anthropic",
    "set_cache_key": true,
    "extra_headers": {},
    "default_model_map": {
      "*": "ark-code-latest"
    },
    "suggested_models": [
      {
        "id": "ark-code-latest",
        "name": "Ark Code Latest",
        "context_window": 256000,
        "max_output_tokens": 32768,
        "reasoning": true
      }
    ],
    "key_hint": "火山方舟 Volcengine Ark API Key",
    "editable_base_url": true,
    "requires_explicit_url": false,
    "requires_explicit_models": false,
    "allow_self_signed": false,
    "proposed_opencode_adapter": false
  },
  {
    "id": "doubao-ark-openai",
    "group": "doubao",
    "label": "字节豆包 / 火山方舟 Ark（OpenAI 兼容）",
    "protocol": "openai_compat",
    "wire_api": "responses_or_chat",
    "default_vendor": "opencode",
    "compatible_clis": [
      "opencode",
      "codex"
    ],
    "base_url": "https://ark.cn-beijing.volces.com/api/coding/v3",
    "alt_base_urls": [
      "https://ark.cn-beijing.volces.com/api/v3",
      "https://ark.cn-beijing.volces.com/api/plan/v3"
    ],
    "auth_mode": "bearer",
    "allow_x_api_key": false,
    "probe_path": "/models",
    "opencode_npm": "@ai-sdk/openai-compatible",
    "set_cache_key": true,
    "extra_headers": {},
    "default_model_map": {},
    "suggested_models": [
      {
        "id": "ark-code-latest",
        "name": "Ark Code Latest",
        "context_window": 256000,
        "max_output_tokens": 32768,
        "reasoning": true
      },
      {
        "id": "doubao-seed-2-1-pro-260915",
        "name": "Doubao Seed 2.1 Pro",
        "context_window": 262144,
        "max_output_tokens": 32768,
        "reasoning": true
      }
    ],
    "key_hint": "火山方舟 Volcengine Ark API Key",
    "editable_base_url": true,
    "requires_explicit_url": false,
    "requires_explicit_models": false,
    "allow_self_signed": false,
    "proposed_opencode_adapter": false
  },
  {
    "id": "xai-grok",
    "group": "xai",
    "label": "xAI Grok（OpenAI 兼容）",
    "protocol": "openai_compat",
    "wire_api": "responses_or_chat",
    "default_vendor": "opencode",
    "compatible_clis": [
      "opencode",
      "codex"
    ],
    "base_url": "https://api.x.ai/v1",
    "alt_base_urls": [],
    "auth_mode": "bearer",
    "allow_x_api_key": false,
    "probe_path": "/models",
    "opencode_npm": "@ai-sdk/openai-compatible",
    "set_cache_key": true,
    "extra_headers": {},
    "default_model_map": {},
    "suggested_models": [
      {
        "id": "grok-4.7",
        "name": "Grok 4.7",
        "context_window": 500000,
        "max_output_tokens": 65536,
        "reasoning": true
      },
      {
        "id": "grok-4.5",
        "name": "Grok 4.5",
        "context_window": 500000,
        "max_output_tokens": 65536,
        "reasoning": true
      }
    ],
    "key_hint": "xAI Console API Key",
    "editable_base_url": true,
    "requires_explicit_url": false,
    "requires_explicit_models": false,
    "allow_self_signed": false,
    "proposed_opencode_adapter": true
  },
  {
    "id": "dashscope-qwen-anthropic",
    "group": "dashscope",
    "label": "阿里云百炼 / DashScope Qwen（Anthropic 兼容）",
    "protocol": "anthropic_compat",
    "wire_api": "anthropic_messages",
    "default_vendor": "claude",
    "compatible_clis": [
      "claude",
      "opencode"
    ],
    "base_url": "https://dashscope.aliyuncs.com/apps/anthropic",
    "alt_base_urls": [
      "https://maas.qianwenaiapi.com/apps/anthropic",
      "https://coding-intl.dashscope.aliyuncs.com/apps/anthropic"
    ],
    "auth_mode": "bearer",
    "allow_x_api_key": true,
    "probe_path": "/v1/models",
    "opencode_npm": "@ai-sdk/anthropic",
    "set_cache_key": true,
    "extra_headers": {},
    "default_model_map": {
      "*": "qwen3.8-max"
    },
    "suggested_models": [
      {
        "id": "qwen3.8-max",
        "name": "Qwen3.8 Max",
        "context_window": 983616,
        "max_output_tokens": 65536,
        "reasoning": true
      },
      {
        "id": "qwen3.7-plus",
        "name": "Qwen3.7 Plus",
        "context_window": 1000000,
        "max_output_tokens": 65536,
        "reasoning": true
      }
    ],
    "key_hint": "阿里云百炼 / DashScope API Key",
    "editable_base_url": true,
    "requires_explicit_url": false,
    "requires_explicit_models": false,
    "allow_self_signed": false,
    "proposed_opencode_adapter": false
  },
  {
    "id": "dashscope-qwen-openai",
    "group": "dashscope",
    "label": "阿里云百炼 / DashScope Qwen（OpenAI 兼容）",
    "protocol": "openai_compat",
    "wire_api": "responses_or_chat",
    "default_vendor": "opencode",
    "compatible_clis": [
      "opencode",
      "codex",
      "qwen"
    ],
    "base_url": "https://dashscope.aliyuncs.com/compatible-mode/v1",
    "alt_base_urls": [
      "https://maas.qianwenaiapi.com/compatible-mode/v1",
      "https://dashscope-intl.aliyuncs.com/compatible-mode/v1"
    ],
    "auth_mode": "bearer",
    "allow_x_api_key": false,
    "probe_path": "/models",
    "opencode_npm": "@ai-sdk/openai-compatible",
    "set_cache_key": true,
    "extra_headers": {},
    "default_model_map": {},
    "suggested_models": [
      {
        "id": "qwen3.8-max",
        "name": "Qwen3.8 Max",
        "context_window": 983616,
        "max_output_tokens": 65536,
        "reasoning": true
      },
      {
        "id": "qwen3-coder-plus",
        "name": "Qwen3 Coder Plus",
        "context_window": 262144,
        "max_output_tokens": 65536,
        "reasoning": true
      }
    ],
    "key_hint": "阿里云百炼 / DashScope API Key",
    "editable_base_url": true,
    "requires_explicit_url": false,
    "requires_explicit_models": false,
    "allow_self_signed": false,
    "proposed_opencode_adapter": false
  },
  {
    "id": "moonshot-kimi-anthropic",
    "group": "kimi",
    "label": "月之暗面 Moonshot / Kimi（Anthropic 兼容）",
    "protocol": "anthropic_compat",
    "wire_api": "anthropic_messages",
    "default_vendor": "claude",
    "compatible_clis": [
      "claude",
      "opencode"
    ],
    "base_url": "https://api.kimi.com/coding",
    "alt_base_urls": [
      "https://api.kimi.ai/coding",
      "https://api.moonshot.cn/anthropic",
      "https://api.moonshot.ai/anthropic"
    ],
    "auth_mode": "bearer",
    "allow_x_api_key": true,
    "probe_path": "/v1/models",
    "opencode_npm": "@ai-sdk/anthropic",
    "set_cache_key": true,
    "extra_headers": {},
    "default_model_map": {
      "*": "kimi-for-coding"
    },
    "suggested_models": [
      {
        "id": "kimi-for-coding",
        "name": "Kimi for Coding",
        "context_window": 1048576,
        "max_output_tokens": 131072,
        "reasoning": true
      },
      {
        "id": "kimi-k3.1-pro",
        "name": "Kimi K3.1 Pro",
        "context_window": 1048576,
        "max_output_tokens": 131072,
        "reasoning": true
      }
    ],
    "key_hint": "Moonshot / Kimi Coding API Key",
    "editable_base_url": true,
    "requires_explicit_url": false,
    "requires_explicit_models": false,
    "allow_self_signed": false,
    "proposed_opencode_adapter": false
  },
  {
    "id": "moonshot-kimi-openai",
    "group": "kimi",
    "label": "月之暗面 Moonshot / Kimi（OpenAI 兼容）",
    "protocol": "openai_compat",
    "wire_api": "responses_or_chat",
    "default_vendor": "opencode",
    "compatible_clis": [
      "opencode",
      "codex",
      "kimi"
    ],
    "base_url": "https://api.moonshot.cn/v1",
    "alt_base_urls": [
      "https://api.moonshot.ai/v1",
      "https://api.kimi.com/coding/v1",
      "https://api.kimi.ai/coding/v1"
    ],
    "auth_mode": "bearer",
    "allow_x_api_key": false,
    "probe_path": "/models",
    "opencode_npm": "@ai-sdk/openai-compatible",
    "set_cache_key": true,
    "extra_headers": {},
    "default_model_map": {},
    "suggested_models": [
      {
        "id": "kimi-k3.1-pro",
        "name": "Kimi K3.1 Pro",
        "context_window": 1048576,
        "max_output_tokens": 131072,
        "reasoning": true
      },
      {
        "id": "kimi-k3.1-pro-highspeed",
        "name": "Kimi K3.1 Pro Highspeed",
        "context_window": 1048576,
        "max_output_tokens": 131072,
        "reasoning": true
      },
      {
        "id": "kimi-for-coding",
        "name": "Kimi for Coding",
        "context_window": 1048576,
        "max_output_tokens": 131072,
        "reasoning": true
      }
    ],
    "key_hint": "Moonshot / Kimi API Key",
    "editable_base_url": true,
    "requires_explicit_url": false,
    "requires_explicit_models": false,
    "allow_self_signed": false,
    "proposed_opencode_adapter": false
  },
  {
    "id": "openrouter-openai",
    "group": "openrouter",
    "label": "OpenRouter（OpenAI 兼容）",
    "protocol": "openai_compat",
    "wire_api": "responses_or_chat",
    "default_vendor": "opencode",
    "compatible_clis": [
      "opencode",
      "codex"
    ],
    "base_url": "https://openrouter.ai/api/v1",
    "alt_base_urls": [],
    "auth_mode": "bearer",
    "allow_x_api_key": false,
    "probe_path": "/models",
    "opencode_npm": "@ai-sdk/openai-compatible",
    "set_cache_key": true,
    "extra_headers": {
      "X-Title": "BotFlow"
    },
    "default_model_map": {},
    "suggested_models": [
      {
        "id": "anthropic/claude-sonnet-5.5",
        "name": "Claude Sonnet 5.5 (OpenRouter)",
        "context_window": 1000000,
        "max_output_tokens": 128000,
        "reasoning": true
      },
      {
        "id": "openai/gpt-5",
        "name": "GPT-5 (OpenRouter)",
        "context_window": 400000,
        "max_output_tokens": 128000,
        "reasoning": true
      },
      {
        "id": "google/gemini-2.5-pro",
        "name": "Gemini 2.5 Pro (OpenRouter)",
        "context_window": 1048576,
        "max_output_tokens": 65536,
        "reasoning": true
      }
    ],
    "key_hint": "OpenRouter API Key",
    "editable_base_url": true,
    "requires_explicit_url": false,
    "requires_explicit_models": false,
    "allow_self_signed": false,
    "proposed_opencode_adapter": false
  },
  {
    "id": "openrouter-anthropic",
    "group": "openrouter",
    "label": "OpenRouter（Anthropic 兼容）",
    "protocol": "anthropic_compat",
    "wire_api": "anthropic_messages",
    "default_vendor": "claude",
    "compatible_clis": [
      "claude",
      "opencode"
    ],
    "base_url": "https://openrouter.ai/api",
    "alt_base_urls": [],
    "auth_mode": "bearer",
    "allow_x_api_key": true,
    "probe_path": "/v1/models",
    "opencode_npm": "@ai-sdk/anthropic",
    "set_cache_key": true,
    "extra_headers": {
      "X-Title": "BotFlow"
    },
    "default_model_map": {
      "*": "anthropic/claude-sonnet-5.5"
    },
    "suggested_models": [
      {
        "id": "anthropic/claude-sonnet-5.5",
        "name": "Claude Sonnet 5.5 (OpenRouter)",
        "context_window": 1000000,
        "max_output_tokens": 128000,
        "reasoning": true
      }
    ],
    "key_hint": "OpenRouter API Key",
    "editable_base_url": true,
    "requires_explicit_url": false,
    "requires_explicit_models": false,
    "allow_self_signed": false,
    "proposed_opencode_adapter": false
  },
  {
    "id": "newapi-oneapi",
    "group": "newapi",
    "label": "NewAPI / OneAPI 自定义聚合网关",
    "protocol": "openai_compat",
    "allowed_protocols": [
      "openai_compat",
      "anthropic_compat"
    ],
    "wire_api": "responses_or_chat",
    "default_vendor": "opencode",
    "compatible_clis": [
      "opencode",
      "codex",
      "claude"
    ],
    "base_url": "",
    "base_url_placeholder": "https://your-newapi.example.com/v1",
    "alt_base_urls": [],
    "auth_mode": "bearer",
    "allow_x_api_key": true,
    "probe_path": "/models",
    "opencode_npm": "@ai-sdk/openai-compatible",
    "set_cache_key": true,
    "extra_headers": {},
    "default_model_map": {},
    "suggested_models": [],
    "key_hint": "NewAPI / OneAPI 网关访问令牌",
    "editable_base_url": true,
    "requires_explicit_url": true,
    "requires_explicit_models": true,
    "allow_self_signed": true,
    "proposed_opencode_adapter": false
  }
];

export const PROXY_TEMPLATE_BY_ID: Readonly<Record<string, ProxyTemplateItem>> =
  Object.fromEntries(PROXY_TEMPLATES.map((item) => [item.id, item]));
