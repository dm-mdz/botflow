import { vi } from 'vitest';
import type { RpcMethodName } from '@botflow/core/protocol';
import type { RpcTransportFn, RpcTransportRequest } from '../rpc/client';
import type { BfHostApi } from '../rpc/host_bridge';
import { workspaceStore, type BotItem, type ProjectItem } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';

let lastTimeoutDelayMs = 0;
let setTimeoutSpyInstalled = false;

function ensureTimeoutObserver(): void {
  if (setTimeoutSpyInstalled) return;
  const origSetTimeout = globalThis.setTimeout;
  vi.spyOn(globalThis, 'setTimeout').mockImplementation(((
    fn: TimerHandler,
    delay?: number,
    ...args: unknown[]
  ) => {
    if (typeof delay === 'number' && delay > 0) {
      lastTimeoutDelayMs = delay;
    }
    return origSetTimeout(fn as (...a: unknown[]) => void, delay, ...args);
  }) as unknown as typeof globalThis.setTimeout);
  setTimeoutSpyInstalled = true;
}

export function mockHostBridge(mock: Partial<BfHostApi> | null): void {
  if (typeof window === 'undefined') return;
  if (mock === null) {
    delete window.bfHost;
  } else {
    window.bfHost = mock;
  }
}

export function mockRpcTransport(handler: RpcTransportFn | null): void {
  if (handler === null) {
    vi.unstubAllGlobals();
    return;
  }
  ensureTimeoutObserver();
  const decoder = new TextDecoder();
  vi.stubGlobal(
    'fetch',
    vi.fn(async (input: RequestInfo | URL, init?: RequestInit) => {
      const url =
        typeof input === 'string'
          ? input
          : input instanceof URL
            ? input.toString()
            : input.url;
      const headers: Record<string, string> = {};
      if (init?.headers && !(init.headers instanceof Headers) && !Array.isArray(init.headers)) {
        for (const [k, v] of Object.entries(init.headers)) {
          headers[k] = String(v);
        }
      }
      const bodyBytes =
        init?.body instanceof Uint8Array
          ? init.body
          : typeof init?.body === 'string'
            ? new TextEncoder().encode(init.body)
            : new Uint8Array();

      let method = '' as RpcMethodName;
      let linkId = 0;
      if (bodyBytes.byteLength > 0) {
        try {
          const parsed = JSON.parse(decoder.decode(bodyBytes)) as {
            method?: RpcMethodName;
            linkId?: number;
          };
          method = (parsed.method ?? '') as RpcMethodName;
          linkId = Number(parsed.linkId ?? 0);
        } catch {
          // Non-JSON payload
        }
      }
      const frameFlags = Number(headers['X-BF-Frame-Flags'] ?? 0) || 0;
      const req: RpcTransportRequest = {
        url,
        method,
        linkId,
        frameFlags,
        headers,
        bodyBytes,
        timeoutMs: lastTimeoutDelayMs,
        signal: init?.signal ?? undefined,
      };
      const resp = await handler(req);
      return {
        ok: true,
        status: 200,
        json: async () => resp,
      } as unknown as Response;
    })
  );
}

export interface SeedWorkspaceOptions {
  projects?: ProjectItem[];
  bots?: BotItem[];
  rpcHandler?: RpcTransportFn | null;
}

export function seedDefaultWorkspace(opts: SeedWorkspaceOptions = {}): {
  projects: ProjectItem[];
  bots: BotItem[];
} {
  const projects: ProjectItem[] = opts.projects ?? [
    normalizeProject({
      id: 1,
      name: 'Alpha',
      work_dir: '/tmp/alpha',
      manager_bot_id: 101,
      sort_order: 0,
    }),
    normalizeProject({
      id: 2,
      name: 'Beta',
      work_dir: '/tmp/beta',
      manager_bot_id: 201,
      sort_order: 1,
    }),
  ];
  const bots: BotItem[] = opts.bots ?? [
    normalizeBot({
      id: 101,
      proj_id: 1,
      name: 'Alpha Lead',
      role: '管理',
      vendor: 'claude',
      model: 'claude-sonnet-4-6',
      perm_mode: 'default',
      is_manager: true,
      sort_order: 0,
    }),
    normalizeBot({
      id: 201,
      proj_id: 2,
      name: 'Beta Lead',
      role: '管理',
      vendor: 'codex',
      model: 'gpt-5.4',
      perm_mode: 'default',
      is_manager: true,
      sort_order: 0,
    }),
  ];
  workspaceStore.projects = projects;
  workspaceStore.bots = bots;
  if (opts.rpcHandler !== undefined) {
    mockRpcTransport(opts.rpcHandler);
  }
  return { projects, bots };
}

export function resetTestHarness(): void {
  mockHostBridge(null);
  vi.unstubAllGlobals();
  vi.restoreAllMocks();
  setTimeoutSpyInstalled = false;
  lastTimeoutDelayMs = 0;
}
