import { readdirSync, readFileSync } from 'node:fs';
import path from 'node:path';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { cleanup } from '@testing-library/svelte';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';

function extractNormalizedSelectors(cssSource: string): string[] {
  const stripped = cssSource
    .replace(/\/\*[\s\S]*?\*\//g, '')
    .replace(/@keyframes\s+[^{]+\{(?:[^{}]|\{[^{}]*\})*\}/g, '');
  const out: string[] = [];
  const blockRe = /([^{}@;]+)\{([^{}]+)\}/g;
  let m: RegExpExecArray | null;
  while ((m = blockRe.exec(stripped)) !== null) {
    const rawHeader = m[1]!.trim();
    if (!rawHeader || rawHeader.startsWith('@')) continue;
    let depth = 0;
    let cur = '';
    for (const ch of rawHeader) {
      if (ch === '(') depth += 1;
      else if (ch === ')') depth = Math.max(0, depth - 1);
      if (ch === ',' && depth === 0) {
        const s = cur.replace(/\s+/g, ' ').trim();
        if (s && !/^(from|to|\d+%)$/.test(s)) out.push(s);
        cur = '';
      } else {
        cur += ch;
      }
    }
    const tail = cur.replace(/\s+/g, ' ').trim();
    if (tail && !/^(from|to|\d+%)$/.test(tail)) out.push(tail);
  }
  return out;
}

function findCrossFileCssCollisions(dirPath: string): Array<{ selector: string; files: string[] }> {
  const bySelector = new Map<string, Set<string>>();
  for (const name of readdirSync(dirPath).sort()) {
    if (!name.endsWith('.css')) continue;
    const src = readFileSync(path.join(dirPath, name), 'utf8');
    for (const sel of extractNormalizedSelectors(src)) {
      let set = bySelector.get(sel);
      if (!set) {
        set = new Set<string>();
        bySelector.set(sel, set);
      }
      set.add(name);
    }
  }
  const collisions: Array<{ selector: string; files: string[] }> = [];
  for (const [selector, files] of bySelector.entries()) {
    if (files.size > 1) collisions.push({ selector, files: [...files].sort() });
  }
  return collisions;
}

describe('BF-41879 / T4-R2-S3b: Chat & Compact CSS collision sweep + CompactLeftDrawer & BF-807 landscape rules', () => {
  afterEach(() => {
    cleanup();
    remoteDeskStore.reset();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  it('eliminates ALL cross-file CSS selector collisions across components/chat/*.css and shells/compact/*.css', () => {
    const chatDir = path.resolve(process.cwd(), 'src/components/chat');
    const compactDir = path.resolve(process.cwd(), 'src/shells/compact');

    expect(findCrossFileCssCollisions(chatDir)).toEqual([]);
    expect(findCrossFileCssCollisions(compactDir)).toEqual([]);

    // chat_pane.css scopes .bf-x and .bf-list under .bf-chat (zero global leak)
    const chatPaneCss = readFileSync(path.join(chatDir, 'chat_pane.css'), 'utf8');
    expect(chatPaneCss).toMatch(/\.bf-chat\s+\.bf-x\s*\{/);
    expect(chatPaneCss).toMatch(/\.bf-chat\s+\.bf-list\s*\{/);
    expect(chatPaneCss).not.toMatch(/^\.bf-x\s*\{/m);
    expect(chatPaneCss).not.toMatch(/^\.bf-list\s*\{/m);

    // composer_model_popover.css has ZERO .bf-cmp-dev-* duplicates (single SSOT in composer_exec_device.css)
    const modelPopoverCss = readFileSync(path.join(chatDir, 'composer_model_popover.css'), 'utf8');
    expect(modelPopoverCss).not.toContain('.bf-cmp-dev-');

    // message_bubble.css is self-contained for user-select:text on .bf-bubble-body & .bf-markdown
    const msgBubbleCss = readFileSync(path.join(chatDir, 'message_bubble.css'), 'utf8');
    expect(msgBubbleCss).toMatch(/\.bf-bubble-body\s*\{[^}]*user-select:\s*text;[^}]*-webkit-touch-callout:\s*default;/s);
    expect(msgBubbleCss).toMatch(/\.bf-bubble-body\s+\.bf-markdown\s*\{[^}]*user-select:\s*text;[^}]*-webkit-touch-callout:\s*default;/s);

    // SystemNoticeCard.svelte has ZERO orphaned .bf-sn-* scoped selectors
    const snSrc = readFileSync(path.join(chatDir, 'SystemNoticeCard.svelte'), 'utf8');
    const [tpl = '', sty = ''] = snSrc.split('<style>');
    const tplClasses = new Set<string>();
    for (const m of tpl.matchAll(/class="([^"]+)"/g)) {
      for (const tok of m[1]!.split(/\s+/)) {
        if (tok && !tok.includes('{')) tplClasses.add(tok);
      }
    }
    const orphans: string[] = [];
    for (const m of sty.matchAll(/\.(bf-sn-[\w-]+)/g)) {
      if (!tplClasses.has(m[1]!)) orphans.push(m[1]!);
    }
    expect(orphans).toEqual([]);
  });

  it('CompactLeftDrawer uses uiPkg.version || 3.1.0 & BF-807 phone-landscape rules exist', () => {
    // Addendum #2 (S1226-2015): CompactLeftDrawer uses uiPkg.version || '3.1.0'
    const drawerSrc = readFileSync(path.resolve(process.cwd(), 'src/shells/compact/CompactLeftDrawer.svelte'), 'utf8');
    expect(drawerSrc).toContain("uiPkg.version || '3.1.0'");
    expect(drawerSrc).toContain("BotFlow v{uiPkg.version || '3.1.0'}");

    // Addendum #3 (BF-807): chat_pane.css & composer_bar.css phone-landscape rules
    const chatPaneCss = readFileSync(path.resolve(process.cwd(), 'src/components/chat/chat_pane.css'), 'utf8');
    const composerBarCss = readFileSync(path.resolve(process.cwd(), 'src/components/chat/composer_bar.css'), 'utf8');
    expect(chatPaneCss).toContain('@media (max-height: 500px) and (orientation: landscape)');
    expect(chatPaneCss).toContain('min-height: 36px');
    expect(composerBarCss).toContain('@media (max-height: 500px) and (orientation: landscape)');
    expect(composerBarCss).toContain('max-height: 72px');
  });
});
