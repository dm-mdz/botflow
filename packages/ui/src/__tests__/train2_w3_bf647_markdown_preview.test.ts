import { cleanup, fireEvent, render, screen, waitFor } from '@testing-library/svelte';
import { tick } from 'svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { prefsStore } from '../bindings/prefs.svelte';
import SafeMarkdown from '../components/common/SafeMarkdown.svelte';
import {
  clearMarkdownBlockCache,
  MAX_STREAMING_MD_PREVIEW_CHARS,
  parseMarkdownBlocksIncremental,
} from '../components/common/markdown_blocks';
import type { ShikiHighlighterLike } from '../workers/shiki_highlight';

async function readTextFile(relPathFromTestFile: string): Promise<string> {
  const fsId: string = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: URL, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(new URL(relPathFromTestFile, import.meta.url), 'utf-8');
}

describe('Train-2 W3 BF-647: Fenced markdown preview, source/wrap toggles, XSS & O(1) streaming', () => {
  afterEach(() => {
    cleanup();
    clearMarkdownBlockCache();
    prefsStore.setLang('zh-CN');
    vi.restoreAllMocks();
  });

  it('TC-BF647-01: fenced markdown/md/MD+meta render .bf-md-preview-body by default; ts/json stay code blocks with 0 preview toggle', () => {
    const src = [
      '```markdown',
      '## Spec Title',
      '',
      '- **Item A** with [docs](https://example.com)',
      '',
      '| Col1 | Col2 |',
      '| --- | --- |',
      '| v1 | v2 |',
      '```',
      '',
      '```MD title="spec.md"',
      'Secondary preview block',
      '```',
      '',
      '```ts',
      'export const x = 42;',
      '```',
    ].join('\n');

    const view = render(SafeMarkdown, { source: src, cacheKey: 'msg-1' });
    const previews = screen.getAllByTestId('md-preview-body');
    expect(previews).toHaveLength(2);
    expect(previews[0]!.querySelector('h2')?.textContent).toBe('Spec Title');
    expect(previews[0]!.querySelector('strong')?.textContent).toBe('Item A');
    expect(previews[0]!.querySelector('.bf-md-table-wrap table')).toBeTruthy();
    expect(previews[1]!.textContent).toContain('Secondary preview block');

    const toggleBtns = screen.getAllByTestId('md-preview-toggle-btn');
    expect(toggleBtns).toHaveLength(2);
    expect(toggleBtns[0]!.getAttribute('data-mode')).toBe('preview');
    expect(toggleBtns[0]!.getAttribute('aria-pressed')).toBe('false');
    expect(toggleBtns[0]!.getAttribute('title')).toBeNull();
    expect(toggleBtns[0]!.querySelector('svg[data-icon="code"]')).toBeTruthy();

    // Non-markdown ts block still renders <pre.bf-code-block> with 0 preview toggle
    const preEls = view.container.querySelectorAll('pre.bf-code-block');
    expect(preEls).toHaveLength(1);
    expect(preEls[0]!.textContent).toContain('export const x = 42;');
    view.unmount();
  });

  it('TC-BF647-02: toggle switches per-block state, survives streaming updates, triggers lazy Shiki, stops propagation, copies raw code, and resets on cacheKey change', async () => {
    const writeText = vi.fn(async () => undefined);
    Object.defineProperty(navigator, 'clipboard', {
      configurable: true,
      value: { writeText },
    });
    const highlightSpy = vi.fn(async (code: string, _lang: string, theme: 'light' | 'dark', jobVersion: number) => ({
      jobId: 1,
      html: `<span class="tok-kw">${code}</span>`,
      theme,
      jobVersion,
      fallback: false,
    }));
    const highlighter: ShikiHighlighterLike = { highlight: highlightSpy };

    const md1 = '```markdown\n# First\n```';
    const md2 = '```md\n# Second\n```';
    const parentClicks = vi.fn();
    const host = document.createElement('div');
    host.addEventListener('click', parentClicks);
    document.body.appendChild(host);

    const view = render(SafeMarkdown, {
      target: host,
      props: { source: `${md1}\n\n${md2}`, cacheKey: 'stream-msg-1', streaming: true, highlighter },
    });
    await tick();
    // Preview mode skips Shiki worker calls (0 calls)
    expect(highlightSpy).toHaveBeenCalledTimes(0);

    // Copy in preview mode copies raw markdown source & stops propagation
    const copyBtns = screen.getAllByTestId('md-code-copy-btn');
    await fireEvent.click(copyBtns[0]!);
    expect(writeText).toHaveBeenCalledWith('# First');
    expect(parentClicks).toHaveBeenCalledTimes(0);

    // Toggle block 0 to source -> block 1 stays preview; lazy Shiki fires ONLY for block 0; stopPropagation works
    const toggles = screen.getAllByTestId('md-preview-toggle-btn');
    await fireEvent.click(toggles[0]!);
    await tick();
    expect(parentClicks).toHaveBeenCalledTimes(0);
    expect(screen.getAllByTestId('md-preview-body')).toHaveLength(1);
    expect(toggles[0]!.getAttribute('data-mode')).toBe('source');
    expect(toggles[0]!.getAttribute('aria-pressed')).toBe('true');
    expect(toggles[0]!.querySelector('svg[data-icon="eye"]')).toBeTruthy();
    await waitFor(() => expect(highlightSpy).toHaveBeenCalledTimes(1));

    // Copy in source mode also copies raw markdown source
    await fireEvent.click(screen.getAllByTestId('md-code-copy-btn')[0]!);
    expect(writeText).toHaveBeenLastCalledWith('# First');

    // Appending streaming tail preserves block 0 source mode
    await view.rerender({ source: `${md1}\n\n${md2}\n\nTrailing chunk`, cacheKey: 'stream-msg-1', streaming: true, highlighter });
    expect(screen.getAllByTestId('md-preview-toggle-btn')[0]!.getAttribute('data-mode')).toBe('source');

    // Switching cacheKey resets per-block source toggle back to preview
    await view.rerender({ source: md1, cacheKey: 'stream-msg-2', streaming: false, highlighter });
    expect(screen.getByTestId('md-preview-toggle-btn').getAttribute('data-mode')).toBe('preview');

    view.unmount();
    host.remove();
  });

  it('TC-BF647-03: soft-wrap toggle flips .is-wrapped with stopPropagation and preserves bf547/P2-2 anti-truncation CSS contracts', async () => {
    const view = render(SafeMarkdown, {
      source: '```ts\nconst veryLongIdentifierName = "a".repeat(200);\n```',
      cacheKey: 'wrap-msg-1',
    });
    const wrapBtn = screen.getByTestId('md-code-wrap-btn');
    const codeWrap = view.container.querySelector('.bf-md-code-wrap')!;
    expect(wrapBtn.getAttribute('aria-pressed')).toBe('false');
    expect(wrapBtn.getAttribute('title')).toBeNull();
    expect(codeWrap.classList.contains('is-wrapped')).toBe(false);

    await fireEvent.click(wrapBtn);
    expect(wrapBtn.getAttribute('aria-pressed')).toBe('true');
    expect(codeWrap.classList.contains('is-wrapped')).toBe(true);
    view.unmount();

    const safeMdSrc = await readTextFile('../components/common/SafeMarkdown.svelte');
    expect(safeMdSrc).toMatch(/\.bf-md-code-head\s*\{[^}]*display:\s*flex;[^}]*min-width:\s*0;/s);
    expect(safeMdSrc).toMatch(/\.bf-code-lang-badge\s*\{[^}]*text-overflow:\s*ellipsis;[^}]*white-space:\s*nowrap;/s);
    expect(safeMdSrc).toMatch(/\.bf-code-actions\s*\{[^}]*flex-shrink:\s*0;/s);
    expect(safeMdSrc).toMatch(/\.bf-md-code-wrap\s+:global\(pre\.bf-code-block\)\s*\{[^}]*border:\s*none;[^}]*border-radius:\s*0;/s);
    expect(safeMdSrc).toMatch(/\.bf-md-code-wrap\.is-wrapped\s+:global\(pre\.bf-code-block\)\s*\{[^}]*white-space:\s*pre-wrap;[^}]*overflow-wrap:\s*anywhere;/s);

    const bubbleCss = await readTextFile('../components/chat/message_bubble.css');
    expect(bubbleCss).toMatch(/\.bf-bubble-body\s*\{[^}]*box-sizing:\s*border-box;[^}]*overflow-x:\s*clip;/s);
  });

  it('TC-BF647-04: fenced markdown strictly sanitizes XSS vectors and caps nested fenced markdown at depth 1', () => {
    const malicious = [
      '````markdown',
      '<script>alert(1)</script>',
      '<img src="x" onerror="alert(1)">',
      '<iframe src="https://evil.test"></iframe>',
      '',
      '[click](javascript:alert(1))',
      '',
      '```markdown',
      '## Nested stays code',
      '```',
      '````',
    ].join('\n');

    const view = render(SafeMarkdown, { source: malicious, cacheKey: 'xss-msg-1' });
    const preview = screen.getByTestId('md-preview-body');
    expect(preview.querySelector('script')).toBeNull();
    expect(preview.querySelector('iframe')).toBeNull();
    expect(preview.innerHTML).not.toMatch(/onerror\s*=/i);
    expect(preview.innerHTML).not.toMatch(/javascript:/i);
    expect(preview.querySelector('a[href^="javascript:"]')).toBeNull();
    // Nested fenced markdown renders as normal <pre><code>, never recursing into another preview card
    expect(screen.getAllByTestId('md-preview-body')).toHaveLength(1);
    expect(preview.querySelector('pre code')?.textContent).toContain('## Nested stays code');
    view.unmount();
  });

  it('TC-BF647-05: O(1) incremental streaming freezes closed markdown blocks by reference (===), guards >24KB unclosed tail, and skips Shiki on oversized tail (P2-1)', async () => {
    const k = 'inc-bf647';
    const chunk1 = '```markdown\n# Frozen Spec\n```\n\nFirst para';
    const blocks1 = parseMarkdownBlocksIncremental(k, chunk1, 'light', true);
    const chunk2 = `${chunk1} more streamed words`;
    const blocks2 = parseMarkdownBlocksIncremental(k, chunk2, 'light', true);
    expect(blocks1[0]?.isMarkdownPreview).toBe(true);
    expect(blocks2[0]).toBe(blocks1[0]);

    // Unclosed >24KB streaming markdown tail defers preview AND skips Shiki (P2-1)
    const oversized = `\`\`\`markdown\n${'x'.repeat(MAX_STREAMING_MD_PREVIEW_CHARS + 64)}`;
    const tailBlocks = parseMarkdownBlocksIncremental('inc-big', oversized, 'light', true);
    expect(tailBlocks[0]?.isCode).toBe(true);
    expect(tailBlocks[0]?.isMarkdownPreview).toBeFalsy();

    const highlightSpy = vi.fn(async () => null);
    const view = render(SafeMarkdown, {
      source: oversized,
      cacheKey: 'inc-big-view',
      streaming: true,
      highlighter: { highlight: highlightSpy },
    });
    await tick();
    expect(highlightSpy).toHaveBeenCalledTimes(0);
    view.unmount();
  });
});
