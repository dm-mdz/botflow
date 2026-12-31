import fs from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  buildMobileBridgeCapabilitySnapshot,
  createMobileSixBridgeClient,
} from '@botflow/core/transport';
import {
  clearAllChatReadingAnchors,
  createChatReadingAnchorStore,
  getChatReadingAnchor,
  isNonTailReadingAnchor,
  resolveReadingAnchorIndex,
  saveChatReadingAnchor,
} from '@botflow/core/state/chat';
import {
  getMobileBridgeCapabilities,
  pickAndUploadNativeMedia,
  queryNativeLifecycleState,
  queryNativeNetworkType,
  scanNativeQr,
  sendNativeLocalNotif,
  shareNativeSystem,
  subscribeNativeLifecycle,
  subscribeNativeNetworkType,
  subscribeNativeNotificationTap,
} from '../bindings/actions/mobile_bridge_actions';
import {
  handleHostLifecycleTransition,
  remoteDeskStore,
} from '../bindings/remote_desk.svelte';
import { rpcClient } from '../rpc/client';
import { getRawHostApi, hostBridge } from '../rpc/host_bridge';

const SHIM_PATH = path.resolve(
  __dirname,
  '../../../../clients/mobile_shells/bridge/bf_mobile_host_shim.js',
);
const SHIM_SOURCE = fs.readFileSync(SHIM_PATH, 'utf8');

type NativeDispatchHandler = (method: string, params: Record<string, unknown>) => {
  ok: boolean;
  result?: unknown;
  error?: string;
};

function installRealMobileShim(handler: NativeDispatchHandler | null): Array<{ method: string; params: Record<string, unknown> }> {
  const calls: Array<{ method: string; params: Record<string, unknown> }> = [];
  const win = window as unknown as Record<string, unknown>;
  delete win.bfHost;
  delete win.botflow;
  delete win.webkit;
  delete win.BfTabletNative;
  delete win.BfArkHost;
  win.__BF_MOBILE_BOOT__ = {
    hostPlatform: 'ios',
    formFactor: 'phone',
    sizeClass: 'compact',
    apiBaseUrl: 'http://127.0.0.1:9999',
    wsUrl: 'ws://127.0.0.1:9999/ws',
    authToken: 'test-token',
    primaryDeviceName: 'Test-Primary',
  };
  if (handler) {
    win.webkit = {
      messageHandlers: {
        bfTabletBridge: {
          postMessage(rawPayload: string) {
            const parsed = JSON.parse(rawPayload) as {
              id: string;
              method: string;
              params: Record<string, unknown>;
            };
            calls.push({ method: parsed.method, params: parsed.params });
            const reply = handler(parsed.method, parsed.params);
            const resolveFn = win.__bfHostResolve as (
              id: string,
              ok: boolean,
              result: unknown,
              error: string | null,
            ) => void;
            queueMicrotask(() => {
              resolveFn(parsed.id, reply.ok, reply.result ?? null, reply.error ?? null);
            });
          },
        },
      },
    };
  }
  const runner = new Function(SHIM_SOURCE);
  runner();
  return calls;
}

function cleanupWindowGlobals(): void {
  const win = window as unknown as Record<string, unknown>;
  delete win.bfHost;
  delete win.botflow;
  delete win.webkit;
  delete win.BfTabletNative;
  delete win.BfArkHost;
  delete win.__BF_MOBILE_BOOT__;
  delete win.__bfHostResolve;
  delete win.__bfTabletNativeResolve;
  delete win.__bfHostNetworkType;
  delete win.__bfHostLifecycleState;
  delete win.__bfHostNotificationTap;
}

describe('Train 3 R2 F1: Real bf_mobile_host_shim.js <-> Core <-> host_bridge <-> mobile_bridge_actions 6-Bridge Wiring', () => {
  beforeEach(() => {
    vi.restoreAllMocks();
    cleanupWindowGlobals();
    remoteDeskStore.dispose();
    remoteDeskStore.reset();
    clearAllChatReadingAnchors();
  });

  afterEach(() => {
    remoteDeskStore.dispose();
    remoteDeskStore.reset();
    cleanupWindowGlobals();
    clearAllChatReadingAnchors();
  });

  it('connects 6/6 canonical ops + 3 listeners through real bf_mobile_host_shim.js with ZERO false unsupported_on_host', async () => {
    const futureExp = Date.now() + 120_000;
    const calls = installRealMobileShim((method) => {
      switch (method) {
        case 'qr.scan':
          return {
            ok: true,
            result: {
              ok: true,
              payload: 'botflow://account-pair?account=alice&sig=' + 'a'.repeat(128),
              expiresAtMs: futureExp,
              accountHint: 'alice',
            },
          };
        case 'media.pickAndUpload':
          return {
            ok: true,
            result: {
              ok: true,
              path: '/uploads/native_photo.png',
              fileName: 'native_photo.png',
              mimeType: 'image/png',
              sizeBytes: 4096,
              nativePickerUsed: true,
            },
          };
        case 'system.share':
          return { ok: true, result: { ok: true, mode: 'activity_sheet', kind: 'bot_info' } };
        case 'notif.local':
          return { ok: true, result: { ok: true, id: 'notif-42' } };
        case 'system.networkType':
          return { ok: true, result: { ok: true, networkType: 'wifi' } };
        case 'lifecycle.state':
          return { ok: true, result: { ok: true, state: 'resumed' } };
        default:
          return { ok: false, error: `unexpected method ${method}` };
      }
    });

    // Capability snapshot sees ALL 6 ops supported on real shim (never false unsupported_on_host!)
    const rawHost = getRawHostApi();
    expect(rawHost).toBeDefined();
    const capFromCore = buildMobileBridgeCapabilitySnapshot(rawHost);
    const capFromFacade = getMobileBridgeCapabilities();
    expect(capFromCore.platform).toBe('ios');
    expect(capFromCore.isControlOnly).toBe(true);
    expect(capFromFacade.supportedOps).toEqual({
      'qr.scan': true,
      'media.pickAndUpload': true,
      'system.share': true,
      'notif.local': true,
      'system.networkType': true,
      'lifecycle.state': true,
    });

    // Invoke all 6 canonical ops via mobile_bridge_actions (which calls createMobileSixBridgeClient(getRawHostApi()))
    const qrRes = await scanNativeQr();
    expect(qrRes.ok).toBe(true);
    if (qrRes.ok) {
      expect(qrRes.data.rawText).toContain('botflow://account-pair');
      expect(qrRes.data.accountHint).toBe('alice');
    }

    const mediaRes = await pickAndUploadNativeMedia({
      accept: 'image',
      source: 'photo',
      uploadUrl: 'http://127.0.0.1:9999/file/upload',
    });
    expect(mediaRes.ok).toBe(true);
    if (mediaRes.ok) {
      expect(mediaRes.data.path).toBe('/uploads/native_photo.png');
      expect(mediaRes.data.name).toBe('native_photo.png');
      expect(mediaRes.data.nativePickerUsed).toBe(true);
    }

    const shareRes = await shareNativeSystem({
      kind: 'bot',
      title: 'Helper Bot',
      text: 'Bot summary',
    });
    expect(shareRes.ok).toBe(true);

    const notifRes = await sendNativeLocalNotif({
      id: 'notif-42',
      title: 'Task Ready',
      body: 'Click to open',
      convId: 12,
    });
    expect(notifRes.ok).toBe(true);

    const netRes = await queryNativeNetworkType();
    expect(netRes.ok).toBe(true);
    if (netRes.ok) expect(netRes.data.networkType).toBe('wifi');

    const lifeRes = await queryNativeLifecycleState();
    expect(lifeRes.ok).toBe(true);
    if (lifeRes.ok) expect(lifeRes.data.state).toBe('resumed');

    // Verify all 6 methods actually crossed real bf_mobile_host_shim.js -> native postMessage
    expect(calls.map((c) => c.method)).toEqual([
      'qr.scan',
      'media.pickAndUpload',
      'system.share',
      'notif.local',
      'system.networkType',
      'lifecycle.state',
    ]);

    // Verify all 3 real shim push listeners (networkType, lifecycleState, notificationTap)
    const netEvents: string[] = [];
    const lifeEvents: string[] = [];
    const tapEvents: Array<{ convId?: number; route?: string }> = [];
    const subNet = subscribeNativeNetworkType((t) => netEvents.push(t));
    const subLife = subscribeNativeLifecycle((s) => lifeEvents.push(s));
    const subTap = subscribeNativeNotificationTap((p) => tapEvents.push({ convId: p.convId, route: p.route }));
    expect(subNet.ok).toBe(true);
    expect(subLife.ok).toBe(true);
    expect(subTap.ok).toBe(true);

    const win = window as unknown as Record<string, (arg: unknown) => void>;
    win.__bfHostNetworkType('cellular');
    win.__bfHostLifecycleState('inactive');
    win.__bfHostLifecycleState('paused');
    win.__bfHostNotificationTap({ id: 'notif-42', conv_id: 12, route: '/chat/12' });

    expect(netEvents).toContain('cellular');
    expect(lifeEvents).toContain('inactive');
    expect(lifeEvents).toContain('paused');
    expect(tapEvents).toEqual([{ convId: 12, route: '/chat/12' }]);

    subNet.unsubscribe();
    subLife.unsubscribe();
    subTap.unsubscribe();
  });

  it('supports flat window.botflow alias AND hostBridge forwarding AND distinct permission_denied vs unsupported_on_host', async () => {
    // 1) Flat window.botflow alias (without window.bfHost)
    installRealMobileShim((method) => {
      if (method === 'qr.scan') return { ok: true, result: { ok: false, error: 'permission_denied' } };
      if (method === 'system.networkType') return { ok: true, result: { ok: true, networkType: 'ethernet' } };
      return { ok: true, result: { ok: false, error: 'unsupported_on_host' } };
    });
    const win = window as unknown as Record<string, unknown>;
    win.botflow = win.bfHost;
    delete win.bfHost;

    const qrDenied = await scanNativeQr();
    expect(qrDenied.ok).toBe(false);
    if (!qrDenied.ok) {
      expect(qrDenied.errorCode).toBe('permission_denied');
      expect(qrDenied.recoverableAction).toBe('open_os_settings');
    }

    const shareUnsup = await shareNativeSystem({ kind: 'bot', title: 'B' });
    expect(shareUnsup.ok).toBe(false);
    if (!shareUnsup.ok) {
      expect(shareUnsup.errorCode).toBe('unsupported_on_host');
      expect(shareUnsup.recoverableAction).toBe('copy_or_save');
    }

    // hostBridge forwards canonical ops directly through window.botflow as well
    const hbNet = (await hostBridge.systemNetworkType?.()) as { ok?: boolean; networkType?: string };
    expect(hbNet?.ok).toBe(true);
    expect(hbNet?.networkType).toBe('ethernet');

    // 2) Real shim with NO native transport (headless web): MUST fail closed as unsupported_on_host (0 fake {ok:true})
    installRealMobileShim(null);
    const noNativeClient = createMobileSixBridgeClient(getRawHostApi());
    const qrNoNative = await noNativeClient.scanQr();
    expect(qrNoNative.ok).toBe(false);
    if (!qrNoNative.ok) expect(qrNoNative.errorCode).toBe('unsupported_on_host');

    // 3) No window.bfHost & no window.botflow at all: hostBridge & actions fail closed as unsupported_on_host
    cleanupWindowGlobals();
    const hbShare = (await hostBridge.systemShare?.({ kind: 'bot', title: 'X' })) as { ok: boolean; error?: string };
    expect(hbShare.ok).toBe(false);
    expect(hbShare.error).toBe('unsupported_on_host');
    const actNotif = await sendNativeLocalNotif({ id: 'n1', title: 'T', body: 'B' });
    expect(actNotif.ok).toBe(false);
    if (!actNotif.ok) expect(actNotif.errorCode).toBe('unsupported_on_host');
  });

  it('enforces handleHostLifecycleTransition: inactive RETAINS active remote session, paused kills <100ms (closeSession + zeroize)', async () => {
    const releaseAll = vi.fn().mockResolvedValue({ ok: true });
    const closeSession = vi.fn().mockResolvedValue({ ok: true });
    const win = window as unknown as Record<string, unknown>;
    win.bfHost = {
      hostPlatform: 'ios',
      isControlOnly: true,
      nativeRemoteDesk: {
        openSession: vi.fn().mockResolvedValue({ ok: true }),
        updateBounds: vi.fn().mockResolvedValue(undefined),
        setInputMode: vi.fn().mockResolvedValue({ ok: true }),
        setAudio: vi.fn().mockResolvedValue({ ok: true }),
        sendReleaseAll: releaseAll,
        closeSession,
      },
    };

    vi.spyOn(rpcClient, 'call').mockImplementation(async (method: string) => {
      if (method === 'dev.remote.status') {
        return { allow_desktop_takeover: true, displays: [{ display_id: 0, is_primary: true }] };
      }
      if (method === 'dev.remote_control.policy') {
        return { allow_desktop_takeover: true };
      }
      return { ok: true };
    });
    vi.spyOn(rpcClient, 'callSensitive').mockResolvedValue({
      ok: true,
      session_id: 'afar-sess-live',
      protocol: 'af_direct_proto_v6',
      master_key_b64: 'dGVzdC1tYXN0ZXIta2V5',
      ticket_expires_at_ms: Date.now() + 60_000,
      host_addrs: ['127.0.0.1'],
      video_port: 19001,
      input_port: 19002,
      audio_port: 19003,
      width: 1920,
      height: 1080,
      fps: 30,
      audio_down: true,
      audio_up_available: false,
      input_mode: 'human_exclusive',
      displays: [{ display_id: 0, is_primary: true }],
      display_id: 0,
    });

    const opened = await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-host-1',
      hostDeviceName: 'Host-1',
      viewerDeviceId: 'dev-mob-1',
      viewerName: 'iPhone',
      viewerFormFactor: 'phone',
      rect: { x: 0, y: 0, width: 390, height: 844 },
    });
    expect(opened.ok).toBe(true);
    expect(remoteDeskStore.state.afarSessionId).toBe('afar-sess-live');

    // inactive MUST RETAIN active session (0 kill, 0 closeSession, 0 state reset)
    const inactiveReceipt = handleHostLifecycleTransition('inactive');
    expect(inactiveReceipt).toBeNull();
    expect(closeSession).not.toHaveBeenCalled();
    expect(releaseAll).not.toHaveBeenCalled();
    expect(remoteDeskStore.state.afarSessionId).toBe('afar-sess-live');

    // paused MUST immediately execute <100ms emergencyKill (0x04 abort + closeSession + state zeroize)
    const pausedReceipt = handleHostLifecycleTransition('paused');
    expect(pausedReceipt?.killed).toBe(true);
    expect(pausedReceipt?.sessionId).toBe('afar-sess-live');
    expect(pausedReceipt?.opcodeSent).toBe(0x04);
    expect(pausedReceipt?.elapsedMs ?? 999).toBeLessThan(100);
    expect(releaseAll).toHaveBeenCalledTimes(1);
    expect(closeSession).toHaveBeenCalledWith('emergency_kill');
    expect(remoteDeskStore.state.afarSessionId).toBeNull();
  });

  it('Q2: preserves exact id/approvalId/todoId/route/routeHint across publish & tap for 2 distinct pending approvals (warm & cold)', async () => {
    const published: Array<Record<string, unknown>> = [];
    installRealMobileShim((method, params) => {
      if (method === 'notif.local') {
        published.push(params);
        return { ok: true, result: { ok: true, id: params.id } };
      }
      return { ok: false, error: 'unsupported_on_host' };
    });

    // Publish two distinct pending approvals via mobile_bridge_actions & hostBridge
    const rA = await sendNativeLocalNotif({
      id: 'ap_alpha_101',
      title: 'Approve Alpha',
      body: 'Deploy alpha',
      routeHint: 'approvals:ap_alpha_101',
      convId: 101,
    });
    const rB = await sendNativeLocalNotif({
      id: 'ap_beta_202',
      title: 'Approve Beta',
      body: 'Deploy beta',
      routeHint: 'approvals:ap_beta_202',
      convId: 202,
    });
    expect(rA.ok).toBe(true);
    expect(rB.ok).toBe(true);

    // Native receives exact canonical id, approvalId, todoId, route, routeHint for BOTH
    expect(published).toHaveLength(2);
    expect(published[0]).toMatchObject({
      id: 'ap_alpha_101',
      approvalId: 'ap_alpha_101',
      todoId: 'ap_alpha_101',
      route: 'approvals:ap_alpha_101',
      routeHint: 'approvals:ap_alpha_101',
    });
    expect(published[1]).toMatchObject({
      id: 'ap_beta_202',
      approvalId: 'ap_beta_202',
      todoId: 'ap_beta_202',
      route: 'approvals:ap_beta_202',
      routeHint: 'approvals:ap_beta_202',
    });

    // Android/OHOS tap returning ONLY { approvalId, route } (no id or todoId) MUST preserve exact approvalId/id/todoId/route/routeHint!
    const received: Array<{ id?: string; approvalId?: string; todoId?: string; route?: string; routeHint?: string }> = [];
    const sub = subscribeNativeNotificationTap((p) => {
      received.push({
        id: p.id,
        approvalId: p.approvalId,
        todoId: p.todoId,
        route: p.route,
        routeHint: p.routeHint,
      });
    });
    expect(sub.ok).toBe(true);

    const win = window as unknown as Record<string, (arg: unknown) => void>;
    // Tap second pending approval first (warm)
    win.__bfHostNotificationTap({ approvalId: 'ap_beta_202', route: 'approvals:ap_beta_202' });
    // Tap first pending approval via snake_case cold extra payload
    win.__bfHostNotificationTap({ approval_id: 'ap_alpha_101', route: 'approvals:ap_alpha_101' });

    expect(received).toEqual([
      {
        id: 'ap_beta_202',
        approvalId: 'ap_beta_202',
        todoId: 'ap_beta_202',
        route: 'approvals:ap_beta_202',
        routeHint: 'approvals:ap_beta_202',
      },
      {
        id: 'ap_alpha_101',
        approvalId: 'ap_alpha_101',
        todoId: 'ap_alpha_101',
        route: 'approvals:ap_alpha_101',
        routeHint: 'approvals:ap_alpha_101',
      },
    ]);
    sub.unsubscribe();
  });
});

describe('Train 3 R2 F2: Core reading_anchor.ts persistence across unmount/remount', () => {
  beforeEach(() => {
    clearAllChatReadingAnchors();
  });

  it('persists non-tail anchor across unmount/remount, resolves by key/id, rejects tail, and clears on repin', () => {
    const items = [
      { key: 'msg:10', id: 10 },
      { key: 'msg:20', id: 20 },
      { key: 'msg:30', id: 30 },
      { key: 'msg:40', id: 40 },
    ];
    expect(isNonTailReadingAnchor(items, 'msg:20')).toBe(true);
    expect(isNonTailReadingAnchor(items, 'msg:40')).toBe(false);

    // Save non-tail anchor before CompactShell unmount
    const saved = saveChatReadingAnchor({
      convId: 77,
      msgKey: 'msg:20',
      topOffsetPx: 42.6,
      pinnedToBottom: false,
      nowMs: 1_000,
    });
    expect(saved).toMatchObject({
      convId: 77,
      msgKey: 'msg:20',
      msgId: 20,
      topOffsetPx: 42.6,
      pinnedToBottom: false,
    });

    // Simulate WideShell remount reading from singleton store
    const restored = getChatReadingAnchor(77);
    expect(restored?.msgKey).toBe('msg:20');
    expect(resolveReadingAnchorIndex(items, restored)).toBe(1);
    // Also resolves by numeric msgId if alternate shell formats keys differently
    expect(resolveReadingAnchorIndex([{ key: 'alt:20', id: 20 }], restored)).toBe(0);

    // Repinning to bottom clears active non-tail anchor
    saveChatReadingAnchor({ convId: 77, msgKey: 'msg:40', pinnedToBottom: true, nowMs: 2_000 });
    expect(getChatReadingAnchor(77)).toBeNull();
    expect(resolveReadingAnchorIndex(items, getChatReadingAnchor(77))).toBe(-1);

    // Isolated factory instance independence
    const iso = createChatReadingAnchorStore();
    iso.save({ convId: 88, msgKey: 'msg:30', pinnedToBottom: false });
    expect(iso.size()).toBe(1);
    expect(iso.get(88)?.msgId).toBe(30);
    iso.clear(88);
    expect(iso.get(88)).toBeNull();
  });
});
