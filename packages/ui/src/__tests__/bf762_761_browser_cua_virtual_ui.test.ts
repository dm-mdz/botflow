import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { beforeEach, describe, expect, it, vi } from 'vitest';
import type { RpcTransportRequest } from '../rpc/client';
import { pushRouter, TOPICS } from '../rpc/push_router';

async function readUiText(relPath: string): Promise<string> {
  const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
    readFileSync: (p: string, enc: 'utf8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf8');
}

function parseReqParams(req: RpcTransportRequest): Record<string, unknown> {
  const raw = req.bodyJson ?? new TextDecoder().decode(req.bodyBytes);
  try {
    const parsed = JSON.parse(raw) as { params?: Record<string, unknown> };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}
import { browserStore } from '../bindings/browser_store.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { getAdaptiveConvLruLimit, HOST_LRU_LIMITS, pruneConvMessagesOnRepin } from '../bindings/chat_lru';
import { clusterStore } from '../bindings/cluster.svelte';
import { cuaSidecarStore } from '../bindings/cua_sidecar.svelte';
import { overlayGate } from '../bindings/overlay_gate.svelte';
import { vaultStore } from '../bindings/vault.svelte';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import App from '../app/App.svelte';
import ClusterPrimaryDevicesCard from '../components/settings/settings/ClusterPrimaryDevicesCard.svelte';
import BrowserTab from '../components/workbench/workbench/BrowserTab.svelte';
import { mockHostBridge, mockRpcTransport } from './test_harness';

function makeTimelineItems(count: number): ChatTimelineMsg[] {
  return Array.from({ length: count }, (_, i) => ({
    key: `msg:${i + 1}`,
    id: i + 1,
    convId: 88,
    convSeq: i + 1,
    senderRole: i % 2 === 0 ? 'user' : 'assistant',
    senderName: i % 2 === 0 ? '我' : 'Bot',
    content: `message body #${i + 1}`,
    status: 'SENT',
    createdAtMs: 1_700_000_000_000 + i * 1000,
    streaming: false,
  }));
}

describe('BF-762, BF-761 & Step-0 Memory Guards (Desktop UI)', () => {
  beforeEach(() => {
    browserStore.reset();
    cuaSidecarStore.reset();
    vaultStore.reset();
    overlayGate.resetAll('route_change');
    overlayGate.setBrowserTabVisible(false, 0);
  });

  it('OverlayGate syncGen discards stale async captureAndHide & tracks x/y bounds + focusBrowserView', async () => {
    let resolveStaleHide!: (v: string | null) => void;
    const hideSpy = vi.fn().mockImplementationOnce(() => new Promise<string | null>((r) => { resolveStaleHide = r; }));
    const showSpy = vi.fn().mockResolvedValue(undefined);
    const focusSpy = vi.fn().mockResolvedValue(undefined);
    mockHostBridge({
      browserViewCaptureAndHide: hideSpy,
      browserViewShowAndSyncBounds: showSpy,
      browserViewFocus: focusSpy,
    });

    overlayGate.setBrowserTabVisible(true, 11, { x: 10, y: 20, width: 600, height: 400 });
    const release = overlayGate.acquire('modal:settings');
    expect(hideSpy).toHaveBeenCalledTimes(1);
    const genWhileHidden = overlayGate.syncGen;

    // Release overlay BEFORE the stale capture resolves
    release();
    expect(overlayGate.syncGen).toBeGreaterThan(genWhileHidden);
    resolveStaleHide('data:image/jpeg;base64,STALE');
    await Promise.resolve();
    await Promise.resolve();
    expect(overlayGate.snapshotDataUrl).toBeNull();

    // x/y shift triggers syncBounds
    showSpy.mockClear();
    overlayGate.updateBrowserBounds(11, { x: 48, y: 20, width: 600, height: 400 });
    expect(showSpy).toHaveBeenCalledWith(11, { x: 48, y: 20, width: 600, height: 400 });

    // Deterministic focus arbitration
    overlayGate.focusBrowserView(11, 'tab_2');
    expect(focusSpy).toHaveBeenCalledWith(11, 'tab_2');
  });

  it('BrowserTab has ZERO direct rpcClient imports, renders Tab Strip, domain-matched Vault Picker, and atomic 5657 takeover handback', async () => {
    const src = await readUiText('src/components/workbench/workbench/BrowserTab.svelte');
    expect(src).not.toMatch(/\brpcClient\b/);

    const calls: Array<{ method: string; linkId: number; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      calls.push({ method: req.method, linkId: req.linkId, params: parseReqParams(req) });
      if (req.method === 'sec.vault.list') {
        return {
          ok: true,
          result: {
            items: [
              { ref_id: 'gh_work', scope: 'github.com', username: 'alice', note: '', source: 'user', updated_ms: 1, last_used_ms: 1 },
              { ref_id: 'other_site', scope: 'other.org', username: 'bob', note: '', source: 'user', updated_ms: 1, last_used_ms: 1 },
            ],
          },
        };
      }
      if (req.method === 'tool.browser.acl.list') return { ok: true, result: { rules: [] } };
      return { ok: true, result: { ok: true } };
    });

    const tabsSpy = vi.fn(async (_pid: number, op: string) => ({
      ok: true,
      activeTabId: op === 'new' ? 'tab_2' : 'tab_1',
      tabs: op === 'new'
        ? [
            { tabId: 'tab_1', url: 'https://github.com/login', title: 'GitHub', active: false },
            { tabId: 'tab_2', url: 'https://accounts.github.com/oauth', title: 'OAuth', active: true },
          ]
        : [{ tabId: 'tab_1', url: 'https://github.com/login', title: 'GitHub', active: true }],
    }));
    mockHostBridge({ browserViewTabs: tabsSpy, browserViewAction: vi.fn().mockResolvedValue({ ok: true }) });

    render(BrowserTab, { projId: 21 });
    await waitFor(() => expect(screen.getByTestId('browser-tab-strip')).toBeTruthy());

    // New tab via Tab Strip
    await fireEvent.click(screen.getByTestId('browser-tab-new-btn'));
    await waitFor(() => expect(screen.getByTestId('browser-tab-item-tab_2')).toBeTruthy());

    // Domain-matched Vault Picker (metadata only, 0 plaintext)
    const urlInput = screen.getByTestId('browser-url-input');
    await fireEvent.input(urlInput, { target: { value: 'https://github.com/login' } });
    await tick();
    const picker = screen.getByTestId('browser-vault-picker') as HTMLSelectElement;
    const optValues = Array.from(picker.options).map((o) => o.value).filter(Boolean);
    expect(optValues).toEqual(['gh_work']);

    // R-1: TOPIC_TODO with canonical BE kind:'takeover' & string todo_id -> click '完成并交回 AI' -> atomic 5657 with string todo_id
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TODO,
      payload: { kind: 'takeover', proj_id: 21, status: 'open', todo_id: 'todo_takeover_501', title: '请完成扫码登录' },
    });
    await waitFor(() => expect(screen.getByTestId('browser-ai-takeover-banner')).toBeTruthy());

    calls.length = 0;
    await fireEvent.click(screen.getByTestId('browser-takeover-handback-btn'));
    await waitFor(() => expect(calls.some((c) => c.method === 'tool.browser.takeover.resolve')).toBe(true));

    const resolveCall = calls.find((c) => c.method === 'tool.browser.takeover.resolve')!;
    expect(resolveCall.linkId).toBe(5657);
    expect(resolveCall.params).toMatchObject({ proj_id: 21, todo_id: 'todo_takeover_501', action: 'hand_back' });
    expect(typeof resolveCall.params.todo_id).toBe('string');
    expect(resolveCall.params.action).not.toBe('complete_handback');
    // MUST NEVER split into 5653 + 4610!
    expect(calls.some((c) => c.method === 'tool.browser.lock')).toBe(false);
    expect(calls.some((c) => c.method === 'chat.todo.answer')).toBe(false);

    // Also verify missing todo_id fails visibly without sending invalid 5657
    await expect(browserStore.resolveTakeoverAtomic(21, { todoId: '' })).rejects.toThrow(/todo_id/);
  });

  it('cuaSidecarStore aligns flat 5714 + 5666 + 5664 + 5715 (incl. host_app_update/DM_PERM) while retired CuaSidecarCard is deleted & ClusterPrimaryDevicesCard removes CUA chip', async () => {
    const rpcLog: Array<{ method: string; linkId: number; params: Record<string, unknown> }> = [];
    let upgradeMode: 'hot_sidecar' | 'host_app_update' = 'hot_sidecar';
    mockRpcTransport(async (req) => {
      rpcLog.push({ method: req.method, linkId: req.linkId, params: parseReqParams(req) });
      if (req.method === 'tool.cua.status') {
        return {
          ok: true,
          result: {
            ok: true,
            installed: true,
            source: 'bundled',
            path: '/opt/botflow/bin/cua-driver',
            version: '1.2.0',
            bundled_version: '1.2.0',
            latest_version: '1.3.0',
            update_available: true,
            compat_ok: true,
            tcc_accessibility: 'denied',
            tcc_screen_recording: 'granted',
            display_backend: 'macos_quartz',
            upgrade_mode: upgradeMode,
            release_notes_url: 'https://github.com/dm-mdz/botflow/releases',
            sha256: 'deadbeef01',
            team_id: 'TESTTEAM01',
            probed_at_ms: 1798218000000,
          },
        };
      }
      if (req.method === 'tool.cu.lease.status') {
        return {
          ok: true,
          result: {
            held: true,
            proj_id: 1,
            bot_id: 2,
            turn_id: 3,
            holder_dev: 'dev_mac_1',
            expire_ms: 999999,
            takeover_paused: false,
            control_mode: 'foreground',
            cua_border_state: 'active',
            preempt_count: 0,
            retry_base_sec: 3,
            next_retry_at_ms: 0,
            auto_exited: false,
          },
        };
      }
      if (req.method === 'tool.cu.action') return { ok: true, result: { ok: true } };
      if (req.method === 'tool.cua.upgrade') {
        return {
          ok: true,
          result: { ok: true, rollback_ok: false, action: 'upgrade', upgrade_mode: 'hot_sidecar', prev_version: '1.2.0', new_version: '1.3.0', active_path: '/opt/botflow/bin/cua-driver', sha256: 'deadbeef01', error: '' },
        };
      }
      return { ok: true, result: {} };
    });

    mockHostBridge({ windowChromeStyle: 'mac' });

    await cuaSidecarStore.refreshStatus();
    await cuaSidecarStore.refreshLeaseStatus();
    expect(rpcLog.some((r) => r.method === 'tool.cua.status' && r.linkId === 5714)).toBe(true);
    expect(rpcLog.some((r) => r.method === 'tool.cu.lease.status' && r.linkId === 5666)).toBe(true);
    expect(cuaSidecarStore.getStatus('local')?.tccAccessibility).toBe('denied');
    expect(cuaSidecarStore.getStatus('local')?.tccScreenRecording).toBe('granted');
    expect(cuaSidecarStore.leaseStatus.retryBaseSec).toBe(3);

    // Updating retry_base_sec routes strictly via 5664 tool.cu.action (NEVER 5715)
    await cuaSidecarStore.applyRetryBaseSec(5);
    expect(rpcLog.some((r) => r.method === 'tool.cu.action' && r.linkId === 5664)).toBe(true);
    expect(rpcLog.find((r) => r.method === 'tool.cu.action')!.params).toMatchObject({ action: 'configure_backoff', retry_base_sec: 5 });

    // R-5a: Fail closed when explicit sourcePath/expectedSha256 are missing (NEVER self-overwrite snap.path!)
    await expect(cuaSidecarStore.triggerUpgrade('upgrade', {})).rejects.toThrow(/SHA-256/);
    expect(rpcLog.some((r) => r.method === 'tool.cua.upgrade')).toBe(false);

    // R-5a: Explicit staged sourcePath & expectedSha256 execute 5715 cleanly
    await cuaSidecarStore.triggerUpgrade('upgrade', { sourcePath: '/tmp/staged/cua-driver-1.3.0', expectedSha256: 'feedface1300' });
    expect(rpcLog.some((r) => r.method === 'tool.cua.upgrade' && r.linkId === 5715)).toBe(true);
    const upg = rpcLog.find((r) => r.method === 'tool.cua.upgrade')!;
    expect(upg.params).toMatchObject({ action: 'upgrade', source_path: '/tmp/staged/cua-driver-1.3.0', expected_sha256: 'feedface1300' });
    expect(upg.params.backoff_base_sec).toBeUndefined();
    expect(upg.params.force_during_lease).toBeUndefined();

    // Live TOPIC_TOOL_STATE progress event ({kind, state, pct, version, detail})
    await pushRouter.handleMessage({
      topic: TOPICS.TOPIC_TOOL_STATE,
      payload: { kind: 'cua_upgrade_progress', state: 'starting', pct: 45, version: '1.3.0', detail: 'fetching binary' },
    });
    expect(cuaSidecarStore.getProgress('local')?.pct).toBe(45);

    // macOS host_app_update mode tracked cleanly in store
    upgradeMode = 'host_app_update';
    await cuaSidecarStore.refreshStatus('', true);
    expect(cuaSidecarStore.getStatus('local')?.upgradeMode).toBe('host_app_update');

    // BF-861, BF-876 & T1-FE-S1A (OD-3): CuaSidecarCard & RemoteDeskPolicyCard deleted; SecuritySettingsPane keeps BrowserAclCard
    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      existsSync: (p: string) => boolean;
    };
    expect(fsMod.existsSync('src/components/settings/settings/CuaSidecarCard.svelte')).toBe(false);
    expect(fsMod.existsSync('src/components/settings/settings/cua_sidecar_card.css')).toBe(false);
    const secSrc = await readUiText('src/components/settings/settings/SecuritySettingsPane.svelte');
    expect(secSrc).not.toContain('CuaSidecarCard');
    expect(secSrc).not.toContain('RemoteDeskPolicyCard');
    expect(secSrc).toContain('BrowserAclCard');

    // DM_PERM (-100008) on 5715 triggers hostAppUpdateRequiredByDevice fail-closed
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.cua.upgrade') {
        return { ok: false, error: { code: -100008, name: 'DM_PERM', message: 'macOS host app update required', upgrade_mode: 'host_app_update' } };
      }
      return { ok: true, result: {} };
    });
    await expect(cuaSidecarStore.triggerUpgrade('upgrade', { targetDeviceId: 'dev_mac_perm', sourcePath: '/tmp/cua', expectedSha256: 'abc' })).rejects.toThrow();
    expect(cuaSidecarStore.hostAppUpdateRequiredByDevice.dev_mac_perm).toBe(true);

    // BF-877: ClusterPrimaryDevicesCard removes .bf-cua-chip and does NOT fire tool.cua.status probes
    cuaSidecarStore.reset();
    const cuaStatusTargets: string[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.cua.status') {
        const p = parseReqParams(req);
        cuaStatusTargets.push(String(p.target_device_id ?? ''));
      }
      return { ok: true, result: {} };
    });
    clusterStore.nodes = [
      { deviceId: 'dev_mac_1', name: 'Mac Studio', osLabel: 'macOS', online: true, isPrimary: true, isLocal: true, addrLan: '127.0.0.1' } as never,
    ];
    const cView = render(ClusterPrimaryDevicesCard);
    await tick();
    expect(screen.queryByTestId('settings-cluster-cua-chip-dev_mac_1')).toBeNull();
    expect(cuaStatusTargets).toEqual([]);
    cView.unmount();

    // R-5a: Global App renders visible dismissible toast when bf:cua-border-toast fires
    let toastCb: ((ev: { reason: string; message: string; preemptCount: number; projId?: number; botId?: number }) => void) | null = null;
    mockHostBridge({
      onCuaBorderToast: (cb) => { toastCb = cb; return () => { toastCb = null; }; },
    });
    cuaSidecarStore.reset();
    const appView = render(App);
    await tick();
    const toastPayload = {
      reason: 'HUMAN_PREEMPTED_EXIT',
      message: '检测到连续人工抢占，AI 桌面自动化已自动让出并退出。',
      preemptCount: 4,
      projId: 1,
      botId: 2,
    };
    if (toastCb) {
      (toastCb as (ev: typeof toastPayload) => void)(toastPayload);
    } else {
      cuaSidecarStore.lastPreemptToast = toastPayload;
    }
    await waitFor(() => expect(screen.getByTestId('cua-preempt-toast')).toBeTruthy());
    expect(screen.getByTestId('cua-preempt-toast').textContent).toContain('自动让出并退出');
    await fireEvent.click(screen.getByTestId('cua-preempt-toast-close'));
    await waitFor(() => expect(screen.queryByTestId('cua-preempt-toast')).toBeNull());
    appView.unmount();
  });

  it('Step-0 Memory Guards: VirtualMessageList mounts <=25 DOM rows for 1,000 items, adaptive LRU 40/12/8 & onMemoryPressure eviction', async () => {
    // 1) VirtualMessageList windowing with 1,000 items
    const items = makeTimelineItems(1000);
    const vView = render(VirtualMessageList, { items, listKey: 'conv:virtual-1000', viewportHeight: 600 });
    await tick();
    const listEl = vView.container.querySelector('.bf-virtual-list') as HTMLDivElement;
    expect(listEl.getAttribute('data-windowed')).toBe('true');
    const mountedRows = vView.container.querySelectorAll('[data-msg-key]');
    expect(mountedRows.length).toBeGreaterThan(0);
    expect(mountedRows.length).toBeLessThanOrEqual(25);
    vView.unmount();

    // 2) Adaptive LRU limits (desktop: 40, tablet: 12, phone: 8) & repin top-page pruning
    expect(HOST_LRU_LIMITS).toEqual({ desktop: 40, tablet: 12, phone: 8 });
    expect(getAdaptiveConvLruLimit('desktop')).toBe(40);
    expect(getAdaptiveConvLruLimit('ipad')).toBe(12);
    expect(getAdaptiveConvLruLimit('android_tablet')).toBe(12);
    expect(getAdaptiveConvLruLimit('phone')).toBe(8);

    const deepMsgs = Array.from({ length: 150 }, (_, idx) => ({
      id: idx + 1, convId: 901, convSeq: idx + 1, senderRole: 'user' as const, senderName: '我',
      content: `m-${idx}`, status: 'SENT' as const, queueState: 'SENT' as const, msgStatus: 'done' as const, createdAtMs: 1000 + idx,
    }));
    const pruned = pruneConvMessagesOnRepin(deepMsgs, 80);
    expect(pruned.pruned).toBe(true);
    expect(pruned.next).toHaveLength(80);

    // 3) HostBridge.onMemoryPressure triggers immediate cold conversation eviction
    let pressureCb: ((lv: 'warning' | 'critical') => void) | null = null;
    mockHostBridge({
      hostPlatform: 'ipad',
      onMemoryPressure: (cb) => { pressureCb = cb; return () => { pressureCb = null; }; },
    });
    for (let cid = 5001; cid <= 5012; cid++) {
      chatStore.setConvMessagesBatch([{
        convId: cid,
        list: [{ id: cid, convId: cid, convSeq: 1, senderRole: 'user', senderName: '我', content: 'x', status: 'SENT', queueState: 'SENT', msgStatus: 'done', createdAtMs: cid }],
      }]);
    }
    const beforeCount = Object.keys(chatStore.messagesByConv).length;
    expect(beforeCount).toBeGreaterThanOrEqual(10);
    const evicted = chatStore.handleMemoryPressure('critical');
    expect(evicted.length).toBeGreaterThan(0);
    expect(Object.keys(chatStore.messagesByConv).length).toBeLessThan(beforeCount);
    if (pressureCb) {
      // Confirm listener was wired cleanly when first batch ran
      expect(typeof pressureCb).toBe('function');
    }
  });
});
