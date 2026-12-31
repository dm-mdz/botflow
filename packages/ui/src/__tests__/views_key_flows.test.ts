import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';
import { FRAME_FLAGS } from '@botflow/core/protocol';
import { overlayGate } from '../bindings/overlay_gate.svelte';
import { routerStore } from '../bindings/router.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import BotModal from '../components/modals/BotModal.svelte';
import NotificationDrawer from '../shells/wide/sidebar/NotificationDrawer.svelte';
import SecureStoreModal from '../components/modals/SecureStoreModal.svelte';
import { mockRpcTransport } from './test_harness';

describe('Key UI flows (R01-R12)', () => {
  // BF-500:
  // Old expectation: ComposerBar rendered an inline '直发音频' label directly on the toolbar.
  // New expectation: Toolbar mic slot now hosts ComposerVoiceButton (composer-voice-btn), while the cap_audio-gated audio file picker (composer-audio-file-input & ctx-action-audio) lives inside the '+' ComposerAddContextPopover; zero interrupt-send button remains unchanged.
  it('ComposerBar gates audio file entry in + menu strictly from cap_audio and has zero interrupt-send button', () => {
    workspaceStore.bots = [
      {
        id: 1,
        projId: 1,
        groupId: null,
        name: 'Gemini Bot',
        role: '助手',
        vendor: 'gemini',
        model: 'gemini-2.5-pro',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: false,
        sortOrder: 0,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'dev-1',
        bindEpoch: 1,
        extraDirs: [],
      },
      {
        id: 2,
        projId: 1,
        groupId: null,
        name: 'Claude Bot',
        role: '助手',
        vendor: 'claude',
        model: 'claude-sonnet-4-5',
        reasoningTier: 'medium',
        permMode: 'default',
        isManager: false,
        sortOrder: 1,
        hidden: false,
        pinned: false,
        handoffSummary: '',
        execDeviceId: 'dev-1',
        bindEpoch: 1,
        extraDirs: [],
      },
    ];

    const first = render(ComposerBar, { convId: 1, botId: 1 });
    expect(screen.getByTestId('composer-voice-btn')).toBeTruthy();
    expect(screen.getByTestId('composer-audio-file-input')).toBeTruthy();
    expect(screen.getByTestId('ctx-action-audio')).toBeTruthy();
    expect(screen.queryByText(/立即发送/)).toBeNull();
    first.unmount();

    const second = render(ComposerBar, { convId: 2, botId: 2 });
    expect(screen.getByTestId('composer-voice-btn')).toBeTruthy();
    expect(screen.queryByTestId('composer-audio-file-input')).toBeNull();
    expect(screen.queryByTestId('ctx-action-audio')).toBeNull();
    second.unmount();
  });

  it('BotModal dynamically shows/hides extraDirs section based on cap_extra_dirs', async () => {
    routerStore.botModalMode = 'create';
    render(BotModal);

    // Default vendor is claude (cap_extra_dirs: true)
    expect(screen.getByTestId('extra-dirs-section')).toBeTruthy();

    // Switch to deepseek (cap_extra_dirs: false) -> extraDirs section hidden
    const vendorSelect = screen.getByTestId('bot-vendor-select') as HTMLSelectElement;
    await fireEvent.change(vendorSelect, { target: { value: 'deepseek' } });
    expect(screen.queryByTestId('extra-dirs-section')).toBeNull();
  });

  it('NotificationDrawer routes secure_store to SecureStoreModal with overlayGate & uncontrolled input wipe', async () => {
    let sentFlags = 0;
    mockRpcTransport(async (req) => {
      sentFlags = req.frameFlags;
      return { ok: true, result: { ok: true } };
    });

    todosStore.items = [
      {
        id: 77,
        projId: 1,
        convId: 5,
        botId: 1,
        kind: 'secure_store',
        title: '需要录入部署口令',
        detail: '用于安全通道签名',
        vaultKey: 'deploy_key',
        createdAtMs: Date.now(),
      },
    ];
    routerStore.notificationsOpen = true;

    render(NotificationDrawer);
    render(SecureStoreModal);

    // Drawer must NOT show direct allow button for secure_store
    expect(screen.queryByRole('button', { name: '允许一次' })).toBeNull();
    const jumpBtn = screen.getByRole('button', { name: '前往安全录入凭据' });
    await fireEvent.click(jumpBtn);

    await waitFor(() => {
      expect(routerStore.secureStoreTodoId).toBe(77);
      expect(overlayGate.activeIds.some((id) => id.startsWith('modal:secure-store'))).toBe(true);
    });

    const secretInput = screen.getByLabelText('安全凭据输入') as HTMLInputElement;
    secretInput.value = 'temp-vault-secret-999';
    const submitBtn = screen.getByRole('button', { name: '加密提交' });
    await fireEvent.click(submitBtn);

    await waitFor(() => {
      expect(sentFlags).toBe(FRAME_FLAGS.DM_FRAME_F_SENSITIVE);
      expect(secretInput.value).toBe('');
      expect(routerStore.secureStoreTodoId).toBeNull();
    });
  });
});
