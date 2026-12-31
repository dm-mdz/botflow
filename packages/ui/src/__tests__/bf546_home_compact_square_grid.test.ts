import { fireEvent, render, screen } from '@testing-library/svelte';
import { describe, expect, it, vi } from 'vitest';
import { botStatusLabel, resolveBotStatusDisplay } from '../lib/bot_status';
import type { BotItem, ProjectItem } from '../bindings/workspace.svelte';
import HomeCompactCard from '../shells/wide/home/HomeCompactCard.svelte';

async function readUiFile(relPath: string): Promise<string> {
  const fsId: string = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

const PROJ: ProjectItem = {
  id: 1,
  projUid: 'p1',
  name: 'Alpha',
  description: 'Compact grid test',
  workspacePath: '/tmp/alpha',
  archived: false,
  managerBotId: 100,
  stages: [],
  homeModulesOrder: [],
};

function makeBot(id: number, name: string): BotItem {
  return {
    id,
    projId: 1,
    groupId: null,
    name,
    role: 'dev',
    vendor: 'claude',
    model: 'claude-sonnet',
    reasoningTier: 'medium',
    permMode: 'default',
    execDeviceId: 'dev_local',
    pinned: false,
    hidden: false,
    sortOrder: id,
    extraDirs: [],
    isManager: id === 100,
    handoffSummary: '',
    bindEpoch: 1,
  };
}

describe('BF-546 & BF-572: HomeCompactCard semantic <article>, clickable 64px sub-bot buttons & status labels', () => {
  it('TC-W6-572-L1-01: renders 0, 3, 5, 6 (4 + +2) and 9 (4 + +5) with direct sub-bot clicks, status labels & in-place +N expand', async () => {
    const lead = makeBot(100, '总控');

    // 0 subBots -> empty hint, no grid
    const r0 = render(HomeCompactCard, {
      proj: PROJ,
      leadBot: lead,
      subBots: [],
      onOpenBotConv: () => {},
    });
    expect(r0.container.querySelector('article.bf-hc-card')).toBeTruthy();
    expect(r0.container.querySelector('button.bf-hc-main-hit')).toBeTruthy();
    expect(r0.container.querySelectorAll('.bf-hc-sub-bot').length).toBe(0);
    expect(r0.container.querySelector('.bf-hc-sub-more')).toBeNull();
    r0.unmount();

    // 3 subBots -> 3 clickable buttons, no +N
    const onOpen3 = vi.fn();
    const subs3 = [makeBot(1, '前端'), makeBot(2, '后端'), makeBot(3, '测试')];
    const r3 = render(HomeCompactCard, {
      proj: PROJ,
      leadBot: lead,
      subBots: subs3,
      onOpenBotConv: onOpen3,
    });
    expect(r3.container.querySelectorAll('.bf-hc-sub-bot').length).toBe(3);
    expect(r3.container.querySelector('.bf-hc-sub-more')).toBeNull();
    await fireEvent.click(screen.getByTestId('home-compact-sub-2'));
    expect(onOpen3).toHaveBeenCalledTimes(1);
    expect(onOpen3).toHaveBeenCalledWith(1, subs3[1]);
    await fireEvent.click(screen.getByTestId('home-compact-lead-btn-1'));
    expect(onOpen3).toHaveBeenCalledWith(1, lead);
    r3.unmount();

    // 5 subBots -> 5 clickable buttons in one row, zero nested <button> inside <button>, zero native title
    const subs5 = [
      makeBot(1, 'A'),
      makeBot(2, '超长名称测试机器人012345'),
      makeBot(3, 'C'),
      makeBot(4, 'D'),
      makeBot(5, 'E'),
    ];
    const r5 = render(HomeCompactCard, {
      proj: PROJ,
      leadBot: lead,
      subBots: subs5,
      onOpenBotConv: () => {},
    });
    expect(r5.container.querySelector('button button')).toBeNull();
    const tiles5 = r5.container.querySelectorAll('.bf-hc-sub-bot');
    expect(tiles5.length).toBe(5);
    expect(r5.container.querySelector('.bf-hc-sub-more')).toBeNull();
    tiles5.forEach((tile, idx) => {
      const sub = subs5[idx]!;
      const expectedStatus = botStatusLabel(resolveBotStatusDisplay(sub).status);
      expect(tile.tagName).toBe('BUTTON');
      expect(tile.getAttribute('title')).toBeNull();
      expect(tile.getAttribute('aria-label')).toContain(sub.name);
      expect(tile.querySelector('.bf-hc-sub-dot')).toBeTruthy();
      expect(tile.querySelector('.bf-hc-sub-name')?.textContent).toBe(sub.name);
      expect(tile.querySelector('.bf-hc-sub-status')?.textContent).toBe(expectedStatus);
    });
    r5.unmount();

    // 7 subBots -> 4 + "+3", clicking "+3" expands in-place without triggering leadBot
    const onOpen7 = vi.fn();
    const subs7 = Array.from({ length: 7 }, (_, i) => makeBot(i + 1, `Bot${i + 1}`));
    const r7 = render(HomeCompactCard, {
      proj: PROJ,
      leadBot: lead,
      subBots: subs7,
      onOpenBotConv: onOpen7,
    });
    expect(r7.container.querySelectorAll('.bf-hc-sub-bot').length).toBe(4);
    const moreBtn = screen.getByTestId('home-compact-more-1');
    expect(moreBtn.tagName).toBe('BUTTON');
    expect(moreBtn.getAttribute('title')).toBeNull();
    expect(moreBtn.getAttribute('aria-expanded')).toBe('false');
    expect(moreBtn.textContent?.trim()).toBe('+3');

    await fireEvent.click(moreBtn);
    expect(onOpen7).not.toHaveBeenCalled();
    expect(moreBtn.getAttribute('aria-expanded')).toBe('true');
    expect(r7.container.querySelectorAll('.bf-hc-sub-bot').length).toBe(7);

    await fireEvent.click(screen.getByTestId('home-compact-sub-7'));
    expect(onOpen7).toHaveBeenCalledWith(1, subs7[6]);
    r7.unmount();
  });

  it('TC-W6-572-L1-02: home-pane.css defines 5-col grid, fixed 64px tile height, no aspect-ratio:1/1, and vertical budget <= 64px', async () => {
    const homePaneCss = await readUiFile('src/shells/wide/home/home_pane.css');
    const compactCardSvelte = await readUiFile('src/shells/wide/home/HomeCompactCard.svelte');

    expect(homePaneCss).toMatch(/\.bf-hc-roster\s*\{[^}]*display:\s*grid;[^}]*grid-template-columns:\s*repeat\(5,\s*minmax\(0,\s*1fr\)\)/s);
    expect(homePaneCss).toMatch(/\.bf-hc-roster\s*\{[^}]*align-items:\s*stretch/s);
    expect(homePaneCss).not.toMatch(/\.bf-hc-sub-bot,\s*\.bf-hc-sub-more\s*\{[^}]*aspect-ratio:\s*1\s*\/\s*1/s);
    expect(homePaneCss).toMatch(/\.bf-hc-sub-bot,\s*\.bf-hc-sub-more\s*\{[^}]*height:\s*64px;/s);
    expect(homePaneCss).toMatch(/\.bf-hc-sub-bot,\s*\.bf-hc-sub-more\s*\{[^}]*min-width:\s*0;/s);
    expect(homePaneCss).toMatch(/\.bf-hc-sub-bot,\s*\.bf-hc-sub-more\s*\{[^}]*overflow:\s*hidden;/s);
    expect(homePaneCss).toMatch(/\.bf-hc-sub-name\s*\{[^}]*overflow:\s*hidden;[^}]*text-overflow:\s*ellipsis;[^}]*white-space:\s*nowrap/s);
    expect(homePaneCss).toMatch(/\.bf-hc-sub-status\s*\{[^}]*white-space:\s*nowrap/s);

    const subAvatarSizeMatch = compactCardSvelte.match(
      /class="bf-hc-sub-bot[\s\S]*?<BotAvatar[\s\S]*?size=\{(\d+)\}/,
    );
    expect(subAvatarSizeMatch).not.toBeNull();
    const subAvatarSize = Number(subAvatarSizeMatch?.[1] ?? 99);
    expect(subAvatarSize).toBeLessThanOrEqual(20);

    const tileRule = homePaneCss.match(/\.bf-hc-sub-bot,\s*\.bf-hc-sub-more\s*\{([^}]*)\}/)?.[1] ?? '';
    const tilePadMatch = tileRule.match(/padding:\s*(\d+)px\s+(\d+)px(?:\s+(\d+)px)?/);
    expect(tilePadMatch).not.toBeNull();
    const padTop = Number(tilePadMatch?.[1] ?? 0);
    const padBottom = Number(tilePadMatch?.[3] ?? tilePadMatch?.[1] ?? 0);
    const tileGap = Number(tileRule.match(/gap:\s*(\d+)px/)?.[1] ?? 0);

    // 20(avatar) + 2(gap) + 13(name) + 2(gap) + 12(status) + 10(pad) + 2(border) = 61px <= 64px
    const maxVerticalContentBudget = subAvatarSize + tileGap * 2 + 13 + 12 + padTop + padBottom + 2;
    expect(maxVerticalContentBudget).toBeLessThanOrEqual(64);
  });
});
