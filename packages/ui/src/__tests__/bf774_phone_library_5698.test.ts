import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import type { RpcTransportRequest } from '../rpc/client';
import { connStore } from '../bindings/conn.svelte';
import { filesStore } from '../bindings/files.svelte';
import { mediaPreviewStore } from '../bindings/media_preview.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import { LocalMediaGallery } from '../components/common';
import CompactWorkbenchOverlay from '../shells/compact/CompactWorkbenchOverlay.svelte';
import PhoneLibraryTab from '../shells/compact/CompactLibraryTab.svelte';
import { mockRpcTransport, resetTestHarness, seedDefaultWorkspace } from './test_harness';

const decoder = new TextDecoder();

function decodeParams(req: RpcTransportRequest): Record<string, unknown> {
  try {
    const parsed = JSON.parse(decoder.decode(req.bodyBytes)) as { params?: Record<string, unknown> };
    return parsed.params ?? {};
  } catch {
    return {};
  }
}

function okResp(result: unknown) {
  return { ok: true, result };
}

function errResp(code: number, message: string) {
  return { ok: false, error: { code, name: 'RPC_ERROR', message } };
}

async function readText(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

// Exact C11 core 5698 (tool.file.attach.list) wire shape from bf_rpc_dispatch_tool_cluster.c:367-400
const PROJ1_C11_5698_ITEMS = [
  {
    id: 2,
    proj_id: 1,
    bot_id: 3,
    file_path: '/tmp/botflow_attachments/shot_02.png',
    name: 'shot_02.png',
    mime_type: 'image/png',
    size_bytes: 16609,
    sha256: 'a1b2c3d4e5f60718293a4b5c6d7e8f90a1b2c3d4e5f60718293a4b5c6d7e8f90',
    created_ms: 1798241000000,
  },
  {
    id: 1,
    proj_id: 1,
    bot_id: 3,
    file_path: '/tmp/botflow_attachments/demo_01.mp4',
    name: 'demo_01.mp4',
    mime_type: 'video/mp4',
    size_bytes: 467598,
    sha256: '098f7e6d5c4b3a291807f6e5d4c3b2a1098f7e6d5c4b3a291807f6e5d4c3b2a1',
    created_ms: 1798240000000,
  },
];

const PROJ2_C11_5698_ITEMS = [
  {
    id: 9,
    proj_id: 2,
    bot_id: 201,
    file_path: '/tmp/botflow_attachments/report.md',
    name: 'report.md',
    mime_type: 'text/markdown',
    size_bytes: 4096,
    sha256: '11223344556677889900aabbccddeeff11223344556677889900aabbccddeeff',
    created_ms: 1798242000000,
  },
];

describe('BF-774: PhoneLibraryTab & CompactWorkbenchOverlay live 5698 attachment hydration', () => {
  afterEach(() => {
    mediaPreviewStore.closeLightbox();
    resetTestHarness();
  });

  it('hydrates real C11 5698 payload on mount even if policy_get fails, filters image/other/doc, and triggers preview', async () => {
    const calls: Array<{ method: string; params: Record<string, unknown> }> = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req);
      calls.push({ method: req.method, params });
      if (req.method === 'tool.file.attach.list') {
        return okResp({ items: PROJ1_C11_5698_ITEMS });
      }
      if (req.method === 'tool.attachment.policy_get') {
        return errResp(403, 'forbidden_for_mobile');
      }
      if (req.method === 'tool.file.preview_token') {
        return okResp({ url: `/file/tok_${String(params.attach_id)}` });
      }
      return okResp({ ok: true });
    });

    const onOpenPreviewUrl = vi.fn();
    const gal = render(LocalMediaGallery, { props: { layout: 'compact' } });
    render(PhoneLibraryTab, {
      props: { activeProjId: 1, onOpenPreviewUrl },
    });

    await waitFor(() => {
      expect(screen.getByTestId('phone-lib-file-2')).toBeTruthy();
      expect(screen.getByTestId('phone-lib-file-1')).toBeTruthy();
    });

    expect(calls.filter((c) => c.method === 'tool.file.attach.list')).toEqual([
      { method: 'tool.file.attach.list', params: { proj_id: 1 } },
    ]);
    expect(screen.getByTestId('phone-library-count').textContent?.trim()).toBe('2');
    expect(screen.queryByTestId('phone-library-empty')).toBeNull();
    expect(screen.getByTestId('phone-lib-file-2').textContent).toContain('shot_02.png');
    expect(screen.getByTestId('phone-lib-file-1').textContent).toContain('demo_01.mp4');

    // Filter: image -> only shot_02.png (id=2)
    await fireEvent.click(screen.getByTestId('phone-lib-cat-image'));
    expect(screen.getByTestId('phone-library-count').textContent?.trim()).toBe('1');
    expect(screen.getByTestId('phone-lib-file-2')).toBeTruthy();
    expect(screen.queryByTestId('phone-lib-file-1')).toBeNull();

    // Filter: other -> video/mp4 demo_01.mp4 (id=1) appears cleanly
    await fireEvent.click(screen.getByTestId('phone-lib-cat-other'));
    expect(screen.getByTestId('phone-library-count').textContent?.trim()).toBe('1');
    expect(screen.getByTestId('phone-lib-file-1')).toBeTruthy();
    expect(screen.queryByTestId('phone-lib-file-2')).toBeNull();

    // Filter: doc -> empty
    await fireEvent.click(screen.getByTestId('phone-lib-cat-doc'));
    expect(screen.getByTestId('phone-library-count').textContent?.trim()).toBe('0');
    expect(screen.getByTestId('phone-library-empty')).toBeTruthy();

    // Back to all: image row opens unified in-app LocalMediaGallery (BF-811/T4-ISS-04) & non-image video triggers onOpenPreviewUrl
    await fireEvent.click(screen.getByTestId('phone-lib-cat-all'));
    await fireEvent.click(screen.getByTestId('phone-lib-file-2'));
    await waitFor(() => {
      expect(screen.getByTestId('lightbox-preview-img').getAttribute('src')).toMatch(/\/file\/tok_2$/);
    });
    expect(onOpenPreviewUrl).not.toHaveBeenCalled();
    await fireEvent.click(screen.getByTestId('lightbox-close-btn'));
    gal.unmount();
    mediaPreviewStore.clearWorkbenchFile();
    await fireEvent.click(screen.getByTestId('phone-lib-file-1'));
    await waitFor(() => {
      expect(mediaPreviewStore.workbenchFile).toMatchObject({
        name: 'demo_01.mp4',
        url: expect.stringMatching(/\/file\/tok_1$/),
        attachId: 1,
        projId: 1,
      });
    });
    expect(onOpenPreviewUrl).not.toHaveBeenCalled();
  });

  it('re-fetches 5698 when activeProjId changes and keeps projects isolated cleanly', async () => {
    const listProjIds: number[] = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req);
      if (req.method === 'tool.file.attach.list') {
        const pid = Number(params.proj_id ?? 0);
        listProjIds.push(pid);
        return okResp({ items: pid === 1 ? PROJ1_C11_5698_ITEMS : PROJ2_C11_5698_ITEMS });
      }
      if (req.method === 'tool.attachment.policy_get') {
        return okResp({ retention_days: 45, updated_ms: 1798242000000 });
      }
      return okResp({ ok: true });
    });

    const view = render(PhoneLibraryTab, {
      props: { activeProjId: 1, onOpenPreviewUrl: vi.fn() },
    });

    await waitFor(() => expect(screen.getByTestId('phone-lib-file-2')).toBeTruthy());
    expect(listProjIds).toEqual([1]);

    await view.rerender({ activeProjId: 2, onOpenPreviewUrl: vi.fn() });
    await waitFor(() => expect(screen.getByTestId('phone-lib-file-9')).toBeTruthy());
    expect(listProjIds).toEqual([1, 2]);
    expect(screen.getByTestId('phone-library-count').textContent?.trim()).toBe('1');
    expect(screen.queryByTestId('phone-lib-file-2')).toBeNull();
    expect(filesStore.retentionDays).toBe(45);
  });

  it('guards filesStore.refresh() with monotonic seq against out-of-order concurrent calls', async () => {
    let resolveSlow!: (v: unknown) => void;
    let resolveFast!: (v: unknown) => void;
    const slowPromise = new Promise((r) => {
      resolveSlow = r;
    });
    const fastPromise = new Promise((r) => {
      resolveFast = r;
    });

    mockRpcTransport(async (req) => {
      const params = decodeParams(req);
      if (req.method === 'tool.file.attach.list') {
        if (Number(params.proj_id) === 1) return (await slowPromise) as ReturnType<typeof okResp>;
        return (await fastPromise) as ReturnType<typeof okResp>;
      }
      if (req.method === 'tool.attachment.policy_get') {
        return Number(params.proj_id) === 1
          ? okResp({ retention_days: 7 })
          : okResp({ retention_days: 60 });
      }
      return okResp({ ok: true });
    });

    const pSlow = filesStore.refresh(1);
    const pFast = filesStore.refresh(2);

    resolveFast(okResp({ items: PROJ2_C11_5698_ITEMS }));
    await pFast;
    expect(filesStore.forProject(2).map((i) => i.id)).toEqual([9]);
    expect(filesStore.retentionDays).toBe(60);

    // Stale proj 1 resolves later: MUST be ignored by monotonic seq guard
    resolveSlow(okResp({ items: PROJ1_C11_5698_ITEMS }));
    await pSlow;
    expect(filesStore.forProject(1)).toEqual([]);
    expect(filesStore.forProject(2).map((i) => i.id)).toEqual([9]);
    expect(filesStore.retentionDays).toBe(60);
  });

  it('hydrates CompactWorkbenchOverlay BotLibraryTab attachments on open & projId change and skips RPC while closed', async () => {
    seedDefaultWorkspace();
    workspaceStore.bots = [
      ...workspaceStore.bots,
      normalizeBot({ id: 3, proj_id: 1, name: 'Bot3', vendor: 'agy' }),
      normalizeBot({ id: 201, proj_id: 2, name: 'Bot201', vendor: 'agy' }),
    ];
    connStore.status = 'connected';
    const listCalls: number[] = [];
    mockRpcTransport(async (req) => {
      const params = decodeParams(req);
      if (req.method === 'tool.file.attach.list') {
        const pid = Number(params.proj_id ?? 0);
        listCalls.push(pid);
        return okResp({ items: pid === 1 ? PROJ1_C11_5698_ITEMS : PROJ2_C11_5698_ITEMS });
      }
      if (req.method === 'tool.attachment.policy_get') {
        return errResp(500, 'policy_unavailable');
      }
      if (req.method === 'tool.file.preview_token') {
        return okResp({ url: `/file/bs_${String(params.attach_id)}` });
      }
      return okResp({ ok: true });
    });

    const onOpenPreviewUrl = vi.fn();
    const view = render(CompactWorkbenchOverlay, {
      props: {
        open: false,
        botId: 3,
        projId: 1,
        onClose: vi.fn(),
        onOpenPreviewUrl,
      },
    });
    expect(listCalls).toEqual([]);

    await view.rerender({
      open: true,
      botId: 3,
      projId: 1,
      onClose: vi.fn(),
      onOpenPreviewUrl,
    });
    await fireEvent.click(screen.getByTestId('wb-pill-library'));
    await waitFor(() => {
      expect(screen.getByTestId('bot-library-tab').textContent).toContain('shot_02.png');
      expect(screen.getByTestId('bot-library-tab').textContent).toContain('demo_01.mp4');
    });
    expect(listCalls).toEqual([1]);

    await view.rerender({
      open: true,
      botId: 201,
      projId: 2,
      onClose: vi.fn(),
      onOpenPreviewUrl,
    });
    await waitFor(() => expect(screen.getByTestId('bot-library-tab').textContent).toContain('report.md'));
    expect(listCalls).toEqual([1, 2]);
  });

  it('upholds static architecture redlines (<=400L, 0 rpcClient, 0 setInterval) on touched phone views', async () => {
    for (const rel of [
      'src/shells/compact/CompactLibraryTab.svelte',
      'src/shells/compact/CompactWorkbenchOverlay.svelte',
      'src/components/workbench/workbench/WorkbenchPane.svelte',
    ]) {
      const text = await readText(rel);
      expect(text.split('\n').length).toBeLessThanOrEqual(400);
      expect(text).not.toMatch(/\brpcClient\b/);
      expect(text).not.toMatch(/\bsetInterval\b/);
    }
  });
});
