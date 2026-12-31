export const ZH_TO_EN_VOICE_STREAM: Readonly<Record<string, string>> = {
  // Voice Recorder & ASR Errors (BF-500)
  '未授予麦克风权限，请在系统隐私设置中允许访问麦克风':
    'Microphone permission denied. Please allow access in system privacy settings.',
  '未检测到可用的麦克风设备': 'No available microphone detected',
  '当前麦克风不支持请求的音频采集参数，请更换默认输入设备后重试':
    'Current microphone does not support the requested audio constraints. Switch default input device and retry.',
  '音频采集未激活，请再次点击麦克风按钮':
    'Audio capture is not active. Click the microphone button again.',
  '麦克风正被其他应用占用，无法启动录音':
    'Microphone is in use by another app and cannot start recording',
  '无法启动麦克风录音': 'Unable to start microphone recording',
  '无法读取语音输入配置，请检查本机内核连接':
    'Unable to read voice input settings. Check the local core connection.',
  '语音转写失败：{reason}': 'Speech transcription failed: {reason}',
  '当前环境不支持麦克风录音': 'Microphone recording is not supported in this environment',
  '当前环境不支持 Web Audio 采集': 'Web Audio capture is not supported in this environment',

  // Relative Completed Time (BF-497)
  '刚刚完成': 'Just finished',
  '已完成 · {m}分前': 'Done · {m}m ago',
  '已完成 · {h}时前': 'Done · {h}h ago',
  '已完成 · {d}天前': 'Done · {d}d ago',
  '已完成 · 刚刚 · 待审阅': 'Done · Just now · Review',
  '已完成 · {m} 分钟前 · 待审阅': 'Done · {m}m ago · Review',
  '已完成 · {m} 分钟前': 'Done · {m}m ago',
  '已完成 · {h} 小时前 · 待审阅': 'Done · {h}h ago · Review',
  '已完成 · {h} 小时前': 'Done · {h}h ago',
  '已完成 · {d} 天前': 'Done · {d}d ago',

  // Composer Context, Model Visibility & Voice Button (BF-483, BF-500)
  '选择音频文件': 'Select audio file',
  '音频文件': 'Audio file',
  '所有模型均已隐藏，可在设置 → Bot 模型与权限中恢复显示':
    'All models are hidden. Restore them in Settings -> Bot Models & Permissions.',
  '暂无可用模型，请先在设置中同步或开启厂商模型':
    'No models available yet. Sync or enable provider models in Settings.',
  '前往设置恢复模型': 'Open Settings to Restore',
  '前往设置配置厂商': 'Open Provider Settings',
  '该厂商下所有模型均已隐藏': 'All models under this provider are hidden',
  '已隐藏': 'Hidden',
  '已完成 {count} 步': '{count} steps done',
  '执行中 · {count} 步': 'Running · {count} steps',
  '正在推进工作区任务…': 'Working on workspace task…',
  '调用工具': 'Running tools',
  '生成中': 'Generating',
  '已取消': 'Cancelled',
  '已中断': 'Aborted',
  '语音转写失败，请检查设置-通用中的语音服务':
    'Speech transcription failed. Check the voice service in Settings -> General.',
  '语音录音即将到达上限，剩余 {sec} 秒': 'Voice recording nearing limit, {sec}s remaining',
  '连续静音 120 秒，已自动停止录音': '120s of silence detected; recording stopped automatically',
  '长时间未检测到人声，已自动停止录音': 'No voice detected for a long time; recording stopped automatically',
  '已达 120 秒上限，已自动停止录音': 'Reached the 120s limit; recording stopped automatically',
  '请先在设置 → 通用中开启语音输入': 'Please enable Voice Input in Settings -> General first',
  '去设置-通用开启': 'Enable in Settings',
  '停止语音输入': 'Stop voice input',
  '语音输入': 'Voice input',
  '点击或按 Alt+V 停止录音': 'Click or press Alt+V to stop recording',
  '语音输入 (Alt+V)': 'Voice input (Alt+V)',
  '转写中…': 'Transcribing…',
  '正在请求麦克风权限…': 'Requesting microphone permission…',
  '正在录音，再次点击结束 (Alt+V)': 'Recording, click again to stop (Alt+V)',
  '正在转写…': 'Transcribing…',
  '未检测到声音，请重试': 'No speech detected, please try again',
  '未识别到有效语音内容，请再试一次': 'No speech recognized, please try again',
  '说话时间太短，请再试一次': 'Speech was too short, please try again',
  '未检测到清晰人声，请靠近麦克风重试': 'No clear voice detected, move closer to the mic and retry',
  '高级设置': 'Advanced Settings',
  '留空自动使用服务端默认模型（如 qwen3-asr-1.7b-yiwei）':
    'Leave empty to use server default model (e.g. qwen3-asr-1.7b-yiwei)',

  // Session Handoff Divider (BF-490)
  '自动交接': 'Auto handoff',
  '上下文水位达限': 'Context limit reached',
  '压缩达上限': 'Compaction limit reached',
  '手动交接': 'Manual handoff',
  '上下文交接': 'Context handoff',
  '已交接新会话（{reason}）': 'Handed off to new session ({reason})',
  '收起摘要': 'Hide summary',
  '查看摘要': 'View summary',
  '会话切换': 'Session switch',
  '暂无交接摘要': 'No handoff summary available',

  // Settings: Model Visibility & Voice ASR Card (BF-483, BF-500)
  '更新模型可见性失败': 'Failed to update model visibility',
  '恢复显示模型失败': 'Failed to restore visible models',
  '语音输入配置已保存': 'Voice input settings saved',
  '保存语音输入配置失败': 'Failed to save voice input settings',
  '加载语音输入配置失败：{reason}': 'Failed to load voice input settings: {reason}',
  '加载语音输入配置失败，请重试': 'Failed to load voice input settings. Please retry.',
  '连通 · {ms}ms': 'Connected · {ms}ms',
  '连接失败，请检查服务地址': 'Connection failed. Check the service endpoint.',
  '语音输入（ASR）': 'Voice Input (ASR)',
  '支持本机、局域网或云端 OpenAI 兼容语音转写接口，发送栏一键语音转文字':
    'Supports local, LAN, or cloud OpenAI-compatible transcription APIs for one-click speech-to-text',
  '支持主设备、局域网或云端 OpenAI 兼容语音转写接口，发送栏一键语音转文字':
    'Supports primary host, LAN, or cloud OpenAI-compatible transcription APIs for one-click speech-to-text',
  '启用语音输入': 'Enable Voice Input',
  '服务模式': 'Service Mode',
  '语音服务模式': 'Voice service mode',
  '本地 / 局域网': 'Local / LAN',
  '云端服务': 'Cloud Service',
  '服务地址': 'Endpoint URL',
  '可填本机或局域网地址，例如 http://192.168.1.x:8765/v1/audio/transcriptions':
    'Enter a local or LAN URL, e.g. http://192.168.1.x:8765/v1/audio/transcriptions',
  '可填主设备或局域网地址，例如 http://192.168.1.x:8765/v1/audio/transcriptions':
    'Enter a primary host or LAN URL, e.g. http://192.168.1.x:8765/v1/audio/transcriptions',
  '模型名称': 'Model Name',
  '识别语言': 'Recognition Language',
  '自动识别': 'Auto-detect',
  '中文': 'Chinese',
  '要点化整理': 'Format as Bullets',
  '将口语化语音转写结果自动做轻度断句与分点排版':
    'Lightly punctuate and format spoken transcripts into concise bullet points',
  '云端 API Key': 'Cloud API Key',
  '清除密钥': 'Clear Key',
  '已由内核保险箱托管 · 输入新 Key 覆盖': 'Stored in Core Vault · Enter a new key to overwrite',
  '可选：输入云端服务 API Key': 'Optional: enter cloud service API key',
  '测试中…': 'Testing…',
  '保存配置': 'Save Settings',

  // Built-in Browser Native Navigation (BF-487)
  '页面加载失败': 'Failed to load page',
  '加载失败 ({code})：{desc}': 'Load failed ({code}): {desc}',
  '浏览器导航操作失败': 'Browser navigation failed',
  '地址拦截：仅允许 http/https 链接': 'Blocked URL: only http/https links are allowed',
  '停止加载': 'Stop loading',
  '输入网址，例如 https://example.com': 'Enter URL, e.g. https://example.com',
  '前往': 'Go',
  '网页加载失败': 'Page Failed to Load',
  '正在加载网页…': 'Loading page…',
  '内置浏览器已就绪': 'Built-in Browser Ready',
  '在上方输入网址并按回车访问网页': 'Enter a URL above and press Enter to browse',

  // Process Fold Mode (BF-507)
  '思考与工具过程': 'Thinking & Tool Steps',
  '控制思考与工具执行卡片在流式处理中与完成后的默认展开状态':
    'Control default expand/collapse state for thinking and tool steps during and after turns',
  '完成后自动折叠（推荐）': 'Auto-collapse when done',
  '完成后自动折叠': 'Auto-fold when done',
  '始终折叠（推荐）': 'Always fold (Recommended)',
  '始终折叠': 'Always collapsed',
  '始终展开': 'Always expanded',
  '默认折叠（推荐）': 'Default collapsed (Recommended)',
  '默认展开': 'Default expanded',
  '隐藏': 'Hide',
  '控制思考与工具卡片的默认折叠方式，折叠后随时可点击手动展开':
    'Default fold state for thinking & tool cards; collapsed items can always be expanded manually',
  '仅影响普通通知，报错与审批始终显示；默认折叠后仍可随时手动点击展开':
    'Default state for ordinary notices only (errors & approvals stay visible); collapsed notices can always be expanded manually',

  // W3 Voice wave, mention & core recovery (BF-541/BF-545/BF-532)
  '听写中…': 'Transcribing…',
  '正在收音…': 'Recording…',
  '聆听中…': 'Listening…',
  '选择要提及的机器人': 'Select a bot to mention',
  '正在启动语音输入': 'Starting voice input',
  '核心熔断': 'Core Tripped',
  '重启中': 'Restarting',
  '重新连接': 'Reconnect',
  '重启中…': 'Restarting…',
  '重启核心': 'Restart Core',

  // W9 Microphone Selector & Live Mic Test (BF-593)
  '麦克风 {index}': 'Microphone {index}',
  '所选麦克风“{name}”当前不可用，已自动回退到系统默认设备':
    'Selected microphone "{name}" is unavailable. Switched back to system default.',
  '所选麦克风当前不可用，已自动回退到系统默认设备':
    'Selected microphone is unavailable. Switched back to system default.',
  '当前麦克风已断开，已停止录音': 'Microphone disconnected. Recording stopped.',
  '当前麦克风已断开，已停止试音': 'Microphone disconnected. Mic test stopped.',
  '麦克风设备': 'Microphone',
  '选择用于语音输入的本机麦克风，仅保存在当前设备':
    'Choose the local microphone for voice input (saved on this device only)',
  '跟随系统默认': 'Follow system default',
  '刷新设备': 'Refresh',
  '刷新中…': 'Refreshing…',
  '刷新麦克风设备列表': 'Refresh microphone list',
  '选择语音输入麦克风': 'Select voice input microphone',
  '开始试音': 'Test Mic',
  '停止试音': 'Stop Test',
  '启动中…': 'Starting…',
  '麦克风实时音量': 'Live microphone level',
  '点击试音检测麦克风': 'Click Test Mic to check input level',
  '试音中 · 请说话测试收音': 'Testing… speak to check input level',
  '已收到声音': 'Input detected',
  '当前环境不支持枚举麦克风设备，将使用系统默认输入':
    'Device listing is unavailable in this environment. System default input will be used.',
  '点击“刷新设备”授权后可显示具体麦克风名称':
    'Click Refresh to grant permission and load microphone names',
  '获取麦克风设备列表失败，请重试': 'Failed to list microphones. Please try again.',
  '首选语音代理主机': 'Preferred Voice Proxy Host',
  '自动选择在线电脑（推荐）': 'Auto-select online computer (recommended)',
  '首选主机离线自动切换': 'Auto-failover when preferred host is offline',
  '首选电脑离线或语音服务不可达时，自动通过其他在线电脑代理转写，外网设备经 Tailscale 虚拟局域网回连，绝不直连 ASR':
    'Automatically fails over to another online desktop host when the preferred host or ASR is unreachable; remote devices connect over Tailscale virtual LAN and never call ASR directly.',
  '当前生效代理：{host}': 'Active proxy: {host}',
  '本地就绪': 'Local Ready',
  '云端就绪': 'Cloud Ready',
  '连通 · {ms}ms · {host}': 'Connected · {ms}ms · {host}',
  '连通 · {ms}ms（已自动切换至 {host}）': 'Connected · {ms}ms (auto-switched to {host})',
  '{oldHost} 不可达，语音识别已自动切换至 {newHost}': '{oldHost} unreachable; voice transcription switched to {newHost}',
  '语音代理已切换至 {host}': 'Voice proxy switched to {host}',
  '其他在线电脑': 'another online computer',
  '开始或停止语音输入': 'Start or stop voice input',
  '语音快捷键': 'Voice Shortcut',
  '请按下快捷键…': 'Press shortcut…',
  '未设置': 'Not set',
  '恢复默认': 'Reset Default',
  '外接键盘在窗口内可按 ⌥A 切换语音输入': 'Press ⌥A on an external keyboard to toggle voice input in window',
  '默认窗口内全局生效（含输入框聚焦态），点击录入框可自定义组合键，Esc 取消、Backspace 清空':
    'Works anywhere in window by default (including focused input). Click to record a custom shortcut, Esc to cancel, Backspace to clear.',
  '若微信/QQ 等软件已占用系统级 Alt+A，可点击上方改绑其他组合（如 Alt+V）':
    'If another app (e.g. WeChat/QQ) claims system Alt+A, click above to rebind (e.g. Alt+V).',
  '允许窗口后台全局触发': 'Allow global trigger in background',
  '开启后即使切换至其他应用也能唤起 BotFlow 语音输入；若与系统或微信截图冲突将自动提示':
    'When enabled, triggers BotFlow voice input even while another app is focused; alerts automatically on OS/app conflicts.',
  '快捷键 {label} 已被系统或其他应用占用，已自动回退为仅窗口内生效':
    'Shortcut {label} is already in use by the OS or another app; reverted to in-window mode.',
  '后台全局快捷键注册失败，已回退为仅窗口内生效':
    'Failed to register global shortcut; reverted to in-window mode.',
  '请先设置语音快捷键后再开启后台全局触发':
    'Set a voice shortcut before enabling background global trigger.',
  '请先进入对话再使用语音快捷键': 'Open a conversation first to use the voice shortcut.',
  '账号与登录': 'Account & Sign In',
  '登录': 'Sign In',
  '语音': 'Voice',

  // BF-875 Concise Voice & Fold Helper Copy
  '控制思考与工具卡片的默认折叠方式': 'Default fold state for thinking & tool cards',
  '支持主设备、局域网或云端语音转写': 'Supports primary host, LAN, or cloud speech-to-text',
  '支持本机、局域网或云端语音转写': 'Supports local, LAN, or cloud speech-to-text',
  '例如 http://192.168.1.x:8765/v1/audio/transcriptions':
    'e.g. http://192.168.1.x:8765/v1/audio/transcriptions',
  '例如 http://127.0.0.1:8765/v1/audio/transcriptions':
    'e.g. http://127.0.0.1:8765/v1/audio/transcriptions',
  '转写后自动断句整理': 'Auto-punctuate & format transcripts',
  '点击自定义组合键，Esc 取消，Backspace 清空':
    'Click to set shortcut, Esc to cancel, Backspace to clear',
  '若与微信/QQ 冲突，可改绑其他组合键': 'Rebind if it conflicts with WeChat/QQ',
  '切到其他应用也能唤起，冲突时自动提示': 'Works across apps; alerts on shortcut conflicts',
  '仅对当前设备生效': 'Saved on this device only',
  '不支持切换麦克风，使用系统默认': 'Mic selection unsupported; using system default',
  '点击“刷新设备”获取麦克风名称': 'Click Refresh to load microphone names',
  '首选离线时自动经在线电脑代理转写': 'Auto-failover to another online PC when offline',

  // Native System Streaming ASR (Boss #44235)
  '鸿蒙 Core Speech Kit（端侧流式）': 'HarmonyOS Core Speech Kit (On-device Streaming)',
  'Apple Speech（端侧流式）': 'Apple Speech (On-device Streaming)',
  'Android 系统流式语音': 'Android System Streaming Speech',
  '系统原生流式语音': 'System Native Streaming Speech',
  '系统原生已开启': 'System Native On',
  '当前引擎：{engine} · 免配置服务地址': 'Active engine: {engine} · No endpoint URL required',
  '优先使用系统原生流式语音（推荐）': 'Prefer System Native Streaming Speech (Recommended)',
  '若无法收音，请前往「系统设置 → 应用权限 → 麦克风 / 语音识别」开启权限': 'If audio input fails, enable Microphone / Speech Recognition in System Settings -> App Permissions',
  '系统麦克风或语音识别权限未开启，请前往「系统设置 → 应用权限 → 麦克风 / 语音识别」开启权限后重试': 'Microphone or speech recognition permission is disabled. Enable it in System Settings -> App Permissions and retry.',
};
