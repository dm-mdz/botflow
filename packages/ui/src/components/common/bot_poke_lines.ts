import type { HarnessDiagItem } from '../../bindings/catalog.svelte';
import { presenceStore, type BotPresenceState } from '../../bindings/presence.svelte';
import type { BotItem } from '../../bindings/workspace.svelte';
import {
  findActiveStreamForBot,
  resolveActiveStreamPresenceState,
  resolveBotStatusDisplay,
  resolveBotStatusFromParts,
  type BotStatusExtraParts,
} from '../../lib/bot_status';

export type BotAvatarStatus =
  | 'online'
  | 'idle'
  | 'busy'
  | 'thinking'
  | 'waiting'
  | 'done'
  | 'error'
  | 'offline'
  | 'paused'
  | 'uninstalled'
  | 'unauthenticated'
  | 'probing';

export interface BotStatusDisplay {
  status: BotAvatarStatus;
  title: string;
}

const IDLE_LINES: readonly string[] = [
  '随时待命，有什么新任务要安排？',
  '点上方「电脑」可查看我的终端与算力设备～',
  '所有进度都在下方任务计划里清清楚楚！',
];

const POKE_LINES: Record<string, readonly string[]> = {
  busy: ['敲代码中，进度已同步到下方看板～', '正在全力推进当前任务，稍等片刻！'],
  thinking: ['正在整理上下文与方案思路…', '马上就好，正在生成回复～'],
  waiting: ['有待确认事项等你拍板哦！', '点一下确认后我就继续推进～'],
  error: ['刚才遇到一点异常，点下方电脑看详情吧', '需要你帮忙看下报错日志～'],
  offline: ['当前运行电脑已离线，恢复连接后自动在线。', '设备离线中，请检查主电脑或集群连接状态。'],
  paused: ['已暂停任务派发，点「恢复」就能继续干活。', '当前处于已暂停状态，点「恢复」立即继续。'],
  uninstalled: ['还没检测到本地 CLI，去设置 → 模型与账号查看安装状态吧。'],
  unauthenticated: ['CLI 已安装但尚未登录，去设置 → 模型与账号完成登录即可开工！'],
  probing: ['正在探测本地 CLI 可用状态，请稍候…'],
  done: ['任务顺利交付啦，去看看成果吧！', '这轮已经搞定，随时接下一单～'],
  idle: IDLE_LINES,
};

const COMBO_POKE_LINES: readonly string[] = [
  '呀～连续摸头三下，干劲直接拉满！',
  '哈哈被你戳笑啦，这就全力加速！',
  '三连击充能完成，灵感爆棚中～',
];

export function pickBotPokeLine(status: BotAvatarStatus | 'paused' | null, seq: number): string {
  const key = status ?? 'idle';
  const pool = POKE_LINES[key] ?? IDLE_LINES;
  return pool[seq % pool.length] ?? '随时待命！';
}

export function pickBotComboPokeLine(seq: number): string {
  return COMBO_POKE_LINES[seq % COMBO_POKE_LINES.length] ?? COMBO_POKE_LINES[0]!;
}

export function resolveBotAvatarStatus(
  state: BotPresenceState | null | undefined,
  paused: boolean,
  diag: HarnessDiagItem | undefined,
  hasProbedCatalog: boolean,
  extra?: BotStatusExtraParts,
): BotStatusDisplay {
  return resolveBotStatusFromParts(state, paused, diag, hasProbedCatalog, extra);
}

export function resolveBotLiveStatus(
  botId: string | number | undefined,
  baseStatus: BotAvatarStatus | null,
): BotAvatarStatus | null {
  if (!baseStatus) return null;
  const numId = typeof botId === 'number' ? botId : botId ? Number(botId) : 0;
  if (
    !numId ||
    baseStatus === 'offline' ||
    baseStatus === 'error' ||
    baseStatus === 'busy' ||
    baseStatus === 'thinking' ||
    baseStatus === 'waiting' ||
    baseStatus === 'paused' ||
    baseStatus === 'uninstalled' ||
    baseStatus === 'unauthenticated' ||
    baseStatus === 'probing'
  ) {
    return baseStatus;
  }
  const p = presenceStore.get(numId);
  let effectiveState: BotPresenceState = p.state;
  if (effectiveState === 'IDLE') {
    const activeStream = findActiveStreamForBot(numId);
    if (!activeStream) return baseStatus;
    effectiveState = resolveActiveStreamPresenceState(activeStream);
  }
  return resolveBotStatusFromParts(effectiveState, false, undefined, false, {
    waitKind: p.waitKind,
    errorSummary: p.errorSummary,
  }).status;
}

export function resolveBotHeroStatus(bot: BotItem | null): BotAvatarStatus | null {
  if (!bot) return null;
  return resolveBotStatusDisplay(bot).status;
}
