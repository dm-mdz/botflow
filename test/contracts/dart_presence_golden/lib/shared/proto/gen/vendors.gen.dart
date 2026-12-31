// GENERATED FROM schema/vendors.json sha256:c88a6c6ac8262481bfb63881734769e70b98f291588e49948453f44b96bf28a2 DO NOT EDIT

const int vendorsSchemaVersion = 1;
const String vendorsVersion = '3.0.0';

class VendorPermMode {
  const VendorPermMode({
    required this.id,
    required this.name,
    required this.description,
    required this.skipPerms,
  });

  final String id;
  final String name;
  final String description;
  final bool skipPerms;
}

class VendorModelSpec {
  const VendorModelSpec({
    required this.id,
    required this.displayName,
    required this.contextWindow,
    required this.maxOutputTokens,
    required this.supportsVision,
    required this.supportsReasoning,
    required this.priceInputPerM,
    required this.priceOutputPerM,
    required this.priceCacheReadPerM,
    required this.priceCacheCreatePerM,
  });

  final String id;
  final String displayName;
  final int contextWindow;
  final int maxOutputTokens;
  final bool supportsVision;
  final bool supportsReasoning;
  final double priceInputPerM;
  final double priceOutputPerM;
  final double priceCacheReadPerM;
  final double priceCacheCreatePerM;
}

class VendorSpec {
  const VendorSpec({
    required this.id,
    required this.enumId,
    required this.label,
    required this.shortLabel,
    required this.exeName,
    required this.capExtraDirs,
    required this.capAudio,
    required this.capResume,
    required this.supportsFast,
    required this.serviceTiers,
    required this.usageIsCumulative,
    required this.inputIncludesCache,
    required this.defaultModel,
    required this.reasoningTiers,
    required this.defaultTier,
    required this.defaultPermMode,
    required this.permModes,
    required this.models,
  });

  final String id;
  final int enumId;
  final String label;
  final String shortLabel;
  final String exeName;
  final bool capExtraDirs;
  final bool capAudio;
  final bool capResume;
  final bool supportsFast;
  final List<String> serviceTiers;
  final bool usageIsCumulative;
  final bool inputIncludesCache;
  final String defaultModel;
  final List<String> reasoningTiers;
  final String defaultTier;
  final String defaultPermMode;
  final List<VendorPermMode> permModes;
  final List<VendorModelSpec> models;
}

const List<VendorSpec> bfVendors = <VendorSpec>[
  VendorSpec(
    id: 'agy',
    enumId: 1,
    label: 'Antigravity (AGY)',
    shortLabel: 'Antigravity',
    exeName: 'agy',
    capExtraDirs: true,
    capAudio: false,
    capResume: true,
    supportsFast: false,
    serviceTiers: <String>[],
    usageIsCumulative: false,
    inputIncludesCache: false,
    defaultModel: 'gemini-2.5-pro',
    reasoningTiers: <String>['low', 'medium', 'high', 'xhigh'],
    defaultTier: 'medium',
    defaultPermMode: 'default',
    permModes: <VendorPermMode>[
      VendorPermMode(
        id: 'default',
        name: 'Default',
        description: '修改文件或执行命令前逐次询问确认',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'acceptEdits',
        name: 'Accept Edits',
        description: '自动允许文件编辑，命令执行前仍需确认',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'plan',
        name: 'Plan',
        description: '只读分析与规划模式，不直接修改文件或执行命令',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'auto',
        name: 'Auto',
        description: '常规操作自动放行，高危操作仍由审批闸门拦截',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'turbo',
        name: 'Turbo',
        description:
            '透传 --dangerously-skip-permissions 启动全自动模式（独立进程槽，严禁回退为 auto）',
        skipPerms: true,
      ),
    ],
    models: <VendorModelSpec>[
      VendorModelSpec(
        id: 'gemini-2.5-pro',
        displayName: 'Gemini 2.5 Pro',
        contextWindow: 1048576,
        maxOutputTokens: 65536,
        supportsVision: true,
        supportsReasoning: true,
        priceInputPerM: 1.25,
        priceOutputPerM: 10.0,
        priceCacheReadPerM: 0.3125,
        priceCacheCreatePerM: 1.25,
      ),
      VendorModelSpec(
        id: 'gemini-2.5-flash',
        displayName: 'Gemini 2.5 Flash',
        contextWindow: 1048576,
        maxOutputTokens: 65536,
        supportsVision: true,
        supportsReasoning: true,
        priceInputPerM: 0.15,
        priceOutputPerM: 0.6,
        priceCacheReadPerM: 0.0375,
        priceCacheCreatePerM: 0.15,
      ),
    ],
  ),
  VendorSpec(
    id: 'claude',
    enumId: 2,
    label: 'Claude Code',
    shortLabel: 'Claude',
    exeName: 'claude-agent-acp',
    capExtraDirs: true,
    capAudio: false,
    capResume: true,
    supportsFast: false,
    serviceTiers: <String>[],
    usageIsCumulative: false,
    inputIncludesCache: false,
    defaultModel: 'claude-sonnet-4-5',
    reasoningTiers: <String>['low', 'medium', 'high', 'max'],
    defaultTier: 'medium',
    defaultPermMode: 'default',
    permModes: <VendorPermMode>[
      VendorPermMode(
        id: 'default',
        name: 'Default',
        description: '修改文件或执行命令前逐次询问确认',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'acceptEdits',
        name: 'Accept Edits',
        description: '自动允许编辑工作区文件，命令执行前询问',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'plan',
        name: 'Plan',
        description: '只读规划模式，不直接改动磁盘或执行命令',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'bypassPermissions',
        name: 'Bypass Permissions',
        description: '跳过本地交互权限确认（受工作区与安全护栏约束）',
        skipPerms: true,
      ),
    ],
    models: <VendorModelSpec>[
      VendorModelSpec(
        id: 'claude-opus-4-6',
        displayName: 'Claude Opus 4.6',
        contextWindow: 200000,
        maxOutputTokens: 32768,
        supportsVision: true,
        supportsReasoning: true,
        priceInputPerM: 15.0,
        priceOutputPerM: 75.0,
        priceCacheReadPerM: 1.5,
        priceCacheCreatePerM: 18.75,
      ),
      VendorModelSpec(
        id: 'claude-sonnet-4-5',
        displayName: 'Claude Sonnet 4.5',
        contextWindow: 200000,
        maxOutputTokens: 16384,
        supportsVision: true,
        supportsReasoning: true,
        priceInputPerM: 3.0,
        priceOutputPerM: 15.0,
        priceCacheReadPerM: 0.3,
        priceCacheCreatePerM: 3.75,
      ),
    ],
  ),
  VendorSpec(
    id: 'codex',
    enumId: 3,
    label: 'OpenAI Codex',
    shortLabel: 'Codex',
    exeName: 'codex',
    capExtraDirs: true,
    capAudio: false,
    capResume: true,
    supportsFast: true,
    serviceTiers: <String>['default', 'fast', 'flex'],
    usageIsCumulative: true,
    inputIncludesCache: true,
    defaultModel: 'gpt-5-codex',
    reasoningTiers: <String>['low', 'medium', 'high', 'xhigh'],
    defaultTier: 'medium',
    defaultPermMode: 'default',
    permModes: <VendorPermMode>[
      VendorPermMode(
        id: 'default',
        name: 'Suggest',
        description: '建议与修改前确认',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'autoEdit',
        name: 'Auto Edit',
        description: '自动应用文件改动，命令执行前确认',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'fullAuto',
        name: 'Full Auto',
        description: '沙箱内自动编辑与执行命令',
        skipPerms: true,
      ),
    ],
    models: <VendorModelSpec>[
      VendorModelSpec(
        id: 'gpt-5-codex',
        displayName: 'GPT-5 Codex',
        contextWindow: 400000,
        maxOutputTokens: 128000,
        supportsVision: true,
        supportsReasoning: true,
        priceInputPerM: 1.25,
        priceOutputPerM: 10.0,
        priceCacheReadPerM: 0.125,
        priceCacheCreatePerM: 1.25,
      ),
      VendorModelSpec(
        id: 'o3',
        displayName: 'OpenAI o3',
        contextWindow: 200000,
        maxOutputTokens: 100000,
        supportsVision: true,
        supportsReasoning: true,
        priceInputPerM: 2.0,
        priceOutputPerM: 8.0,
        priceCacheReadPerM: 0.5,
        priceCacheCreatePerM: 2.0,
      ),
    ],
  ),
  VendorSpec(
    id: 'gemini',
    enumId: 4,
    label: 'Gemini CLI',
    shortLabel: 'Gemini',
    exeName: 'gemini',
    capExtraDirs: true,
    capAudio: true,
    capResume: true,
    supportsFast: false,
    serviceTiers: <String>[],
    usageIsCumulative: false,
    inputIncludesCache: false,
    defaultModel: 'gemini-2.5-pro',
    reasoningTiers: <String>['low', 'medium', 'high'],
    defaultTier: 'medium',
    defaultPermMode: 'default',
    permModes: <VendorPermMode>[
      VendorPermMode(
        id: 'default',
        name: 'Default',
        description: '工具调用与写入前确认',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'autoEdit',
        name: 'Auto Edit',
        description: '自动允许文件编辑，命令执行前确认',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'yolo',
        name: 'YOLO',
        description: '自动批准非高危工具调用',
        skipPerms: true,
      ),
    ],
    models: <VendorModelSpec>[
      VendorModelSpec(
        id: 'gemini-2.5-pro',
        displayName: 'Gemini 2.5 Pro',
        contextWindow: 1048576,
        maxOutputTokens: 65536,
        supportsVision: true,
        supportsReasoning: true,
        priceInputPerM: 1.25,
        priceOutputPerM: 10.0,
        priceCacheReadPerM: 0.3125,
        priceCacheCreatePerM: 1.25,
      ),
      VendorModelSpec(
        id: 'gemini-2.5-flash',
        displayName: 'Gemini 2.5 Flash',
        contextWindow: 1048576,
        maxOutputTokens: 65536,
        supportsVision: true,
        supportsReasoning: true,
        priceInputPerM: 0.15,
        priceOutputPerM: 0.6,
        priceCacheReadPerM: 0.0375,
        priceCacheCreatePerM: 0.15,
      ),
    ],
  ),
  VendorSpec(
    id: 'deepseek',
    enumId: 5,
    label: 'DeepSeek (dsh)',
    shortLabel: 'DeepSeek',
    exeName: 'dsh',
    capExtraDirs: false,
    capAudio: false,
    capResume: false,
    supportsFast: false,
    serviceTiers: <String>[],
    usageIsCumulative: false,
    inputIncludesCache: true,
    defaultModel: 'deepseek-reasoner',
    reasoningTiers: <String>['low', 'medium', 'high'],
    defaultTier: 'medium',
    defaultPermMode: 'default',
    permModes: <VendorPermMode>[
      VendorPermMode(
        id: 'default',
        name: 'Default',
        description: '修改文件或执行命令前询问确认',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'acceptEdits',
        name: 'Accept Edits',
        description: '自动允许编辑，命令执行前询问',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'auto',
        name: 'Auto',
        description: '自动放行常规工具操作',
        skipPerms: false,
      ),
    ],
    models: <VendorModelSpec>[
      VendorModelSpec(
        id: 'deepseek-reasoner',
        displayName: 'DeepSeek Reasoner',
        contextWindow: 131072,
        maxOutputTokens: 65536,
        supportsVision: false,
        supportsReasoning: true,
        priceInputPerM: 0.55,
        priceOutputPerM: 2.19,
        priceCacheReadPerM: 0.14,
        priceCacheCreatePerM: 0.55,
      ),
      VendorModelSpec(
        id: 'deepseek-chat',
        displayName: 'DeepSeek Chat',
        contextWindow: 131072,
        maxOutputTokens: 8192,
        supportsVision: false,
        supportsReasoning: false,
        priceInputPerM: 0.27,
        priceOutputPerM: 1.1,
        priceCacheReadPerM: 0.07,
        priceCacheCreatePerM: 0.27,
      ),
    ],
  ),
  VendorSpec(
    id: 'opencode',
    enumId: 6,
    label: 'OpenCode',
    shortLabel: 'OpenCode',
    exeName: 'opencode',
    capExtraDirs: true,
    capAudio: false,
    capResume: true,
    supportsFast: false,
    serviceTiers: <String>[],
    usageIsCumulative: false,
    inputIncludesCache: false,
    defaultModel: 'opencode/big-pickle',
    reasoningTiers: <String>['low', 'medium', 'high', 'xhigh'],
    defaultTier: 'medium',
    defaultPermMode: 'build',
    permModes: <VendorPermMode>[
      VendorPermMode(
        id: 'build',
        name: 'Build',
        description: '默认开发模式，按已配置的权限策略执行工具与修改文件',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'plan',
        name: 'Plan',
        description: '只读分析与规划模式，不直接修改文件或执行命令',
        skipPerms: false,
      ),
    ],
    models: <VendorModelSpec>[
      VendorModelSpec(
        id: 'opencode/big-pickle',
        displayName: 'OpenCode Big Pickle',
        contextWindow: 200000,
        maxOutputTokens: 32768,
        supportsVision: true,
        supportsReasoning: true,
        priceInputPerM: 0.0,
        priceOutputPerM: 0.0,
        priceCacheReadPerM: 0.0,
        priceCacheCreatePerM: 0.0,
      ),
    ],
  ),
  VendorSpec(
    id: 'qwen',
    enumId: 7,
    label: 'Qwen Code',
    shortLabel: 'Qwen',
    exeName: 'qwen',
    capExtraDirs: true,
    capAudio: false,
    capResume: true,
    supportsFast: false,
    serviceTiers: <String>[],
    usageIsCumulative: false,
    inputIncludesCache: true,
    defaultModel: 'qwen3.8-max',
    reasoningTiers: <String>['low', 'medium', 'high'],
    defaultTier: 'medium',
    defaultPermMode: 'default',
    permModes: <VendorPermMode>[
      VendorPermMode(
        id: 'default',
        name: 'Default',
        description: '修改文件或执行命令前逐次询问确认',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'plan',
        name: 'Plan',
        description: '只读分析与规划模式，不直接修改文件或执行命令',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'auto-edit',
        name: 'Auto Edit',
        description: '自动允许文件编辑，命令执行前仍需确认',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'auto',
        name: 'Auto',
        description: '常规工具操作自动放行，高危操作仍由审批闸门拦截',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'yolo',
        name: 'YOLO',
        description: '自动批准非高危工具调用（受工作区与安全护栏约束）',
        skipPerms: true,
      ),
    ],
    models: <VendorModelSpec>[
      VendorModelSpec(
        id: 'qwen3.8-max',
        displayName: 'Qwen3.8 Max',
        contextWindow: 983616,
        maxOutputTokens: 65536,
        supportsVision: true,
        supportsReasoning: true,
        priceInputPerM: 0.4,
        priceOutputPerM: 1.2,
        priceCacheReadPerM: 0.08,
        priceCacheCreatePerM: 0.4,
      ),
      VendorModelSpec(
        id: 'qwen3-coder-plus',
        displayName: 'Qwen3 Coder Plus',
        contextWindow: 262144,
        maxOutputTokens: 65536,
        supportsVision: false,
        supportsReasoning: true,
        priceInputPerM: 0.3,
        priceOutputPerM: 1.5,
        priceCacheReadPerM: 0.06,
        priceCacheCreatePerM: 0.3,
      ),
    ],
  ),
  VendorSpec(
    id: 'kimi',
    enumId: 8,
    label: 'Kimi Code CLI',
    shortLabel: 'Kimi',
    exeName: 'kimi',
    capExtraDirs: true,
    capAudio: false,
    capResume: true,
    supportsFast: false,
    serviceTiers: <String>[],
    usageIsCumulative: false,
    inputIncludesCache: true,
    defaultModel: 'kimi-k3.1-pro',
    reasoningTiers: <String>['low', 'medium', 'high'],
    defaultTier: 'medium',
    defaultPermMode: 'default',
    permModes: <VendorPermMode>[
      VendorPermMode(
        id: 'default',
        name: 'Default',
        description: '修改文件或执行命令前逐次询问确认',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'plan',
        name: 'Plan',
        description: '只读分析与规划模式，不直接修改文件或执行命令',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'auto',
        name: 'Auto',
        description: '常规工具操作自动放行，高危操作仍由审批闸门拦截',
        skipPerms: false,
      ),
      VendorPermMode(
        id: 'yolo',
        name: 'YOLO',
        description: '自动批准非高危工具调用（受工作区与安全护栏约束）',
        skipPerms: true,
      ),
    ],
    models: <VendorModelSpec>[
      VendorModelSpec(
        id: 'kimi-k3.1-pro',
        displayName: 'Kimi K3.1 Pro',
        contextWindow: 1048576,
        maxOutputTokens: 131072,
        supportsVision: true,
        supportsReasoning: true,
        priceInputPerM: 0.6,
        priceOutputPerM: 2.5,
        priceCacheReadPerM: 0.15,
        priceCacheCreatePerM: 0.6,
      ),
      VendorModelSpec(
        id: 'kimi-for-coding',
        displayName: 'Kimi for Coding',
        contextWindow: 1048576,
        maxOutputTokens: 131072,
        supportsVision: true,
        supportsReasoning: true,
        priceInputPerM: 0.6,
        priceOutputPerM: 2.5,
        priceCacheReadPerM: 0.15,
        priceCacheCreatePerM: 0.6,
      ),
    ],
  ),
];
