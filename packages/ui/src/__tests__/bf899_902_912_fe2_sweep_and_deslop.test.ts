// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { controlPrimaryRedirector } from '../bindings/control_primary_redirector.svelte';
import { routerStore } from '../bindings/router.svelte';
import ClusterPrimaryDevicesCard from '../components/settings/settings/ClusterPrimaryDevicesCard.svelte';
import SecuritySettingsPane from '../components/settings/settings/SecuritySettingsPane.svelte';
import HomePane from '../shells/wide/home/HomePane.svelte';
import { resetRuntimeCoreCredentials } from '../rpc/host_bridge';
import { assertTargetFilesZeroCssIssues } from './css_isolation_audit';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(process.cwd(), 'src');
const REPO_ROOT = path.resolve(process.cwd(), '../..');
const readUiSrc = (rel: string): string => fs.readFileSync(path.join(UI_SRC_ROOT, rel), 'utf8');

describe('Car FE-2 (#4604): Portrait/360-402dp Sweep + BF-877 + BF-912 Yasir 6-Step De-Slopping', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    resetRuntimeCoreCredentials();
    controlPrimaryRedirector.clearNotice();
    mockRpcTransport(async () => ({ ok: true, result: { items: [], nodes: [] } }));
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    resetRuntimeCoreCredentials();
    delete window.bfHost;
    vi.restoreAllMocks();
  });

  it('BF-899: CrossDeviceToast lifts above BottomDock on portrait & redirector omits 请点击发送 outside chat', async () => {
    const toastSrc = readUiSrc('components/common/CrossDeviceToast.svelte');
    expect(toastSrc).toContain(":global([data-shell-mode='phone_portrait']) .bf-xd-toast");
    expect(toastSrc).toContain('bottom: calc(var(--ph-dock-h, 58px) + var(--bf-safe-bottom, 0px) + 16px);');

    routerStore.activePane = 'home';
    await controlPrimaryRedirector.switchControlHostEndpoint(
      { apiBaseUrl: 'http://127.0.0.1:41999', wsUrl: 'ws://127.0.0.1:41999/ws', authToken: 'tok', primaryDeviceName: 'MacMini' },
      { source: 'auto' },
    );
    expect(controlPrimaryRedirector.redirectNotice).toBe('已自动切回主设备 MacMini');
    expect(controlPrimaryRedirector.redirectNotice).not.toContain('请点击发送');

    routerStore.activePane = 'chat';
    await controlPrimaryRedirector.switchControlHostEndpoint(
      { apiBaseUrl: 'http://127.0.0.1:41999', wsUrl: 'ws://127.0.0.1:41999/ws', authToken: 'tok', primaryDeviceName: 'MacMini' },
      { source: 'auto' },
    );
    expect(controlPrimaryRedirector.redirectNotice).toBe('已自动切回主设备 MacMini，请重新发送');
  });

  it('BF-902: compact_chrome.css & compact_shell.css add full Android/HarmonyOS safe-bottom dock clearance while preserving iOS fit & line budgets', () => {
    const chromeCss = readUiSrc('shells/compact/compact_chrome.css');
    const shellCss = readUiSrc('shells/compact/compact_shell.css');
    expect(chromeCss.split('\n').length).toBeLessThanOrEqual(400);
    expect(shellCss.split('\n').length).toBeLessThanOrEqual(285);

    // iOS Home Indicator clearance (BF-991 raised from -18px to -4px / max(12px,...))
    expect(chromeCss).toContain('padding: 0 12px max(12px, calc(var(--bf-safe-bottom, 0px) - 4px));');
    expect(shellCss).toContain('padding: 6px 14px calc(80px + max(8px, calc(var(--bf-safe-bottom, 0px) - 18px)));');
    // BF-1109 (supersedes BF-902 +8px gap): tight Android/HarmonyOS bottom dock clearance matching iOS
    expect(chromeCss).toMatch(/html\[data-host-platform='android'\]\s+\.ph-dock-host[\s\S]*?padding-bottom:\s*max\(8px,\s*calc\(var\(--bf-safe-bottom,\s*0px\)\s*-\s*4px\)\);/);
    expect(shellCss).toMatch(/html\[data-host-platform='android'\]\s+\.ph-scroll[\s\S]*?padding-bottom:\s*calc\(80px\s*\+\s*var\(--bf-safe-bottom,\s*0px\)\s*\+\s*8px\);/);
    expect(shellCss).not.toContain('.ph-mascot-quick-card');
    expect(shellCss).not.toMatch(/\bbackdrop-filter\s*:/);
  });

  it('BF-885/886/893/895/896: 360-402dp narrow-screen sweep eliminates select clip, vault table clip, search truncation, long-path & ASR overflow', () => {
    const bmCss = readUiSrc('components/settings/settings/bot_model_table.css');
    expect(bmCss).toMatch(/\.ph-subpage-body\s+\.bf-bm-grid[^{]*\{[^}]*min-width:\s*0;[^}]*grid-template-columns:\s*minmax\(0,\s*1fr\);/s);
    expect(bmCss).toMatch(/@media\s*\(max-width:\s*(?:640|760)px\)\s*\{[\s\S]*?\.bf-bm-grid\s*\{[^}]*min-width:\s*0;[^}]*grid-template-columns:\s*minmax\(0,\s*1fr\);/s);

    const vspCss = readUiSrc('components/settings/settings/vault_settings_pane.css');
    expect(vspCss).toMatch(/@media\s*\(max-width:\s*640px\)\s*\{[\s\S]*?\.bf-vsp-toolbar\s+input\[type='search'\]\s*\{[^}]*flex:\s*1 1 100%;[^}]*width:\s*100%;/s);
    expect(vspCss).toMatch(/@media\s*\(max-width:\s*640px\)\s*\{[\s\S]*?\.bf-vsp-table\s+tr\s*\{[^}]*flex-direction:\s*column;/s);
    expect(vspCss).toMatch(/@media\s*\(max-width:\s*640px\)\s*\{[\s\S]*?\.bf-vsp-table\s+td\s*\{[^}]*display:\s*block;/s);

    const envCss = readUiSrc('components/settings/settings/bot_budget_env.css');
    expect(envCss).toMatch(/\.bf-budget-env\s+\.bf-row\s*\{[^}]*flex-wrap:\s*wrap;[^}]*min-width:\s*0;/s);
    expect(envCss).toMatch(/\.bf-budget-env\s+\.bf-mono\s*\{[^}]*overflow-wrap:\s*anywhere;[^}]*word-break:\s*break-all;/s);

    const asrSrc = readUiSrc('components/settings/settings/VoiceAsrSettingsCard.svelte');
    expect(asrSrc).toContain('bf-asr-hdr-row');
    const asrCss = readUiSrc('components/settings/settings/voice_asr_card.css');
    expect(asrCss).toMatch(/\.bf-asr-hdr-row\s*\{[^}]*flex-wrap:\s*wrap;/s);
    expect(asrCss).toMatch(/@media\s*\(max-width:\s*640px\)\s*\{[\s\S]*?\.bf-asr-hdr-row\s+\.bf-st-meta\s*\{[^}]*flex:\s*1 1 100%;/s);
  });

  it('BF-887 & BF-877/888/894: device-agnostic control-only copy, zero CUA chip/probes, no dangling leading dot, nowrap primary badge', async () => {
    mockHostBridge({ isControlOnly: true, hostPlatform: 'ios', formFactor: 'phone' });
    const secView = render(SecuritySettingsPane, { projId: 1 });
    await tick();
    const cardText = screen.getByTestId('security-control-only-card').textContent ?? '';
    expect(cardText).toContain('移动控制端不支持远端接管');
    expect(cardText).not.toContain('平板控制端');
    secView.unmount();

    const cuaCalls: string[] = [];
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.cua.status') cuaCalls.push(req.method);
      return { ok: true, result: { nodes: [] } };
    });
    clusterStore.nodes = [
      { deviceId: 'dev_pri', name: 'POWERPC', osLabel: 'Windows', deviceFormFactor: 'desktop', roleTier: 20, online: true, isPrimary: true, isLocal: true, rttMs: 1, remoteControlAllowed: true, harnessCaps: {}, addrLan: '192.168.1.5' },
      { deviceId: 'dev_mob', name: 'iPhone', osLabel: '', deviceFormFactor: 'phone', botCap: 'control_only', roleTier: 1, online: true, isPrimary: false, isLocal: false, rttMs: 5, remoteControlAllowed: false, harnessCaps: {} },
    ];
    const clusterView = render(ClusterPrimaryDevicesCard);
    await tick();
    expect(cuaCalls).toEqual([]);
    expect(screen.queryByTestId('settings-cluster-cua-chip-dev_pri')).toBeNull();
    expect(screen.getByTestId('settings-primary-badge-dev_pri').textContent?.trim()).toBe('主设备');
    const mobSub = screen.getByTestId('settings-cluster-node-dev_mob').querySelector('.bf-pri-sub')?.textContent?.trim() ?? '';
    expect(mobSub.startsWith('·')).toBe(false);
    expect(mobSub).toContain('移动设备');
    clusterView.unmount();

    const cardSrc = readUiSrc('components/settings/settings/ClusterPrimaryDevicesCard.svelte');
    expect(cardSrc).not.toContain('cuaSidecarStore');
    expect(cardSrc).not.toContain('bf-cua-chip');
    expect(cardSrc).toMatch(/\.bf-pri-badge\s*\{[^}]*white-space:\s*nowrap;[^}]*flex-shrink:\s*0;/s);
  });

  it('BF-912: Yasir 6-Step De-Slopping tokens (<=595L), sidebar guides/tabular counts, Home/Usage restraint, spec §5.3 & CSS isolation', () => {
    const tokensCss = readUiSrc('styles/tokens.css');
    expect(tokensCss.split('\n').length).toBeLessThanOrEqual(595);
    expect(tokensCss).toContain('--radius-xs: 4px;');
    expect(tokensCss).toContain('--radius-inner: 6px;');

    const sidebarCss = readUiSrc('shells/wide/sidebar/bot_sidebar.css');
    expect(sidebarCss).toContain('.bf-sidebar .bf-tree-l2');
    expect(sidebarCss).toContain('font-variant-numeric: tabular-nums;');

    const homeView = render(HomePane);
    expect(screen.getByTestId('home-kpi-strip')).toBeTruthy();
    homeView.unmount();

    const homeCss = readUiSrc('shells/wide/home/home_pane.css');
    expect(homeCss).toMatch(/\.bf-kpi-value\s*\{[^}]*font-variant-numeric:\s*tabular-nums;/s);
    const usageCss = readUiSrc('components/settings/usage/usage_pane.css');
    expect(usageCss).toMatch(/\.bf-hero-val\s*\{[^}]*font-variant-numeric:\s*tabular-nums;/s);
    expect(usageCss).toContain('border-radius: var(--radius-inner, 6px);');

    const specPath = path.join(REPO_ROOT, 'docx/BotFlow_前端编码规范_v3.md');
    if (fs.existsSync(specPath)) {
      const specMd = fs.readFileSync(specPath, 'utf8');
      expect(specMd).toContain('### 5.3 BF-912');
      expect(specMd).toContain('铁律 #0');
    }

    const iso = assertTargetFilesZeroCssIssues(UI_SRC_ROOT, [
      'components/common/CrossDeviceToast.svelte',
      'shells/compact/compact_chrome.css',
      'shells/compact/compact_shell.css',
      'components/settings/settings/bot_model_table.css',
      'components/settings/settings/vault_settings_pane.css',
      'components/settings/settings/SecuritySettingsPane.svelte',
      'components/settings/settings/bot_budget_env.css',
      'components/settings/settings/ClusterPrimaryDevicesCard.svelte',
      'components/settings/settings/VoiceAsrSettingsCard.svelte',
      'components/settings/settings/voice_asr_card.css',
      'styles/tokens.css',
      'shells/wide/sidebar/bot_sidebar.css',
      'shells/wide/home/HomePane.svelte',
      'shells/wide/home/home_pane.css',
      'components/settings/usage/usage_pane.css',
    ]);
    expect(iso.collisionsInvolvingTargets).toEqual([]);
    expect(iso.globalInCssInTargets).toEqual([]);
    expect(iso.orphansInTargets).toEqual([]);
  });
});
