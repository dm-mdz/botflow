import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { clientDiagRing } from '../lib/client_diag_ring';
import { t } from '../lib/i18n/index.svelte';
import ChatMoreMenu from '../components/chat/ChatMoreMenu.svelte';
import {
  exportTranscriptArtifact,
  formatTranscriptHtml,
  formatTranscriptMarkdown,
} from '../components/chat/chat_pane_controller';
import type { ChatTimelineMsg } from '../components/chat/chat_timeline_merge';
import SkillsSubPane from '../components/workbench/tools/SkillsSubPane.svelte';

function makeMsg(overrides: Partial<ChatTimelineMsg> = {}): ChatTimelineMsg {
  return {
    key: 'm1',
    id: 1,
    convId: 10,
    convSeq: 1,
    senderRole: 'user',
    senderName: 'Boss',
    content: 'hello <script>alert("xss")</script> & \'quote\'',
    status: 'SENT',
    createdAtMs: 1_700_000_000_000,
    ...overrides,
  };
}

describe('Train-1 B3b Track A (BF-636/#39688 + BF-637/#39669): SkillsSubPane, dual-mode export & iPad hardening', () => {
  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
    clientDiagRing.reset();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
  });

  it('SWEEP-FE-05: SkillsSubPane empty save button stays clickable, focuses input, shows notice, and blocks empty submit', async () => {
    const onUpdateSkills = vi.fn();
    render(SkillsSubPane, {
      projects: [],
      bots: [],
      selectedProjId: 'all',
      selectedScope: 'all',
      skills: [],
      onChangeProj: () => {},
      onChangeScope: () => {},
      onUpdateSkills,
    });

    await fireEvent.click(screen.getByTestId('tools-add-skill-btn'));
    const nameInput = screen.getByTestId('tools-skill-name-input') as HTMLInputElement;
    const saveBtn = screen.getByTestId('tools-skill-save-btn') as HTMLButtonElement;
    expect(saveBtn.disabled).toBe(false);

    // Click with empty/whitespace name -> notice + focus + 0 onUpdateSkills
    await fireEvent.input(nameInput, { target: { value: '   ' } });
    await fireEvent.click(saveBtn);
    expect(screen.getByTestId('tools-skill-notice').textContent).toBe('请输入技能名称');
    expect(document.activeElement).toBe(nameInput);
    expect(onUpdateSkills).not.toHaveBeenCalled();

    // Enter valid name -> saves cleanly
    await fireEvent.input(nameInput, { target: { value: 'code-flow' } });
    await fireEvent.click(saveBtn);
    expect(onUpdateSkills).toHaveBeenCalledTimes(1);
    expect(onUpdateSkills.mock.calls[0]?.[0]?.[0]).toMatchObject({ name: 'code-flow', enabled: true });
  });

  it('B1-NEW-08: ChatMoreMenu exposes Markdown/HTML export buttons and formatTranscriptHtml escapes XSS strictly', async () => {
    const onExportMarkdown = vi.fn();
    const onExportHtml = vi.fn();
    render(ChatMoreMenu, {
      open: true,
      handoffSummary: true,
      botPaused: false,
      onToggleHandoff: () => {},
      onLoadFullHistory: () => {},
      onAttachTerminal: () => {},
      onTogglePauseBot: () => {},
      onCopyTranscript: () => {},
      onExportMarkdown,
      onExportHtml,
      onClearDraft: () => {},
    });

    await fireEvent.click(screen.getByTestId('chat-export-md-btn'));
    await fireEvent.click(screen.getByTestId('chat-export-html-btn'));
    expect(onExportMarkdown).toHaveBeenCalledTimes(1);
    expect(onExportHtml).toHaveBeenCalledTimes(1);

    const msgs = [makeMsg(), makeMsg({ key: 'm2', id: 2, senderRole: 'assistant', senderName: 'Bot<1>', content: '<b>safe</b>' })];
    const md = formatTranscriptMarkdown('Session <A&B>', msgs);
    expect(md).toContain('# Session <A&B>');
    expect(md).toContain('## Bot<1>');

    const html = formatTranscriptHtml('Title <img src=x onerror=1> & "q" \'s\'', msgs);
    expect(html).not.toContain('<script>');
    expect(html).not.toContain('<img src=x');
    expect(html).toContain('&lt;script&gt;alert(&quot;xss&quot;)&lt;/script&gt; &amp; &#39;quote&#39;');
    expect(html).toContain('Title &lt;img src=x onerror=1&gt; &amp; &quot;q&quot; &#39;s&#39;');
  });

  it('B1-NEW-08 Desktop: exportTranscriptArtifact uses Blob + URL.createObjectURL + <a download> and revokes URL', async () => {
    (window as unknown as { bfHost?: unknown }).bfHost = { isControlOnly: false };
    const createdUrls: string[] = [];
    const origCreate = URL.createObjectURL;
    const origRevoke = URL.revokeObjectURL;
    const createSpy = vi.fn((blob: Blob) => {
      expect(blob.type).toContain('text/markdown');
      createdUrls.push('blob:desktop-test');
      return 'blob:desktop-test';
    });
    const revokeSpy = vi.fn();
    URL.createObjectURL = createSpy;
    URL.revokeObjectURL = revokeSpy;
    const clickSpy = vi.spyOn(HTMLAnchorElement.prototype, 'click').mockImplementation(() => {});

    try {
      const notice = await exportTranscriptArtifact({
        filename: 'demo.md',
        content: '# Hello',
        mimeType: 'text/markdown;charset=utf-8',
        format: 'Markdown',
        tr: t,
      });
      expect(notice).toBe('已导出 demo.md');
      expect(createSpy).toHaveBeenCalledTimes(1);
      expect(clickSpy).toHaveBeenCalledTimes(1);
      expect(revokeSpy).toHaveBeenCalledWith('blob:desktop-test');
      expect(document.querySelector('a[download]')).toBeNull();
    } finally {
      URL.createObjectURL = origCreate;
      URL.revokeObjectURL = origRevoke;
    }
  });

  it('B1-NEW-08 iPad: NEVER uses <a download>; handles share, AbortError, clipboard fallback, and 60s coalesced EXPORT_FAIL with 0 content leak', async () => {
    (window as unknown as { bfHost?: unknown }).bfHost = { isControlOnly: true };
    const createElSpy = vi.spyOn(document, 'createElement');
    const origShare = (navigator as unknown as { share?: unknown }).share;
    const origCanShare = (navigator as unknown as { canShare?: unknown }).canShare;
    const origClipboard = Object.getOwnPropertyDescriptor(navigator, 'clipboard');
    const secretContent = 'TOP_SECRET_TRANSCRIPT_BODY_991122';
    const secretTitle = 'PRIVATE_CHAT_TITLE_8844.md';

    try {
      // 1) navigator.share succeeds
      Object.defineProperty(navigator, 'canShare', { configurable: true, value: vi.fn(() => false) });
      Object.defineProperty(navigator, 'share', { configurable: true, value: vi.fn(async () => {}) });
      const resShare = await exportTranscriptArtifact({
        filename: secretTitle, content: secretContent, mimeType: 'text/markdown;charset=utf-8', format: 'Markdown', tr: t,
      });
      expect(resShare).toBe('已通过系统分享导出 Markdown');

      // 2) navigator.share AbortError -> honest cancel notice, 0 diag fail
      Object.defineProperty(navigator, 'share', {
        configurable: true,
        value: vi.fn(async () => { throw Object.assign(new Error('cancelled'), { name: 'AbortError' }); }),
      });
      const resAbort = await exportTranscriptArtifact({
        filename: secretTitle, content: secretContent, mimeType: 'text/html;charset=utf-8', format: 'HTML', tr: t,
      });
      expect(resAbort).toBe('已取消导出');
      expect(clientDiagRing.snapshot()).toHaveLength(0);

      // 3) No share -> clipboard fallback succeeds with honest copied notice
      Object.defineProperty(navigator, 'share', { configurable: true, value: undefined });
      Object.defineProperty(navigator, 'clipboard', {
        configurable: true,
        value: { writeText: vi.fn(async () => {}) },
      });
      const resClipMd = await exportTranscriptArtifact({
        filename: secretTitle, content: secretContent, mimeType: 'text/markdown;charset=utf-8', format: 'Markdown', tr: t,
      });
      expect(resClipMd).toBe('已复制 Markdown 内容，可直接粘贴保存');
      const resClipHtml = await exportTranscriptArtifact({
        filename: 'doc.html', content: '<p>x</p>', mimeType: 'text/html;charset=utf-8', format: 'HTML', tr: t,
      });
      expect(resClipHtml).toBe('已复制 HTML 内容，可直接粘贴保存');

      // 4) Total failure -> honest error + CLI_IPC/4/EXPORT_FAIL + 60s coalesce + 0 transcript/title leak
      Object.defineProperty(navigator, 'clipboard', {
        configurable: true,
        value: { writeText: vi.fn(async () => { throw new Error('denied'); }) },
      });
      const origExec = (document as unknown as { execCommand?: unknown }).execCommand;
      Object.defineProperty(document, 'execCommand', { configurable: true, value: undefined });
      try {
        const fail1 = await exportTranscriptArtifact({
          filename: secretTitle, content: secretContent, mimeType: 'text/markdown;charset=utf-8', format: 'Markdown', tr: t,
        });
        const fail2 = await exportTranscriptArtifact({
          filename: secretTitle, content: secretContent, mimeType: 'text/markdown;charset=utf-8', format: 'Markdown', tr: t,
        });
        expect(fail1).toBe('导出失败，请重试或改用复制对话内容');
        expect(fail2).toBe('导出失败，请重试或改用复制对话内容');
      } finally {
        Object.defineProperty(document, 'execCommand', { configurable: true, value: origExec });
      }

      const stats = clientDiagRing.getStats();
      expect(stats.suppressed).toBe(1);
      const report = clientDiagRing.formatTextReport();
      expect(report).toContain('CLI_IPC/4/EXPORT_FAIL');
      expect(report).toContain('suppressed=1');
      expect(report).not.toContain(secretContent);
      expect(report).not.toContain(secretTitle);
      expect(createElSpy.mock.calls.filter(([tag]) => String(tag).toLowerCase() === 'a')).toHaveLength(0);
    } finally {
      Object.defineProperty(navigator, 'share', { configurable: true, value: origShare });
      Object.defineProperty(navigator, 'canShare', { configurable: true, value: origCanShare });
      if (origClipboard) Object.defineProperty(navigator, 'clipboard', origClipboard);
    }
  });

  it('BF-637/#39669 static contracts: Info.plist zh_CN/en, Swift shake/linkPreview/DispatchGroup, tokens.css touch-callout reset', async () => {
    const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
      readFileSync: (p: string, enc: 'utf8') => string;
    };
    const pathMod = (await import(/* @vite-ignore */ ['node', 'path'].join(':'))) as {
      resolve: (...parts: string[]) => string;
    };
    const cwd = (globalThis as unknown as { process: { cwd: () => string } }).process.cwd();
    const root = pathMod.resolve(cwd, '..', '..');
    const plist = fsMod.readFileSync(pathMod.resolve(root, 'clients/mobile_shells/ios/Info.plist'), 'utf8');
    expect(plist).toContain('<key>CFBundleLocalizations</key>');
    expect(plist).toContain('<string>zh-Hans</string>');
    expect(plist).toContain('<string>en</string>');

    const swift = fsMod.readFileSync(pathMod.resolve(root, 'clients/mobile_shells/ios/TabletWebViewController.swift'), 'utf8');
    expect(swift).toContain('UIApplication.shared.applicationSupportsShakeToEdit = false');
    expect(swift).toContain('wv.allowsLinkPreview = false');
    expect(swift).toContain('DispatchGroup()');
    expect(swift).toContain('DispatchWorkItem');
    expect(swift).toContain('.now() + 2.5'); expect(swift).toContain('WS_BG_SUSPEND'); expect(swift).toContain('bgSuspendGen');
    const bgFn = swift.slice(swift.indexOf('func notifyBackgroundSuspend()'), swift.indexOf('func notifyForegroundResume()'));
    expect(bgFn).not.toMatch(/\b(NSLog|print)\s*\(/);
    const css = fsMod.readFileSync(pathMod.resolve(root, 'packages/ui/src/styles/tokens.css'), 'utf8');
    expect(css).toMatch(/#app\s*\{[^}]*-webkit-touch-callout:\s*none;/s);
    expect(css).toMatch(/button\s*\{[^}]*-webkit-touch-callout:\s*none;/s);
    expect(css).toMatch(/\.bf-markdown\s*\{[^}]*-webkit-touch-callout:\s*default;/s);
  });

  it('BF-658 Anchor 4 runtime: window.__bfClientDiagRecord records & coalesces WS_BG_SUSPEND and ignores invalid args', () => {
    const rec = (window as Window & { __bfClientDiagRecord?: (...args: unknown[]) => void }).__bfClientDiagRecord;
    expect(typeof rec).toBe('function');
    rec?.('INVALID_MOD', 4, 'WS_BG_SUSPEND', { reason: 'bg_timeout' }, 'tablet_bg_suspend');
    rec?.('CLI_WS', 99, 'WS_BG_SUSPEND', { reason: 'bg_timeout' }, 'tablet_bg_suspend');
    rec?.('CLI_WS', 4, '   ', { reason: 'bg_timeout' }, 'tablet_bg_suspend');
    expect(clientDiagRing.snapshot()).toHaveLength(0);
    rec?.('CLI_WS', 4, 'WS_BG_SUSPEND', { reason: 'bg_timeout' }, 'tablet_bg_suspend');
    rec?.('CLI_WS', 4, 'WS_BG_SUSPEND', { reason: 'bg_timeout' }, 'tablet_bg_suspend');
    const report = clientDiagRing.formatTextReport();
    expect(report).toContain('CLI_WS/4/WS_BG_SUSPEND');
    expect(report).toContain('reason=bg_timeout');
    expect(report).toContain('suppressed=1');
  });
});
