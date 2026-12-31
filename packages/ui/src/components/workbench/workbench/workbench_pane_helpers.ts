import { isControlOnlyHost } from '../../../app/host_platform_adapter';
import { chatStore } from '../../../bindings/chat.svelte';
import { clusterStore } from '../../../bindings/cluster.svelte';
import { routerStore, type WorkbenchTab } from '../../../bindings/router.svelte';
import { workspaceStore, type BotItem } from '../../../bindings/workspace.svelte';
import { openOrCreateBotConv } from '../../../app/app_actions';
import type { IconName } from '../../common';

export type ComputerTool = 'terminal' | 'browser' | 'diff' | 'devices';
export type DrawerSection = 'dynamic' | 'library' | 'computer' | 'vault' | 'preview';
export type ComputerView = 'home' | 'remote' | ComputerTool;

export const WORKBENCH_MIN_WIDTH = 280;
export const WORKBENCH_MAX_WIDTH = 720;

export const COMPUTER_TOOLS: ReadonlyArray<{ id: ComputerTool; label: string; icon: IconName }> = [
  { id: 'terminal', label: '终端', icon: 'terminal' },
  { id: 'browser', label: '浏览器', icon: 'globe' },
  { id: 'diff', label: '改动审查', icon: 'git-diff' },
  { id: 'devices', label: '设备', icon: 'server' },
];

export const DRAWER_PILLS: ReadonlyArray<{
  id: 'dynamic' | 'library' | 'computer' | 'vault';
  label: string;
}> = [
  { id: 'dynamic', label: '动态' },
  { id: 'library', label: '资料库' },
  { id: 'computer', label: '电脑' },
  { id: 'vault', label: '密码保险箱' },
];

export function isComputerToolTab(tab: WorkbenchTab): tab is Exclude<ComputerView, 'home'> {
  return (
    tab === 'terminal' ||
    tab === 'browser' ||
    tab === 'diff' ||
    tab === 'devices' ||
    tab === 'remote'
  );
}

export function resolveDefaultRemoteDeviceId(
  explicitId?: string | null,
  controlOnly = isControlOnlyHost(),
): string {
  const trimmed = typeof explicitId === 'string' ? explicitId.trim() : '';
  if (trimmed) return trimmed;
  const eligible = clusterStore.nodes.filter(
    (n) => Boolean(n.deviceId) && n.botCap !== 'control_only' && (controlOnly || !n.isLocal),
  );
  const remoteOnline = eligible.find((n) => n.online);
  if (remoteOnline?.deviceId) return remoteOnline.deviceId;
  if (eligible[0]?.deviceId) return eligible[0].deviceId;
  return '';
}

export function resolveInitialSection(tab: WorkbenchTab): DrawerSection {
  if (tab === 'preview') return 'preview';
  if (tab === 'library') return 'library';
  if (tab === 'computer' || isComputerToolTab(tab)) return 'computer';
  return 'dynamic';
}

export function resolveInitialComputerView(tab: WorkbenchTab): ComputerView {
  return isComputerToolTab(tab) ? tab : 'home';
}

export function clampWorkbenchWidth(next: number): number {
  return Math.min(WORKBENCH_MAX_WIDTH, Math.max(WORKBENCH_MIN_WIDTH, Math.round(next)));
}

export function attachWorkbenchResize(
  ev: PointerEvent,
  startWidth: number,
  onResize: (w: number) => void,
  onDone: () => void,
): () => void {
  ev.preventDefault();
  if (typeof window === 'undefined') {
    onDone();
    return () => undefined;
  }
  const startX = ev.clientX;
  const onMove = (m: PointerEvent): void =>
    onResize(clampWorkbenchWidth(startWidth + (startX - m.clientX)));
  const cleanup = (): void => {
    window.removeEventListener('pointermove', onMove);
    window.removeEventListener('pointerup', onUp);
    window.removeEventListener('pointercancel', onUp);
  };
  const onUp = (): void => {
    cleanup();
    onDone();
  };
  window.addEventListener('pointermove', onMove);
  window.addEventListener('pointerup', onUp);
  window.addEventListener('pointercancel', onUp);
  return cleanup;
}

export async function openWorkbenchBotChat(
  bot: BotItem | null,
  fallbackProjId: number | null,
): Promise<void> {
  if (!bot) return;
  const targetProjId = bot.projId || fallbackProjId || 0;
  if (targetProjId <= 0) return;
  routerStore.projId = targetProjId;
  routerStore.selectedBotId = bot.id;
  routerStore.homeScopeAll = false;
  const convId = await openOrCreateBotConv(targetProjId, bot);
  routerStore.convId = convId;
  routerStore.navigate('chat');
  void chatStore.loadHistory(convId).catch(() => undefined);
}

export function resolveWorkbenchBot(
  explicitBot: BotItem | null | undefined,
  projId: number | null,
): BotItem | null {
  if (explicitBot) return explicitBot;
  if (routerStore.selectedBotId > 0) {
    const picked = workspaceStore.getBot(routerStore.selectedBotId);
    if (picked && (!projId || picked.projId === projId)) return picked;
  }
  if (routerStore.convId > 0) {
    const conv = chatStore.getConversation(routerStore.convId);
    if (conv && !conv.isGroup && conv.memberBotIds.length > 0) {
      const dmBot = workspaceStore.getBot(conv.memberBotIds[0]!);
      if (dmBot) return dmBot;
    }
  }
  if (projId && projId > 0) {
    return workspaceStore.botsByProject(projId)[0] ?? null;
  }
  return workspaceStore.bots[0] ?? null;
}
