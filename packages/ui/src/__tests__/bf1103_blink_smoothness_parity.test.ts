// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { describe, expect, it } from 'vitest';
import { MAX_WINDOW_MOUNTED_ROWS, WINDOW_OVERSCAN_ROWS } from '../components/chat/virtual_list_helper';

const UI_SRC = path.resolve(__dirname, '..');
const readUi = (rel: string): string => fs.readFileSync(path.join(UI_SRC, rel), 'utf8');

describe('P1 BF-1103: Android WebView & HarmonyOS ArkWeb Blink smoothness parity w/ iOS (0 Liquid Glass blur downgrade)', () => {
  it('exempts Android WebView, Android Tablet, and HarmonyOS ArkWeb from Blink content-visibility: auto tile eviction while preserving desktop three_pane & iOS/iPadOS', () => {
    const vlistCss = readUi('components/chat/virtual_message_list.css');
    expect(vlistCss).toMatch(/\.bf-virtual-list\s*\{[^}]*contain:\s*layout style;/s);
    expect(vlistCss).toMatch(
      /html\[data-host-platform='ipad'\]\s+\.bf-flow-row\.is-settled,[\s\S]*html\[data-host-platform='ios'\]\s+\.bf-flow-row\.is-settled,[\s\S]*html\[data-host-platform='android'\]\s+\.bf-flow-row\.is-settled,[\s\S]*html\[data-host-platform='android_tablet'\]\s+\.bf-flow-row\.is-settled,[\s\S]*html\[data-host-platform='harmonyos'\]\s+\.bf-flow-row\.is-settled\s*\{[^}]*content-visibility:\s*visible;[^}]*contain-intrinsic-block-size:\s*auto none;/s,
    );
    // Desktop three_pane default retains content-visibility: auto
    expect(vlistCss).toMatch(/\.bf-flow-row\.is-settled\s*\{[^}]*content-visibility:\s*auto;/s);
    // Blink scroll-edge flicker guard keeps visible avatars running on Android/OHOS while respecting .bf-avatar-offscreen
    expect(vlistCss).toContain("html[data-host-platform='android'] .bf-virtual-list.is-scrolling .bf-avatar:not(.bf-avatar-offscreen)");
    expect(vlistCss).toContain("html[data-host-platform='harmonyos'] .bf-virtual-list.is-scrolling .bf-avatar:not(.bf-avatar-offscreen)");
  });

  it('expands virtual-window fling overscan & scroll step to prevent 120Hz Android fling blank-spacer flash', () => {
    expect(WINDOW_OVERSCAN_ROWS).toBeGreaterThanOrEqual(8);
    expect(MAX_WINDOW_MOUNTED_ROWS).toBe(25);
    const vlistSvelte = readUi('components/chat/VirtualMessageList.svelte');
    expect(vlistSvelte).toContain('WINDOW_SCROLL_STEP_PX = 96');
  });

  it('disables HarmonyOS & Android Tablet composer padding transition, isolates Blink .ph-scroll containment, and preserves 100% Liquid Glass & ModalShell blur', () => {
    const chatCss = readUi('shells/compact/compact_chat.css');
    expect(chatCss).toMatch(/html\[data-host-platform='harmonyos'\]\s+\.ph-composer-wrap[\s\S]*transition:\s*none;/);
    expect(chatCss).toMatch(/html\[data-host-platform='android_tablet'\]\s+\.ph-composer-wrap[\s\S]*transition:\s*none;/);

    const shellCss = readUi('shells/compact/compact_shell.css');
    expect(shellCss).toMatch(/html\[data-host-platform='android'\]\s+\.ph-scroll,\s*html\[data-host-platform='harmonyos'\]\s+\.ph-scroll\s*\{[^}]*contain:\s*layout style;/s);
    // BF-1103 P0: .bf-phone-shell button MUST exclude .ph-dock-center-btn so Chromium Blink never overrides touch-action: none -> pointercancel on mascot horizontal swipe
    expect(shellCss).toContain('.bf-phone-shell button:not(.ph-dock-center-btn)');
    expect(shellCss).toMatch(/\.bf-phone-shell\s+\.ph-dock-center-btn\s*\{\s*touch-action:\s*none;\s*\}/);

    // Boss Hard Redlines: ZERO Liquid Glass or ModalShell blur downgrade
    const chromeCss = readUi('shells/compact/compact_chrome.css');
    expect(chromeCss).toMatch(/\.ph-dock-bar::before\s*\{[^}]*backdrop-filter:\s*blur\(22px\)\s+saturate\(185%\)/s);
    expect(chromeCss).toMatch(/html\[data-host-platform='android'\]\s+\.ph-dock-bar::before[\s\S]*backdrop-filter:\s*blur\(16px\)\s+saturate\(160%\)/s);
    const modalSrc = readUi('components/common/ModalShell.svelte');
    expect(modalSrc).toContain('backdrop-filter: blur(6px);');

    // BF-1103 Blink polish: app.css disables padding-bottom transition on harmonyos & android_tablet;
    // plush_bake_worker.ts defers revokeObjectURL until onmessage/onerror/dispose (0 sync revoke race)
    const appCss = readUi('styles/app.css');
    expect(appCss).toMatch(/html\[data-host-platform='harmonyos'\]\s+\.bf-app[\s\S]*?transition:\s*none;/);
    expect(appCss).toMatch(/html\[data-host-platform='android_tablet'\]\s+\.bf-app[\s\S]*?transition:\s*none;/);
    const workerSrc = readUi('components/common/plush_bake_worker.ts');
    expect(workerSrc).not.toMatch(/new Worker\(blobUrl\);\s*URL\.revokeObjectURL\(blobUrl\);/);
    expect(workerSrc).toMatch(/w\.onmessage\s*=\s*\([^)]*\)\s*=>\s*\{\s*revokeWorkerBlobUrl\(\);/);
    expect(workerSrc).toMatch(/w\.onerror\s*=\s*\(\)\s*=>\s*\{\s*revokeWorkerBlobUrl\(\);/);
  });
});
