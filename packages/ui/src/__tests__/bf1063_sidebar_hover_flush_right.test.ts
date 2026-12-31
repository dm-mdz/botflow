import fs from 'node:fs';
import path from 'node:path';
import { describe, expect, it } from 'vitest';

const SIDEBAR_ITEMS_CSS_PATH = path.resolve(
  __dirname,
  '../shells/wide/sidebar/bot_sidebar_items.css',
);

function stripTouchOnlyMediaBlocks(rawCss: string): string {
  const cleaned = rawCss.replace(/\/\*[\s\S]*?\*\//g, '');
  let out = '';
  let i = 0;
  const re = /@media\s*\(\s*hover\s*:\s*none\s*\)\s*,\s*\(\s*pointer\s*:\s*coarse\s*\)\s*\{/g;
  let m: RegExpExecArray | null;
  while ((m = re.exec(cleaned)) !== null) {
    out += cleaned.slice(i, m.index);
    let depth = 1;
    let j = m.index + m[0].length;
    while (j < cleaned.length && depth > 0) {
      if (cleaned[j] === '{') depth += 1;
      else if (cleaned[j] === '}') depth -= 1;
      j += 1;
    }
    i = j;
    re.lastIndex = j;
  }
  out += cleaned.slice(i);
  return out;
}

describe('P1 BF-1063 (IMG_0031): Sidebar .bf-tree-act & .bf-edit-bot hover-only reveal + zero-width collapse', () => {
  const css = fs.readFileSync(SIDEBAR_ITEMS_CSS_PATH, 'utf-8');

  it('collapses hidden .bf-tree-act and .bf-edit-bot to width:0 / margin:0 / padding:0 / overflow:hidden / opacity:0 / pointer-events:none', () => {
    const treeActBlock = css.match(/\.bf-tree-act\s*\{[^}]*\}/);
    expect(treeActBlock).toBeTruthy();
    expect(treeActBlock?.[0]).toContain('width: 0;');
    expect(treeActBlock?.[0]).toContain('margin: 0;');
    expect(treeActBlock?.[0]).toContain('padding: 0;');
    expect(treeActBlock?.[0]).toContain('overflow: hidden;');
    expect(treeActBlock?.[0]).toContain('opacity: 0;');
    expect(treeActBlock?.[0]).toContain('pointer-events: none;');
    expect(treeActBlock?.[0]).toContain('flex-shrink: 0;');

    const editBotBlock = css.match(/\n\.bf-edit-bot\s*\{[^}]*\}/);
    expect(editBotBlock).toBeTruthy();
    expect(editBotBlock?.[0]).toContain('width: 0;');
    expect(editBotBlock?.[0]).toContain('margin: 0;');
    expect(editBotBlock?.[0]).toContain('padding: 0;');
    expect(editBotBlock?.[0]).toContain('overflow: hidden;');
    expect(editBotBlock?.[0]).toContain('opacity: 0;');
    expect(editBotBlock?.[0]).toContain('pointer-events: none;');
    expect(editBotBlock?.[0]).toContain('flex-shrink: 0;');
  });

  it('keeps desktop/base CSS free of .is-current/.is-active forced-visible gaps while preserving hover, :focus-within, and BF-1100 touch/iPad reachability', () => {
    const desktopBaseCss = stripTouchOnlyMediaBlocks(css);
    expect(desktopBaseCss).not.toMatch(/\.bf-tree-proj-row\.is-current\s+\.bf-tree-act/);
    expect(desktopBaseCss).not.toMatch(/\.bf-tree-lead-wrap\.is-(?:active|current)\s+\.bf-edit-bot/);
    expect(desktopBaseCss).not.toMatch(/\.bf-tree-sub-wrap\.is-(?:active|current)\s+\.bf-edit-bot/);
    expect(desktopBaseCss).not.toMatch(/\.bf-bot-wrap\.is-(?:active|current)\s+\.bf-edit-bot\s*[,{]/);

    // Desktop hover reveal strictly scoped inside pointer-fine hover media query + keyboard :focus-within + explicit .is-actions-open
    expect(css).toMatch(/\.bf-tree-proj-row:focus-within\s+\.bf-tree-act[^{]*\{[^}]*width:\s*20px;[^}]*opacity:\s*1;[^}]*pointer-events:\s*auto;/s);
    expect(css).toMatch(/\.bf-tree-proj-row:hover\s+\.bf-tree-act\s*\{[^}]*width:\s*20px;[^}]*opacity:\s*1;[^}]*pointer-events:\s*auto;/s);
    expect(css).toMatch(/\.bf-bot-wrap:focus-within\s+\.bf-edit-bot[^{]*\{[^}]*width:\s*26px;[^}]*opacity:\s*1;[^}]*pointer-events:\s*auto;/s);
    expect(css).toMatch(/\.bf-bot-wrap:hover\s+\.bf-edit-bot\s*\{[^}]*width:\s*26px;[^}]*opacity:\s*1;[^}]*pointer-events:\s*auto;/s);

    // BF-1100: Touch/iPad devices (@media (hover: none), (pointer: coarse)) MUST reveal +/... on current/active & .is-actions-open rows
    expect(css).toMatch(/@media\s*\(hover:\s*none\),\s*\(pointer:\s*coarse\)\s*\{[^}]*\.bf-tree-proj-row\.is-current\s+\.bf-tree-act[^{]*\{[^}]*width:\s*26px;[^}]*opacity:\s*1;[^}]*pointer-events:\s*auto;/s);
    expect(css).toMatch(/@media\s*\(hover:\s*none\),\s*\(pointer:\s*coarse\)\s*\{[^}]*\.bf-bot-wrap\.is-active\s+\.bf-edit-bot[^{]*\{[^}]*width:\s*26px;[^}]*opacity:\s*1;[^}]*pointer-events:\s*auto;/s);
  });
});
