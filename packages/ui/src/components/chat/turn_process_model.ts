import { t } from '../../lib/i18n/index.svelte';
import { formatDynamicToolStepTitle, looksLikeRawToolOutput } from '../../lib/tool_step_title';
import type { IconName } from '../common';
import { extractToolFilePath, formatToolStepDisplayTitle, isToolImagePath } from './tool_media_path';

export type TurnStepKind = 'text' | 'thinking' | 'tool_read' | 'tool_write' | 'tool_exec' | 'tool_search' | 'tool_browser' | 'tool_agent' | 'tool_other';
export type ActivityCategory = 'read_file' | 'edit_file' | 'command' | 'search_code' | 'browser' | 'subagent' | 'image' | 'mcp' | 'tool';
export type ProcessMsgStatus = 'streaming' | 'done' | 'aborted' | 'error';
export interface TurnToolStep {
  id: string; title: string; status: 'running' | 'completed' | 'failed';
  stepKind?: TurnStepKind | string; mcpServer?: string; imagePath?: string; groupSummary?: string;
}
export interface ClassifiedStep extends TurnToolStep { category: ActivityCategory; icon: IconName; }
export type TurnTimelineEntry =
  | { kind: 'thought'; text: string }
  | { kind: 'tool'; id: string; title: string; status: TurnToolStep['status']; stepKind?: string; mcpServer?: string; imagePath?: string; groupSummary?: string };
export type StyleBBlock =
  | { kind: 'thought'; id: string; text: string }
  | { kind: 'group'; id: string; icon: IconName; summary: string; status: TurnToolStep['status']; isImageGroup?: boolean; items: ClassifiedStep[] };

const STEP_KIND_META: Readonly<Record<string, { category: ActivityCategory; icon: IconName; run: string; done: string }>> = {
  tool_read: { category: 'read_file', icon: 'file-code', run: '正在读取文件…', done: '已读取文件' },
  tool_write: { category: 'edit_file', icon: 'pencil', run: '正在编辑文件…', done: '编辑了文件' },
  tool_exec: { category: 'command', icon: 'terminal', run: '正在运行命令…', done: '运行了命令' },
  tool_search: { category: 'search_code', icon: 'search', run: '正在搜索代码…', done: '已搜索代码' },
  tool_browser: { category: 'browser', icon: 'globe', run: '正在访问网页…', done: '已访问网页' },
  tool_agent: { category: 'subagent', icon: 'users', run: '子代理处理中…', done: '子代理已完成' },
  tool_other: { category: 'tool', icon: 'blocks', run: '正在执行工具…', done: '调用了工具' },
};
const PHASE_ICONS: Readonly<Record<string, IconName>> = { sending: 'activity', connecting: 'network', session: 'network', waking: 'network', configuring: 'sliders', compact: 'compress', thinking: 'sparkles', approval: 'shield' };

export function classifyToolStep(step: TurnToolStep): ClassifiedStep {
  const title = step.title || '执行工具', extracted = !step.imagePath ? extractToolFilePath(title) : null;
  const imgPath = step.imagePath || (extracted && isToolImagePath(extracted.path) ? extracted.path : undefined);
  if (imgPath) return { ...step, title, category: 'image', icon: 'image', imagePath: imgPath };
  if (step.mcpServer) return { ...step, title, category: 'mcp', icon: 'mcp-dots' };
  const meta = STEP_KIND_META[step.stepKind ?? ''];
  if (meta) return { ...step, title, category: meta.category, icon: meta.icon };
  return extracted?.explicitFilePrefix ? { ...step, title, category: 'read_file', icon: 'file-code' } : { ...step, title, category: 'tool', icon: 'blocks' };
}
export function normalizeRawToolSteps(rawSteps?: ReadonlyArray<{
  id: string; name?: string; title?: string; status: string; summary?: string;
  step_kind?: string; stepKind?: string; mcp_server?: string; mcpServer?: string; image_path?: string; imagePath?: string; group_summary?: string; groupSummary?: string;
}>): TurnToolStep[] {
  return (rawSteps ?? []).map((s) => {
    const st = String(s.status || '').toLowerCase();
    const status: TurnToolStep['status'] = st === 'running' || st === 'in_progress' ? 'running' : st === 'error' || st === 'failed' ? 'failed' : 'completed';
    const clean = (v?: string): string => (v && !looksLikeRawToolOutput(v) ? v.trim() : '');
    const cTitle = clean(s.title), cName = clean(s.name), cSum = clean(s.summary);
    const title = cTitle || (cName && cSum && cSum !== cName ? `${cName}: ${cSum}` : cName || cSum) || formatDynamicToolStepTitle(s);
    const stepKind = s.stepKind ?? s.step_kind, mcpServer = s.mcpServer ?? s.mcp_server, imagePath = s.imagePath ?? s.image_path, groupSummary = s.groupSummary ?? s.group_summary;
    return { id: s.id, title, status, ...(stepKind ? { stepKind } : {}), ...(mcpServer ? { mcpServer } : {}), ...(imagePath ? { imagePath } : {}), ...(groupSummary ? { groupSummary } : {}) };
  });
}
export const formatElapsed = (ms: number): string => (ms < 60_000 ? `${Math.max(0, Math.floor(ms / 1000))}s` : `${Math.floor(ms / 60_000)}m ${Math.floor((ms % 60_000) / 1000)}s`);
export const phaseIconName = (phase: string): IconName => PHASE_ICONS[phase] ?? 'terminal';
export function resolveActiveStepSummary(blocks: readonly StyleBBlock[]): string {
  const rev = [...blocks].reverse();
  const grp = rev.find((b) => b.kind === 'group' && b.status === 'running') ?? rev.find((b) => b.kind === 'group');
  if (grp?.kind === 'group') return grp.summary;
  const th = rev.find((b) => b.kind === 'thought');
  const line = th?.kind === 'thought' ? th.text.split(/\r?\n/).map((l) => l.replace(/^[#*\s>-]+/, '').trim()).find(Boolean) : '';
  return line ? (line.length > 48 ? `${line.slice(0, 48)}…` : line) : '';
}
export function resolveHeaderIconName(opts: { isStreaming: boolean; isPreOutputPhase: boolean; phase: string; blocks: readonly StyleBBlock[] }): IconName {
  if (!opts.isStreaming) return 'check';
  if (opts.isPreOutputPhase) return phaseIconName(opts.phase);
  const rev = [...opts.blocks].reverse();
  const grp = rev.find((b) => b.kind === 'group' && b.status === 'running') ?? rev.find((b) => b.kind === 'group');
  return grp?.kind === 'group' ? grp.icon : 'sparkles';
}
export function formatProcessHeaderLabel(opts: { isStreaming: boolean; isPreOutputPhase: boolean; phase: string; phaseLabel: string; toolCount: number; displayMs: number; activeStepSummary?: string }): string {
  const dur = formatElapsed(opts.displayMs);
  if (opts.isStreaming) {
    if (opts.isPreOutputPhase) {
      const p = opts.phase;
      const text = opts.phaseLabel || (p === 'sending' ? '发送至主电脑…' : p === 'waking' ? '正在唤醒引擎…' : p === 'connecting' || p === 'session' ? '正在连接引擎…' : p === 'configuring' ? '正在同步模型与权限配置…' : p === 'cancelling' ? '正在停止当前生成…' : p === 'thinking' || p === 'streaming' || p === 'waiting' || p === 'prompt_sent' ? t('等待首字响应…') : '引擎已连接，等待回复…');
      return opts.displayMs >= 250 ? `${text} · ${dur}` : text;
    }
    const base = opts.toolCount > 0 ? `正在处理 · ${dur}` : `思考中 · ${dur}`;
    return opts.activeStepSummary?.trim() ? `${base} · ${opts.activeStepSummary.trim()}` : base;
  }
  return opts.displayMs >= 1000 ? (opts.toolCount > 0 ? `用时 ${dur} · ${opts.toolCount} 个步骤` : `用时 ${dur}`) : opts.toolCount > 0 ? `已完成 ${opts.toolCount} 个步骤` : '思考与执行过程';
}
function summarizeGroup(items: ClassifiedStep[]): { icon: IconName; summary: string } {
  const running = items.some((i) => i.status === 'running'), first = items[0]!;
  if (first.groupSummary) return { icon: first.icon, summary: first.groupSummary };
  if (items.every((i) => i.category === 'image')) return { icon: 'image', summary: running ? '正在查看图像…' : `已查看 ${items.length} 张图像` };
  if (first.mcpServer) return { icon: 'mcp-dots', summary: running ? `正在使用 ${first.mcpServer} 集成…` : `已使用 ${first.mcpServer} 集成` };
  const meta = STEP_KIND_META[first.stepKind ?? ''];
  if (meta) return { icon: meta.icon, summary: running ? meta.run : meta.done };
  const lbl = formatToolStepDisplayTitle(first.title).label || first.title;
  return { icon: first.icon, summary: running ? `正在执行 ${lbl}` : items.length > 1 ? `调用了 ${items.length} 个工具` : first.category === 'read_file' ? '已读取文件' : lbl };
}
export function buildStyleBBlocks(timeline: readonly TurnTimelineEntry[] | undefined, fallbackReasoning: string, fallbackSteps: readonly TurnToolStep[]): StyleBBlock[] {
  const entries: TurnTimelineEntry[] = timeline?.length ? [...timeline] : [...(fallbackReasoning.trim() ? [{ kind: 'thought' as const, text: fallbackReasoning }] : []), ...fallbackSteps.map((s) => ({ kind: 'tool' as const, ...s }))];
  const blocks: StyleBBlock[] = [];
  let pending: ClassifiedStep[] = [], seq = 0;
  const flush = (): void => {
    if (!pending.length) return;
    const { icon, summary } = summarizeGroup(pending);
    const status: TurnToolStep['status'] = pending.some((i) => i.status === 'running') ? 'running' : pending.some((i) => i.status === 'failed') ? 'failed' : 'completed';
    blocks.push({ kind: 'group', id: `grp-${++seq}`, icon, summary, status, ...(pending.every((i) => i.category === 'image') ? { isImageGroup: true } : {}), items: pending });
    pending = [];
  };
  for (const e of entries) {
    if (e.kind === 'thought' && e.text.trim()) {
      flush();
      blocks.push({ kind: 'thought', id: `th-${++seq}`, text: e.text.trim() });
    } else if (e.kind === 'tool') {
      const cls = classifyToolStep(e);
      if (pending.length && (pending[0]!.category === 'image') !== (cls.category === 'image')) flush();
      pending.push(cls);
    }
  }
  flush();
  return blocks;
}
