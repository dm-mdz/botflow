import { rpcClient } from '../rpc/client';
import { hostBridge, type BrowserTabInfo, type BrowserViewEventPayload } from '../rpc/host_bridge';
import { pushRouter, TOPICS } from '../rpc/push_router';
import { normalizeBrowserAclRules, type BrowserAclRule, type RawBrowserAclRow } from '@botflow/core/state/settings';
import type { VaultMetaItem } from './vault.svelte';

export interface BrowserTakeoverState {
  active: boolean; todoId?: string; reason?: string; url?: string; tabId?: string; takeoverCount?: number; wokeBotId?: number;
}

export interface BrowserTakeoverResolveResult {
  ok: boolean; todoId: string; projId: number; action: 'hand_back';
  takeoverActive: boolean; takeoverCount: number; wokeBotId: number;
}

const trimStr = (v: unknown): string => (typeof v === 'string' ? v.trim() : '');
const normalizeTodoId = (raw: unknown): string =>
  typeof raw === 'string' ? raw.trim() : typeof raw === 'number' && Number.isFinite(raw) && raw > 0 ? String(Math.trunc(raw)) : '';

export function extractUrlHostname(rawUrl: string): string {
  try {
    return new URL(rawUrl.trim()).hostname.toLowerCase();
  } catch {
    return '';
  }
}

/** Matches metadata-only Vault items to the active browser URL domain (zero plaintext secrets). */
export function matchVaultItemsForUrl(rawUrl: string, items: readonly VaultMetaItem[]): VaultMetaItem[] {
  const host = extractUrlHostname(rawUrl);
  if (!host) return [...items];
  const matched = items.filter((it) => {
    const scope = (it.scope || '').trim().toLowerCase();
    const sh = scope.includes('://') ? extractUrlHostname(scope) : scope.replace(/^\*\./, '');
    return Boolean(sh) && (host === sh || host.endsWith(`.${sh}`) || sh.endsWith(`.${host}`));
  });
  return matched.length > 0 ? matched : [...items];
}

class BrowserStore {
  tabsByProj = $state<Record<number, BrowserTabInfo[]>>({});
  activeTabByProj = $state<Record<number, string>>({});
  takeoverByProj = $state<Record<number, BrowserTakeoverState>>({});
  private subscribed = false;

  ensureSubscribed(): void {
    if (this.subscribed) return;
    this.subscribed = true;
    pushRouter.onTopic(TOPICS.TOPIC_TOOL_STATE, (p) => this.handleToolStatePush(p));
    pushRouter.onTopic(TOPICS.TOPIC_TODO, (p) => this.handleTodoPush(p));
  }

  handleToolStatePush(p: Record<string, unknown>): void {
    if (p.kind !== 'browser_takeover_state' && p.kind !== 'browser_takeover') return;
    const pid = Number(p.proj_id ?? p.projId ?? 0);
    if (!Number.isFinite(pid)) return;
    const todoId = normalizeTodoId(p.todo_id ?? p.todoId);
    const reason = trimStr(p.reason);
    const url = trimStr(p.url);
    const tabId = trimStr(p.tab_id);
    this.takeoverByProj = {
      ...this.takeoverByProj,
      [pid]: {
        active: p.kind === 'browser_takeover' ? p.active !== false : Boolean(p.active),
        ...(todoId ? { todoId } : {}), ...(reason ? { reason } : {}), ...(url ? { url } : {}), ...(tabId ? { tabId } : {}),
      },
    };
  }

  handleTodoPush(p: Record<string, unknown>): void {
    const kind = String(p.kind ?? p.todo_kind ?? '').toLowerCase();
    if (kind !== 'takeover' && kind !== 'browser_takeover') return;
    const pid = Number(p.proj_id ?? p.projId ?? 0);
    const todoId = normalizeTodoId(p.todo_id ?? p.todoId ?? p.id);
    const st = String(p.status ?? 'open').toLowerCase();
    this.takeoverByProj = {
      ...this.takeoverByProj,
      [pid]: {
        active: st === 'open' || st === 'pending',
        ...(todoId ? { todoId } : {}),
        ...(typeof p.title === 'string' ? { reason: p.title } : {}),
        ...(typeof p.url === 'string' ? { url: p.url } : {}),
      },
    };
  }

  getTabs(projId: number): BrowserTabInfo[] { return this.tabsByProj[projId] ?? []; }
  getActiveTabId(projId: number): string { return this.activeTabByProj[projId] ?? ''; }
  getTakeoverState(projId: number): BrowserTakeoverState { return this.takeoverByProj[projId] ?? { active: false }; }

  syncTabsFromEvent(ev: BrowserViewEventPayload): void {
    if (ev.kind !== 'tab_opened' && ev.kind !== 'tabs_changed') return;
    if (Array.isArray(ev.tabs)) this.tabsByProj = { ...this.tabsByProj, [ev.projId]: ev.tabs };
    if (typeof ev.activeTabId === 'string') this.activeTabByProj = { ...this.activeTabByProj, [ev.projId]: ev.activeTabId };
  }

  private async runTabOp(projId: number, op: 'list' | 'new' | 'switch' | 'close', arg?: string): Promise<BrowserTabInfo[]> {
    const res = await hostBridge.browserViewTabs?.(projId, op, arg);
    if (res?.ok) {
      this.tabsByProj = { ...this.tabsByProj, [projId]: res.tabs };
      this.activeTabByProj = { ...this.activeTabByProj, [projId]: res.activeTabId };
      return res.tabs;
    }
    return this.getTabs(projId);
  }

  refreshTabs(projId: number): Promise<BrowserTabInfo[]> { return this.runTabOp(projId, 'list'); }
  createTab(projId: number, url?: string): Promise<BrowserTabInfo[]> { return this.runTabOp(projId, 'new', url); }
  async switchTab(projId: number, tabId: string): Promise<void> { await this.runTabOp(projId, 'switch', tabId); }
  async closeTab(projId: number, tabId: string): Promise<void> { await this.runTabOp(projId, 'close', tabId); }

  async loadAcl(projId: number): Promise<BrowserAclRule[]> {
    let rules: BrowserAclRule[] = [];
    try {
      const pid = Number.isFinite(projId) && projId > 0 ? Math.trunc(projId) : 0;
      const res = await rpcClient.call<{ rules?: RawBrowserAclRow[]; items?: RawBrowserAclRow[] }>('tool.browser.acl.list', pid > 0 ? { proj_id: pid } : {});
      rules = normalizeBrowserAclRules(Array.isArray(res?.rules) ? res.rules : Array.isArray(res?.items) ? res.items : [], pid);
    } catch {
      rules = [];
    }
    void hostBridge.browserViewSetAcl(projId, rules).catch(() => undefined);
    return rules;
  }

  async sendCdp(projId: number, method: string, params: Record<string, unknown> = {}): Promise<Record<string, unknown> | null> {
    const tabId = this.getActiveTabId(projId);
    return (await rpcClient.call<Record<string, unknown>>('tool.browser.cdp', {
      proj_id: projId, ...(tabId ? { tab_id: tabId } : {}), method,
      ...(typeof params.url === 'string' ? { url: params.url } : {}), params,
    })) ?? null;
  }

  async setTakeoverLock(projId: number, active: boolean, origin: string): Promise<void> {
    this.takeoverByProj = { ...this.takeoverByProj, [projId]: { ...this.getTakeoverState(projId), active } };
    await rpcClient.call('tool.browser.lock', { proj_id: projId, lock_kind: 'takeover', active, origin });
  }

  /** BF-762 atomic handback via 5657 `tool.browser.takeover.resolve` (`action: 'hand_back'`). */
  async resolveTakeoverAtomic(
    projId: number,
    opts?: { todoId?: string | number; note?: string; origin?: string; isHuman?: boolean; actorBotId?: number },
  ): Promise<BrowserTakeoverResolveResult> {
    const cur = this.getTakeoverState(projId);
    const tabId = this.getActiveTabId(projId);
    const todoId = normalizeTodoId(opts?.todoId ?? cur.todoId);
    if (!todoId) throw new Error('缺少待办 todo_id，无法原子交回 AI');
    const raw = await rpcClient.call<Record<string, unknown>>('tool.browser.takeover.resolve', {
      proj_id: projId, todo_id: todoId, ...(tabId ? { tab_id: tabId } : {}),
      ...(opts?.origin ? { origin: opts.origin } : {}), ...(opts?.note ? { note: opts.note } : {}),
      is_human: typeof opts?.isHuman === 'boolean' ? opts.isHuman : true,
      ...(opts?.actorBotId ? { actor_bot_id: opts.actorBotId } : {}), action: 'hand_back',
    });
    const takeoverActive = Boolean(raw?.takeover_active ?? false);
    const takeoverCount = Math.max(0, Number(raw?.takeover_count ?? 0) || 0);
    const wokeBotId = Math.max(0, Number(raw?.woke_bot_id ?? 0) || 0);
    this.takeoverByProj = {
      ...this.takeoverByProj,
      [projId]: takeoverActive ? { ...cur, active: true, takeoverCount, wokeBotId } : { active: false, takeoverCount, wokeBotId },
    };
    return {
      ok: raw?.ok !== false, todoId: normalizeTodoId(raw?.todo_id) || todoId,
      projId: Number(raw?.proj_id ?? projId) || projId, action: 'hand_back', takeoverActive, takeoverCount, wokeBotId,
    };
  }

  async triggerAutofill(projId: number, refId: string, expectedOrigin: string, targetUrl: string): Promise<void> {
    const tabId = this.getActiveTabId(projId);
    await rpcClient.callSensitive('tool.browser.autofill', {
      proj_id: projId, ...(tabId ? { tab_id: tabId } : {}), ref_id: refId, expected_origin: expectedOrigin, target_url: targetUrl,
    });
  }

  reset(): void {
    this.tabsByProj = {};
    this.activeTabByProj = {};
    this.takeoverByProj = {};
  }
}

export const browserStore = new BrowserStore();
