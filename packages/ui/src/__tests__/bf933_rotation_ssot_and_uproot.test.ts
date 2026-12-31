import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore } from '../bindings/chat.svelte';
import { filesStore } from '../bindings/files.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { routerStore } from '../bindings/router.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import ComposerAddContextPopover from '../components/chat/ComposerAddContextPopover.svelte';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import CompactMasterStage from '../shells/compact/CompactMasterStage.svelte';
import CompactShell from '../shells/compact/CompactShell.svelte';
import SidebarBotRow from '../shells/wide/sidebar/SidebarBotRow.svelte';
import { DEFAULT_PHONE_METRICS } from '../shells/compact/compact_types';
import { mockHostBridge, mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');

function seedProjects(): void {
  workspaceStore.projects = [
    normalizeProject({ id: 1, name: 'Alpha', work_dir: '/repo/a', manager_bot_id: 11 }),
    normalizeProject({ id: 2, name: 'Beta', work_dir: '/repo/b', manager_bot_id: 22 }),
  ];
  workspaceStore.bots = [
    normalizeBot({ id: 11, proj_id: 1, name: 'AlphaLead', role: 'director', vendor: 'agy', is_manager: true, dm_conv_id: 101 }),
    normalizeBot({ id: 12, proj_id: 1, name: 'QaGuard', role: 'qa', vendor: 'agy', dm_conv_id: 102 }),
    normalizeBot({ id: 22, proj_id: 2, name: 'BetaLead', role: 'director', vendor: 'claude', is_manager: true, dm_conv_id: 201 }),
  ];
  chatStore.conversations = [
    { id: 101, projId: 1, title: 'AlphaLead', kind: 'dm_human', isGroup: false, dissolved: false, unreadCount: 0, memberBotIds: [11] },
    { id: 201, projId: 2, title: 'BetaLead', kind: 'dm_human', isGroup: false, dissolved: false, unreadCount: 0, memberBotIds: [22] },
  ];
  routerStore.projId = 1;
  routerStore.homeScopeAll = true;
}

describe('Wave 2 W2-A (BF-933 + 6160 + BF-903): Rotation SSOT, Center Retap Chat, Uproot VoiceSheet/QuickCard, Utilization Edit & Take Photo', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    seedProjects();
    mockRpcTransport(async () => ({ ok: true, result: { items: [], messages: [], schedules: [], plugins: [] } }));
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    mockHostBridge(null);
    vi.restoreAllMocks();
  });

  it('1) Uproots CompactVoiceCommandSheet & mascot quick popups; center tap switches to master, retap opens primary Bot chat, swipe switches project', async () => {
    expect(fs.existsSync(path.join(UI_SRC, 'shells/compact/CompactVoiceCommandSheet.svelte'))).toBe(false);
    const shellSrc = fs.readFileSync(path.join(UI_SRC, 'shells/compact/CompactShell.svelte'), 'utf8');
    const shellCss = fs.readFileSync(path.join(UI_SRC, 'shells/compact/compact_shell.css'), 'utf8');
    expect(shellSrc).not.toContain('CompactVoiceCommandSheet');
    expect(shellSrc).not.toContain('mascotQuickOpen');
    expect(shellSrc).not.toContain('voiceOpen');
    expect(shellSrc).not.toContain('commitVoiceTranscript');
    expect(shellCss).not.toContain('ph-mascot-quick-');

    const view = render(CompactShell, { props: { metrics: DEFAULT_PHONE_METRICS, initialTab: 'devices' } });
    await tick();
    expect(screen.getByTestId('phone-nav-devices').getAttribute('aria-current')).toBe('page');

    // Tap center from non-master tab -> goes to master (not chat yet)
    const center = screen.getByTestId('phone-nav-master');
    await fireEvent.pointerDown(center, { pointerId: 1, clientX: 180, clientY: 800 });
    await fireEvent.pointerUp(center, { pointerId: 1, clientX: 180, clientY: 800 });
    await tick();
    expect(screen.getByTestId('phone-nav-master').getAttribute('aria-current')).toBe('page');
    expect(routerStore.activePane).toBe('home');

    // Swipe center left -> project switches 1 -> 2 (portal intact)
    await fireEvent.pointerDown(center, { pointerId: 2, clientX: 200, clientY: 800 });
    await fireEvent.pointerMove(center, { pointerId: 2, clientX: 150, clientY: 800 });
    await fireEvent.pointerUp(center, { pointerId: 2, clientX: 150, clientY: 800 });
    await tick();
    expect(routerStore.projId).toBe(2);

    // Retap center on master -> straight into primary Bot chat for project 2 (BetaLead, convId=201), 0 quick card
    await fireEvent.pointerDown(center, { pointerId: 3, clientX: 180, clientY: 800 });
    await fireEvent.pointerUp(center, { pointerId: 3, clientX: 180, clientY: 800 });
    await waitFor(() => expect(routerStore.activePane).toBe('chat'));
    expect(routerStore.convId).toBe(201);
    expect(screen.queryByTestId('phone-mascot-quick-card')).toBeNull();
    expect(screen.queryByTestId('phone-voice-command-sheet')).toBeNull();
    view.unmount();
  });

  it('2) Wide<->Compact rotation SSOT syncs routerStore panes & settingsOpen (0 floating SettingsModal bleed) and syncs portrait changes back', async () => {
    // 2a: files -> library
    routerStore.activePane = 'files';
    let v = render(CompactShell, { props: { metrics: DEFAULT_PHONE_METRICS } });
    await tick();
    expect(screen.getByTestId('phone-nav-library').getAttribute('aria-current')).toBe('page');
    v.unmount();

    // 2b: tasks -> approvals
    routerStore.activePane = 'tasks';
    v = render(CompactShell, { props: { metrics: DEFAULT_PHONE_METRICS } });
    await tick();
    expect(screen.getByTestId('phone-nav-approvals').getAttribute('aria-current')).toBe('page');
    v.unmount();

    // 2c: usage -> subpage usage
    routerStore.activePane = 'usage';
    v = render(CompactShell, { props: { metrics: DEFAULT_PHONE_METRICS } });
    await tick();
    expect(screen.getByTestId('phone-subpage-usage')).toBeTruthy();
    v.unmount();

    // 2d: tools -> subpage plugins
    routerStore.activePane = 'tools';
    v = render(CompactShell, { props: { metrics: DEFAULT_PHONE_METRICS } });
    await tick();
    expect(screen.getByTestId('phone-subpage-plugins')).toBeTruthy();
    v.unmount();

    // 2e: plugin -> subpage plugin:<id>
    routerStore.activePane = 'plugin';
    routerStore.activePluginId = 'dao';
    v = render(CompactShell, { props: { metrics: DEFAULT_PHONE_METRICS } });
    await tick();
    expect(screen.getByTestId('phone-subpage-plugin:dao')).toBeTruthy();
    v.unmount();

    // 2f: settingsOpen=true + settingsTab='vault' -> opens portrait vault subpage & keeps routerStore.settingsOpen=true for Landscape rotation SSOT (BF-983)
    routerStore.activePane = 'home';
    routerStore.settingsOpen = true;
    routerStore.settingsTab = 'vault';
    v = render(CompactShell, { props: { metrics: DEFAULT_PHONE_METRICS } });
    await tick();
    expect(screen.getByTestId('phone-subpage-vault')).toBeTruthy();
    expect(routerStore.settingsOpen).toBe(true);
    expect(routerStore.settingsTab).toBe('vault');
    await fireEvent.click(screen.getByTestId('phone-topbar-back'));
    await tick();
    expect(routerStore.settingsOpen).toBe(false);
    v.unmount();

    // 2f-2: BF-983 bidirectional Devices tab & Settings/Vault rotation SSOT
    routerStore.activePane = 'home';
    routerStore.settingsOpen = false;
    v = render(CompactShell, { props: { metrics: DEFAULT_PHONE_METRICS } });
    await tick();
    await fireEvent.click(screen.getByTestId('phone-nav-devices'));
    await tick();
    expect(routerStore.settingsOpen).toBe(true);
    expect(routerStore.settingsTab).toBe('devices');
    v.unmount();

    // Remounting CompactShell (Landscape -> Portrait) restores Devices tab cleanly
    v = render(CompactShell, { props: { metrics: DEFAULT_PHONE_METRICS } });
    await tick();
    expect(screen.getByTestId('phone-nav-devices').getAttribute('aria-current')).toBe('page');
    expect(screen.queryByTestId('phone-subpage-storage')).toBeNull();

    // Opening Vault from Drawer sets settingsOpen=true + settingsTab='vault'; closing returns to devices
    await fireEvent.click(screen.getByTestId('phone-drawer-open-btn'));
    await tick();
    await fireEvent.click(screen.getByTestId('phone-drawer-nav-vault'));
    await tick();
    expect(routerStore.settingsOpen).toBe(true);
    expect(routerStore.settingsTab).toBe('vault');
    expect(screen.getByTestId('phone-subpage-vault')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('phone-topbar-back'));
    await tick();
    expect(routerStore.settingsOpen).toBe(true);
    expect(routerStore.settingsTab).toBe('devices');

    // Switching back to master via center portal tap clears settingsOpen
    const centerBtn = screen.getByTestId('phone-nav-master');
    await fireEvent.pointerDown(centerBtn, { pointerId: 9, clientX: 180, clientY: 800 });
    await fireEvent.pointerUp(centerBtn, { pointerId: 9, clientX: 180, clientY: 800 });
    await tick();
    expect(routerStore.settingsOpen).toBe(false);
    v.unmount();

    // 2g: home preserves ALL projects board intact & portrait tab/subpage changes sync back to routerStore
    routerStore.activePane = 'home';
    routerStore.homeScopeAll = false;
    v = render(CompactShell, { props: { metrics: DEFAULT_PHONE_METRICS } });
    await tick();
    expect(routerStore.homeScopeAll).toBe(true);
    expect(screen.getByTestId('phone-project-card-1')).toBeTruthy();
    expect(screen.getByTestId('phone-project-card-2')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('phone-nav-library'));
    await tick();
    expect(routerStore.activePane).toBe('files');
    await fireEvent.click(screen.getByTestId('phone-nav-approvals'));
    await tick();
    expect(routerStore.activePane).toBe('tasks');
    await fireEvent.click(screen.getByTestId('phone-drawer-open-btn'));
    await tick();
    await fireEvent.click(screen.getByTestId('phone-drawer-nav-usage'));
    await tick();
    expect(routerStore.activePane).toBe('usage');
    v.unmount();
  });

  it('3) 6160 Mobile Utilization Whitelist Edit: tapping per-project phone-proj-utilization-1 opens sheet and saves via tasksStore (0 shells/wide import)', async () => {
    const masterSrc = fs.readFileSync(path.join(UI_SRC, 'shells/compact/CompactMasterStage.svelte'), 'utf8');
    expect(masterSrc).not.toContain('shells/wide');

    tasksStore.utilizationByProj = {
      1: {
        effective_busy: 1,
        effective_total: 2,
        effective_pct: 50,
        total_busy: 1,
        total_bots: 2,
        total_pct: 50,
        excluded_roles: [],
        excluded_bot_ids: [],
        updated_at_ms: 1700000000,
      },
    };
    const saveSpy = vi.spyOn(tasksStore, 'saveUtilizationWhitelist').mockResolvedValue({
      ok: true,
      projId: 1,
      utilization: {
        effective_busy: 1,
        effective_total: 1,
        effective_pct: 100,
        total_busy: 1,
        total_bots: 2,
        total_pct: 50,
        excluded_roles: ['qa'],
        excluded_bot_ids: [12],
        updated_at_ms: 1700000001,
      },
    });

    const view = render(CompactMasterStage, {
      props: { activeProjId: 1, onSelectProject: vi.fn(), onOpenChat: vi.fn(), onOpenBotSpace: vi.fn() },
    });
    await tick();

    expect(screen.queryByTestId('phone-master-utilization')).toBeNull();
    const utilBtn = screen.getByTestId('phone-proj-utilization-1');
    expect(utilBtn.tagName).toBe('BUTTON');
    expect(utilBtn.textContent?.trim()).toBe('负载 1/2');
    await fireEvent.click(utilBtn);
    await tick();
    expect(screen.getByTestId('phone-util-whitelist-sheet')).toBeTruthy();

    expect(screen.queryByTestId('phone-util-role-qa')).toBeNull();
    await fireEvent.click(screen.getByTestId('phone-util-bot-12'));
    await fireEvent.click(screen.getByTestId('phone-util-save'));
    await waitFor(() => expect(saveSpy).toHaveBeenCalledWith(1, [], [12]));
    await waitFor(() => expect(screen.queryByTestId('phone-util-whitelist-sheet')).toBeNull());
    view.unmount();
  });

  it('4) BF-903 Android + Take Photo: capture="environment" works in both CompactChatComposer and ComposerAddContextPopover on mobile/touch', async () => {
    mockHostBridge({ isControlOnly: true, hostPlatform: 'android', formFactor: 'phone' });
    const onAddCompactFiles = vi.fn();
    const compactView = render(CompactChatComposer, {
      props: {
        convId: 101,
        projId: 1,
        draftText: '',
        isStreaming: false,
        sending: false,
        sendError: null,
        modelChipLabel: 'GPT-5',
        permLabel: '默认',
        onDraftChange: vi.fn(),
        onSend: vi.fn(),
        onStop: vi.fn(),
        onAddFiles: onAddCompactFiles,
      },
    });
    await fireEvent.click(screen.getByTestId('phone-composer-attach-btn'));
    await tick();
    expect(screen.getByTestId('phone-add-ctx-camera').textContent).toContain('拍照');
    const compactCamInput = screen.getByTestId('phone-camera-file-input') as HTMLInputElement;
    expect(compactCamInput.getAttribute('accept')).toBe('image/*');
    expect(compactCamInput.getAttribute('capture')).toBe('environment');
    const photo = new File(['jpg-bytes'], 'snap.jpg', { type: 'image/jpeg' });
    Object.defineProperty(compactCamInput, 'files', { value: [photo], configurable: true });
    await fireEvent.change(compactCamInput);
    expect(onAddCompactFiles).toHaveBeenCalledWith([photo], 'image');
    compactView.unmount();

    const onAddDesktopAtts = vi.fn();
    const popView = render(ComposerAddContextPopover, {
      props: { onAddAttachments: onAddDesktopAtts, onInsertPrefix: vi.fn() },
    });
    await tick();
    expect(screen.getByTestId('ctx-action-camera').textContent).toContain('拍照');
    const wideCamInput = screen.getByTestId('composer-camera-file-input') as HTMLInputElement;
    expect(wideCamInput.getAttribute('accept')).toBe('image/*');
    expect(wideCamInput.getAttribute('capture')).toBe('environment');
    Object.defineProperty(wideCamInput, 'files', { value: [photo], configurable: true });
    await fireEvent.change(wideCamInput);
    expect(onAddDesktopAtts).toHaveBeenCalledTimes(1);
    popView.unmount();
  });

  it('5) Carpet-Fix CS-A: Library ZIP/PDF routes to WorkbenchOverlay preview_full (BF-976/979), perspective label below button (BF-964), and ChatConvSwitcher above ChatAcpToast (BF-975)', async () => {
    const onOpenPreviewUrl = vi.fn();
    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.attach.list') {
        return {
          ok: true,
          result: {
            items: [
              { id: 901, proj_id: 1, name: 'golden_nested_bundle.zip', mime_type: 'application/zip', size_bytes: 776, created_at_ms: 1700000000000 },
            ],
          },
        };
      }
      if (req.method === 'tool.file.preview_token') {
        return { ok: true, result: { url: 'http://127.0.0.1:41689/file/tok_zip_901' } };
      }
      return { ok: true, result: { items: [], messages: [], schedules: [], plugins: [] } };
    });

    routerStore.activePane = 'files';
    const view = render(CompactShell, { props: { metrics: DEFAULT_PHONE_METRICS, onOpenPreviewUrl } });
    await waitFor(() => expect(screen.getByTestId('phone-lib-file-901')).toBeTruthy());
    await fireEvent.click(screen.getByTestId('phone-lib-file-901'));

    await waitFor(() => expect(mediaPreviewStore.workbenchFile?.attachId).toBe(901));
    expect(mediaPreviewStore.workbenchFile?.name).toBe('golden_nested_bundle.zip');
    expect(onOpenPreviewUrl).not.toHaveBeenCalled();
    await waitFor(() => expect(screen.getByTestId('phone-bot-space-overlay').getAttribute('data-mode')).toBe('preview_full'));
    view.unmount();
    mediaPreviewStore.clearWorkbenchFile();
    filesStore.items = [];

    // BF-993 (supersedes BF-964): standalone .ph-perspective-label & .ph-perspective-btn uprooted into unified ChatConvSwitcher menu
    const chatCss = fs.readFileSync(path.join(UI_SRC, 'shells/compact/compact_chat.css'), 'utf8');
    expect(chatCss).not.toContain('.ph-perspective-label');
    expect(chatCss).not.toContain('.ph-perspective-btn');

    // BF-975: ChatConvSwitcher above ChatAcpToast without breaking var(--z-toast) guard
    const swCss = fs.readFileSync(path.join(UI_SRC, 'components/chat/chat_conv_switcher.css'), 'utf8');
    const toastSrc = fs.readFileSync(path.join(UI_SRC, 'components/chat/ChatAcpToast.svelte'), 'utf8');
    expect(swCss).toMatch(/\.bf-sw\s*\{[^}]*z-index:\s*calc\(var\(--z-toast\)\s*\+\s*1\);/s);
    expect(swCss).toMatch(/\.bf-drop-menu\s*\{[^}]*z-index:\s*calc\(var\(--z-toast\)\s*\+\s*2\);/s);
    expect(toastSrc).toContain('z-index: var(--z-toast);');
    expect(toastSrc).toContain(':global(.bf-chat:has(.bf-drop-menu)) .bf-acp-toast');

    // BF-989 (1)(2)(3): Pair modal full-viewport opaque portrait sheet, Dock .ph-scroll bottom clearance, chat scroll-bottom centered & timeline clearance
    const pairCss = fs.readFileSync(path.join(UI_SRC, 'components/modals/control_only_pair_modal.css'), 'utf8');
    const shellCss = fs.readFileSync(path.join(UI_SRC, 'shells/compact/compact_shell.css'), 'utf8');
    expect(pairCss).toMatch(/@media\s*\(max-width:\s*640px\)\s*\{[\s\S]*\.bf-pair-card\s*\{[^}]*width:\s*100vw;[^}]*height:\s*calc\(100dvh\s*-\s*var\(--bf-kb-inset,\s*0px\)\);/s);
    expect(pairCss).toMatch(/html\[data-shell-mode='phone_portrait'\]\s+\.bf-pair-card\s*\{[^}]*height:\s*calc\(100dvh\s*-\s*var\(--bf-kb-inset,\s*0px\)\);/s);
    expect(shellCss).toMatch(/\.ph-scroll\s*\{[^}]*padding-bottom:\s*calc\(104px\s*\+\s*var\(--bf-safe-bottom,\s*0px\)\);/s);
    // BF-1101: restored centered 40px scroll-bottom button (left:50%; right:auto; bottom:12px; transform:translateX(-50%))
    expect(chatCss).toMatch(/\.ph-scroll-bottom-btn\s*\{[^}]*left:\s*50%;[^}]*right:\s*auto;[^}]*bottom:\s*12px;[^}]*transform:\s*translateX\(-50%\);/s);
    expect(chatCss).toMatch(/\.ph-chat-stream\s*\{[^}]*padding:\s*12px 14px 56px;[^}]*scroll-padding-top:\s*12px;[^}]*scroll-padding-bottom:\s*56px;/s);
  });

  it('BF-991: iPhone bottom dock raises clearance above Home Indicator, center plushie clears pager dots & SidebarBotRow vertically centers indicators on .bf-bot-row', () => {
    const chromeCss = fs.readFileSync(path.join(UI_SRC, 'shells/compact/compact_chrome.css'), 'utf8');
    const dockHostBlock = chromeCss.match(/^\.ph-dock-host\s*\{[^}]*\}/m)?.[0] ?? '';
    expect(dockHostBlock).not.toContain('- 18px');
    expect(dockHostBlock).toContain('padding: 0 12px max(12px, calc(var(--bf-safe-bottom, 0px) - 4px));');
    expect(dockHostBlock).toContain(
      'padding-bottom: max(12px, calc(max(env(safe-area-inset-bottom, 0px), var(--bf-safe-bottom, 0px)) - 4px));',
    );
    // BF-1109: Android/HarmonyOS tight bottom dock clearance matching iOS
    expect(chromeCss).toMatch(
      /html\[data-host-platform='android'\]\s+\.ph-dock-host[\s\S]*?padding-bottom:\s*max\(8px,\s*calc\(var\(--bf-safe-bottom,\s*0px\)\s*-\s*4px\)\);/,
    );
    const centerBtnBlock = chromeCss.match(/^\.ph-dock-center-btn\s*\{[^}]*\}/m)?.[0] ?? '';
    expect(centerBtnBlock).toContain('bottom: 13px;');

    const rowView = render(SidebarBotRow, {
      props: {
        projId: 1,
        bot: normalizeBot({ id: 26412, proj_id: 1, name: '前端架构师', role: 'foreman', vendor: 'agy', dm_conv_id: 264 }),
        mode: 'lead',
        isDirector: false,
        unread: true,
        busySubCount: 1,
        onSelectBot: vi.fn(),
        onOpenBotMenu: vi.fn(),
      },
    });
    const rowBtn = screen.getByTestId('sidebar-bot-26412');
    const indicators = screen.getByTestId('sidebar-bot-indicators-26412');
    expect(indicators.parentElement).toBe(rowBtn);
    expect(indicators.closest('.bf-tree-bot-top')).toBeNull();
    expect(rowBtn.classList.contains('bf-bot-row')).toBe(true);
    rowView.unmount();
  });
});
