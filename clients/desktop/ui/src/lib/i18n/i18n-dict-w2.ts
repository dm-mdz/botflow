export const ZH_TO_EN_W2: Readonly<Record<string, string>> = {
  // Wave 2: Browser Stage Mask & Takeover (BF-522)
  '弹窗打开中，浏览画面已暂停': 'Popup open, browser view paused',
  '访问已被 URL 访问控制拦截': 'Blocked by URL access control',
  '已人工接管超过 15 分钟，完成后请点击交还控制权':
    'Manual takeover active for over 15 minutes; click Return Control when done',
  交还控制权: 'Return Control',
  完成接管: 'Finish Takeover',

  // Wave 2: Tools / MCP / Skills / Prompts (BF-525)
  '作为 Bot 常驻系统指令': 'Always inject as Bot system prompt',
  'MCP 配置已更新，新会话或重启引擎生效':
    'MCP config updated; takes effect in new sessions or after restarting engine',
  'MCP 配置已更新，新会话或点击重启引擎生效':
    'MCP config updated; takes effect in new sessions or click Restart Engine',
  重启引擎: 'Restart Engine',
  斜杠模板: 'Slash template',
  常驻系统指令: 'System prompt',
  '从本机导入 MCP': 'Import local MCP',

  // Wave 2: Proxy Pool DNS+TLS & 1A Migration (BF-526)
  测试连通性: 'Test Connection',
  '连通性测试中…': 'Testing connection…',
  连通性正常: 'Connection OK',
  连通性失败: 'Connection failed',
  '允许自签证书（仅局域网）': 'Allow self-signed certificate (LAN only)',
  仅支持局域网或本机地址使用自签证书:
    'Self-signed certificates are only allowed for LAN or localhost addresses',
  通用兼容: 'OpenAI-Compatible',

  // Wave 2: Sync Privacy & Freeze Notice (BF-531)
  '已停止同步，其他设备现有副本不会自动删除':
    'Sync stopped; existing copies on other devices will not be deleted automatically',
  同步已冻结: 'Sync frozen',

  // Wave 2: Schedules Status, Timezone & Project Pause (BF-537 / BF-532)
  跟随本机时区: 'Follow host timezone',
  本机时区: 'Host timezone',
  时区: 'Timezone',
  上次运行: 'Last run',
  下次运行: 'Next run',
  上次状态: 'Last status',
  已触发: 'Triggered',
  遇忙跳过: 'Skipped (busy)',
  暂停跳过: 'Skipped (paused)',
  已暂停跳过: 'Skipped (paused)',
  失败: 'Failed',
  累计运行: 'Total runs',
  累计跳过: 'Total skips',
  暂停项目: 'Pause Project',
  恢复项目: 'Resume Project',

  // Wave 2: Bot Dedicated Working Directory (BF-539)
  独立工作目录: 'Dedicated Working Directory',
  '独立工作目录（Worktree，留空继承项目目录）':
    'Dedicated Working Directory (Worktree; leave blank to inherit project directory)',
  留空继承项目目录: 'Leave blank to inherit project directory',
  继承项目目录: 'Inherit project directory',
  路径有效: 'Path exists',
  路径不存在: 'Path not found',
  浏览: 'Browse',

  // Train-2 W3: Global Rules Editor (BF-650)
  '全局规则 (AGENTS.md)': 'Global Rules (AGENTS.md)',
  刷新全局规则: 'Refresh global rules',
  '仅同步 BotFlow 托管区块，自动保留本机个人习惯与 dao 规则块（<!-- dao:begin/end -->）。':
    'Only syncs the BotFlow managed block; local personal rules and dao blocks (<!-- dao:begin/end -->) are preserved.',
  已挂载: 'Mounted',
  未安装跳过: 'Skipped (not installed)',
  挂载异常: 'Mount error',
  '当前为控制端只读模式，请在主电脑桌面端修改全局 AGENTS.md。':
    'Read-only control mode. Edit global AGENTS.md on the primary desktop.',
  '当前为从机节点，请在主电脑「{primary}」修改全局规则，保存后将自动同步至本机。':
    'Follower node. Edit global rules on primary "{primary}"; changes will sync automatically.',
  主电脑: 'Primary device',
  '检测到远端规则已更新（最新版本 rev #{rev}），请先重新加载后再合并保存。':
    'Remote rules were updated (latest rev #{rev}). Reload first before merging and saving.',
  '检测到远端规则已更新，请先重新加载后再合并保存。':
    'Remote rules were updated. Reload first before merging and saving.',
  重新加载最新规则: 'Reload latest rules',
  复制我的草稿: 'Copy my draft',
  已复制草稿: 'Draft copied',
  '在此编写全局 AGENTS.md 规则（支持 Markdown，上限 64 KiB）…':
    'Write global AGENTS.md rules here (Markdown supported, max 64 KiB)…',
  保存并同步: 'Save & Sync',
  '超出 64 KiB 上限，请精简后再保存': 'Exceeds 64 KiB limit; shorten before saving',
  '内容包含非法控制字符，请清理后再保存': 'Contains disallowed control characters; remove before saving',
  '内容不得嵌套 <!-- botflow:agents:begin/end --> 标记':
    'Content must not embed <!-- botflow:agents:begin/end --> markers',
  '内容包含敏感凭证或权限受限，已被安全拦截（请移除密钥/Token 或改用占位符后重试）。':
    'Blocked for security (secret detected or permission denied). Remove keys/tokens or use placeholders and retry.',
  '全局规则已保存（rev #{rev}）并开始同步挂载。':
    'Global rules saved (rev #{rev}) and syncing to mounts.',
};
