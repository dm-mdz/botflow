import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { chatStore } from '../bindings/chat.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot, normalizeProject } from '../bindings/workspace_normalizers';
import CompactShell from '../shells/compact/CompactShell.svelte';
import CompactWorkbenchOverlay from '../shells/compact/CompactWorkbenchOverlay.svelte';
import { DEFAULT_PHONE_METRICS } from '../shells/compact/compact_types';
import { mockRpcTransport, resetTestHarness } from './test_harness';

function seedBot(): void {
  workspaceStore.projects = [
    normalizeProject({ id: 1, name: 'BotFlow', work_dir: '/repo', manager_bot_id: 42 }),
  ];
  workspaceStore.bots = [
    normalizeBot({
      id: 42,
      proj_id: 1,
      name: '小助理',
      role: '研发搭档',
      vendor: 'agy',
      exec_device_id: 'dev-mac',
    }),
  ];
  routerStore.projId = 1;
  routerStore.workbenchTab = 'dynamic';
}

describe('Train-4 WB-4 (T4-ISS-20 / BF-914): Classic f03e761b Bot Space Drop-Sheet Parity & Full-Height Preview', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    seedBot();
    mockRpcTransport(async () => ({ ok: true, result: { items: [] } }));
  });

  afterEach(() => {
    cleanup();
    mediaPreviewStore.clearWorkbenchFile();
    routerStore.workbenchTab = 'dynamic';
    mockRpcTransport(null);
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('reuses landscape WorkbenchPane 1:1 (56px interactive BotAvatar + 3 DRAWER_PILLS 动态/资料库/电脑 + phone-bot-space-close, 0 .ph-bs-head/.ph-bs-tabs) inside top-anchored drop-sheet with outside-tap dismiss and elastic retract', async () => {
    vi.useFakeTimers();
    const onClose = vi.fn();
    const view = render(CompactWorkbenchOverlay, {
      props: { open: true, botId: 42, projId: 1, onClose },
    });
    await tick();
    await Promise.resolve();
    await tick();

    const overlay = screen.getByTestId('phone-bot-space-overlay');
    expect(overlay.getAttribute('data-mode')).toBe('drop_sheet');
    expect(overlay.classList.contains('is-preview-full')).toBe(false);

    // 1:1 landscape WorkbenchPane header reuse (NO duplicate .ph-bs-head / .ph-bs-tabs!)
    expect(view.container.querySelector('.ph-bs-head')).toBeNull();
    expect(view.container.querySelector('.ph-bs-tabs')).toBeNull();
    expect(screen.queryByTestId('phone-bot-space-header')).toBeNull();
    expect(screen.queryByTestId('phone-bot-space-tabs')).toBeNull();

    const wbPane = screen.getByTestId('workbench-pane');
    expect(wbPane.classList.contains('is-portrait')).toBe(true);
    const botBtn = screen.getByTestId('workbench-bot-chat-btn');
    expect(botBtn.textContent).toContain('小助理');
    const avatar = botBtn.querySelector('[data-testid="bot-avatar"]') as HTMLElement | null;
    expect(avatar).toBeTruthy();
    expect(avatar?.style.width).toBe('56px');
    expect(screen.getByTestId('phone-bot-space-close')).toBeTruthy();

    // Exact 3 landscape DRAWER_PILLS (动态 | 资料库 | 电脑) sync directly to routerStore.workbenchTab
    const pills = wbPane.querySelectorAll('.bf-wb-pills [role="tab"]');
    expect(pills).toHaveLength(3);
    expect(screen.getByTestId('wb-pill-dynamic')).toBeTruthy();
    expect(screen.getByTestId('wb-pill-library')).toBeTruthy();
    expect(screen.getByTestId('wb-pill-computer')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('wb-pill-library'));
    await tick();
    expect(routerStore.workbenchTab).toBe('library');
    expect(screen.getByTestId('bot-library-tab')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('wb-pill-computer'));
    await tick();
    expect(routerStore.workbenchTab).toBe('computer');

    // Outside-tap on dim backdrop below drop-sheet dismisses cleanly
    await fireEvent.click(screen.getByTestId('phone-bot-space-backdrop'));
    expect(onClose).toHaveBeenCalledTimes(1);

    // Circular X button closes cleanly
    await fireEvent.click(screen.getByTestId('phone-bot-space-close'));
    expect(onClose).toHaveBeenCalledTimes(2);

    // Retract animation cleans up cleanly after 260ms
    await view.rerender({ open: false, botId: 42, projId: 1, onClose });
    await tick();
    expect(view.container.querySelector('.ph-wb-overlay.is-closing')).toBeTruthy();
    vi.advanceTimersByTime(270);
    await tick();
    expect(view.container.querySelector('.ph-wb-overlay')).toBeNull();
    view.unmount();
  });

  it('switches to unobstructed full-height preview mode when workbenchTab === "preview" (file:/// & ChatFileCard)', async () => {
    routerStore.workbenchTab = 'preview';
    mediaPreviewStore.openWorkbenchFile({
      path: '/repo/design.pdf',
      name: 'design.pdf',
      kind: 'pdf',
      url: 'http://127.0.0.1:41689/preview/design.pdf',
      mimeType: 'application/pdf',
      sizeBytes: 2048,
    });

    const onClose = vi.fn();
    const view = render(CompactWorkbenchOverlay, {
      props: { open: true, botId: 42, projId: 1, onClose },
    });
    await tick();

    const overlay = screen.getByTestId('phone-bot-space-overlay');
    expect(overlay.getAttribute('data-mode')).toBe('preview_full');
    expect(overlay.classList.contains('is-preview-full')).toBe(true);
    expect(view.container.querySelector('.ph-bs-head')).toBeNull();
    expect(screen.getByTestId('workbench-pane')).toBeTruthy();
    // 0 double header in fullscreen preview: outer WorkbenchPane header hidden, MediaPreviewTab top bar owns close
    expect(view.container.querySelector('.bf-wb-top')).toBeNull();
    expect(screen.getByTestId('media-preview-close-btn')).toBeTruthy();
    view.unmount();
  });

  it('enforces 1:1 WorkbenchPane reuse, 0 double header in preview, drop-sheet geometry, elastic 300ms/260ms animation, LOC <= 140, and zero backdrop-filter', () => {
    const src = fs.readFileSync(
      path.resolve(__dirname, '../shells/compact/CompactWorkbenchOverlay.svelte'),
      'utf8',
    );
    expect(src.split('\n').length).toBeLessThanOrEqual(140);
    expect(src).toContain('portraitMode={true} hideHeader={isPreviewFull}');
    expect(src).not.toContain('ph-bs-head');
    expect(src).not.toContain('ph-bs-tabs');
    expect(src).toContain('max-height: 82dvh');
    expect(src).toContain('border-bottom-left-radius: 22px');
    expect(src).toContain('border-bottom-right-radius: 22px');
    expect(src).toContain('300ms cubic-bezier(0.22, 1, 0.36, 1)');
    expect(src).toContain('260ms cubic-bezier(0.4, 0, 0.2, 1)');
    expect(src).toMatch(
      /\.ph-wb-overlay\.is-preview-full\s*\{[^}]*padding-top:\s*max\(env\(safe-area-inset-top,\s*0px\),\s*var\(--bf-safe-top,\s*0px\)\);[^}]*box-sizing:\s*border-box;/s,
    );
    expect(src).not.toMatch(/backdrop-filter/i);
  });

  it('P1-BF914-BOTSPACE-STUCK-PREVIEW: preview close restores lastNonPreviewTab w/o retract flash & subsequent Bot Avatar tap opens drop_sheet (incl. cold-stuck preview)', async () => {
    vi.useFakeTimers();
    chatStore.conversations = [
      { id: 501, projId: 1, title: '小助理', kind: 'dm_human', isGroup: false, dissolved: false, unreadCount: 0, memberBotIds: [42] },
    ];
    routerStore.selectedBotId = 42;
    routerStore.workbenchTab = 'library';

    const view = render(CompactShell, {
      props: { metrics: DEFAULT_PHONE_METRICS, initialChatConvId: 501 },
    });
    await tick();

    // 1. Open file preview -> CompactWorkbenchOverlay switches to full-height preview_full
    mediaPreviewStore.openWorkbenchFile({
      path: '/repo/spec.pdf',
      name: 'spec.pdf',
      kind: 'pdf',
      url: 'http://127.0.0.1:41689/preview/spec.pdf',
      mimeType: 'application/pdf',
      sizeBytes: 4096,
      projId: 1,
      botId: 42,
    });
    await tick();
    await Promise.resolve();
    await tick();

    const previewOverlay = screen.getByTestId('phone-bot-space-overlay');
    expect(previewOverlay.getAttribute('data-mode')).toBe('preview_full');
    expect(previewOverlay.classList.contains('is-preview-full')).toBe(true);

    // 2. Close preview via MediaPreviewTab close button (0 double header) -> resets workbenchTab back to 'library', clears workbenchFile, and keeps preview_full latched during 260ms retract
    await fireEvent.click(screen.getByTestId('media-preview-close-btn'));
    await tick();
    expect(routerStore.workbenchTab).toBe('library');
    expect(mediaPreviewStore.workbenchFile).toBeNull();
    const closingEl = view.container.querySelector('.ph-wb-overlay.is-closing');
    expect(closingEl?.classList.contains('is-preview-full')).toBe(true);
    expect(view.container.querySelector('.ph-bs-head')).toBeNull();

    vi.advanceTimersByTime(270);
    await tick();
    expect(view.container.querySelector('.ph-wb-overlay')).toBeNull();

    // 3. Tap Chat Header Bot Avatar -> opens 1:1 WorkbenchPane drop_sheet (NOT stuck preview_full!)
    await fireEvent.click(screen.getByTestId('phone-chat-botspace-trigger'));
    await tick();
    await Promise.resolve();
    await tick();
    const dropOverlay = screen.getByTestId('phone-bot-space-overlay');
    expect(dropOverlay.getAttribute('data-mode')).toBe('drop_sheet');
    expect(dropOverlay.classList.contains('is-preview-full')).toBe(false);
    expect(screen.getByTestId('workbench-bot-chat-btn')).toBeTruthy();
    expect(screen.getByTestId('wb-pill-dynamic')).toBeTruthy();
    expect(screen.getByTestId('wb-pill-library')).toBeTruthy();
    expect(screen.getByTestId('wb-pill-computer')).toBeTruthy();

    // Backdrop click dismisses cleanly
    await fireEvent.click(screen.getByTestId('phone-bot-space-backdrop'));
    await tick();
    vi.advanceTimersByTime(270);
    await tick();
    expect(screen.queryByTestId('phone-bot-space-overlay')).toBeNull();

    // 4. Cold-stuck guard: routerStore.workbenchTab === 'preview' before Bot Avatar tap -> opens drop_sheet & resets away from 'preview'
    view.unmount();
    routerStore.workbenchTab = 'preview';
    const coldView = render(CompactShell, {
      props: { metrics: DEFAULT_PHONE_METRICS, initialChatConvId: 501 },
    });
    await tick();
    await fireEvent.click(screen.getByTestId('phone-chat-botspace-trigger'));
    await tick();
    await Promise.resolve();
    await tick();
    expect(routerStore.workbenchTab).toBe('dynamic');
    const coldOverlay = screen.getByTestId('phone-bot-space-overlay');
    expect(coldOverlay.getAttribute('data-mode')).toBe('drop_sheet');
    expect(coldOverlay.classList.contains('is-preview-full')).toBe(false);
    expect(screen.getByTestId('workbench-bot-chat-btn')).toBeTruthy();
    coldView.unmount();
  });
});
