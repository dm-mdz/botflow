import { fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';
import { renderSafeMarkdown } from '../lib/markdown';
import { acctUsageStore } from '../stores/acct_usage.svelte';
import { chatStore } from '../stores/chat.svelte';
import { draftsStore } from '../stores/drafts.svelte';
import { filesStore } from '../stores/files.svelte';
import { overlayGate } from '../stores/overlay_gate.svelte';
import { routerStore } from '../stores/router.svelte';
import { workspaceStore } from '../stores/workspace.svelte';
import ChatHeaderBar from '../view/chat/ChatHeaderBar.svelte';
import ComposerBar from '../view/chat/ComposerBar.svelte';
import ContextMenu from '../view/common/ContextMenu.svelte';
import LocalMediaGallery from '../view/common/LocalMediaGallery.svelte';
import FilesPane from '../view/files/FilesPane.svelte';
import QuotaPopover from '../view/sidebar/QuotaPopover.svelte';
import { mockRpcTransport } from './test_harness';

describe('Batch 1A: ChatHeaderBar search, QuotaPopover, ContextMenu, slash.exec, Files/Gallery, Markdown', () => {
  it('chatStore.searchHistory resolves results and ChatHeaderBar renders perspective controls', async () => {
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.msg.search') {
        return {
          ok: true,
          result: {
            items: [
              {
                id: 501,
                convId: 1,
                convSeq: 12,
                senderRole: 'assistant',
                senderName: '架构师',
                content: '已完成毛绒资产与群聊接口联调',
                status: 'SENT',
                createdAtMs: Date.now(),
              },
            ],
          },
        };
      }
      return { ok: true, result: {} };
    });

    const results = await chatStore.searchHistory(1, '毛绒');
    expect(results).toHaveLength(1);
    expect(results[0]?.id).toBe(501);
    expect(results[0]?.content).toContain('已完成毛绒资产与群聊接口联调');

    let switchedPerspective = '';
    render(ChatHeaderBar, {
      projId: 1,
      convId: 1,
      project: null,
      conv: { id: 1, projId: 1, title: '架构师', isGroup: false, dissolved: false, memberBotIds: [1] },
      primaryBot: null,
      recentConvs: [],
      perspective: 'dialog',
      showPerspectiveBar: true,
      workbenchOpen: false,
      handoffSummary: true,
      botPaused: false,
      onChangePerspective: (next: 'dialog' | 'bot') => {
        switchedPerspective = next;
      },
      onSelectConv: () => {},
      onCreateDirect: () => {},
      onCreateGroup: () => {},
      onToggleWorkbench: () => {},
      onOpenWorkbenchTab: () => {},
      onToggleHandoff: () => {},
      onLoadFullHistory: () => {},
      onTogglePauseBot: () => {},
      onCopyTranscript: () => {},
      onClearDraft: () => {},
    });

    await fireEvent.click(screen.getByTestId('chat-perspective-bot'));
    expect(switchedPerspective).toBe('bot');
  });

  it('QuotaPopover acquires overlayGate, renders vendor buckets, and triggers acct.quota.probe on refresh', async () => {
    acctUsageStore.providers = [
      { id: 10, vendor: 'claude', label: 'Claude Main', active: true, hasSecret: true },
    ];
    acctUsageStore.quotaByProvider = {
      10: {
        providerId: 10,
        vendor: 'claude',
        buckets: [{ bucket: '5h_window', used: 42, limit: 100 }],
        updatedAtMs: Date.now(),
      },
    };

    let probed = false;
    mockRpcTransport(async (req) => {
      if (req.method === 'acct.quota.probe') {
        probed = true;
        return {
          ok: true,
          result: { buckets: [{ bucket: '5h_window', used: 55, limit: 100 }] },
        };
      }
      return { ok: true, result: {} };
    });

    render(QuotaPopover, { open: true, onClose: () => {} });
    await waitFor(() => expect(overlayGate.activeIds).toContain('popover:quota'));
    expect(screen.getByTestId('quota-buckets-claude')).toBeTruthy();
    expect(screen.getAllByText('58% · 按周期刷新').length).toBeGreaterThan(0);

    const refreshBtn = screen.getByLabelText('刷新额度') as HTMLButtonElement;
    await waitFor(() => expect(refreshBtn.disabled).toBe(false));
    await fireEvent.click(refreshBtn);
    await waitFor(() => {
      expect(probed).toBe(true);
      expect(screen.getAllByText('45% · 按周期刷新').length).toBeGreaterThan(0);
    });
  });

  it('ContextMenu clamps coordinates inside viewport to prevent overflow and supports keyboard selection', async () => {
    let picked = '';
    render(ContextMenu, {
      open: true,
      x: 9999,
      y: 9999,
      items: [
        { id: 'a', label: '第一项', icon: 'copy', onClick: () => (picked = 'a') },
        { id: 'sep-1', divider: true },
        { id: 'b', label: '第二项', icon: 'trash', danger: true, onClick: () => (picked = 'b') },
      ],
      onClose: () => {},
    });

    const menu = screen.getByTestId('context-menu');
    const left = Number.parseFloat(menu.style.left);
    const top = Number.parseFloat(menu.style.top);
    expect(left).toBeLessThan(window.innerWidth);
    expect(top).toBeLessThan(window.innerHeight);

    await fireEvent.keyDown(menu, { key: 'ArrowDown' });
    await fireEvent.keyDown(menu, { key: 'ArrowDown' });
    await fireEvent.keyDown(menu, { key: 'Enter' });
    expect(picked).toBe('b');
  });

  it('ComposerBar loads chat.slash.list, executes /cmd via chat.slash.exec, and renders attachments bar', async () => {
    workspaceStore.bots = [
      {
        id: 5,
        projId: 1,
        groupId: null,
        name: '开发 Bot',
        role: '开发',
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
    ];

    let slashListCalled = false;
    let slashExecPayload: Record<string, unknown> | null = null;
    mockRpcTransport(async (req) => {
      if (req.method === 'chat.slash.list') {
        slashListCalled = true;
        return {
          ok: true,
          result: {
            items: [{ name: 'compact', layer: 0, description: '压缩上下文' }],
          },
        };
      }
      if (req.method === 'chat.slash.exec') {
        const parsed = JSON.parse(new TextDecoder().decode(req.bodyBytes)) as { params: Record<string, unknown> };
        slashExecPayload = parsed.params;
        return { ok: true, result: { ok: true, output: '上下文已压缩完成' } };
      }
      return { ok: true, result: {} };
    });

    draftsStore.addAttachment(7, {
      id: 'att-1',
      name: 'spec.md',
      mime: 'text/markdown',
      sizeBytes: 2048,
      dataBase64: 'IyBIZWxsbw==',
    });

    render(ComposerBar, { convId: 7, botId: 5 });
    await waitFor(() => expect(slashListCalled).toBe(true));
    expect(screen.getByTestId('composer-attachments-bar').textContent).toContain('spec.md');

    // Remove attachment, then send /compact command
    await fireEvent.click(screen.getByLabelText('移除附件 spec.md'));
    draftsStore.setText(7, '/compact keep-recent');
    await fireEvent.click(screen.getByRole('button', { name: /发送/ }));

    await waitFor(() => {
      expect(slashExecPayload?.cmd).toBe('compact');
      expect(slashExecPayload?.args).toBe('keep-recent');
      expect(chatStore.vendorNoticeByConv[7]).toBe('上下文已压缩完成');
    });
  });

  it('LocalMediaGallery supports next/prev/zoom and Markdown highlights code blocks while keeping BF-267 tables', async () => {
    const html = renderSafeMarkdown('```ts\nconst total = 42;\n```\n\n| A | B |\n| - | - |\n| 1 | 2 |');
    expect(html).toContain('bf-code-block');
    expect(html).toContain('bf-tok-kw');
    expect(html).toContain('data-bf-copy-code="1"');
    expect(html).not.toContain('onclick=');
    expect(html).toContain('<div class="bf-table-scroll"><table>');

    mockRpcTransport(async (req) => {
      if (req.method === 'tool.file.preview_token') {
        return { ok: true, result: { token: 'tok-preview' } };
      }
      return { ok: true, result: { removed: 1 } };
    });

    filesStore.items = [
      { id: 1, projId: 1, botId: 1, name: 'shot1.png', category: 'image', mime: 'image/png', sizeBytes: 1024, sha256: 'a', createdAtMs: Date.now() },
      { id: 2, projId: 1, botId: 2, name: 'shot2.png', category: 'image', mime: 'image/png', sizeBytes: 2048, sha256: 'b', createdAtMs: Date.now() },
    ];

    const gal = render(LocalMediaGallery, {
      items: filesStore.items,
      initialIndex: 0,
      onClose: () => {},
    });
    expect(screen.getByText('shot1.png')).toBeTruthy();
    await fireEvent.click(screen.getByLabelText('下一项'));
    expect(screen.getByText('shot2.png')).toBeTruthy();
    await fireEvent.click(screen.getByTestId('lightbox-zoom-btn'));
    expect(screen.getByTestId('gallery-zoom-pct').textContent).toBe('150%');
    gal.unmount();

    routerStore.projId = 1;
    render(FilesPane);
    expect(screen.getByTestId('files-pane')).toBeTruthy();
    expect(screen.getByTestId('files-add-toggle-btn')).toBeTruthy();
    expect(screen.getByTestId('files-bot-filter')).toBeTruthy();
  });
});
