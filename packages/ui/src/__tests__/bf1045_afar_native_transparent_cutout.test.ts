// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { remoteDeskStore, type NativeRemoteDeskMetrics } from '../bindings/remote_desk.svelte';
import { resolveAttachmentThumbUrl, resolveCoreAssetUrl } from '../components/chat/composer_attachments_preview';
import AfarRemoteHost from '../components/workbench/workbench/AfarRemoteHost.svelte';
import { assertTargetFilesZeroCssIssues } from './css_isolation_audit';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(process.cwd(), 'src');
const readUi = (rel: string): string => fs.readFileSync(path.join(UI_SRC_ROOT, rel), 'utf8');

const DISPLAYS = [
  {
    display_id: 1,
    name: 'Main 4K',
    width: 2560,
    height: 1440,
    is_primary: true,
    origin_x: 0,
    origin_y: 0,
    dpi: 144,
    refresh_hz: 60,
    rotation: 0 as const,
  },
];

describe('P0 BF-1045: Transparent WebView Cutout over z=-2 Native Afar Video + Stage-2 Bell Clearance', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    remoteDeskStore.reset();
    mockHostBridge(null);
    delete document.documentElement.dataset.afarNativeVideo;
    delete document.documentElement.dataset.afarNativeLive;
  });

  afterEach(() => {
    cleanup();
    remoteDeskStore.reset();
    mockHostBridge(null);
    mockRpcTransport(null);
    delete document.documentElement.dataset.afarNativeVideo;
    delete document.documentElement.dataset.afarNativeLive;
    vi.restoreAllMocks();
  });

  it('CSS transparentizes html/body/#app/.bf-app/.ph-shell/.bf-phone-shell, hides sibling chrome/bell, uses Stage-1 100vmax cutout scrim & has 0 hardcoded colors/CSS issues', () => {
    const css = readUi('components/workbench/workbench/afar_stage.css');

    // Transparent WebView root chain
    expect(css).toMatch(
      /html\[data-afar-native-video\][\s\S]*?html\[data-afar-native-video\]\s+body[\s\S]*?html\[data-afar-native-video\]\s+#app[\s\S]*?html\[data-afar-native-video\]\s+\.bf-app[\s\S]*?html\[data-afar-native-video\]\s+\.ph-shell[\s\S]*?background:\s*transparent\s*!important;/s,
    );

    // Underlying chrome & topbar bell hidden during non-modal native Afar stage (BF-1066 modal iOS hosts exempt)
    expect(css).toMatch(
      /html\[data-afar-native-video\]:not\(\[data-afar-modal-host='1'\]\)\s+\.bf-app\s*>\s*:not\(\[data-testid='afar-remote-host'\]\)\s*\{[^}]*visibility:\s*hidden\s*!important;[^}]*pointer-events:\s*none\s*!important;/s,
    );

    // Stage-1 mini-card alpha=0 cutout with outward 100vmax scrim
    expect(css).toContain('.afar-stage-backdrop.is-mini.is-afar-live');
    expect(css).toMatch(
      /\.afar-stage-backdrop\.is-mini\.is-afar-live\s+\.afar-stage-frame\s*\{[^}]*background:\s*transparent;[^}]*box-shadow:\s*0\s+0\s+0\s+100vmax\s+color-mix\(in srgb,\s*var\(--ph-portal-hole\)\s+62%,\s*transparent\);/s,
    );

    // Stage-2 HUD pill safe-top clearance >= 12px
    expect(css).toMatch(
      /\.afar-float-hud\s*\{[^}]*top:\s*max\(var\(--afar-pill-top,\s*16px\),\s*calc\(var\(--bf-safe-top,\s*0px\)\s*\+\s*12px\)\);/s,
    );

    // Strict BF-ARCH-27c / no-blur / zero-hardcoded-color / zero-CSS-isolation checks
    expect(css).not.toMatch(/backdrop-filter/i);
    expect(css).not.toMatch(/#[0-9a-f]{3,8}\b|rgba?\(|hsla?\(/i);
    expect(css).not.toContain(':global(');

    const iso = assertTargetFilesZeroCssIssues(UI_SRC_ROOT, [
      'components/workbench/workbench/afar_stage.css',
    ]);
    expect(iso.collisionsInvolvingTargets).toEqual([]);
    expect(iso.globalInCssInTargets).toEqual([]);
    expect(iso.orphansInTargets).toEqual([]);
  });

  it('AfarRemoteHost sets documentElement.dataset.afarNativeVideo mini -> fullscreen and cleans up on close and unmount', async () => {
    let emitMetrics: ((m: NativeRemoteDeskMetrics) => void) | null = null;
    const nativeMock = {
      openSession: vi.fn().mockResolvedValue({ ok: true }),
      updateBounds: vi.fn().mockResolvedValue(undefined),
      setPresentationMode: vi.fn().mockResolvedValue({ ok: true }),
      setInputMode: vi.fn().mockResolvedValue({ ok: true }),
      setAudio: vi.fn().mockResolvedValue({ ok: true }),
      sendReleaseAll: vi.fn().mockResolvedValue({ ok: true }),
      closeSession: vi.fn().mockResolvedValue({ ok: true }),
      onMetrics: vi.fn((cb: (m: NativeRemoteDeskMetrics) => void) => {
        emitMetrics = cb;
        return () => { emitMetrics = null; };
      }),
    };
    mockHostBridge({ nativeRemoteDesk: nativeMock });
    const rpcMethods: string[] = [];
    mockRpcTransport(async (req) => {
      rpcMethods.push(req.method);
      if (req.method === 'dev.remote.status') {
        return { ok: true, result: { ok: true, host_device_id: 'dev-mac', allow_desktop_takeover: true, displays: DISPLAYS } };
      }
      if (req.method === 'dev.remote_control.policy') {
        return { ok: true, result: { ok: true, allow_desktop_takeover: true } };
      }
      if (req.method === 'dev.remote.session.open') {
        return {
          ok: true,
          result: {
            ok: true,
            session_id: 'sess_bf1045',
            host_device_id: 'dev-mac',
            host_os: 'darwin',
            protocol: 'af_direct_proto_v6',
            cipher: 'chacha20-poly1305',
            hkdf: 'hkdf-sha256',
            master_key_b64: 'KEY_OK',
            ticket_expires_at_ms: Date.now() + 60_000,
            host_addrs: ['192.168.50.7'],
            video_port: 51200,
            input_port: 51201,
            audio_port: 51202,
            audio_down: true,
            audio_up_available: false,
            display_id: 1,
            width: 1280,
            height: 720,
            fps: 30,
            chroma444: false,
            no_cursor: false,
            input_mode: 'human_exclusive',
            displays: DISPLAYS,
            view_profile: 'mini',
            clipboard_sync: true,
            transport_mode: 'direct_udp',
          },
        };
      }
      return { ok: true, result: { ok: true, session_id: 'sess_bf1045', closed: true } };
    });

    const view = render(AfarRemoteHost);
    await tick();
    expect(document.documentElement.dataset.afarNativeVideo).toBeUndefined();
    expect(document.documentElement.dataset.afarNativeLive).toBeUndefined();

    // Stage 1 connecting -> dataset.afarNativeVideo = 'mini' immediately; once frames arrive, afarNativeLive = '1' & .is-afar-live activates cutout
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac',
      hostDeviceName: 'Mac Mini',
      viewerDeviceId: 'dev-android',
      viewerName: 'vivo',
      viewerFormFactor: 'phone',
      presentation: 'mini_centered',
    });
    await tick();
    expect(document.documentElement.dataset.afarNativeVideo).toBe('mini');
    expect(document.documentElement.dataset.afarNativeLive).toBeUndefined();
    expect(screen.getByTestId('afar-remote-host').classList.contains('is-mini')).toBe(true);

    // Live video frames arrive -> overlayPhase transitions to 'none' -> afarNativeLive = '1' & alpha=0 cutout active
    (emitMetrics as ((m: NativeRemoteDeskMetrics) => void) | null)?.({
      decodeFps: 30,
      rttMs: 8,
      packetLossPct: 0,
      connectedAddr: '192.168.50.7:51200',
      audioActive: true,
    });
    await tick();
    expect(document.documentElement.dataset.afarNativeVideo).toBe('mini');
    expect(document.documentElement.dataset.afarNativeLive).toBe('1');
    expect(screen.getByTestId('afar-remote-host').classList.contains('is-afar-live')).toBe(true);

    // Stage 2: fullscreen -> dataset.afarNativeVideo = 'fullscreen'
    await fireEvent.click(screen.getByTestId('afar-hud-presentation-toggle'));
    await waitFor(() => {
      expect(document.documentElement.dataset.afarNativeVideo).toBe('fullscreen');
    });
    expect(document.documentElement.dataset.afarNativeLive).toBe('1');

    // QA R2 P1-1: Native Stage-2 '小窗' emits bf-remote-desk-presentation -> flips immediately to Stage-1 mini_centered with .afar-mini-head without echoing native setPresentationMode
    const setPresCallsBefore = nativeMock.setPresentationMode.mock.calls.length;
    const updateBoundsBefore = nativeMock.updateBounds.mock.calls.length;
    window.dispatchEvent(
      new CustomEvent('bf-remote-desk-presentation', {
        detail: { presentation: 'mini_centered', source: 'native_stage' },
      }),
    );
    await waitFor(() => {
      const host = screen.getByTestId('afar-remote-host');
      expect(host.getAttribute('data-presentation')).toBe('mini_centered');
      expect(document.documentElement.dataset.afarNativeVideo).toBe('mini');
      expect(host.querySelector('.afar-mini-head')).toBeTruthy();
      expect(nativeMock.updateBounds.mock.calls.length).toBeGreaterThan(updateBoundsBefore);
    });
    expect(nativeMock.setPresentationMode.mock.calls.length).toBe(setPresCallsBefore);

    // Emergency disconnect -> dataset cleaned up immediately
    await remoteDeskStore.emergencyDisconnect('dev-android');
    await tick();
    expect(document.documentElement.dataset.afarNativeVideo).toBeUndefined();
    expect(document.documentElement.dataset.afarNativeLive).toBeUndefined();

    // QA R2 P0-2 (BF-1066): Native modal AFStreamViewController close emits bf-remote-desk-closed -> sends RPC 6432 dev.remote.session.close & resets to idle (0 close-trap, 0 leaked session)
    rpcMethods.length = 0;
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac',
      hostDeviceName: 'Mac Mini',
      viewerDeviceId: 'dev-ipad',
      viewerName: 'iPad',
      viewerFormFactor: 'tablet',
      presentation: 'fullscreen',
    });
    await tick();
    expect(remoteDeskStore.state.transport).toBe('afar_hevc');
    window.dispatchEvent(
      new CustomEvent('bf-remote-desk-closed', {
        detail: { reason: 'user_closed', source: 'native_afar_vc', sessionId: 'sess_bf1045' },
      }),
    );
    await waitFor(() => {
      expect(remoteDeskStore.state.transport).toBe('idle');
      expect(rpcMethods).toContain('dev.remote.session.close');
    });
    expect(document.documentElement.dataset.afarNativeVideo).toBeUndefined();

    // QA R2 P2: Non-user fatal native exit (network_lost) closes leaked server session while preserving reconnect overlay
    rpcMethods.length = 0;
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac',
      hostDeviceName: 'Mac Mini',
      viewerDeviceId: 'dev-android',
      viewerName: 'vivo',
      viewerFormFactor: 'phone',
      presentation: 'mini_centered',
    });
    await tick();
    window.dispatchEvent(
      new CustomEvent('bf-remote-desk-closed', {
        detail: { reason: 'network_lost', source: 'native_stage', sessionId: 'sess_bf1045' },
      }),
    );
    await waitFor(() => {
      expect(rpcMethods).toContain('dev.remote.session.close');
      expect(screen.getByTestId('afar-overlay-reconnect-btn')).toBeTruthy();
    });
    expect(remoteDeskStore.state.transport).not.toBe('idle');
    expect(screen.getByTestId('afar-state-overlay').getAttribute('data-phase')).toBe('reconnecting');
    await remoteDeskStore.emergencyDisconnect('dev-android');
    await tick();

    // Re-open and unmount directly -> unmount cleanup deletes dataset cleanly
    await remoteDeskStore.openAfarRemoteDesk({
      targetDeviceId: 'dev-mac',
      hostDeviceName: 'Mac Mini',
      viewerDeviceId: 'dev-ohos',
      viewerName: 'OHOS',
      viewerFormFactor: 'phone',
      presentation: 'mini_centered',
    });
    await tick();
    expect(document.documentElement.dataset.afarNativeVideo).toBe('mini');
    view.unmount();
    expect(document.documentElement.dataset.afarNativeVideo).toBeUndefined();
    expect(document.documentElement.dataset.afarNativeLive).toBeUndefined();
  });

  it('QA R2 P2-2: resolveCoreAssetUrl & resolveAttachmentThumbUrl reject javascript:/vbscript:/non-image data: URIs while preserving data:image/png and /file/ tokens', () => {
    mockHostBridge({ apiBaseUrl: 'http://192.168.50.7:41688' });
    expect(resolveCoreAssetUrl('javascript:alert(1)')).toBeNull();
    expect(resolveCoreAssetUrl('  JAVASCRIPT:alert(2)')).toBeNull();
    expect(resolveCoreAssetUrl('vbscript:msgbox(1)')).toBeNull();
    expect(resolveCoreAssetUrl('data:text/html,<script>alert(1)</script>')).toBeNull();
    expect(resolveCoreAssetUrl('data:application/javascript,alert(1)')).toBeNull();

    const pngData = 'data:image/png;base64,iVBORw0KGgo=';
    expect(resolveCoreAssetUrl(pngData)).toBe(pngData);
    expect(resolveCoreAssetUrl('/file/tok_safe')).toBe('http://192.168.50.7:41688/file/tok_safe');

    const emptyMap = new Map<string, string>();
    const scope = { effectiveWorkdir: null };
    expect(
      resolveAttachmentThumbUrl(
        { id: '1', name: 'x.png', size: 12, kind: 'image', mime: 'image/png', thumbUrl: 'javascript:alert(1)' },
        scope,
        emptyMap,
      ),
    ).toBeNull();
    expect(
      resolveAttachmentThumbUrl(
        { id: '2', name: 'x.png', size: 12, kind: 'image', mime: 'image/png', thumbUrl: 'vbscript:foo' },
        scope,
        emptyMap,
      ),
    ).toBeNull();
    expect(
      resolveAttachmentThumbUrl(
        { id: '3', name: 'x.png', size: 12, kind: 'image', mime: 'image/png', previewUrl: 'data:text/html,<script>' },
        scope,
        emptyMap,
      ),
    ).toBeNull();
    expect(
      resolveAttachmentThumbUrl(
        { id: '4', name: 'x.png', size: 12, kind: 'image', mime: 'image/png', thumbUrl: pngData },
        scope,
        emptyMap,
      ),
    ).toBe(pngData);
    expect(
      resolveAttachmentThumbUrl(
        { id: '5', name: 'x.png', size: 12, kind: 'image', mime: 'image/png', thumbUrl: '/file/tok_ok' },
        scope,
        emptyMap,
      ),
    ).toBe('http://192.168.50.7:41688/file/tok_ok');
  });
});
