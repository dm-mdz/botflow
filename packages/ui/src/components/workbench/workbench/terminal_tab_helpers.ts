/**
 * Target-device resolution and history-fetch helpers for TerminalTab.svelte.
 */
import { callWorkbenchRpc } from '../../../bindings/actions/workbench_rpc_actions';
import { clusterStore } from '../../../bindings/cluster.svelte';
import { routerStore } from '../../../bindings/router.svelte';
import { workspaceStore } from '../../../bindings/workspace.svelte';
import type { MountedTerminal } from './term_xterm';

export function resolveTerminalTargetDevice(targetDeviceId: string, controlOnly: boolean, projId: number | null): string {
  const explicit = (targetDeviceId ?? '').trim();
  if (!controlOnly) return explicit;
  if (explicit && explicit !== 'dev_local') return explicit;
  const desktopNodes = clusterStore.getDesktopComputeNodes();
  const activeBot = routerStore.selectedBotId > 0
    ? workspaceStore.getBot(routerStore.selectedBotId)
    : projId ? workspaceStore.botsByProject(projId)[0] : undefined;
  const botExecId = (activeBot?.execDeviceId ?? '').trim();
  if (botExecId && botExecId !== 'dev_local') {
    const matched = desktopNodes.find((n) => n.deviceId === botExecId);
    if (!matched || matched.online) return botExecId;
  }
  return desktopNodes.find((n) => n.online && n.deviceId && n.deviceId !== 'dev_local')?.deviceId ?? '';
}
export function resolveTerminalHostLabel(resolvedTargetDeviceId: string, controlOnly: boolean): string {
  if (!resolvedTargetDeviceId) return controlOnly ? '无在线执行电脑' : '本机';
  const node = clusterStore.nodes.find((n) => n.deviceId === resolvedTargetDeviceId);
  return node ? (node.isLocal && !controlOnly ? '本机' : node.name) : resolvedTargetDeviceId;
}

export interface TerminalWriteQueue {
  enqueue: (termId: number, data: string) => void;
  disposeTerm: (termId: number) => void;
  disposeAll: () => void;
  isBusy: (termId: number) => boolean;
}
interface TermWriteSlot {
  pending: string;
  inFlight: boolean;
  timer: ReturnType<typeof setTimeout> | null;
  disposed: boolean;
}
const IMMEDIATE_FLUSH_RE = /[\r\n\x03\x04\x1b]/;
export function createTerminalWriteQueue(
  sendWrite: (termId: number, data: string) => Promise<unknown>,
  opts?: { batchDelayMs?: number },
): TerminalWriteQueue {
  const batchDelayMs = Math.max(0, opts?.batchDelayMs ?? 8);
  const slots = new Map<number, TermWriteSlot>();
  const clearTimer = (slot: TermWriteSlot): void => {
    if (slot.timer === null) return;
    clearTimeout(slot.timer);
    slot.timer = null;
  };
  function flush(termId: number, slot: TermWriteSlot): void {
    clearTimer(slot);
    if (slot.disposed || slot.inFlight || !slot.pending) return;
    const chunk = slot.pending;
    slot.pending = '';
    slot.inFlight = true;
    let req: Promise<unknown>;
    try { req = Promise.resolve(sendWrite(termId, chunk)); } catch { req = Promise.resolve(); }
    void req.catch(() => undefined).finally(() => {
      slot.inFlight = false;
      if (!slot.disposed && slot.pending.length > 0) flush(termId, slot);
    });
  }
  const disposeTerm = (termId: number): void => {
    const slot = slots.get(termId);
    if (!slot) return;
    slot.disposed = true;
    slot.pending = '';
    clearTimer(slot);
    slots.delete(termId);
  };
  return {
    enqueue(termId: number, data: string): void {
      if (!termId || !data) return;
      let slot = slots.get(termId);
      if (!slot || slot.disposed) {
        slot = { pending: '', inFlight: false, timer: null, disposed: false };
        slots.set(termId, slot);
      }
      slot.pending += data;
      if (slot.inFlight) return;
      if (batchDelayMs === 0 || IMMEDIATE_FLUSH_RE.test(data)) return flush(termId, slot);
      if (slot.timer === null) slot.timer = setTimeout(() => flush(termId, slot!), batchDelayMs);
    },
    disposeTerm,
    disposeAll: () => { for (const id of Array.from(slots.keys())) disposeTerm(id); },
    isBusy: (termId: number) => Boolean(slots.get(termId)?.inFlight || slots.get(termId)?.pending.length),
  };
}
export function extractTerminalPushChunk(payload: Record<string, unknown>): string | null {
  for (const key of ['data', 'chunk', 'output', 'stdout'] as const) {
    const val = payload[key];
    if (typeof val === 'string' && val.length > 0) return val;
  }
  return null;
}
export async function fetchTerminalHistoryToXterm(tid: number, target: MountedTerminal, isStale?: () => boolean): Promise<void> {
  try {
    const res = await callWorkbenchRpc<{
      raw?: string; raw_ring?: string; data?: string; output?: string; stdout?: string; chunks?: string[];
    }>('tool.term.history', { term_id: tid, since_offset: 0 });
    if (isStale?.()) return;
    const text =
      (typeof res.raw_ring === 'string' && res.raw_ring) ||
      (typeof res.raw === 'string' && res.raw) ||
      (typeof res.data === 'string' && res.data) ||
      (typeof res.output === 'string' && res.output) ||
      (typeof res.stdout === 'string' && res.stdout) ||
      (Array.isArray(res.chunks) ? res.chunks.join('') : '');
    if (text) target.xterm.write(text);
  } catch (err) { void err; }
}
