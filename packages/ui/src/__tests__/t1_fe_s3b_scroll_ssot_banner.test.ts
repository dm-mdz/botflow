import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { RpcError } from '@botflow/core/transport';
import type { HostOpResult as CoreHostOpResult } from '@botflow/core/transport';
import type { HostOpResult as UiHostOpResult } from '../rpc/host_bridge_types';
import { formatRpcError, isDmBusyError } from '../rpc/error_format';
import { isRpcError } from '../bindings/actions/rpc_error_helper';
import type { AccountSwitchMode as UiAccountSwitchMode } from '../bindings/account.svelte';
import type { AccountSwitchMode as CoreAccountSwitchMode } from '../../../core/state/account';
import {
  isCoreFilePreviewUrl,
  toCoreImageOriginalUrl,
  toCoreImageThumbUrl,
} from '../components/common/local_media_url';
import { parsePlushLookJson, serializePlushLook } from '../components/common/plush_presets';
import PrimaryUnreachableBanner from '../components/common/PrimaryUnreachableBanner.svelte';
import VirtualMessageList from '../components/chat/VirtualMessageList.svelte';
import {
  computeVirtualWindow,
  DESKTOP_WINDOW_ACTIVATION_THRESHOLD,
  resolveWindowActivationThreshold,
  WINDOW_ACTIVATION_THRESHOLD,
} from '../components/chat/virtual_list_helper';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import { connStore } from '../bindings/conn.svelte';
import { routerStore } from '../bindings/router.svelte';
import { secondClock } from '../bindings/second_clock.svelte';
import { resetRuntimeCoreCredentials } from '../rpc/host_bridge';

function makeTimelineMsgs(count: number): ChatTimelineMsg[] {
  const now = Date.now();
  return Array.from({ length: count }, (_, idx) => ({
    key: `m-${idx + 1}`,
    id: idx + 1,
    convId: 42,
    convSeq: idx + 1,
    senderRole: idx % 2 === 0 ? 'user' : 'assistant',
    senderName: idx % 2 === 0 ? 'mdz' : 'Bot',
    content: `msg ${idx + 1}`,
    status: 'SENT',
    msgStatus: 'done',
    createdAtMs: now - (count - idx) * 1000,
    streaming: false,
    blocks: [],
    attachments: [],
    reactions: [],
  })) as unknown as ChatTimelineMsg[];
}

describe('T1-FE-S3B (T1-TC-15..18): Desktop Scroll Threshold, L0 Transport/Helper SSOT & PrimaryUnreachableBanner', () => {
  beforeEach(() => {
    cleanup();
    resetRuntimeCoreCredentials();
    connStore.status = 'offline';
    connStore.coreState = 'running';
    connStore.reconnectCount = 1;
    routerStore.activePane = 'chat';
    routerStore.convId = 42;
    routerStore.pairGuideOpen = false;
  });

  afterEach(() => {
    cleanup();
    document.querySelectorAll('.bf-app').forEach((n) => n.remove());
    resetRuntimeCoreCredentials();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('T1-TC-15: three_pane sets VirtualMessageList threshold to 48 (BF-1060#1) while compact keeps 25 & BF-900 touch lock', async () => {
    expect(WINDOW_ACTIVATION_THRESHOLD).toBe(25);
    expect(DESKTOP_WINDOW_ACTIVATION_THRESHOLD).toBe(48);
    expect(resolveWindowActivationThreshold('three_pane')).toBe(48);
    expect(resolveWindowActivationThreshold('phone_portrait')).toBe(25);
    expect(resolveWindowActivationThreshold(null)).toBe(25);

    const items40 = makeTimelineMsgs(40);
    const items60 = makeTimelineMsgs(60);
    const cache = new Map<string, number>();
    const desktopSmallWin = computeVirtualWindow(
      items40,
      cache,
      0,
      700,
      true,
      -1,
      resolveWindowActivationThreshold('three_pane'),
    );
    expect(desktopSmallWin.windowed).toBe(false);
    expect(desktopSmallWin.start).toBe(0);
    expect(desktopSmallWin.end).toBe(39);

    const desktopWin = computeVirtualWindow(
      items60,
      cache,
      0,
      700,
      true,
      -1,
      resolveWindowActivationThreshold('three_pane'),
    );
    expect(desktopWin.windowed).toBe(true);

    const mobileWin = computeVirtualWindow(
      items60,
      cache,
      0,
      700,
      true,
      -1,
      resolveWindowActivationThreshold('phone_portrait'),
    );
    expect(mobileWin.windowed).toBe(true);

    // Mounted DOM verification inside .bf-app[data-shell-mode="three_pane"] -> 40 rows unwindowed (<=48), 60 rows windowed
    const appHost = document.createElement('div');
    appHost.className = 'bf-app';
    appHost.setAttribute('data-shell-mode', 'three_pane');
    document.body.appendChild(appHost);

    const desktopView = render(VirtualMessageList, {
      target: appHost,
      props: { items: items40, convId: 42, listKey: 'desktop-40', viewportHeight: 700 },
    });
    await tick();
    expect(appHost.querySelectorAll('[data-msg-index]').length).toBe(40);

    // Switching data-shell-mode to phone_portrait activates windowing (<=25 rows) cleanly
    appHost.setAttribute('data-shell-mode', 'phone_portrait');
    await tick();
    await new Promise((r) => setTimeout(r, 0));
    await tick();
    expect(appHost.querySelectorAll('[data-msg-index]').length).toBeLessThanOrEqual(25);
    desktopView.unmount();
  });

  it('T1-TC-17: preserves HostOpResult.errorCode=DIRECT_DOWNLOAD_EXCEEDS_50MIB & unifies L0/helper SSOTs', () => {
    const coreRes: CoreHostOpResult = {
      ok: false,
      errorCode: 'DIRECT_DOWNLOAD_EXCEEDS_50MIB',
      error: 'File exceeds 50 MiB',
    };
    const uiRes: UiHostOpResult = coreRes;
    expect(uiRes.errorCode).toBe('DIRECT_DOWNLOAD_EXCEEDS_50MIB');

    const mode: CoreAccountSwitchMode = 'drain';
    const uiMode: UiAccountSwitchMode = mode;
    expect(uiMode).toBe('drain');

    const rpcErr = new RpcError('chat.msg.send', { code: -100005, name: 'DM_BUSY', message: 'busy' });
    expect(isRpcError(rpcErr)).toBe(true);
    expect(isDmBusyError(rpcErr)).toBe(true);
    expect(formatRpcError(rpcErr)).toContain('正在处理中');

    expect(isCoreFilePreviewUrl('/file/tok_s3b')).toBe(true);
    expect(isCoreFilePreviewUrl(null)).toBe(false);
    expect(toCoreImageThumbUrl('/file/tok_s3b', 480)).toBe('/file/tok_s3b?thumb=1&max=480');
    expect(toCoreImageOriginalUrl('/file/tok_s3b?thumb=1&max=480')).toBe('/file/tok_s3b');

    const json = serializePlushLook({
      shape: 'cloud',
      color: '#4D8DFF',
      eyes: 'sparkle',
      eyewear: null,
      accessories: ['cap'],
      accessoryColors: { cap: '#2B3A67' },
    });
    const parsed = parsePlushLookJson(json);
    expect(parsed?.shape).toBe('cloud');
    expect(parsed?.accessories).toEqual(['cap']);
  });

  it('T1-TC-18: PrimaryUnreachableBanner subscribes to secondClock while visible & routes Inspect Devices to portrait devices tab', async () => {
    Object.defineProperty(window, 'bfHost', {
      value: { isControlOnly: true, authToken: 'tok-live', apiBaseUrl: 'http://127.0.0.1:41689' },
      configurable: true,
      writable: true,
    });
    connStore.status = 'reconnecting';
    secondClock.nowMs = 1_700_000_005_000;

    const appHost = document.createElement('div');
    appHost.className = 'bf-app';
    appHost.setAttribute('data-shell-mode', 'phone_portrait');
    const navDevices = document.createElement('button');
    navDevices.setAttribute('data-testid', 'phone-nav-devices');
    const navClicked = vi.fn();
    navDevices.addEventListener('click', navClicked);
    appHost.appendChild(navDevices);
    document.body.appendChild(appHost);

    const onDesktopInspect = vi.fn();
    const tabEvents: string[] = [];
    const onTabEvt = (ev: Event) => {
      const detail = (ev as CustomEvent<{ tab?: string }>).detail;
      if (detail?.tab) tabEvents.push(detail.tab);
    };
    window.addEventListener('botflow:portrait-select-tab', onTabEvt);

    const beforeSubs = secondClock.subscriberCount;
    const view = render(PrimaryUnreachableBanner, {
      target: appHost,
      props: { failoverWindowSec: 15, onInspectDevices: onDesktopInspect },
    });
    await tick();

    // Subscribed to secondClock while unreachable banner is visible
    expect(secondClock.subscriberCount).toBe(beforeSubs + 1);
    secondClock.tickNow(1_700_000_005_000);
    await tick();
    const firstText = screen.getByTestId('primary-banner-countdown').textContent;
    secondClock.tickNow(1_700_000_006_000);
    await tick();
    expect(screen.getByTestId('primary-banner-countdown').textContent).not.toBe(firstText);

    // Portrait Inspect Devices: deterministic single-action (navBtn present -> clicks once, no duplicate event)
    await fireEvent.click(screen.getByTestId('primary-banner-inspect-devices-btn'));
    expect(onDesktopInspect).not.toHaveBeenCalled();
    expect(navClicked).toHaveBeenCalledTimes(1);
    expect(tabEvents).toEqual([]);
    expect(routerStore.activePane).toBe('home');

    // When portrait navBtn is absent (e.g. dock hidden), falls back to botflow:portrait-select-tab event
    navDevices.remove();
    await fireEvent.click(screen.getByTestId('primary-banner-inspect-devices-btn'));
    expect(onDesktopInspect).not.toHaveBeenCalled();
    expect(navClicked).toHaveBeenCalledTimes(1);
    expect(tabEvents).toEqual(['devices']);

    // Unmount unsubscribes secondClock cleanly (0 idle CPU leak)
    view.unmount();
    window.removeEventListener('botflow:portrait-select-tab', onTabEvt);
    expect(secondClock.subscriberCount).toBe(beforeSubs);
  });
});
