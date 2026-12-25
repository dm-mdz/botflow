import type { VendorId } from '../gen/vendors.gen';
import { t } from './i18n/index.svelte';
import { catalogStore, type HarnessDiagItem } from '../stores/catalog.svelte';
import { clusterStore } from '../stores/cluster.svelte';
import { presenceStore, type BotPresenceState } from '../stores/presence.svelte';
import { streamStore } from '../stores/stream.svelte';
import { tasksStore } from '../stores/tasks.svelte';
import type { BotItem } from '../stores/workspace.svelte';
import type { BotAvatarStatus, BotStatusDisplay } from '../view/common/bot-poke-lines';

export type { BotAvatarStatus, BotStatusDisplay };

export interface BotStatusExtraParts {
  waitKind?: string;
  errorSummary?: string;
}

function resolveWaitingTitle(waitKind?: string): string {
  switch ((waitKind ?? '').trim().toLowerCase()) {
    case 'approval':
      return t('待审批');
    case 'decision':
      return t('待拍板');
    case 'question':
    case 'elicitation':
    case 'ask_question':
      return t('待回答');
    case 'credential':
    case 'secure_input':
    case 'secure_store':
      return t('待录凭据');
    case 'takeover':
      return t('待接管');
    default:
      return t('等待用户');
  }
}

export function resolveUnifiedTurnPhaseLabel(
  phase?: string,
  hasRunningTool = false,
  hasContent = false,
): string {
  const ph = (phase ?? '').trim().toLowerCase();
  if (hasRunningTool || ph === 'tool_calling') return '调用工具';
  if (ph === 'cancelling') return '取消中';
  if (
    ph === 'thinking' ||
    ph === 'working_silent' ||
    ph === 'sending' ||
    ph === 'connecting' ||
    ph === 'waking' ||
    ph === 'session' ||
    ph === 'configuring' ||
    ph === 'ready'
  ) {
    return '思考中';
  }
  if (ph === 'streaming') return '生成中';
  return hasContent ? '生成中' : '思考中';
}

export function findActiveStreamForBot(botId: number): { phase?: string; optimistic?: boolean } | null {
  const coarsePhase = streamStore.activeBotPhase[botId];
  if (!coarsePhase) return null;
  if (coarsePhase === 'TOOL_CALLING') return { phase: 'tool_calling', optimistic: false };
  return { phase: coarsePhase === 'THINKING' ? 'thinking' : 'streaming', optimistic: false };
}

export interface EffectiveBotHarnessDiag {
  remoteOffline: boolean;
  diag: HarnessDiagItem | undefined;
  hasProbed: boolean;
}

const LIVE_PEER_FRESH_MS = 120_000;

function hasFreshLivePeerOnExecHost(execId: string): boolean {
  const now = Date.now();
  for (const entry of Object.values(presenceStore.byBot)) {
    if (!entry || entry.execDeviceId !== execId) continue;
    const activeState =
      entry.state === 'QUEUED' ||
      entry.state === 'STARTING' ||
      entry.state === 'THINKING' ||
      entry.state === 'TOOL_CALLING' ||
      entry.state === 'STREAMING' ||
      entry.state === 'CANCELLING' ||
      entry.state === 'WAITING_USER';
    if (!activeState) continue;
    const hasLiveStream = Boolean(streamStore.activeBotPhase[entry.botId]);
    const hasLiveLease = entry.leaseExpireMs > now;
    const hasRecentTurn =
      Boolean(entry.turnStartedLocalMs) && now - (entry.turnStartedLocalMs ?? 0) < LIVE_PEER_FRESH_MS;
    if (hasLiveStream || hasLiveLease || hasRecentTurn) return true;
  }
  return false;
}

/**
 * P1-FE-2 / BF-682: Resolves harness availability against the bot's execution node instead of blindly
 * reading local catalogStore.harnessDiag when execDeviceId targets a remote cluster node, with
 * freshness-guarded + authoritative-offline-vetoed same-host live counter-proof.
 */
export function resolveEffectiveHarnessDiagForBot(
  vendor: string | undefined,
  execDeviceId: string | undefined,
): EffectiveBotHarnessDiag {
  const execId = (execDeviceId ?? '').trim();
  const localId = (clusterStore.status.localDeviceId ?? '').trim();
  const matchedNode = execId ? clusterStore.nodes.find((n) => n.deviceId === execId) : undefined;
  const isRemoteExec = Boolean(
    execId &&
      execId !== 'local' &&
      execId !== 'dev_local' &&
      execId !== localId &&
      !matchedNode?.isLocal,
  );
  if (!isRemoteExec) {
    return {
      remoteOffline: false,
      diag: vendor ? catalogStore.harnessDiag[vendor] : undefined,
      hasProbed: catalogStore.lastRefreshedAt > 0,
    };
  }
  if (matchedNode && !matchedNode.online) {
    const livePeerCounterProof =
      !clusterStore.isAuthoritativelyOffline(execId) && hasFreshLivePeerOnExecHost(execId);
    if (!livePeerCounterProof) {
      return { remoteOffline: true, diag: undefined, hasProbed: true };
    }
  }
  const caps = matchedNode?.harnessCaps ?? {};
  const capKeys = Object.keys(caps);
  if (capKeys.length > 0 && vendor) {
    const remoteCap = caps[vendor as VendorId];
    if (!remoteCap || !remoteCap.enabled) {
      return {
        remoteOffline: false,
        diag: { vendor: vendor as VendorId, ready: false, installed: false, status: 'missing' } as HarnessDiagItem,
        hasProbed: true,
      };
    }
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
  return stream.optimistic ||
    ph === 'sending' ||
    ph === 'thinking' ||
    ph === 'working_silent' ||
    ph === 'connecting' ||
    ph === 'waking' ||
    ph === 'session' ||
    ph === 'configuring' ||
    ph === 'ready'
    ? 'THINKING'
    : 'STREAMING';
}

/**
 * BF-520 / BF-643-N5 / P1-B / BF-674 S7: Single-authority mapping from backend presenceStore fused with
 * O(1) active streamStore phase so IDLE and STREAMING align cleanly with THINKING/TOOL_CALLING/STREAMING.
 */
export function resolveBotStatusDisplay(bot: BotItem): BotStatusDisplay {
  const p = presenceStore.get(bot.id);
  const paused = tasksStore.isScopePaused('bot', bot.id);
  const effHarness = resolveEffectiveHarnessDiagForBot(bot.vendor, bot.execDeviceId);
  let effectiveState: BotPresenceState = p.state;
  if (!paused && effectiveState === 'IDLE') {
    const activeStream = findActiveStreamForBot(bot.id);
    if (activeStream) {
      effectiveState = resolveActiveStreamPresenceState(activeStream);
    } else if (effHarness.remoteOffline) {
      effectiveState = 'OFFLINE';
    }
  } else if (!paused && effectiveState === 'STREAMING') {
    // BF-496/BF-520: Never downgrade STREAMING ('busy') to THINKING ('thinking'); only refine to TOOL_CALLING ('busy').
    const activeStream = findActiveStreamForBot(bot.id);
    if (activeStream && resolveActiveStreamPresenceState(activeStream) === 'TOOL_CALLING') {
      effectiveState = 'TOOL_CALLING';
    }
  }
  return resolveBotStatusFromParts(effectiveState, paused, effHarness.diag, effHarness.hasProbed, {
    waitKind: p.waitKind,
    errorSummary: p.errorSummary,
  });
}

export function resolveBotStatusFromParts(
  state: BotPresenceState | 'WAITING_APPROVAL' | null | undefined,
  paused: boolean,
  diag: HarnessDiagItem | undefined,
  hasProbedCatalog: boolean,
  extra?: BotStatusExtraParts,
): BotStatusDisplay {
  if (paused || state === 'PAUSED') {
    return { status: 'paused', title: t('已暂停') };
  }
  if (state === 'ERROR') {
    const summary = extra?.errorSummary?.trim();
    return { status: 'error', title: summary ? `${t('异常')}：${summary}` : t('异常') };
  }
  if (state === 'OFFLINE') {
    return { status: 'offline', title: t('离线') };
  }
  if (state === 'WAITING_USER' || state === 'WAITING_APPROVAL') {
    return {
      status: 'waiting',
      title: resolveWaitingTitle(state === 'WAITING_APPROVAL' ? 'approval' : extra?.waitKind),
    };
  }
  if (state === 'QUEUED') {
    return { status: 'thinking', title: t('已排队') };
  }
  if (state === 'STARTING') {
    return { status: 'thinking', title: t('启动中') };
  }
  if (state === 'THINKING') {
    return { status: 'thinking', title: t('思考中') };
  }
  if (state === 'TOOL_CALLING') {
    return { status: 'busy', title: t('调用工具中') };
  }
  if (state === 'CANCELLING') {
    return { status: 'busy', title: t('取消中') };
  }
  if (state === 'STREAMING') {
    return { status: 'busy', title: t('忙碌') };
  }
  if (diag) {
    if (diag.ready) {
      return { status: 'idle', title: t('就绪在线') };
    }
    if (diag.status === 'unauthenticated' || diag.unauthenticated) {
      return { status: 'unauthenticated', title: t('未登录（请在设置中完成认证）') };
    }
    return { status: 'uninstalled', title: t('未安装 CLI') };
  }
  return {
    status: 'probing',
    title: hasProbedCatalog ? t('未安装 CLI') : t('正在检测 CLI 状态…'),
  };
}

export function isBotBusy(bot: BotItem): boolean {
  const st = resolveBotStatusDisplay(bot).status;
  return st === 'busy' || st === 'thinking';
}

export function botStatusLabel(status: BotAvatarStatus): string {
  switch (status) {
    case 'busy':
      return t('进行中');
    case 'thinking':
      return t('思考中');
    case 'waiting':
      return t('待确认');
    case 'error':
      return t('异常');
    case 'paused':
      return t('已暂停');
    case 'unauthenticated':
      return t('未登录');
    case 'uninstalled':
      return t('未安装');
    case 'probing':
      return t('检测中');
    case 'offline':
      return t('离线');
    default:
      return t('空闲');
  }
}
