// GENERATED FROM schema/vendors.json sha256:c88a6c6ac8262481bfb63881734769e70b98f291588e49948453f44b96bf28a2 DO NOT EDIT

export const VENDORS_SCHEMA_VERSION = 1 as const;
export const VENDORS_VERSION = "3.0.0" as const;

export type VendorId = "agy" | "claude" | "codex" | "gemini" | "deepseek" | "opencode" | "qwen" | "kimi";

export interface VendorPermMode {
  readonly id: string;
  readonly name: string;
  readonly description: string;
  readonly skip_perms: boolean;
}

export interface VendorModelSpec {
  readonly id: string;
  readonly display_name: string;
  readonly context_window: number;
  readonly max_output_tokens: number;
  readonly supports_vision: boolean;
  readonly supports_reasoning: boolean;
  readonly price_input_per_m: number;
  readonly price_output_per_m: number;
  readonly price_cache_read_per_m: number;
  readonly price_cache_create_per_m: number;
}

export interface VendorSpec {
  readonly id: VendorId;
  readonly enum_id: number;
  readonly label: string;
  readonly short_label: string;
  readonly exe_name: string;
  readonly probe_bins: readonly string[];
  readonly args: readonly string[];
  readonly version_args: readonly string[];
  readonly compat_range: string;
  readonly reserved: boolean;
  readonly cap_extra_dirs: boolean;
  readonly cap_audio: boolean;
  readonly cap_resume: boolean;
  readonly supports_http_mcp: boolean;
  readonly supports_mid_turn_inject: boolean;
  readonly supports_fast: boolean;
  readonly service_tiers: readonly string[];
  readonly usage_is_cumulative: boolean;
  readonly input_includes_cache: boolean;
  readonly idle_close_sec: number;
  readonly aliases: readonly string[];
  readonly default_model: string;
  readonly reasoning_tiers: readonly string[];
  readonly default_tier: string;
  readonly default_perm_mode: string;
  readonly perm_modes: readonly VendorPermMode[];
  readonly models: readonly VendorModelSpec[];
}

export const VENDORS: readonly VendorSpec[] = [
  {
    "id": "agy",
    "enum_id": 1,
    "label": "Antigravity (AGY)",
    "short_label": "Antigravity",
    "exe_name": "agy",
    "probe_bins": [
      "agy"
    ],
    "args": [
      "acp"
    ],
    "version_args": [
      "--version"
    ],
    "compat_range": "1.0.0-2.x",
    "reserved": false,
    "cap_extra_dirs": true,
    "cap_audio": false,
    "cap_resume": true,
    "supports_http_mcp": true,
    "supports_mid_turn_inject": false,
    "supports_fast": false,
    "service_tiers": [],
    "usage_is_cumulative": false,
    "input_includes_cache": false,
    "idle_close_sec": 900,
    "aliases": [
      "antigravity"
    ],
    "default_model": "gemini-2.5-pro",
    "reasoning_tiers": [
      "low",
      "medium",
      "high",
      "xhigh"
    ],
    "default_tier": "medium",
    "default_perm_mode": "default",
    "perm_modes": [
      {
        "id": "default",
        "name": "Default",
        "description": "修改文件或执行命令前逐次询问确认",
        "skip_perms": false
      },
      {
        "id": "acceptEdits",
        "name": "Accept Edits",
        "description": "自动允许文件编辑，命令执行前仍需确认",
        "skip_perms": false
      },
      {
        "id": "plan",
        "name": "Plan",
        "description": "只读分析与规划模式，不直接修改文件或执行命令",
        "skip_perms": false
      },
      {
        "id": "auto",
        "name": "Auto",
        "description": "常规操作自动放行，高危操作仍由审批闸门拦截",
        "skip_perms": false
      },
      {
        "id": "turbo",
        "name": "Turbo",
        "description": "透传 --dangerously-skip-permissions 启动全自动模式（独立进程槽，严禁回退为 auto）",
        "skip_perms": true
      }
    ],
    "models": [
      {
        "id": "gemini-2.5-pro",
        "display_name": "Gemini 2.5 Pro",
        "context_window": 1048576,
        "max_output_tokens": 65536,
        "supports_vision": true,
        "supports_reasoning": true,
        "price_input_per_m": 1.25,
        "price_output_per_m": 10.0,
        "price_cache_read_per_m": 0.3125,
        "price_cache_create_per_m": 1.25
      },
      {
        "id": "gemini-2.5-flash",
        "display_name": "Gemini 2.5 Flash",
        "context_window": 1048576,
        "max_output_tokens": 65536,
        "supports_vision": true,
        "supports_reasoning": true,
        "price_input_per_m": 0.15,
        "price_output_per_m": 0.6,
        "price_cache_read_per_m": 0.0375,
        "price_cache_create_per_m": 0.15
      }
    ]
  },
  {
    "id": "claude",
    "enum_id": 2,
    "label": "Claude Code",
    "short_label": "Claude",
    "exe_name": "claude-agent-acp",
    "probe_bins": [
      "claude-agent-acp",
      "claude"
    ],
    "args": [],
    "version_args": [
      "--version"
    ],
    "compat_range": "0.5.0-2.x",
    "reserved": false,
    "cap_extra_dirs": true,
    "cap_audio": false,
    "cap_resume": true,
    "supports_http_mcp": true,
    "supports_mid_turn_inject": false,
    "supports_fast": false,
    "service_tiers": [],
    "usage_is_cumulative": false,
    "input_includes_cache": false,
    "idle_close_sec": 900,
    "aliases": [
      "claude-code",
      "anthropic"
    ],
    "default_model": "claude-sonnet-4-5",
    "reasoning_tiers": [
      "low",
      "medium",
      "high",
      "max"
    ],
    "default_tier": "medium",
    "default_perm_mode": "default",
    "perm_modes": [
      {
        "id": "default",
        "name": "Default",
        "description": "修改文件或执行命令前逐次询问确认",
        "skip_perms": false
      },
      {
        "id": "acceptEdits",
        "name": "Accept Edits",
        "description": "自动允许编辑工作区文件，命令执行前询问",
        "skip_perms": false
      },
      {
        "id": "plan",
        "name": "Plan",
        "description": "只读规划模式，不直接改动磁盘或执行命令",
        "skip_perms": false
      },
      {
        "id": "bypassPermissions",
        "name": "Bypass Permissions",
        "description": "跳过本地交互权限确认（受工作区与安全护栏约束）",
        "skip_perms": true
      }
    ],
    "models": [
      {
        "id": "claude-opus-4-6",
        "display_name": "Claude Opus 4.6",
        "context_window": 200000,
        "max_output_tokens": 32768,
        "supports_vision": true,
        "supports_reasoning": true,
        "price_input_per_m": 15.0,
        "price_output_per_m": 75.0,
        "price_cache_read_per_m": 1.5,
        "price_cache_create_per_m": 18.75
      },
      {
        "id": "claude-sonnet-4-5",
        "display_name": "Claude Sonnet 4.5",
        "context_window": 200000,
        "max_output_tokens": 16384,
        "supports_vision": true,
        "supports_reasoning": true,
        "price_input_per_m": 3.0,
        "price_output_per_m": 15.0,
        "price_cache_read_per_m": 0.3,
        "price_cache_create_per_m": 3.75
      }
    ]
  },
  {
    "id": "codex",
    "enum_id": 3,
    "label": "OpenAI Codex",
    "short_label": "Codex",
    "exe_name": "codex",
    "probe_bins": [
      "codex"
    ],
    "args": [
      "app-server"
    ],
    "version_args": [
      "--version"
    ],
    "compat_range": "0.5.0-2.x",
    "reserved": false,
    "cap_extra_dirs": true,
    "cap_audio": false,
    "cap_resume": true,
    "supports_http_mcp": true,
    "supports_mid_turn_inject": false,
    "supports_fast": true,
    "service_tiers": [
      "default",
      "fast",
      "flex"
    ],
    "usage_is_cumulative": true,
    "input_includes_cache": true,
    "idle_close_sec": 900,
    "aliases": [
      "openai",
      "openai-codex"
    ],
    "default_model": "gpt-5-codex",
    "reasoning_tiers": [
      "low",
      "medium",
      "high",
      "xhigh"
    ],
    "default_tier": "medium",
    "default_perm_mode": "default",
    "perm_modes": [
      {
        "id": "default",
        "name": "Suggest",
        "description": "建议与修改前确认",
        "skip_perms": false
      },
      {
        "id": "autoEdit",
        "name": "Auto Edit",
        "description": "自动应用文件改动，命令执行前确认",
        "skip_perms": false
      },
      {
        "id": "fullAuto",
        "name": "Full Auto",
        "description": "沙箱内自动编辑与执行命令",
        "skip_perms": true
      }
    ],
    "models": [
      {
        "id": "gpt-5-codex",
        "display_name": "GPT-5 Codex",
        "context_window": 400000,
        "max_output_tokens": 128000,
        "supports_vision": true,
        "supports_reasoning": true,
        "price_input_per_m": 1.25,
        "price_output_per_m": 10.0,
        "price_cache_read_per_m": 0.125,
        "price_cache_create_per_m": 1.25
      },
      {
        "id": "o3",
        "display_name": "OpenAI o3",
        "context_window": 200000,
        "max_output_tokens": 100000,
        "supports_vision": true,
        "supports_reasoning": true,
        "price_input_per_m": 2.0,
        "price_output_per_m": 8.0,
        "price_cache_read_per_m": 0.5,
        "price_cache_create_per_m": 2.0
      }
    ]
  },
  {
    "id": "gemini",
    "enum_id": 4,
    "label": "Gemini CLI",
    "short_label": "Gemini",
    "exe_name": "gemini",
    "probe_bins": [
      "gemini"
    ],
    "args": [
      "--experimental-acp"
    ],
    "version_args": [
      "--version"
    ],
    "compat_range": "0.1.0-2.x",
    "reserved": false,
    "cap_extra_dirs": true,
    "cap_audio": true,
    "cap_resume": true,
    "supports_http_mcp": true,
    "supports_mid_turn_inject": false,
    "supports_fast": false,
    "service_tiers": [],
    "usage_is_cumulative": false,
    "input_includes_cache": false,
    "idle_close_sec": 900,
    "aliases": [
      "gemini-cli",
      "google"
    ],
    "default_model": "gemini-2.5-pro",
    "reasoning_tiers": [
      "low",
      "medium",
      "high"
    ],
    "default_tier": "medium",
    "default_perm_mode": "default",
    "perm_modes": [
      {
        "id": "default",
        "name": "Default",
        "description": "工具调用与写入前确认",
        "skip_perms": false
      },
      {
        "id": "autoEdit",
        "name": "Auto Edit",
        "description": "自动允许文件编辑，命令执行前确认",
        "skip_perms": false
      },
      {
        "id": "yolo",
        "name": "YOLO",
        "description": "自动批准非高危工具调用",
        "skip_perms": true
      }
    ],
    "models": [
      {
        "id": "gemini-2.5-pro",
        "display_name": "Gemini 2.5 Pro",
        "context_window": 1048576,
        "max_output_tokens": 65536,
        "supports_vision": true,
        "supports_reasoning": true,
        "price_input_per_m": 1.25,
        "price_output_per_m": 10.0,
        "price_cache_read_per_m": 0.3125,
        "price_cache_create_per_m": 1.25
      },
      {
        "id": "gemini-2.5-flash",
        "display_name": "Gemini 2.5 Flash",
        "context_window": 1048576,
        "max_output_tokens": 65536,
        "supports_vision": true,
        "supports_reasoning": true,
        "price_input_per_m": 0.15,
        "price_output_per_m": 0.6,
        "price_cache_read_per_m": 0.0375,
        "price_cache_create_per_m": 0.15
      }
    ]
  },
  {
    "id": "deepseek",
    "enum_id": 5,
    "label": "DeepSeek (dsh)",
    "short_label": "DeepSeek",
    "exe_name": "dsh",
    "probe_bins": [
      "dsh"
    ],
    "args": [
      "--profile",
      "acp"
    ],
    "version_args": [
      "--version"
    ],
    "compat_range": "0.2.0-2.x",
    "reserved": false,
    "cap_extra_dirs": false,
    "cap_audio": false,
    "cap_resume": false,
    "supports_http_mcp": true,
    "supports_mid_turn_inject": false,
    "supports_fast": false,
    "service_tiers": [],
    "usage_is_cumulative": false,
    "input_includes_cache": true,
    "idle_close_sec": 900,
    "aliases": [
      "dsh"
    ],
    "default_model": "deepseek-reasoner",
    "reasoning_tiers": [
      "low",
      "medium",
      "high"
    ],
    "default_tier": "medium",
    "default_perm_mode": "default",
    "perm_modes": [
      {
        "id": "default",
        "name": "Default",
        "description": "修改文件或执行命令前询问确认",
        "skip_perms": false
      },
      {
        "id": "acceptEdits",
        "name": "Accept Edits",
        "description": "自动允许编辑，命令执行前询问",
        "skip_perms": false
      },
      {
        "id": "auto",
        "name": "Auto",
        "description": "自动放行常规工具操作",
        "skip_perms": false
      }
    ],
    "models": [
      {
        "id": "deepseek-reasoner",
        "display_name": "DeepSeek Reasoner",
        "context_window": 131072,
        "max_output_tokens": 65536,
        "supports_vision": false,
        "supports_reasoning": true,
        "price_input_per_m": 0.55,
        "price_output_per_m": 2.19,
        "price_cache_read_per_m": 0.14,
        "price_cache_create_per_m": 0.55
      },
      {
        "id": "deepseek-chat",
        "display_name": "DeepSeek Chat",
        "context_window": 131072,
        "max_output_tokens": 8192,
        "supports_vision": false,
        "supports_reasoning": false,
        "price_input_per_m": 0.27,
        "price_output_per_m": 1.1,
        "price_cache_read_per_m": 0.07,
        "price_cache_create_per_m": 0.27
      }
    ]
  },
  {
    "id": "opencode",
    "enum_id": 6,
    "label": "OpenCode",
    "short_label": "OpenCode",
    "exe_name": "opencode",
    "probe_bins": [
      "opencode"
    ],
    "args": [
      "acp"
    ],
    "version_args": [
      "--version"
    ],
    "compat_range": "1.0.0-3.x",
    "reserved": false,
    "cap_extra_dirs": true,
    "cap_audio": false,
    "cap_resume": true,
    "supports_http_mcp": true,
    "supports_mid_turn_inject": false,
    "supports_fast": false,
    "service_tiers": [],
    "usage_is_cumulative": false,
    "input_includes_cache": false,
    "idle_close_sec": 900,
    "aliases": [
      "open-code",
      "opencode-cli"
    ],
    "default_model": "opencode/big-pickle",
    "reasoning_tiers": [
      "low",
      "medium",
      "high",
      "xhigh"
    ],
    "default_tier": "medium",
    "default_perm_mode": "build",
    "perm_modes": [
      {
        "id": "build",
        "name": "Build",
        "description": "默认开发模式，按已配置的权限策略执行工具与修改文件",
        "skip_perms": false
      },
      {
        "id": "plan",
        "name": "Plan",
        "description": "只读分析与规划模式，不直接修改文件或执行命令",
        "skip_perms": false
      }
    ],
    "models": [
      {
        "id": "opencode/big-pickle",
        "display_name": "OpenCode Big Pickle",
        "context_window": 200000,
        "max_output_tokens": 32768,
        "supports_vision": true,
        "supports_reasoning": true,
        "price_input_per_m": 0.0,
        "price_output_per_m": 0.0,
        "price_cache_read_per_m": 0.0,
        "price_cache_create_per_m": 0.0
      }
    ]
  },
  {
    "id": "qwen",
    "enum_id": 7,
    "label": "Qwen Code",
    "short_label": "Qwen",
    "exe_name": "qwen",
    "probe_bins": [
      "qwen"
    ],
    "args": [
      "--acp"
    ],
    "version_args": [
      "--version"
    ],
    "compat_range": "0.1.0-2.x",
    "reserved": false,
    "cap_extra_dirs": true,
    "cap_audio": false,
    "cap_resume": true,
    "supports_http_mcp": true,
    "supports_mid_turn_inject": false,
    "supports_fast": false,
    "service_tiers": [],
    "usage_is_cumulative": false,
    "input_includes_cache": true,
    "idle_close_sec": 900,
    "aliases": [
      "qwen-code",
      "dashscope",
      "qianwen"
    ],
    "default_model": "qwen3.8-max",
    "reasoning_tiers": [
      "low",
      "medium",
      "high"
    ],
    "default_tier": "medium",
    "default_perm_mode": "default",
    "perm_modes": [
      {
        "id": "default",
        "name": "Default",
        "description": "修改文件或执行命令前逐次询问确认",
        "skip_perms": false
      },
      {
        "id": "plan",
        "name": "Plan",
        "description": "只读分析与规划模式，不直接修改文件或执行命令",
        "skip_perms": false
      },
      {
        "id": "auto-edit",
        "name": "Auto Edit",
        "description": "自动允许文件编辑，命令执行前仍需确认",
        "skip_perms": false
      },
      {
        "id": "auto",
        "name": "Auto",
        "description": "常规工具操作自动放行，高危操作仍由审批闸门拦截",
        "skip_perms": false
      },
      {
        "id": "yolo",
        "name": "YOLO",
        "description": "自动批准非高危工具调用（受工作区与安全护栏约束）",
        "skip_perms": true
      }
    ],
    "models": [
      {
        "id": "qwen3.8-max",
        "display_name": "Qwen3.8 Max",
        "context_window": 983616,
        "max_output_tokens": 65536,
        "supports_vision": true,
        "supports_reasoning": true,
        "price_input_per_m": 0.4,
        "price_output_per_m": 1.2,
        "price_cache_read_per_m": 0.08,
        "price_cache_create_per_m": 0.4
      },
      {
        "id": "qwen3-coder-plus",
        "display_name": "Qwen3 Coder Plus",
        "context_window": 262144,
        "max_output_tokens": 65536,
        "supports_vision": false,
        "supports_reasoning": true,
        "price_input_per_m": 0.3,
        "price_output_per_m": 1.5,
        "price_cache_read_per_m": 0.06,
        "price_cache_create_per_m": 0.3
      }
    ]
  },
  {
    "id": "kimi",
    "enum_id": 8,
    "label": "Kimi Code CLI",
    "short_label": "Kimi",
    "exe_name": "kimi",
    "probe_bins": [
      "kimi"
    ],
    "args": [
      "acp"
    ],
    "version_args": [
      "--version"
    ],
    "compat_range": "0.1.0-2.x",
    "reserved": false,
    "cap_extra_dirs": true,
    "cap_audio": false,
    "cap_resume": true,
    "supports_http_mcp": true,
    "supports_mid_turn_inject": false,
    "supports_fast": false,
    "service_tiers": [],
    "usage_is_cumulative": false,
    "input_includes_cache": true,
    "idle_close_sec": 900,
    "aliases": [
      "kimi-code",
      "kimi-cli",
      "moonshot"
    ],
    "default_model": "kimi-k3.1-pro",
    "reasoning_tiers": [
      "low",
      "medium",
      "high"
    ],
    "default_tier": "medium",
    "default_perm_mode": "default",
    "perm_modes": [
      {
        "id": "default",
        "name": "Default",
        "description": "修改文件或执行命令前逐次询问确认",
        "skip_perms": false
      },
      {
        "id": "plan",
        "name": "Plan",
        "description": "只读分析与规划模式，不直接修改文件或执行命令",
        "skip_perms": false
      },
      {
        "id": "auto",
        "name": "Auto",
        "description": "常规工具操作自动放行，高危操作仍由审批闸门拦截",
        "skip_perms": false
      },
      {
        "id": "yolo",
        "name": "YOLO",
        "description": "自动批准非高危工具调用（受工作区与安全护栏约束）",
        "skip_perms": true
      }
    ],
    "models": [
      {
        "id": "kimi-k3.1-pro",
        "display_name": "Kimi K3.1 Pro",
        "context_window": 1048576,
        "max_output_tokens": 131072,
        "supports_vision": true,
        "supports_reasoning": true,
        "price_input_per_m": 0.6,
        "price_output_per_m": 2.5,
        "price_cache_read_per_m": 0.15,
        "price_cache_create_per_m": 0.6
      },
      {
        "id": "kimi-for-coding",
        "display_name": "Kimi for Coding",
        "context_window": 1048576,
        "max_output_tokens": 131072,
        "supports_vision": true,
        "supports_reasoning": true,
        "price_input_per_m": 0.6,
        "price_output_per_m": 2.5,
        "price_cache_read_per_m": 0.15,
        "price_cache_create_per_m": 0.6
      }
    ]
  }
] as const;
