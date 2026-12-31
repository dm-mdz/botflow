import { afterEach, describe, expect, it } from 'vitest';
import { flushSync, mount, unmount } from 'svelte';
import SafeMarkdown from '../components/common/SafeMarkdown.svelte';

async function readTextFile(relPathFromTestFile: string): Promise<string> {
  const fsId: string = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: URL, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(new URL(relPathFromTestFile, import.meta.url), 'utf-8');
}

function extractCssRule(source: string, selectorRegex: RegExp): string {
  const match = source.match(selectorRegex);
  expect(match, `Missing CSS rule for ${selectorRegex}`).not.toBeNull();
  return match?.[1] ?? '';
}

describe('BF-547: long-path markdown wrapping and bubble anti-clipping contract', () => {
  let host: HTMLDivElement | null = null;

  afterEach(() => {
    if (host) {
      host.remove();
      host = null;
    }
  });

  it('enforces SafeMarkdown wrapping rules while preserving table and code horizontal scroll', async () => {
    const src = await readTextFile('../components/common/SafeMarkdown.svelte');

    const markdownRule = extractCssRule(src, /\.bf-markdown\s*\{([^}]*)\}/);
    expect(markdownRule).toMatch(/min-width:\s*0/);
    expect(markdownRule).toMatch(/max-width:\s*100%/);
    expect(markdownRule).toMatch(/overflow-wrap:\s*anywhere/);

    const blockRule = extractCssRule(src, /\.bf-md-block\s*\{([^}]*)\}/);
    expect(blockRule).toMatch(/min-width:\s*0/);
    expect(blockRule).toMatch(/max-width:\s*100%/);
    expect(blockRule).toMatch(/overflow-wrap:\s*anywhere/);

    for (const tag of ['p', 'a', 'li']) {
      const rule = extractCssRule(
        src,
        new RegExp(`\\.bf-md-block\\s+:global\\(${tag}\\)\\s*\\{([^}]*)\\}`),
      );
      expect(rule).toMatch(/min-width:\s*0/);
      expect(rule).toMatch(/max-width:\s*100%/);
      expect(rule).toMatch(/overflow-wrap:\s*anywhere/);
    }

    const tableWrapRule = extractCssRule(
      src,
      /\.bf-md-block\s+:global\(\.bf-md-table-wrap\)\s*\{([^}]*)\}/,
    );
    expect(tableWrapRule).toMatch(/overflow-x:\s*auto/);
    expect(tableWrapRule).toMatch(/max-width:\s*100%/);

    const preRule = extractCssRule(
      src,
      /\.bf-md-code-wrap\s+:global\(pre\),\s*\.bf-md-code-wrap\s+:global\(pre\.bf-code-block\)\s*\{([^}]*)\}/,
    );
    expect(preRule).toMatch(/overflow-x:\s*auto/);
    expect(preRule).toMatch(/max-width:\s*100%/);
  });

  it('enforces flex shrink and horizontal overflow containment across chat list and bubble CSS', async () => {
    const chatPaneCss = await readTextFile('../components/chat/chat_pane.css');
    const listRule = extractCssRule(chatPaneCss, /\.bf-list\s*\{([^}]*)\}/);
    expect(listRule).toMatch(/box-sizing:\s*border-box/);
    expect(listRule).toMatch(/min-width:\s*0/);
    expect(listRule).toMatch(/max-width:\s*100%/);
    expect(listRule).toMatch(/overflow-x:\s*hidden/);

    const virtualCss = await readTextFile('../components/chat/virtual_message_list.css');
    const virtualListRule = extractCssRule(virtualCss, /\.bf-virtual-list\s*\{([^}]*)\}/);
    expect(virtualListRule).toMatch(/box-sizing:\s*border-box/);
    expect(virtualListRule).toMatch(/min-width:\s*0/);
    expect(virtualListRule).toMatch(/max-width:\s*100%/);
    expect(virtualListRule).toMatch(/overflow-x:\s*hidden/);

    const flowListRule = extractCssRule(virtualCss, /\.bf-flow-list\s*\{([^}]*)\}/);
    expect(flowListRule).toMatch(/box-sizing:\s*border-box/);
    expect(flowListRule).toMatch(/min-width:\s*0/);
    expect(flowListRule).toMatch(/max-width:\s*100%/);
    expect(flowListRule).toMatch(/overflow-x:\s*hidden/);

    const flowRowRule = extractCssRule(virtualCss, /\.bf-flow-row\s*\{([^}]*)\}/);
    expect(flowRowRule).toMatch(/box-sizing:\s*border-box/);
    expect(flowRowRule).toMatch(/min-width:\s*0/);
    expect(flowRowRule).toMatch(/max-width:\s*100%/);

    const bubbleCss = await readTextFile('../components/chat/message_bubble.css');
    const bubbleRowRule = extractCssRule(bubbleCss, /\.bf-bubble-row\s*\{([^}]*)\}/);
    expect(bubbleRowRule).toMatch(/box-sizing:\s*border-box/);
    expect(bubbleRowRule).toMatch(/min-width:\s*0/);
    expect(bubbleRowRule).toMatch(/max-width:\s*(min\(860px,\s*100%\)|100%)/);
  });

  it('renders long local file-path links inside list items and paragraphs with click routing intact', () => {
    const longPath =
      '/Volumes/Example/Developer/Projects/BotFlow_w3_artifacts/w3_design/01_w3_lld.md';
    const openedLocal: string[] = [];
    host = document.createElement('div');
    document.body.appendChild(host);

    const app = mount(SafeMarkdown, {
      target: host,
      props: {
        source: [
          `请查看详设正文：${longPath}`,
          '',
          `- 装配表：[${longPath}](file://${longPath})`,
          '',
          '| 列A | 列B |',
          '| --- | --- |',
          '| 值1 | 值2 |',
          '',
          '```ts',
          'const veryLongCodeIdentifierWithoutSpaces = "0123456789abcdef0123456789abcdef";',
          '```',
        ].join('\n'),
        onOpenLocalFile: (p: string) => openedLocal.push(p),
      },
    });
    flushSync();

    try {
      const root = host.querySelector('.bf-markdown');
      expect(root).not.toBeNull();
      const anchors = Array.from(host.querySelectorAll('a'));
      expect(anchors.length).toBeGreaterThanOrEqual(1);
      expect(anchors.some((a) => a.textContent?.includes('01_w3_lld.md'))).toBe(true);

      const localAnchor = host.querySelector('a[data-bf-local-path]');
      expect(localAnchor).not.toBeNull();
      localAnchor?.dispatchEvent(new MouseEvent('click', { bubbles: true, cancelable: true }));
      expect(openedLocal).toContain(longPath);

      expect(host.querySelector('.bf-md-table-wrap table')).not.toBeNull();
      expect(host.querySelector('pre.bf-code-block')).not.toBeNull();
    } finally {
      unmount(app);
    }
  });
});
