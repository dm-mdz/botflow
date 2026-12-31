// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { connStore } from '../bindings/conn.svelte';
import { tasksStore } from '../bindings/tasks.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import BotDynamicTab from '../components/workbench/workbench/BotDynamicTab.svelte';
import BotLibraryTab from '../components/workbench/workbench/BotLibraryTab.svelte';
import BotTaskPlanCard from '../components/workbench/workbench/BotTaskPlanCard.svelte';
import MediaPreviewTab from '../components/workbench/workbench/MediaPreviewTab.svelte';
import { formatLibraryError, isNotFoundLibraryError } from '../components/workbench/workbench/bot_library_model';
import { mockRpcTransport, resetTestHarness } from './test_harness';

const UI_SRC_ROOT = path.resolve(process.cwd(), 'src');
const readUi = (rel: string): string => fs.readFileSync(path.join(UI_SRC_ROOT, rel), 'utf8');

function buildSimplePdf(text: string): Uint8Array {
  const s = `%PDF-1.4\n1 0 obj << /Type /Catalog /Pages 2 0 R >> endobj\n2 0 obj << /Type /Pages /Kids [3 0 R] /Count 1 >> endobj\n3 0 obj << /Type /Page /Parent 2 0 R /Contents 4 0 R >> endobj\n4 0 obj << /Length ${text.length + 14} >> stream\nBT (${text}) Tj ET\nendstream endobj\n%%EOF\n`;
  return new TextEncoder().encode(s);
}

describe('Wave-B WB-B: BF-1002 (BotSpace Plan Hydration), BF-996 (Library DM_NOT_FOUND), BF-1010 (393px PDF & MD Tables)', () => {
  beforeEach(() => {
    cleanup();
    resetTestHarness();
    connStore.status = 'connected';
    delete window.bfHost;
    delete document.documentElement.dataset.shellMode;
  });

  afterEach(() => {
    cleanup();
    mockRpcTransport(null);
    delete window.bfHost;
    delete document.documentElement.dataset.shellMode;
    vi.restoreAllMocks();
    vi.unstubAllGlobals();
  });

  it('BF-1002: BotDynamicTab auto-triggers loadMoreDone once when formalTasks is empty & doneTotalCount>0, and BotTaskPlanCard never shows 暂无正式任务计划 when totalCount>0', async () => {
    const director = normalizeBot({
      id: 86883,
      proj_id: 77,
      name: 'Director',
      is_manager: true,
      org_role: 'director',
      vendor: 'claude',
      model: 'claude-sonnet-4',
      perm_mode: 'default',
    });
    workspaceStore.bots = [director];
    tasksStore.tasks = [];
    tasksStore.summaryByProj = {
      77: {
        totalCount: 27,
        activeCount: 0,
        doneTotalCount: 27,
        doneReturned: 0,
        hasMoreDone: true,
        countsByStatus: { done: 27 },
      },
    };

    const loadSpy = vi.spyOn(tasksStore, 'loadMoreDone').mockImplementation(async () => {
      tasksStore.tasks = [
        {
          id: 901,
          projId: 77,
          batchId: null,
          title: 'Completed Milestone Task',
          description: '',
          status: 'DONE',
          assigneeBotId: 86883,
          updatedAtMs: 1_700_000_001_000,
        },
      ];
      return 1;
    });

    const view = render(BotDynamicTab, { projId: 77, bot: director });
    await waitFor(() => {
      expect(loadSpy).toHaveBeenCalledTimes(1);
      expect(loadSpy).toHaveBeenCalledWith(77);
      expect(view.getByTestId('bot-task-plan-board').textContent).toContain('Completed Milestone Task');
    });
    expect(view.getByTestId('bot-task-plan-board').textContent).not.toContain('暂无正式任务计划');
    view.unmount();

    // Direct BotTaskPlanCard check: totalCount=27 with empty tasks shows loading/unhydrated/filter-specific copy, NEVER 暂无正式任务计划
    const onLoad = vi.fn();
    const cardLoading = render(BotTaskPlanCard, {
      tasks: [],
      summaryCounts: { doneTotalCount: 27, activeCount: 0, totalCount: 27 },
      loading: true,
      onLoadMoreDone: onLoad,
    });
    expect(screen.getByTestId('bot-task-plan-loading').textContent).toContain('正在加载已完成任务');
    expect(cardLoading.container.textContent).not.toContain('暂无正式任务计划');
    cardLoading.unmount();

    const cardUnhydrated = render(BotTaskPlanCard, {
      tasks: [],
      summaryCounts: { doneTotalCount: 27, activeCount: 0, totalCount: 27 },
      loading: false,
      onLoadMoreDone: onLoad,
    });
    expect(cardUnhydrated.container.textContent).not.toContain('暂无正式任务计划');
    await fireEvent.click(screen.getByTestId('bot-task-plan-load-more'));
    expect(onLoad).toHaveBeenCalledTimes(1);
    cardUnhydrated.unmount();
  });

  it('BF-996: BotLibraryTab suppresses raw DM_NOT_FOUND on background auto-preview & maps raw error codes to user-friendly copy on explicit open', async () => {
    expect(isNotFoundLibraryError(new Error('DM_NOT_FOUND'))).toBe(true);
    expect(isNotFoundLibraryError(new Error('ENOENT: no such file'))).toBe(true);
    expect(formatLibraryError(new Error('DM_NOT_FOUND'), 'fallback', false)).toBe('文件不存在或已被移动，暂无法预览');
    expect(formatLibraryError(new Error('DM_ERR_INTERNAL'), '预览失败', false)).toBe('预览失败');
    expect(formatLibraryError(new Error('DM_NOT_FOUND'), 'fallback', true)).toContain('File not found');

    mockRpcTransport(async (req) => {
      if (req.method === 'bot.library.list' || req.method === 'tool.file.attach.list') {
        return {
          ok: true,
          result: {
            items: [
              {
                attach_id: 501,
                proj_id: 1,
                file_path: '/workspace/test-fixture/missing_report.png',
                mime_type: 'image/png',
                size_bytes: 2048,
                created_ms: Date.now(),
              },
            ],
          },
        };
      }
      if (req.method === 'tool.file.preview_token') {
        return { ok: false, error: { code: -100003, name: 'DM_NOT_FOUND', message: 'DM_NOT_FOUND' } };
      }
      return { ok: true, result: {} };
    });

    const view = render(BotLibraryTab, { projId: 1 });
    await waitFor(() => {
      expect(screen.getByTestId('bot-library-item-501')).toBeTruthy();
    });
    await tick();

    // Background auto-preview DM_NOT_FOUND MUST be suppressed (no red error banner above loaded file cards!)
    expect(screen.queryByTestId('bot-library-error')).toBeNull();
    expect(view.container.textContent).not.toContain('DM_NOT_FOUND');

    // Explicit click on "打开" shows friendly localized message with ZERO raw DM_NOT_FOUND code
    await fireEvent.click(screen.getByTestId('bot-library-open-btn'));
    await waitFor(() => {
      const errEl = screen.getByTestId('bot-library-error');
      expect(errEl.textContent).toContain('文件不存在或已被移动');
      expect(errEl.textContent).not.toContain('DM_NOT_FOUND');
    });
    view.unmount();
  });

  it('BF-1010: 393px iPhone portrait renders responsive PDF reader (0 clipped iframe) & MediaPreviewTab/Compact Markdown tables wrap cleanly within 393px', async () => {
    Object.defineProperty(window, 'innerWidth', { configurable: true, writable: true, value: 393 });
    Object.defineProperty(window, 'innerHeight', { configurable: true, writable: true, value: 852 });
    document.documentElement.dataset.shellMode = 'phone_portrait';
    window.bfHost = {
      isControlOnly: true,
      hostPlatform: 'ios',
      apiBaseUrl: 'http://192.168.50.7:41688',
      authToken: 'tok_393',
    };

    const pdfBytes = buildSimplePdf('393px Responsive iPhone PDF Reader');
    vi.stubGlobal('fetch', vi.fn(async (input: RequestInfo | URL) => {
      const url = String(input);
      if (url.includes('/rpc')) {
        return new Response(JSON.stringify({ ok: true, result: { token: 'pdf_393', url: '/file/pdf_393' } }), { status: 200 });
      }
      return new Response(pdfBytes.slice(), { status: 200, headers: { 'content-type': 'application/pdf' } });
    }));

    const pdfView = render(MediaPreviewTab, {
      file: {
        path: '/workspace/test-fixture/spec.pdf',
        name: 'spec.pdf',
        kind: 'pdf',
        url: 'http://192.168.50.7:41688/file/pdf_393',
        mimeType: 'application/pdf',
        deviceId: 'dev-mac',
      },
      projId: 1,
    });

    const reader = await screen.findByTestId('media-preview-pdf-reader');
    expect(reader).toBeTruthy();
    expect(screen.queryByTestId('media-preview-pdf')).toBeNull();
    expect(screen.getByTestId('media-preview-pdf-text').textContent).toContain('393px Responsive iPhone PDF Reader');
    pdfView.unmount();

    // Static CSS contracts for 393px Markdown tables in MediaPreviewTab, Compact chat & SafeMarkdown
    const mpCss = readUi('components/workbench/workbench/media_preview_tab.css');
    const compactMdCss = readUi('shells/compact/compact_markdown.css');
    const safeMdSrc = readUi('components/common/SafeMarkdown.svelte');

    expect(mpCss).toMatch(/\.bf-mp-md\s*\{[^}]*max-width:\s*100%;[^}]*overflow-x:\s*hidden;/s);
    expect(mpCss).toMatch(/\.bf-mp-md\s+\.bf-md-table-wrap[\s\S]*overflow-x:\s*auto;/s);
    expect(mpCss).toMatch(/\.bf-mp-md\s+\.bf-md-table-wrap\s+table[\s\S]*width:\s*100%;/s);
    expect(compactMdCss).toMatch(/\.bf-phone-chat-md\s+\.bf-md-table-wrap\s+table\s*\{[^}]*width:\s*100%;/s);
    expect(compactMdCss).toMatch(/\.bf-phone-chat-md\s+\.bf-md-table-wrap\s+th\s*\{[^}]*white-space:\s*normal;/s);
    expect(safeMdSrc).toMatch(/@media\s*\(max-width:\s*640px\)\s*\{[\s\S]*?\.bf-md-block\s+:global\(table\)\s*\{[^}]*width:\s*100%;/s);
  });
});
