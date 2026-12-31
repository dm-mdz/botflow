// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { clusterStore } from '../bindings/cluster.svelte';
import { connStore } from '../bindings/conn.svelte';
import { filesStore } from '../bindings/files.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { todosStore } from '../bindings/todos.svelte';
import ChatSearchBar from '../components/chat/ChatSearchBar.svelte';
import PrefsSettingsPane from '../components/settings/settings/PrefsSettingsPane.svelte';
import VaultSettingsPane from '../components/settings/settings/VaultSettingsPane.svelte';
import ApprovalsCenterPane from '../components/workbench/tasks/ApprovalsCenterPane.svelte';
import CompactDevicesTab from '../shells/compact/CompactDevicesTab.svelte';
import CompactLibraryTab from '../shells/compact/CompactLibraryTab.svelte';
import { assertTargetFilesZeroCssIssues } from './css_isolation_audit';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(process.cwd(), 'src');
const REPO_ROOT = path.resolve(process.cwd(), '../..');
const readUi = (rel: string): string => fs.readFileSync(path.join(UI_SRC_ROOT, rel), 'utf8');

describe('UX-D: BF-1039 (Library PTR/Search/Skeleton/Gallery), BF-1040 (Clear/Lock/Haptics/Touch/24px Pills) & QA P2 Path Hardening', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    mediaPreviewStore.closeLightbox();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    mediaPreviewStore.closeLightbox();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('BF-1039: CompactLibraryTab shows loading skeleton without empty flicker, filters via search + explicit clear, attaches PTR & passes multi-image gallery to lightbox', async () => {
    let resolveList!: (val: unknown) => void;
    const listPending = new Promise((r) => { resolveList = r; });

    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.attach.list') return listPending as never;
      return { ok: true, result: {} };
    });

    const view = render(CompactLibraryTab, { activeProjId: 7 });
    await waitFor(() => {
      expect(screen.getByTestId('phone-library-skeleton')).toBeTruthy();
      expect(screen.queryByTestId('phone-library-empty')).toBeNull();
    });

    resolveList({
      ok: true,
      result: {
        items: [
          { id: 101, proj_id: 7, name: 'alpha_photo.png', mime_type: 'image/png', size_bytes: 2048, sha256: 'aa', created_ms: 1700000001000 },
          { id: 102, proj_id: 7, name: 'beta_photo.jpg', mime_type: 'image/jpeg', size_bytes: 4096, sha256: 'bb', created_ms: 1700000002000 },
          { id: 103, proj_id: 7, name: 'architecture.md', mime_type: 'text/markdown', size_bytes: 1024, sha256: 'cc', created_ms: 1700000003000 },
        ],
      },
    });

    await waitFor(() => {
      expect(screen.queryByTestId('phone-library-skeleton')).toBeNull();
      expect(screen.getByTestId('phone-library-count').textContent?.trim()).toBe('3');
    });

    // Filename search + explicit clear button
    const searchIn = screen.getByTestId('phone-library-search-input') as HTMLInputElement;
    expect(screen.queryByTestId('phone-library-search-clear')).toBeNull();
    await fireEvent.input(searchIn, { target: { value: 'beta' } });
    expect(screen.getByTestId('phone-library-count').textContent?.trim()).toBe('1');
    expect(screen.getByTestId('phone-library-search-clear')).toBeTruthy();

    await fireEvent.click(screen.getByTestId('phone-library-search-clear'));
    expect(searchIn.value).toBe('');
    expect(screen.getByTestId('phone-library-count').textContent?.trim()).toBe('3');

    // Clicking second image passes full 2-image gallery & galleryIndex=1
    await fireEvent.click(screen.getByTestId('phone-lib-file-102'));
    expect(mediaPreviewStore.lightbox?.name).toBe('beta_photo.jpg');
    expect(mediaPreviewStore.lightbox?.gallery?.map((g) => g.name)).toEqual(['alpha_photo.png', 'beta_photo.jpg']);
    expect(mediaPreviewStore.lightbox?.galleryIndex).toBe(1);

    // Pull-to-refresh indicator & attachTouchPullRefresh present
    expect(screen.getByTestId('phone-library-ptr')).toBeTruthy();
    const libSrc = readUi('shells/compact/CompactLibraryTab.svelte');
    expect(libSrc).toContain('attachTouchPullRefresh');

    view.unmount();
    filesStore.items = [];
  });

  it('BF-1039 + BF-1040: CompactDevicesTab shows loading skeleton when connecting with 0 nodes; ApprovalsCenterPane guards double-tap with answeringIds lock, emits feedback & shows skeleton during refresh', async () => {
    // 1) CompactDevicesTab loading skeleton while reconnecting
    clusterStore.nodes = [];
    connStore.status = 'reconnecting';
    const devView = render(CompactDevicesTab, { onOpenRemoteDesk: vi.fn(), onOpenPairEnroll: vi.fn() });
    expect(screen.getByTestId('phone-devices-skeleton')).toBeTruthy();
    expect(screen.queryByTestId('phone-devices-empty')).toBeNull();
    devView.unmount();
    connStore.status = 'offline';

    // 2) ApprovalsCenterPane per-item double-tap answeringIds lock & action feedback
    let resolveAnswer!: () => void;
    let answerCalls = 0;
    const answerSpy = vi.spyOn(todosStore, 'answer').mockImplementation(
      () => new Promise<void>((r) => { answerCalls += 1; resolveAnswer = r; }),
    );

    todosStore.items = [
      {
        id: 501,
        projId: 10,
        botId: 2,
        kind: 'approval',
        title: 'Approve command execution',
        detail: 'npm test',
        status: 'PENDING',
        createdAtMs: 1700000000000,
      } as never,
    ];

    const appView = render(ApprovalsCenterPane, { projId: 10, initialTab: 'pending' });
    const allowBtn = screen.getByTestId('approvals-allow-501') as HTMLButtonElement;
    await fireEvent.click(allowBtn);
    await tick();
    expect(allowBtn.disabled).toBe(true);
    await fireEvent.click(allowBtn);
    expect(answerCalls).toBe(1);

    resolveAnswer();
    await waitFor(() => {
      expect(screen.getByTestId('approvals-batch-feedback').textContent).toContain('已批准');
    });
    answerSpy.mockRestore();

    // 3) ApprovalsCenterPane refresh loading skeleton when empty
    todosStore.items = [];
    let resolveRefresh!: () => void;
    const refreshSpy = vi.spyOn(todosStore, 'refresh').mockImplementation(
      () => new Promise<void>((r) => { resolveRefresh = r; }),
    );
    const decSpy = vi.spyOn(tasksStore, 'refreshDecisions').mockResolvedValue(undefined as never);
    const taskSpy = vi.spyOn(tasksStore, 'refresh').mockResolvedValue(undefined as never);

    await fireEvent.click(screen.getByTestId('approvals-refresh-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('approvals-loading-skeleton')).toBeTruthy();
      expect(screen.queryByTestId('approvals-pending-empty')).toBeNull();
    });
    resolveRefresh();
    await waitFor(() => {
      expect(screen.getByTestId('approvals-pending-empty')).toBeTruthy();
    });

    refreshSpy.mockRestore();
    decSpy.mockRestore();
    taskSpy.mockRestore();
    appView.unmount();
  });

  it('BF-1040: ChatSearchBar & VaultSettingsPane expose explicit clear buttons; PrefsSettingsPane fires subtle mobile haptic on toggle', async () => {
    // 1) ChatSearchBar explicit clear button
    const searchView = render(ChatSearchBar, { open: true, convId: 99, onClose: vi.fn(), onJumpMessage: vi.fn() });
    const csIn = screen.getByTestId('chat-search-input') as HTMLInputElement;
    expect(screen.queryByTestId('chat-search-clear')).toBeNull();
    await fireEvent.input(csIn, { target: { value: 'hello' } });
    expect(screen.getByTestId('chat-search-clear')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('chat-search-clear'));
    expect(csIn.value).toBe('');
    expect(screen.queryByTestId('chat-search-clear')).toBeNull();
    searchView.unmount();

    // 2) VaultSettingsPane explicit clear button
    mockRpcTransport(async () => ({ ok: true, result: { items: [] } }));
    const vaultView = render(VaultSettingsPane);
    const vsIn = screen.getByTestId('vault-search-input') as HTMLInputElement;
    expect(screen.queryByTestId('vault-search-clear')).toBeNull();
    await fireEvent.input(vsIn, { target: { value: 'github' } });
    expect(screen.getByTestId('vault-search-clear')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('vault-search-clear'));
    expect(vsIn.value).toBe('');
    expect(screen.queryByTestId('vault-search-clear')).toBeNull();
    vaultView.unmount();

    // 3) PrefsSettingsPane triggers subtle selection haptic on toggle/mode changes
    const hapticSpy = vi.fn(async () => ({ ok: true }));
    (window as unknown as { bfHost?: unknown }).bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      triggerHaptic: hapticSpy,
    };
    const prefsView = render(PrefsSettingsPane);
    await fireEvent.click(screen.getByTestId('settings-process-fold-always_fold'));
    expect(hapticSpy).toHaveBeenCalledWith('selection');
    prefsView.unmount();
  });

  it('BF-1040 (#90996 24px pills, touch ergonomics) + QA P2 safePath hardening & CSS isolation zero-regression', () => {
    // 1) Global touch-action: manipulation & >=40px mobile touch targets
    const shellCss = readUi('shells/compact/compact_shell.css');
    expect(shellCss).toContain('touch-action: manipulation;');
    expect(shellCss).toMatch(/\.bf-phone-shell\s+\.ph-topbar\s+\.ph-circle-btn\s*\{[^}]*min-width:\s*40px;[^}]*min-height:\s*40px;/s);

    const devSrc = readUi('shells/compact/CompactDevicesTab.svelte');
    expect(devSrc).toMatch(/\.ph-enroll-btn\s*\{[^}]*min-height:\s*40px;/s);
    expect(devSrc).toMatch(/\.ph-dev-remote-cta\s*\{[^}]*min-height:\s*40px;/s);

    const acCss = readUi('components/workbench/tasks/approvals_center_pane.css');
    expect(acCss).toMatch(/\.bf-ac\.is-portrait\s+\.bf-ac-tab\s*\{[^}]*min-height:\s*40px;[^}]*touch-action:\s*manipulation;/s);

    const mdSrc = readUi('components/common/SafeMarkdown.svelte');
    expect(mdSrc).toMatch(/\.bf-code-act-btn,\s*\.bf-code-copy-btn\s*\{[^}]*min-height:\s*40px;[^}]*touch-action:\s*manipulation;/s);

    // 2) #90996 two <24px desktop pills bumped >=26px
    const homeSrc = readUi('shells/wide/home/HomePane.svelte');
    expect(homeSrc).toMatch(/\.bf-mode-seg-btn\s*\{\s*min-height:\s*26px;\s*\}/);

    const tbSrc = readUi('components/common/TitleBar.svelte');
    expect(tbSrc).toMatch(/\.bf-tb-bb\s*\{\s*min-height:\s*26px;\s*\}/);

    // 3) QA P2 advisory: verify_ui_shift_left_gates.mjs prefix-collision hardened safePath check
    const gateScript = fs.readFileSync(path.join(REPO_ROOT, 'tools/verify/verify_ui_shift_left_gates.mjs'), 'utf8');
    expect(gateScript).toContain('safePath !== distRoot && !safePath.startsWith(distRoot + path.sep)');

    // 4) Zero CSS isolation / orphan regressions
    const iso = assertTargetFilesZeroCssIssues(UI_SRC_ROOT, [
      'shells/compact/CompactLibraryTab.svelte',
      'shells/compact/CompactDevicesTab.svelte',
      'shells/compact/compact_shell.css',
      'components/workbench/tasks/approvals_center_pane.css',
      'components/chat/ChatSearchBar.svelte',
      'components/settings/settings/VaultSettingsPane.svelte',
      'components/common/SafeMarkdown.svelte',
      'shells/wide/home/HomePane.svelte',
      'components/common/TitleBar.svelte',
    ]);
    expect(iso.collisionsInvolvingTargets).toEqual([]);
    expect(iso.globalInCssInTargets).toEqual([]);
    expect(iso.orphansInTargets).toEqual([]);
  });
});
