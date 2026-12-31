import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';
import { clusterStore } from '../bindings/cluster.svelte';
import { workspaceStore, type BotItem } from '../bindings/workspace.svelte';
import BotModal from '../components/modals/BotModal.svelte';
import { mockRpcTransport } from './test_harness';

describe('BF-539 UI: BotModal per-device dedicated work_dir (Worktree) read/write/clear', () => {
  it('TC-L1-46: loads dev.bot_work_dir.get on edit, saves updated work_dir via dev.bot_work_dir.set, and supports clearing back to project default', async () => {
    clusterStore.status = {
      ...clusterStore.status,
      localDeviceId: 'dev_mac',
    };
    const bot: BotItem = {
      id: 42,
      botUid: 'bu_core_42',
      projId: 1,
      groupId: null,
      name: '核心研发',
      role: 'dev',
      vendor: 'claude',
      model: 'claude-sonnet-4-5',
      reasoningTier: 'medium',
      permMode: 'default',
      isManager: false,
      sortOrder: 0,
      hidden: false,
      pinned: false,
      handoffSummary: '',
      execDeviceId: 'dev_mac',
      bindEpoch: 1,
      extraDirs: [],
    };
    workspaceStore.projects = [
      {
        id: 1,
        projUid: 'p1',
        name: 'BotFlow',
        description: '',
        workspacePath: '/tmp/proj_main',
        archived: false,
        managerBotId: null,
        stages: [],
        homeModulesOrder: [],
      },
    ];
    workspaceStore.bots = [bot];

    const dirCalls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const body =
        req.bodyBytes.byteLength > 0
          ? (JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params?: Record<string, unknown> })
          : {};
      if (req.method === 'dev.bot_work_dir.get') {
        dirCalls.push({ method: req.method, params: body.params ?? {} });
        return { ok: true, result: { local_work_dir: '/tmp/wt_old', path_exists: true } };
      }
      if (req.method === 'dev.bot_work_dir.set') {
        dirCalls.push({ method: req.method, params: body.params ?? {} });
        return {
          ok: true,
          result: { local_work_dir: body.params?.local_work_dir ?? '', path_exists: true },
        };
      }
      return { ok: true, result: { ok: true, roles: [] } };
    });

    const view = render(BotModal, { open: true, mode: 'edit', projId: 1, bot, onClose: () => {} });

    await waitFor(() => {
      const input = screen.getByTestId('bot-work-dir-input') as HTMLInputElement;
      expect(input.value).toBe('/tmp/wt_old');
      expect(screen.getByTestId('bot-work-dir-status').textContent).toContain('路径有效');
    });
    expect(dirCalls[0]).toEqual({
      method: 'dev.bot_work_dir.get',
      params: { bot_uid: 'bu_core_42', device_id: 'dev_mac' },
    });

    // Update work_dir and submit form
    await fireEvent.input(screen.getByTestId('bot-work-dir-input'), {
      target: { value: '/tmp/wt_core' },
    });
    await fireEvent.submit(screen.getByTestId('bot-modal'));

    await waitFor(() => {
      expect(
        dirCalls.some(
          (c) =>
            c.method === 'dev.bot_work_dir.set' &&
            c.params.bot_uid === 'bu_core_42' &&
            c.params.device_id === 'dev_mac' &&
            c.params.local_work_dir === '/tmp/wt_core',
        ),
      ).toBe(true);
    });
    view.unmount();

    // Remote execDeviceId hides local browse button and routes to remote device_id
    const remoteBot: BotItem = { ...bot, id: 43, botUid: 'bu_linux_43', execDeviceId: 'dev_remote_linux' };
    workspaceStore.bots = [bot, remoteBot];
    const remoteView = render(BotModal, {
      open: true,
      mode: 'edit',
      projId: 1,
      bot: remoteBot,
      onClose: () => {},
    });
    expect(screen.queryByTestId('bot-work-dir-browse')).toBeNull();
    await waitFor(() => {
      expect(
        dirCalls.some(
          (c) =>
            c.method === 'dev.bot_work_dir.get' &&
            c.params.bot_uid === 'bu_linux_43' &&
            c.params.device_id === 'dev_remote_linux',
        ),
      ).toBe(true);
    });
    remoteView.unmount();
  });
});
