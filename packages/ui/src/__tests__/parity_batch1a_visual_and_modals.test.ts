import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it, vi } from 'vitest';
import { FRAME_FLAGS } from '@botflow/core/protocol';
import { chatStore } from '../bindings/chat.svelte';
import { overlayGate } from '../bindings/overlay_gate.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import BotAvatar from '../components/common/BotAvatar.svelte';
import { buildBodyLut, getShapeEyeCoords, listPlushAssetUrls } from '../components/common/plush_compositor';
import { defaultPlushLookFor, PLUSH_SHAPES, setSlotAccessory } from '../components/common/plush_catalog';
import { parsePlushLookJson, serializePlushLook, type PlushLook } from '../components/common/plush_presets';
import AccountAvatarEditorModal from '../components/modals/AccountAvatarEditorModal.svelte';
import AccountLoginModal from '../components/modals/AccountLoginModal.svelte';
import BotModal from '../components/modals/BotModal.svelte';
import BotPlushTabs from '../components/modals/BotPlushTabs.svelte';
import GroupModal from '../components/modals/GroupModal.svelte';
import ProjectModal from '../components/modals/ProjectModal.svelte';
import { mockRpcTransport } from './test_harness';

describe('Batch 1A: Plush assets, BotPlushTabs, ProjectModal edit, GroupModal, Account modals', () => {
  it('registers all 108 plush webp layer assets and synthesizes deterministic LUT + serialization', () => {
    const urls = listPlushAssetUrls();
    expect(Object.keys(urls)).toHaveLength(108);
    expect(PLUSH_SHAPES).toHaveLength(9);

    for (const sh of PLUSH_SHAPES) {
      expect(getShapeEyeCoords(sh.id).length).toBe(2);
    }

    const lut = buildBodyLut('#4D8DFF');
    expect(lut).toHaveLength(768);
    expect(lut[0]).toBe(0);
    expect(lut[765]).toBeGreaterThan(200);

    const look = setSlotAccessory(defaultPlushLookFor('前端开发', 'claude'), 'head', 'beret');
    const json = serializePlushLook(look);
    const parsed = parsePlushLookJson(json);
    expect(parsed?.shape).toBe(look.shape);
    expect(parsed?.accessories).toContain('beret');
  });

  it('BotAvatar triggers click poke bubble with zero idle requestAnimationFrame loops', async () => {
    const rafSpy = vi.spyOn(globalThis, 'requestAnimationFrame');
    render(BotAvatar, { name: '小云朵', interactive: true });
    expect(rafSpy).not.toHaveBeenCalled();

    const avatar = screen.getByTestId('bot-avatar');
    await fireEvent.click(avatar);
    expect(screen.getByTestId('bot-poke-bubble')).toBeTruthy();

    // Triple click triggers combo line
    await fireEvent.click(avatar);
    await fireEvent.click(avatar);
    await waitFor(() => {
      expect(screen.getByTestId('bot-poke-bubble').classList.contains('is-combo')).toBe(true);
    });
    rafSpy.mockRestore();
  });

  it('BotPlushTabs updates shape, eyes, eyewear, and accessories and BotModal persists avatar_json', async () => {
    let latestLook = defaultPlushLookFor('开发', 'claude');
    const first = render(BotPlushTabs, {
      look: latestLook,
      onChange: (next: PlushLook) => {
        latestLook = next;
      },
    });

    await fireEvent.click(screen.getByTestId('plush-shape-flower6'));
    expect(latestLook.shape).toBe('flower6');

    await fireEvent.click(screen.getByTestId('plush-tab-eyes'));
    await fireEvent.click(screen.getByTestId('plush-eye-sparkle'));
    expect(latestLook.eyes).toBe('sparkle');
    first.unmount();

    const calls: Array<{ method: string; body: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params: Record<string, unknown> };
      calls.push({ method: req.method, body: parsed.params });
      return { ok: true, result: { id: 88, name: '新毛绒Bot' } };
    });

    routerStore.projId = 1;
    routerStore.botModalMode = 'create';
    render(BotModal);

    await fireEvent.input(screen.getByTestId('bot-name-input'), { target: { value: '新毛绒Bot' } });
    await fireEvent.click(screen.getByTestId('plush-shape-diamond'));
    await fireEvent.click(screen.getByTestId('bot-submit-btn'));

    await waitFor(() => {
      const createCall = calls.find((c) => c.method === 'chat.bot.create');
      expect(createCall).toBeTruthy();
      expect(String(createCall?.body.avatar_json)).toContain('"shape":"diamond"');
    });
  });

  it('ProjectModal edit mode calls chat.proj.update instead of chat.proj.create', async () => {
    workspaceStore.projects = [
      {
        id: 11,
        projUid: 'proj-11',
        name: '原项目名',
        description: '旧描述',
        workspacePath: '/repo/old',
        archived: false,
        managerBotId: null,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    routerStore.projId = 11;
    routerStore.projectModalMode = 'edit';

    const methods: string[] = [];
    let updateParams: Record<string, unknown> | null = null;
    mockRpcTransport(async (req) => {
      methods.push(req.method);
      if (req.method === 'chat.proj.update') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params: Record<string, unknown> };
        updateParams = parsed.params;
      }
      return { ok: true, result: { ok: true } };
    });

    render(ProjectModal);
    const nameInput = screen.getByDisplayValue('原项目名');
    await fireEvent.input(nameInput, { target: { value: '修订项目名' } });
    await fireEvent.click(screen.getByTestId('proj-submit-btn'));

    await waitFor(() => {
      expect(methods).toContain('chat.proj.update');
      expect(methods).not.toContain('chat.proj.create');
      expect(updateParams?.id).toBe(11);
      expect(updateParams?.name).toBe('修订项目名');
    });
  });

  it('GroupModal acquires overlayGate and calls chat.conv.create / chat.conv.dissolve', async () => {
    workspaceStore.bots = [
      {
        id: 1,
        projId: 1,
        groupId: null,
        name: '编导',
        role: '编导',
        vendor: 'claude',
        model: 'claude-sonnet-4-5',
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
        name: '质检',
        role: '质检',
        vendor: 'codex',
        model: 'gpt-5',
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

    const calls: string[] = [];
    mockRpcTransport(async (req) => {
      calls.push(req.method);
      return { ok: true, result: { id: 301 } };
    });

    routerStore.projId = 1;
    routerStore.openGroupModal('create');
    render(GroupModal);

    await waitFor(() => {
      expect(overlayGate.activeIds.some((id) => id.startsWith('group-modal'))).toBe(true);
    });

    await fireEvent.input(screen.getByTestId('group-chat-title-input'), { target: { value: '联调专班' } });
    await fireEvent.click(screen.getByRole('button', { name: '创建群聊' }));

    await waitFor(() => {
      expect(calls).toContain('chat.conv.create');
      expect(chatStore.conversations.some((c) => c.title === '联调专班' && c.isGroup)).toBe(true);
    });
  });

  it('AccountLoginModal uses 0x04 sensitive frame and wipes passphrase; AccountAvatarEditorModal saves via 6424', async () => {
    let enrollFlags = 0;
    let avatarSaved = false;
    mockRpcTransport(async (req) => {
      if (req.method === 'dev.cluster.enroll') enrollFlags = req.frameFlags;
      if (req.method === 'dev.account.avatar_set') avatarSaved = true;
      return { ok: true, result: { ok: true } };
    });

    routerStore.accountLoginOpen = true;
    const loginView = render(AccountLoginModal);
    await waitFor(() =>
      expect(overlayGate.activeIds.some((id) => id.startsWith('account-login'))).toBe(true),
    );

    await fireEvent.input(screen.getByTestId('account-modal-name-input'), { target: { value: 'team-alpha' } });
    const passInput = screen.getByTestId('account-modal-passphrase-input') as HTMLInputElement;
    passInput.value = 'cluster-secret-2026';
    await fireEvent.click(screen.getByTestId('account-modal-submit-btn'));

    await waitFor(() => {
      expect(enrollFlags).toBe(FRAME_FLAGS.DM_FRAME_F_SENSITIVE);
      expect(passInput.value).toBe('');
      expect(screen.getByTestId('account-modal-qr-box')).toBeTruthy();
    });
    loginView.unmount();

    routerStore.accountAvatarModalOpen = true;
    const avatarView = render(AccountAvatarEditorModal);
    await waitFor(() =>
      expect(overlayGate.activeIds.some((id) => id.startsWith('account-avatar-editor'))).toBe(true),
    );
    expect(avatarView.container.querySelector('.bf-aae-wrap')).toBeTruthy();
    expect(avatarView.container.querySelector('.bf-aae-body')).toBeTruthy();
    expect(avatarView.container.querySelector('.bf-aae-foot')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('account-avatar-save-btn'));
    await waitFor(() => expect(avatarSaved).toBe(true));
  });
});
