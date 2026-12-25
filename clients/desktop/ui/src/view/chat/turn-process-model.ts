import { t } from '../../lib/i18n/index.svelte';
import { formatDynamicToolStepTitle, looksLikeRawToolOutput } from '../../lib/tool-step-title';
import type { IconName } from '../common/icon-paths';
import {
  extractToolFilePath,
  formatToolStepDisplayTitle,
  isToolImagePath,
  isToolSourceOrTextPath,
} from './tool-media-path';

export interface TurnToolStep {
  id: string;
  title: string;
  status: 'running' | 'completed' | 'failed';
}

export type TurnTimelineEntry =
  | { kind: 'thought'; text: string }
  | { kind: 'tool'; id: string; title: string; status: TurnToolStep['status'] };

export type ProcessMsgStatus = 'streaming' | 'done' | 'aborted' | 'error';

export type ActivityCategory =
  | 'mcp'
  | 'command'
  | 'bg_terminal'
  | 'read_file'
  | 'list_dir'
  | 'search_code'
  | 'edit_file'
  | 'git'
  | 'web'
  | 'browser'
  | 'image'
  | 'skill'
  | 'compact'
  | 'approval'
  | 'subagent'
  | 'tool';

export interface ClassifiedStep {
  id: string;
  title: string;
  status: TurnToolStep['status'];
  category: ActivityCategory;
  icon: IconName;
  mcpServer?: string;
  imagePath?: string;
}

export type StyleBBlock =
  | { kind: 'thought'; id: string; text: string }
  | {
      kind: 'group';
      id: string;
      icon: IconName;
      summary: string;
      status: TurnToolStep['status'];
      isImageGroup?: boolean;
      items: ClassifiedStep[];
    };

export function normalizeRawToolSteps(
  rawSteps?: ReadonlyArray<{
    id: string;
    name?: string;
    title?: string;
    status: string;
    summary?: string;
  }>,
): TurnToolStep[] {
  if (!rawSteps || rawSteps.length === 0) return [];
  return rawSteps.map((s) => {
    const rawSt = String(s.status || '').toLowerCase();
    const status: TurnToolStep['status'] =
      rawSt === 'running' || rawSt === 'in_progress'
        ? 'running'
        : rawSt === 'error' || rawSt === 'failed'
          ? 'failed'
          : 'completed';
    const cleanTitle = s.title && !looksLikeRawToolOutput(s.title) ? s.title.trim() : '';
    const cleanName = s.name && !looksLikeRawToolOutput(s.name) ? s.name.trim() : '';
    const cleanSummary = s.summary && !looksLikeRawToolOutput(s.summary) ? s.summary.trim() : '';
    const title =
      cleanTitle ||
      (cleanName && cleanSummary && cleanSummary !== cleanName
        ? `${cleanName}: ${cleanSummary}`
        : cleanName || cleanSummary) ||
      formatDynamicToolStepTitle(s);
    return { id: s.id, title, status };
  });
}

export function formatElapsed(ms: number): string {
  const sec = Math.max(0, Math.floor(ms / 1000));
  if (sec < 60) return `${sec}s`;
  const mins = Math.floor(sec / 60);
  const rem = sec % 60;
  return `${mins}m ${rem}s`;
}

export function phaseIconName(phase: string): IconName {
  if (phase === 'sending') return 'activity';
  if (phase === 'connecting' || phase === 'session' || phase === 'waking') return 'network';
  if (phase === 'configuring') return 'sliders';
  if (phase === 'compact') return 'compress';
  if (phase === 'thinking') return 'sparkles';
  if (phase === 'approval') return 'shield';
  return 'terminal';
}

export function resolveActiveStepSummary(blocks: readonly StyleBBlock[]): string {
  for (let i = blocks.length - 1; i >= 0; i -= 1) {
    const b = blocks[i];
    if (b && b.kind === 'group' && b.status === 'running') return b.summary;
  }
  for (let i = blocks.length - 1; i >= 0; i -= 1) {
    const b = blocks[i];
    if (b && b.kind === 'group') return b.summary;
  }
  for (let i = blocks.length - 1; i >= 0; i -= 1) {
    const b = blocks[i];
    if (b && b.kind === 'thought') {
      const firstLine = b.text
        .split(/\r?\n/)
        .map((line) => line.replace(/^[#*\s>-]+/, '').trim())
        .find((line) => line.length > 0);
      if (firstLine) return firstLine.length > 48 ? `${firstLine.slice(0, 48)}…` : firstLine;
    }
  }
  return '';
}

export function resolveHeaderIconName(opts: {
  isStreaming: boolean;
  isPreOutputPhase: boolean;
  phase: string;
  blocks: readonly StyleBBlock[];
}): IconName {
  if (!opts.isStreaming) return 'check';
  if (opts.isPreOutputPhase) return phaseIconName(opts.phase);
  for (let i = opts.blocks.length - 1; i >= 0; i -= 1) {
    const b = opts.blocks[i];
    if (b && b.kind === 'group' && b.status === 'running') return b.icon;
  }
  for (let i = opts.blocks.length - 1; i >= 0; i -= 1) {
    const b = opts.blocks[i];
    if (b && b.kind === 'group') return b.icon;
  }
  return 'sparkles';
}

export function formatProcessHeaderLabel(opts: {
  isStreaming: boolean;
  isPreOutputPhase: boolean;
  phase: string;
  phaseLabel: string;
  toolCount: number;
  displayMs: number;
  activeStepSummary?: string;
}): string {
  const durationText = formatElapsed(opts.displayMs);
  if (opts.isStreaming) {
    if (opts.isPreOutputPhase) {
      const text =
        opts.phaseLabel ||
        (opts.phase === 'sending'
          ? '发送至主电脑…'
          : opts.phase === 'waking'
            ? '正在唤醒引擎…'
            : opts.phase === 'connecting' || opts.phase === 'session'
              ? '正在连接引擎…'
              : opts.phase === 'configuring'
                ? '正在同步模型与权限配置…'
                : opts.phase === 'cancelling'
                  ? '正在停止当前生成…'
                  : opts.phase === 'thinking' ||
                      opts.phase === 'streaming' ||
                      opts.phase === 'waiting' ||
                      opts.phase === 'prompt_sent'
                    ? t('等待首字响应…')
                    : '引擎已连接，等待回复…');
      // #23308 I-3: Show live elapsed feedback within the first second (>=250ms) instead of waiting >=1000ms,
      // while keeping exact initial 0ms label ('等待首字响应…') for BF-518.
      return opts.displayMs >= 250 ? `${text} · ${durationText}` : text;
    }
    const base = opts.toolCount > 0 ? `正在处理 · ${durationText}` : `思考中 · ${durationText}`;
    const step = (opts.activeStepSummary ?? '').trim();
    return step ? `${base} · ${step}` : base;
  }
  if (opts.displayMs >= 1000) {
    return opts.toolCount > 0 ? `用时 ${durationText} · ${opts.toolCount} 个步骤` : `用时 ${durationText}`;
  }
  return opts.toolCount > 0 ? `已完成 ${opts.toolCount} 个步骤` : '思考与执行过程';
}

export function classifyToolStep(step: TurnToolStep): ClassifiedStep {
  const title = step.title || '执行工具';
  const low = title.toLowerCase();
  const extractedPath = extractToolFilePath(title);

  // Explicit `File <path>` / `read_file <path>` / `view_file <path>` titles must classify
  // strictly by file extension so filenames containing words like `screenshot`/`edit`/`search`
  // are never hijacked into MCP/edit/web buckets.
  if (extractedPath?.explicitFilePrefix) {
    if (/(?:^|[\\/])skill\.md$/i.test(extractedPath.path)) {
      return { ...step, category: 'skill', icon: 'sparkles' };
    }
    if (isToolImagePath(extractedPath.path)) {
      return { ...step, category: 'image', icon: 'image', imagePath: extractedPath.path };
    }
    return { ...step, category: 'read_file', icon: 'file-code' };
  }

  const mcpMatch = title.match(/(?:mcp[_:\s-]+|windows-mcp|search service)([\w-]*)/i);
  if (
    mcpMatch ||
    /\bmcp\b/.test(low) ||
    low.includes('snapshot') ||
    low.includes('click') ||
    low.includes('screenshot')
  ) {
    const srv = low.includes('windows-mcp')
      ? 'windows-mcp'
      : low.includes('search service')
        ? 'Search Service'
        : 'MCP';
    return { ...step, category: 'mcp', icon: 'mcp-dots', mcpServer: srv };
  }
  if (
    /\bgit\s+(status|diff|commit|push|pull|checkout|branch|log|stash|merge|rebase)\b/i.test(low)
  ) {
    return { ...step, category: 'git', icon: 'git-diff' };
  }
  if (
    low.includes('edit') ||
    low.includes('write_file') ||
    low.includes('file_change') ||
    low.includes('apply_patch') ||
    low.includes('patch') ||
    low.includes('replace') ||
    low.includes('编辑') ||
    low.includes('修改文件') ||
    low.includes('写入')
  ) {
    return { ...step, category: 'edit_file', icon: 'pencil' };
  }
  if (
    low.includes('search_web') ||
    low.includes('web_search') ||
    low.includes('http://') ||
    low.includes('https://') ||
    low.includes('fetch') ||
    low.includes('网页')
  ) {
    return { ...step, category: 'web', icon: 'globe' };
  }
  if (extractedPath && isToolImagePath(extractedPath.path)) {
    return { ...step, category: 'image', icon: 'image', imagePath: extractedPath.path };
  }
  if (
    low.includes('image') ||
    /\.(?:png|jpe?g|webp|gif|bmp|svg|avif)\b/i.test(low) ||
    low.includes('图像')
  ) {
    return { ...step, category: 'image', icon: 'image' };
  }
  if (low.includes('skill.md') || low.includes('技能')) {
    return { ...step, category: 'skill', icon: 'sparkles' };
  }
  if (low.includes('browser') || low.includes('chrome') || low.includes('浏览器')) {
    return { ...step, category: 'browser', icon: 'globe' };
  }
  if (low.includes('approval') || low.includes('permission') || low.includes('批准')) {
    return { ...step, category: 'approval', icon: 'shield' };
  }
  const titleLow = title.toLowerCase();
  if (
    /\b(invoke_subagent|define_subagent|manage_subagents|spawn_agent|subagent|agent_call)\b/.test(
      titleLow,
    ) ||
    titleLow.includes('子代理')
  ) {
    return { ...step, category: 'subagent', icon: 'users' };
  }
  if (low.includes('compact') || low.includes('压缩')) {
    return { ...step, category: 'compact', icon: 'compress' };
  }
  if (
    low.includes('grep') ||
    low.includes('select-string') ||
    low.includes('find_by_name') ||
    low.includes('search') ||
    low.includes('搜索')
  ) {
    return { ...step, category: 'search_code', icon: 'search' };
  }
  if (
    low.includes('get-childitem') ||
    low.includes('list_dir') ||
    /\b(ls|dir)\b/.test(low) ||
    low.includes('列出')
  ) {
    return { ...step, category: 'list_dir', icon: 'folder' };
  }
  if (
    low.includes('read_file') ||
    low.includes('view_file') ||
    low.includes('get-content') ||
    /\bread\b/.test(low) ||
    low.includes('读取') ||
    low.includes('查看文件')
  ) {
    return { ...step, category: 'read_file', icon: 'file-code' };
  }
  if (low.includes('daemon') || low.includes('background') || low.includes('后台终端')) {
    return { ...step, category: 'bg_terminal', icon: 'terminal-bg' };
  }
  if (
    low.includes('command_execution') ||
    low.includes('exec_command') ||
    /\b(?:execute|exec)\b/.test(low) ||
    low.includes('cmd') ||
    low.includes('shell') ||
    low.includes('powershell') ||
    low.includes('bash') ||
    low.includes('run_command') ||
    low.includes('get-location') ||
    low.includes('write-output') ||
    low.includes('命令')
  ) {
    return { ...step, category: 'command', icon: 'terminal' };
  }
  if (extractedPath && isToolSourceOrTextPath(extractedPath.path)) {
    return { ...step, category: 'read_file', icon: 'file-code' };
  }
  return { ...step, category: 'tool', icon: 'blocks' };
}

function summarizeGroup(items: ClassifiedStep[]): { icon: IconName; summary: string } {
  const running = items.some((i) => i.status === 'running');
  const cats = new Set(items.map((i) => i.category));
  const mcpSrv = items.find((i) => i.mcpServer)?.mcpServer;
  const hasCmd = cats.has('command') || cats.has('bg_terminal');
  const hasEdit = cats.has('edit_file');
  const hasRead = cats.has('read_file') || cats.has('list_dir');
  const hasSearch = cats.has('search_code');

  if (mcpSrv) {
    const suffix = hasCmd ? '运行了命令' : items.length > 1 ? `调用了 ${items.length} 次` : '';
    return {
      icon: 'mcp-dots',
      summary: running
        ? `正在使用 ${mcpSrv} 集成${hasCmd ? '运行命令…' : '…'}`
        : `已使用 ${mcpSrv} 集成${suffix}`,
    };
  }
  if (hasEdit && hasCmd) {
    return {
      icon: 'pencil',
      summary: running ? '正在编辑文件并运行命令…' : '编辑了文件并运行了命令',
    };
  }
  if (hasEdit) {
    return {
      icon: 'pencil',
      summary: running
        ? '正在编辑文件…'
        : items.length > 1
          ? `编辑了 ${items.length} 个文件`
          : '编辑了文件',
    };
  }
  if (hasCmd) {
    return {
      icon: cats.has('bg_terminal') ? 'terminal-bg' : 'terminal',
      summary: running
        ? '正在运行命令…'
        : items.length > 1
          ? `运行了 ${items.length} 条命令`
          : '运行了命令',
    };
  }
  if (hasRead && hasSearch) {
    return { icon: 'search', summary: running ? '正在探索和搜索文件…' : '已读取并搜索文件' };
  }
  if (hasSearch) {
    return {
      icon: 'search',
      summary: running
        ? '正在搜索代码…'
        : items.length > 1
          ? `已搜索代码（${items.length} 次）`
          : '已搜索代码',
    };
  }
  if (cats.has('list_dir') && !cats.has('read_file')) {
    return { icon: 'folder', summary: running ? '正在列出目录文件…' : '已列出目录文件' };
  }
  if (hasRead) {
    return {
      icon: 'file-code',
      summary: running
        ? '正在读取文件…'
        : items.length > 1
          ? `已读取 ${items.length} 个文件`
          : '已读取文件',
    };
  }
  const first = items[0]!;
  if (items.every((i) => i.category === 'image')) {
    return {
      icon: 'image',
      summary: running ? '正在查看图像…' : `已查看 ${items.length} 张图像`,
    };
  }
  if (first.category === 'git') {
    return { icon: 'git-diff', summary: running ? '正在执行 Git 操作…' : '已完成 Git 操作' };
  }
  if (first.category === 'web') {
    return { icon: 'globe', summary: running ? '正在搜索网页…' : '已搜索网页' };
  }
  if (first.category === 'subagent') {
    return { icon: 'users', summary: running ? '子代理处理中…' : '子代理已完成' };
  }
  if (first.category === 'compact') {
    return { icon: 'compress', summary: running ? '正在压缩上下文…' : '上下文已自动压缩' };
  }
  const displayTitle = formatToolStepDisplayTitle(first.title).label || first.title;
  return {
    icon: first.icon,
    summary: running
      ? `正在执行 ${displayTitle}`
      : items.length > 1
        ? `调用了 ${items.length} 个工具`
        : displayTitle,
  };
}

export function buildStyleBBlocks(
  timeline: readonly TurnTimelineEntry[] | undefined,
  fallbackReasoning: string,
  fallbackSteps: readonly TurnToolStep[],
): StyleBBlock[] {
  const entries: TurnTimelineEntry[] =
    timeline && timeline.length > 0
      ? [...timeline]
      : [
          ...(fallbackReasoning.trim()
            ? [{ kind: 'thought' as const, text: fallbackReasoning }]
            : []),
          ...fallbackSteps.map((s) => ({
            kind: 'tool' as const,
            id: s.id,
            title: s.title,
            status: s.status,
          })),
        ];

  const blocks: StyleBBlock[] = [];
  let pendingTools: ClassifiedStep[] = [];
  let seq = 0;

  const flushTools = (): void => {
    if (pendingTools.length === 0) return;
    const { icon, summary } = summarizeGroup(pendingTools);
    const isImageGroup = pendingTools.every((t) => t.category === 'image');
    const status: TurnToolStep['status'] = pendingTools.some((t) => t.status === 'running')
      ? 'running'
      : pendingTools.some((t) => t.status === 'failed')
        ? 'failed'
        : 'completed';
    blocks.push({
      kind: 'group',
      id: `grp-${++seq}`,
      icon,
      summary,
      status,
      ...(isImageGroup ? { isImageGroup: true } : {}),
      items: pendingTools,
    });
    pendingTools = [];
  };

  for (const entry of entries) {
    if (entry.kind === 'thought') {
      const clean = entry.text.trim();
      if (!clean) continue;
      flushTools();
      blocks.push({ kind: 'thought', id: `th-${++seq}`, text: clean });
    } else {
      const classified = classifyToolStep({
        id: entry.id,
        title: entry.title,
        status: entry.status,
      });
      if (pendingTools.length > 0) {
        const prevIsImage = pendingTools[0]!.category === 'image';
        const curIsImage = classified.category === 'image';
        if (prevIsImage !== curIsImage) {
          flushTools();
        }
      }
      pendingTools.push(classified);
    }
  }
  flushTools();
  return blocks;
}
