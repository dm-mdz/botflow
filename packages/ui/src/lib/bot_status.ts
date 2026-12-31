import type { VendorId } from '@botflow/core/protocol';
import { t } from './i18n/index.svelte';
import { catalogStore, type HarnessDiagItem } from '../bindings/catalog.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { presenceStore, type BotPresenceState } from '../bindings/presence.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import type { BotItem } from '../bindings/workspace.svelte';

export type BotAvatarStatus =
  | 'online' | 'idle' | 'busy' | 'thinking' | 'waiting' | 'done'
  | 'error' | 'offline' | 'paused' | 'uninstalled' | 'unauthenticated' | 'probing';

export interface BotStatusDisplay { status: BotAvatarStatus; title: string; }
export interface BotStatusExtraParts { waitKind?: string; errorSummary?: string; }
export interface EffectiveBotHarnessDiag { remoteOffline: boolean; diag: HarnessDiagItem | undefined; hasProbed: boolean; }

const LIVE_PEER_FRESH_MS = 120_000;
const THINKING_PHASES = new Set(['thinking', 'working_silent', 'sending', 'connecting', 'waking', 'session', 'configuring', 'ready']);
const ACTIVE_PRESENCE = new Set<BotPresenceState>(['QUEUED', 'STARTING', 'THINKING', 'TOOL_CALLING', 'STREAMING', 'CANCELLING', 'WAITING_USER']);
const WAIT_TITLES: Readonly<Record<string, string>> = {
  approval: '待审批', decision: '待拍板', question: '待回答', elicitation: '待回答', ask_question: '待回答',
  credential: '待录凭据', secure_input: '待录凭据', secure_store: '待录凭据', takeover: '待接管',
};
const STATE_DISPLAY: Readonly<Partial<Record<BotPresenceState, { status: BotAvatarStatus; label: string }>>> = {
  OFFLINE: { status: 'offline', label: '离线' }, QUEUED: { status: 'thinking', label: '已排队' },
  STARTING: { status: 'thinking', label: '启动中' }, THINKING: { status: 'thinking', label: '思考中' },
  TOOL_CALLING: { status: 'busy', label: '调用工具中' }, CANCELLING: { status: 'busy', label: '取消中' },
  STREAMING: { status: 'busy', label: '忙碌' },
};
const STATUS_LABELS: Readonly<Partial<Record<BotAvatarStatus, string>>> = {
  busy: '进行中', thinking: '思考中', waiting: '待确认', error: '异常', paused: '已暂停',
  unauthenticated: '未登录', uninstalled: '未安装', probing: '检测中', offline: '离线',
};

export function resolveUnifiedTurnPhaseLabel(phase?: string, hasRunningTool = false, hasContent = false): string {
  const ph = (phase ?? '').trim().toLowerCase();
  if (hasRunningTool || ph === 'tool_calling') return '调用工具';
  if (ph === 'cancelling') return '取消中';
  if (THINKING_PHASES.has(ph)) return '思考中';
  return ph === 'streaming' || hasContent ? '生成中' : '思考中';
}

export function findActiveStreamForBot(botId: number): { phase?: string; optimistic?: boolean } | null {
  const coarse = streamStore.activeBotPhase[botId];
  if (!coarse) return null;
  return { phase: coarse === 'TOOL_CALLING' ? 'tool_calling' : coarse === 'THINKING' ? 'thinking' : 'streaming', optimistic: false };
}

function hasFreshLivePeerOnExecHost(execId: string): boolean {
  const now = Date.now();
  for (const e of Object.values(presenceStore.byBot)) {
    if (!e || e.execDeviceId !== execId || !ACTIVE_PRESENCE.has(e.state)) continue;
    if (streamStore.activeBotPhase[e.botId] || e.leaseExpireMs > now || (e.turnStartedLocalMs && now - e.turnStartedLocalMs < LIVE_PEER_FRESH_MS)) {
      return true;
    }
  }
  return false;
}

export function resolveEffectiveHarnessDiagForBot(vendor: string | undefined, execDeviceId: string | undefined): EffectiveBotHarnessDiag {
  const execId = (execDeviceId ?? '').trim();
  const localId = (clusterStore.status.localDeviceId ?? '').trim();
  const node = execId ? clusterStore.nodes.find((n) => n.deviceId === execId) : undefined;
  const isRemote = Boolean(execId && execId !== 'local' && execId !== 'dev_local' && execId !== localId && !node?.isLocal);
  if (!isRemote) {
    return { remoteOffline: false, diag: vendor ? catalogStore.harnessDiag[vendor] : undefined, hasProbed: catalogStore.lastRefreshedAt > 0 };
  }
  if (node && !node.online && (clusterStore.isAuthoritativelyOffline(execId) || !hasFreshLivePeerOnExecHost(execId))) {
    return { remoteOffline: true, diag: undefined, hasProbed: true };
  }
  const caps = node?.harnessCaps ?? {};
  if (Object.keys(caps).length > 0 && vendor && !caps[vendor as VendorId]?.enabled) {
    return { remoteOffline: false, diag: { vendor: vendor as VendorId, ready: false, installed: false, status: 'missing' } as HarnessDiagItem, hasProbed: true };
  }
  return {
    remoteOffline: false,
    diag: vendor ? ({ vendor: vendor as VendorId, ready: true, installed: true, status: 'ok' } as HarnessDiagItem) : undefined,
    hasProbed: true,
  };
}

export function resolveActiveStreamPresenceState(stream: { phase?: string; optimistic?: boolean }): BotPresenceState {
  const ph = (stream.phase ?? '').trim().toLowerCase();
  if (ph === 'tool_calling') return 'TOOL_CALLING';
  return stream.optimistic || THINKING_PHASES.has(ph) ? 'THINKING' : 'STREAMING';
}

export function resolveBotStatusDisplay(bot: BotItem): BotStatusDisplay {
  const p = presenceStore.get(bot.id);
  const paused = tasksStore.isScopePaused('bot', bot.id);
  const effHarness = resolveEffectiveHarnessDiagForBot(bot.vendor, bot.execDeviceId);
  const canonicalEff = String((bot as { effectiveStatus?: string; effective_status?: string }).effectiveStatus
    ?? (bot as { effective_status?: string }).effective_status ?? '').trim().toUpperCase();
  let effectiveState: BotPresenceState = p.state;
  if (!paused && effectiveState === 'IDLE') {
    const activeStream = findActiveStreamForBot(bot.id);
    if (activeStream) effectiveState = resolveActiveStreamPresenceState(activeStream);
    else if (effHarness.remoteOffline || (p.presenceSeq === 0 && canonicalEff === 'OFFLINE')) effectiveState = 'OFFLINE';
  } else if (!paused && effectiveState === 'STREAMING') {
    const activeStream = findActiveStreamForBot(bot.id);
    if (activeStream && resolveActiveStreamPresenceState(activeStream) === 'TOOL_CALLING') effectiveState = 'TOOL_CALLING';
  }
  return resolveBotStatusFromParts(effectiveState, paused, effHarness.diag, effHarness.hasProbed, { waitKind: p.waitKind, errorSummary: p.errorSummary });
}

export function resolveBotStatusFromParts(
  state: BotPresenceState | 'WAITING_APPROVAL' | null | undefined,
  paused: boolean,
  diag: HarnessDiagItem | undefined,
  hasProbedCatalog: boolean,
  extra?: BotStatusExtraParts,
): BotStatusDisplay {
  if (paused || state === 'PAUSED') return { status: 'paused', title: t('已暂停') };
  if (state === 'ERROR') {
    const summary = extra?.errorSummary?.trim();
    return { status: 'error', title: summary ? `${t('异常')}：${summary}` : t('异常') };
  }
  if (state === 'WAITING_USER' || state === 'WAITING_APPROVAL') {
    const key = (state === 'WAITING_APPROVAL' ? 'approval' : (extra?.waitKind ?? '')).trim().toLowerCase();
    return { status: 'waiting', title: t(WAIT_TITLES[key] ?? '等待用户') };
  }
  const mapped = state ? STATE_DISPLAY[state] : undefined;
  if (mapped) return { status: mapped.status, title: t(mapped.label) };
  if (diag) {
    if (diag.ready) return { status: 'idle', title: t('就绪在线') };
    if (diag.status === 'unauthenticated' || diag.unauthenticated) return { status: 'unauthenticated', title: t('未登录（请在设置中完成认证）') };
    return { status: 'uninstalled', title: t('未安装 CLI') };
  }
  return { status: 'probing', title: hasProbedCatalog ? t('未安装 CLI') : t('正在检测 CLI 状态…') };
}

export function isBotBusy(bot: BotItem): boolean {
  const st = resolveBotStatusDisplay(bot).status;
  return st === 'busy' || st === 'thinking';
}

export const botStatusLabel = (status: BotAvatarStatus): string => t(STATUS_LABELS[status] ?? '空闲');
