import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { ROLE_TIER } from '@botflow/core/protocol';
import { createAppCoreCoordinator } from '../app/app_reconnect_hooks';
import { acctUsageStore } from '../bindings/acct_usage.svelte';
import { chatStore } from '../bindings/chat.svelte';
import { clusterStore } from '../bindings/cluster.svelte';
import { routerStore } from '../bindings/router.svelte';
import { streamStore } from '../bindings/stream.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { fetchBotDynamicFeed } from '../components/workbench/workbench/bot_dynamic_model';
import {
  buildLibraryArtifacts,
  fetchLibraryItems,
  resolveLibraryPreviewUrl,
} from '../components/workbench/workbench/bot_library_model';
import { checkLatestRelease } from '../lib/app_updater';
import { getHostClockOffsetMs, resetHostServerClock } from '../lib/server_clock';
import { mockRpcTransport, resetTestHarness } from './test_harness';

describe('T3-FE-S8-5: Wire 5939 bootstrap_snapshot, 5940 bot.dynamic.list, 5941 bot.library.list, 6445 app.update.check', () => {
  beforeEach(() => {
    resetTestHarness();
    resetHostServerClock();
    vi.restoreAllMocks();
    delete (window as { bfHost?: unknown }).bfHost;
  });

  afterEach(() => {
    mockRpcTransport(null);
    resetHostServerClock();
    vi.restoreAllMocks();
    delete (window as { bfHost?: unknown }).bfHost;
  });

  it('5939 workspace.bootstrap_snapshot hydrates workspace, cluster, convs/unread, active_turns, quota_cache & server_now_ms in 1 RTT', async () => {
    const called: string[] = [];
    const srvNow = Date.now() + 6_000;
    mockRpcTransport(async (req) => {
      called.push(req.method);
      if (req.method === 'workspace.bootstrap_snapshot') {
        return {
          ok: true,
          result: {
            server_now_ms: srvNow,
            local_device_id: 'dev_local_5939',
            primary_device_id: 'dev_pri_5939',
            cluster_epoch: 19,
            projects: [{ id: 55, proj_uid: 'p55', name: 'Proj5939', workspace_path: '/tmp/p55' }],
            bots: [{ id: 550, proj_id: 55, name: 'Bot5939', vendor: 'codex', model: 'gpt-5', role: 'dev' }],
            convs: [{ id: 5500, proj_id: 55, title: 'Conv5939', kind: 'dm_human', member_bot_ids: [550] }],
            unread_counts: { '5500': 3 },
            nodes: [
              {
                device_id: 'dev_pri_5939',
                name: 'MacPrimary',
                role_tier: ROLE_TIER.WORKSTATION,
                is_primary: true,
                is_local: false,
                connection_state: 'online',
              },
            ],
            active_turns: [
              { conv_id: 5500, bot_id: 550, turn_id: 7, turn_uid: 'tu_5939', phase: 'thinking', active: true },
            ],
            quota_cache: [
              {
                device_id: 'dev_pri_5939',
                vendor: 'codex',
                supported: true,
                valid: true,
                remaining_ratio: 0.88,
                buckets: [{ label: '5h', remaining_ratio: 0.88 }],
              },
            ],
          },
        };
      }
      return { ok: true, result: { items: [], accounts: [], nodes: [] } };
    });

    routerStore.activePane = 'home';
    const syncedProjs: number[] = [];
    const coord = createAppCoreCoordinator({ onSyncedProject: (pid) => syncedProjs.push(pid) });
    await coord.bootstrapCoreData();
    coord.dispose();

    expect(called).toContain('workspace.bootstrap_snapshot');
    expect(called).not.toContain('chat.snapshot');
    expect(called).not.toContain('dev.node.list');
    expect(called).not.toContain('chat.stream.resume');
    expect(called).not.toContain('chat.conv.list');
    expect(syncedProjs).toEqual([55]);
    expect(Math.abs(getHostClockOffsetMs() - 6_000)).toBeLessThan(1_000);
    expect(workspaceStore.projects.map((p) => p.id)).toEqual([55]);
    expect(clusterStore.status.primaryDeviceId).toBe('dev_pri_5939');
    expect(clusterStore.status.epoch).toBe(19);
    expect(clusterStore.nodes[0]?.name).toBe('MacPrimary');
    expect(chatStore.conversations.find((c) => c.id === 5500)?.unreadCount).toBe(3);
    expect(streamStore.byConv[5500]?.turnUid).toBe('tu_5939');
    expect(acctUsageStore.quotaByDevice['dev_pri_5939']?.codex?.info?.remainingRatio).toBeCloseTo(0.88, 2);
  });

  it('5940 bot.dynamic.list maps canonical items, cursor & has_more via BF-ARCH-19 facade', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'bot.dynamic.list') {
        return {
          ok: true,
          result: {
            items: [
              { id: 101, kind: 'task', bot_id: 9, conv_id: 20, task_id: 101, title: 'Build Core', summary: 'Running ninja', status: 'IN_PROGRESS', ts_ms: 1700000000000, elapsed_ms: 1200 },
              { id: 102, kind: 'turn', bot_id: 9, conv_id: 20, task_id: 0, title: 'Review PR', summary: 'Done', status: 'DONE', ts_ms: 1699999999000, elapsed_ms: 800 },
            ],
            next_cursor: { before_ts_ms: 1699999999000, before_id: 102 },
            has_more: true,
          },
        };
      }
      return { ok: true, result: {} };
    });

    const feed = await fetchBotDynamicFeed({ projId: 55, botId: 9, limit: 20 });
    expect(feed.hasMore).toBe(true);
    expect(feed.nextCursor).toEqual({ before_ts_ms: 1699999999000, before_id: 102 });
    expect(feed.items).toHaveLength(2);
    expect(feed.items[0]).toMatchObject({ id: 'task:101', title: 'Build Core', status: 'running', assigneeBotId: 9 });
    expect(feed.items[1]).toMatchObject({ id: 'turn:102', title: 'Review PR', status: 'done' });
  });

  it('5941 bot.library.list consumes preview_url/thumb_url/is_local/can_inline_preview and falls back cleanly to tool.file.attach.list', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'bot.library.list') {
        return {
          ok: true,
          result: {
            items: [
              {
                attach_id: 901,
                sha256: 'sha_901',
                name: 'diagram.png',
                mime_type: 'image/png',
                file_ext: 'png',
                size_bytes: 4096,
                preview_url: '/file/tok_901',
                thumb_url: '/file/tok_901?thumb=1',
                is_local: false,
                can_inline_preview: true,
                source_device_id: 'dev_pri_5939',
                created_ms: Date.now(),
              },
            ],
            next_cursor: null,
            has_more: false,
          },
        };
      }
      return { ok: true, result: {} };
    });

    const raw = await fetchLibraryItems(55, 9);
    expect(raw).toHaveLength(1);
    expect(raw[0]).toMatchObject({
      id: 901,
      sha256: 'sha_901',
      deviceId: 'dev_pri_5939',
      previewUrl: '/file/tok_901',
      thumbUrl: '/file/tok_901?thumb=1',
      isLocal: false,
      canInlinePreview: true,
    });
    const arts = buildLibraryArtifacts(raw);
    expect(resolveLibraryPreviewUrl(arts[0]!, {}, 'http://127.0.0.1:41688', null, null)).toBe('http://127.0.0.1:41688/file/tok_901');
  });

  it('6445 app.update.check maps canonical fields (update_available, release_url, release_notes, cooldown_remaining_ms, offline_skipped)', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'app.update.check') {
        return {
          ok: true,
          result: {
            current_version: '3.1.0',
            latest_version: '3.2.0',
            update_available: true,
            release_url: 'https://github.com/dm-mdz/botflow/releases/tag/v3.2.0',
            release_notes: '## Highlights\n- **6445** backend update checker',
            checked_at_ms: 1735440000000,
            cooldown_remaining_ms: 0,
            offline_skipped: false,
          },
        };
      }
      return { ok: true, result: {} };
    });

    const res = await checkLatestRelease('3.1.0', { force: true });
    expect(res).toEqual({
      status: 'update-available',
      currentVersion: '3.1.0',
      latestVersion: '3.2.0',
      releaseUrl: 'https://github.com/dm-mdz/botflow/releases/tag/v3.2.0',
      notes: 'Highlights 6445 backend update checker',
      checkedAtMs: 1735440000000,
      cooldownRemainingMs: 0,
      offlineSkipped: false,
    });
  });
});
