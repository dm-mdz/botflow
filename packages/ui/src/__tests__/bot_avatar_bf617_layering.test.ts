import { cleanup, render } from '@testing-library/svelte';
import { afterEach, describe, expect, it } from 'vitest';
import BotAvatar from '../components/common/BotAvatar.svelte';

async function readTextFile(relPathFromTestFile: string): Promise<string> {
  const fsId: string = 'node:fs';
  const fsMod = (await import(/* @vite-ignore */ fsId)) as {
    readFileSync: (p: URL, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(new URL(relPathFromTestFile, import.meta.url), 'utf-8');
}

function readBotAvatarCss(): Promise<string> {
  return readTextFile('../components/common/bot_avatar.css');
}

function extractRuleBlock(css: string, selectorRegex: RegExp): string {
  const match = css.match(selectorRegex);
  return match ? match[1] ?? '' : '';
}

function extractZIndex(block: string): number {
  const m = block.match(/z-index\s*:\s*(\d+)/);
  return m ? Number(m[1]) : -1;
}

describe('BF-617 & #21793: Desktop/iPad BotAvatar stacking isolation, director-star flip & working motion', () => {
  afterEach(() => {
    cleanup();
  });

  it('toggles has-director-star class on .bf-avatar root iff showDirectorStar && effectiveIsDirector', () => {
    // 1. Both true -> class present + star element rendered
    const withStar = render(BotAvatar, {
      name: 'DirectorBot',
      status: 'thinking',
      size: 32,
      showStatus: true,
      isProjectDirector: true,
      showDirectorStar: true,
    });
    const rootWithStar = withStar.container.querySelector('[data-testid="bot-avatar"]');
    expect(rootWithStar?.classList.contains('has-director-star')).toBe(true);
    expect(withStar.container.querySelector('[data-testid="bot-director-star"]')).toBeTruthy();
    expect(withStar.container.querySelector('[data-testid="bot-prop-think"]')).toBeTruthy();
    expect(withStar.container.querySelector('[data-testid="bot-status-dot"]')).toBeTruthy();
    withStar.unmount();

    // 2. Director true but showDirectorStar false -> class absent + star absent
    const hiddenStar = render(BotAvatar, {
      name: 'DirectorBot',
      status: 'thinking',
      size: 32,
      showStatus: true,
      isProjectDirector: true,
      showDirectorStar: false,
    });
    expect(hiddenStar.container.querySelector('[data-testid="bot-avatar"]')?.classList.contains('has-director-star')).toBe(false);
    expect(hiddenStar.container.querySelector('[data-testid="bot-director-star"]')).toBeNull();
    hiddenStar.unmount();

    // 3. Non-director with showDirectorStar true -> class absent + star absent
    const workerView = render(BotAvatar, {
      name: 'WorkerBot',
      status: 'busy',
      size: 28,
      showStatus: true,
      isProjectDirector: false,
      showDirectorStar: true,
    });
    expect(workerView.container.querySelector('[data-testid="bot-avatar"]')?.classList.contains('has-director-star')).toBe(false);
    expect(workerView.container.querySelector('[data-testid="bot-director-star"]')).toBeNull();
    workerView.unmount();
  });

  it('isolates .bf-avatar-stage and enforces strict stacking order: stage(1) < director-star(6) < prop(7) < badge(8)', async () => {
    const css = await readBotAvatarCss();

    const stageBlock = extractRuleBlock(css, /(?:^|\n)\.bf-avatar-stage\s*\{([^}]*)\}/);
    expect(stageBlock).toContain('isolation: isolate;');
    expect(extractZIndex(stageBlock)).toBe(1);

    const starBlock = extractRuleBlock(css, /(?:^|\n)\.bf-avatar-director-star\s*\{([^}]*)\}/);
    const propBlock = extractRuleBlock(css, /(?:^|\n)\.bf-prop\s*\{([^}]*)\}/);
    const badgeBlock = extractRuleBlock(css, /(?:^|\n)\.bf-avatar-badge\s*\{([^}]*)\}/);

    const starZ = extractZIndex(starBlock);
    const propZ = extractZIndex(propBlock);
    const badgeZ = extractZIndex(badgeBlock);

    expect(starZ).toBe(6);
    expect(propZ).toBe(7);
    expect(badgeZ).toBe(8);
    expect(starZ).toBeLessThan(propZ);
    expect(propZ).toBeLessThan(badgeZ);
  });

  it('flips all top-right props to top-left under .bf-avatar.has-director-star across default, compact, and mini while keeping laptop at bottom-left and 0 zZ/sleep residue (BF-682)', async () => {
    const css = await readBotAvatarCss();

    // Default size flips
    expect(css).toMatch(/\.bf-avatar\.has-director-star\s+\.bf-prop-think\s*\{[^}]*right:\s*auto;[^}]*left:\s*-10px;/);
    expect(css).toMatch(/\.bf-avatar\.has-director-star\s+\.bf-prop-wait,\s*\.bf-avatar\.has-director-star\s+\.bf-prop-error\s*\{[^}]*right:\s*auto;[^}]*left:\s*-7px;/);
    expect(css).toMatch(/\.bf-avatar\.has-director-star\s+\.bf-prop-sparkle\s*\{[^}]*right:\s*auto;[^}]*left:\s*-6px;/);

    // Compact size flips
    expect(css).toMatch(/\.bf-avatar\.has-director-star\.is-compact\s+\.bf-prop-think\s*\{[^}]*right:\s*auto;[^}]*left:\s*-6px;/);
    expect(css).toMatch(/\.bf-avatar\.has-director-star\.is-compact\s+\.bf-prop-wait,\s*\.bf-avatar\.has-director-star\.is-compact\s+\.bf-prop-error,\s*\.bf-avatar\.has-director-star\.is-compact\s+\.bf-prop-sparkle\s*\{[^}]*right:\s*auto;[^}]*left:\s*-4px;/);

    // Mini size flips (verifies intact 3-selector comma syntax after removing .bf-prop-zzz)
    expect(css).toMatch(/\.bf-avatar\.has-director-star\.is-mini\s+\.bf-prop-think\s*\{[^}]*right:\s*auto;[^}]*left:\s*-5px;/);
    expect(css).toMatch(/\.bf-avatar\.has-director-star\.is-mini\s+\.bf-prop-wait,\s*\.bf-avatar\.has-director-star\.is-mini\s+\.bf-prop-error,\s*\.bf-avatar\.has-director-star\.is-mini\s+\.bf-prop-sparkle\s*\{[^}]*right:\s*auto;[^}]*left:\s*-4px;/);

    // BF-682: strictly 0 .bf-prop-zzz / bf-plush-sleep / bf-zzz-drift residue
    expect(css).not.toContain('.bf-prop-zzz');
    expect(css).not.toContain('bf-plush-sleep');
    expect(css).not.toContain('bf-zzz-drift');

    // Laptop remains untouched at bottom-left (never overridden by has-director-star)
    expect(css).not.toMatch(/\.has-director-star[^{]*\.bf-prop-laptop/);
  });

  it('enables lightweight GPU-composited working animations ONLY for busy/thinking states and ZERO animations for idle/steady states', async () => {
    const css = await readBotAvatarCss();

    // Active working-state motion rules present
    expect(css).toMatch(/\.bf-anim-busy\.is-plush\s+\.bf-avatar-stage\s*\{[^}]*animation:\s*bf-plush-busy-soft\s+1\.4s\s+ease-in-out\s+infinite;/);
    expect(css).toMatch(/\.bf-anim-thinking\.is-plush\s+\.bf-avatar-stage\s*\{[^}]*animation:\s*bf-plush-think\s+1\.8s\s+ease-in-out\s+infinite;/);
    expect(css).toMatch(/\.bf-anim-busy\s+\.bf-prop-laptop\s*\{[^}]*animation:\s*bf-prop-float\s+1\.8s\s+ease-in-out\s+infinite;/);
    expect(css).toMatch(/\.bf-anim-busy\s+\.bf-prop-laptop-line\s*\{[^}]*animation:\s*bf-code-pulse\s+1\.1s\s+ease-in-out\s+infinite;/);
    expect(css).toMatch(/\.bf-anim-thinking\s+\.bf-prop-dot\s*\{[^}]*animation:\s*bf-dot-wave\s+1\.15s\s+ease-in-out\s+infinite;/);

    // Strictly ZERO animations on idle / steady / paused / offline / waiting / error states
    expect(css).not.toMatch(/\.bf-anim-(?:idle|still|paused|offline|waiting|error)[^{]*\{[^}]*animation\s*:/);

    // prefers-reduced-motion guard intact
    expect(css).toMatch(/@media\s*\(prefers-reduced-motion:\s*reduce\)/);
  });
});
