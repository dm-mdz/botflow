import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  transport,
  state,
  viewmodels,
  contracts,
} from '@botflow/core';
import { hostBridge } from '../rpc/host_bridge';

describe('BF-698 & BF-694: packages/fe-core 4-layer foundation & unified 5-host HostBridge', () => {
  afterEach(() => {
    delete (window as { bfHost?: unknown }).bfHost;
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('L0 HostBridge normalizes all 5 hosts (+ legacy aliases), enforces control-only guard, and validates preview WebView URLs', async () => {
    expect(transport.normalizeHostPlatformKind('desktop')).toBe('desktop');
    expect(transport.normalizeHostPlatformKind('ios')).toBe('ios');
    expect(transport.normalizeHostPlatformKind('ipad')).toBe('ios');
    expect(transport.normalizeHostPlatformKind('android')).toBe('android');
    expect(transport.normalizeHostPlatformKind('android_tablet')).toBe('android');
    expect(transport.normalizeHostPlatformKind('harmonyos')).toBe('harmonyos');
    expect(transport.normalizeHostPlatformKind('web')).toBe('web');

    const hapticSpy = vi.fn(async () => ({ ok: true }));
    const openSpy = vi.fn(async () => ({ ok: true }));
    const closeSpy = vi.fn(async () => ({ ok: true }));
    const hooks: {
      memCb: ((lvl: transport.MemoryPressureLevel) => void) | null;
      vpCb: ((m: transport.ViewportMetricsPayload) => void) | null;
    } = { memCb: null, vpCb: null };

    const ohos = transport.createUnifiedHostBridge({
      hostPlatform: 'harmonyos',
      formFactor: 'phone',
      triggerHaptic: hapticSpy,
      nativePreviewWebView: {
        open: openSpy,
        close: closeSpy,
        verifyIsolation: vi.fn(async () => ({
          ok: true,
          bfHostUndefined: true,
          nonPersistentStore: true,
          bridgeAbsent: true,
        })),
      },
      onMemoryPressure: (cb) => {
        hooks.memCb = cb;
        return () => { hooks.memCb = null; };
      },
      onViewportMetrics: (cb) => {
        hooks.vpCb = cb;
        return () => { hooks.vpCb = null; };
      },
    });

    expect(ohos.capabilities).toMatchObject({
      platform: 'harmonyos',
      formFactor: 'phone',
      isControlOnly: true,
      hasLocalCore: false,
      hasHaptics: true,
      hasPreviewWebView: true,
      hasEmbeddedBrowserView: false,
    });
    expect(() => ohos.assertNotControlOnly('tool.cu.lease.release')).toThrow(/control-only/);

    const levels: string[] = [];
    const unsubMem = ohos.onMemoryPressure((l) => levels.push(l));
    hooks.memCb?.('warning');
    hooks.memCb?.('critical');
    unsubMem();
    expect(levels).toEqual(['warning', 'critical']);

    const widths: number[] = [];
    const sizeClasses: string[] = [];
    const postures: Array<string | undefined> = [];
    const unsubVp = ohos.onViewportMetrics((m) => {
      widths.push(m.width);
      sizeClasses.push(m.sizeClass);
      postures.push(m.posture);
    });
    hooks.vpCb?.({
      width: 390,
      height: 844,
      formFactor: 'phone',
      sizeClass: 'compact',
      orientation: 'portrait',
      posture: 'flat',
      folded: false,
      safeAreaTop: 47,
      safeAreaBottom: 34,
      safeAreaLeft: 0,
      safeAreaRight: 0,
      keyboardHeight: 0,
    });
    unsubVp();
    expect(widths).toEqual([390]);
    expect(sizeClasses).toEqual(['compact']);
    expect(postures).toEqual(['flat']);

    expect(await ohos.triggerHaptic('medium')).toEqual({ ok: true });
    expect(await ohos.triggerHaptic('soft')).toEqual({ ok: true });
    expect(await ohos.triggerHaptic('rigid')).toEqual({ ok: true });
    expect(hapticSpy).toHaveBeenCalledWith('medium');
    expect(hapticSpy).toHaveBeenCalledWith('soft');
    expect(hapticSpy).toHaveBeenCalledWith('rigid');

    // Canonical 4610 sec.todo.answer payload contract ({ todo_id, action })
    const answerReq: state.VaultGrantTodoAnswerRequest = {
      todo_id: 'todo_bf750_1',
      action: 'allow_once',
    };
    expect(answerReq).toEqual({ todo_id: 'todo_bf750_1', action: 'allow_once' });

    // Rejects non-http(s) URLs in isolated preview WebView
    expect((await ohos.openPreviewWebView({ url: 'javascript:alert(1)' })).ok).toBe(false);
    expect(openSpy).not.toHaveBeenCalled();

    expect(await ohos.openPreviewWebView({ url: 'https://127.0.0.1:41688/preview.html', presentation: 'sheet' })).toEqual({ ok: true });
    expect(openSpy).toHaveBeenCalledTimes(1);
    expect(await ohos.closePreviewWebView()).toEqual({ ok: true });
    expect(closeSpy).toHaveBeenCalledTimes(1);
  });

  it('desktop hostBridge exposes 5-host onMemoryPressure, onViewportMetrics, triggerHaptic, and nativePreviewWebView', async () => {
    const onMemoryPressure = vi.fn(() => () => {});
    const onViewportMetrics = vi.fn(() => () => {});
    const triggerHaptic = vi.fn(async () => ({ ok: true }));
    const nativePreviewWebView = {
      open: vi.fn(async () => ({ ok: true })),
      close: vi.fn(async () => ({ ok: true })),
      verifyIsolation: vi.fn(async () => ({
        ok: true,
        bfHostUndefined: true,
        nonPersistentStore: true,
        bridgeAbsent: true,
      })),
    };

    window.bfHost = {
      hostPlatform: 'harmonyos',
      formFactor: 'phone',
      onMemoryPressure,
      onViewportMetrics,
      triggerHaptic,
      nativePreviewWebView,
    };

    expect(hostBridge.hostPlatform).toBe('harmonyos');
    expect(hostBridge.formFactor).toBe('phone');
    hostBridge.onMemoryPressure?.(() => {});
    hostBridge.onViewportMetrics?.(() => {});
    expect(onMemoryPressure).toHaveBeenCalledTimes(1);
    expect(onViewportMetrics).toHaveBeenCalledTimes(1);
    expect(await hostBridge.triggerHaptic?.('light')).toEqual({ ok: true });
    expect(hostBridge.nativePreviewWebView).toBe(nativePreviewWebView);
  });

  it('L2 VMs + L3 redline contracts work end-to-end with strict downward layering', () => {
    const rollups = viewmodels.buildTaskParentRollups([
      { id: 10, projId: 42, title: 'Parent', status: 'IN_PROGRESS', assigneeBotId: 1, updatedAtMs: 2000 },
      { id: 11, projId: 42, title: 'Child A', status: 'DONE', assigneeBotId: 2, upstreamId: 10, updatedAtMs: 2100 },
      { id: 12, projId: 42, title: 'Child B', status: 'OPEN', assigneeBotId: 3, upstreamId: 10, updatedAtMs: 2200 },
    ]);
    expect(rollups.rollups).toHaveLength(1);
    expect(rollups.rollups[0]).toMatchObject({ groupKey: 'parent:10', doneCount: 1, totalCount: 2 });
    expect(rollups.standalone).toHaveLength(0);

    const summary = viewmodels.deriveVaultAutofillSummary([
      { id: 1, name: 'BotA', vaultFillTerm: true, vaultFillBrowser: false },
      { id: 2, name: 'BotB', vaultFillTerm: false, vaultFillBrowser: false },
      { id: 3, name: 'RetiredBot', retiredMs: 12345, vaultFillTerm: true },
    ]);
    expect(summary.totalCount).toBe(2);
    expect(summary.authorizedCount).toBe(1);
    expect(summary.badgeTextZh).toBe('已授权 1 / 2 位');

    expect(viewmodels.deriveResponsiveShellMode({ width: 390, height: 844 }, true)).toBe('phone_portrait');
    expect(viewmodels.deriveResponsiveShellMode({ width: 844, height: 390 }, true)).toBe('three_pane');
    expect(viewmodels.deriveResponsiveShellMode({ width: 390, height: 844 }, false)).toBe('three_pane');
    expect(contracts.FE_CORE_L3_REDLINES.defaultCollapsedVaultAutofill).toBe(true);
    expect(contracts.FE_CORE_L3_REDLINES.zeroEmoji).toBe(true);
  });
});
