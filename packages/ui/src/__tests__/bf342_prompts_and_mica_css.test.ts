import { render, screen } from '@testing-library/svelte';
import { describe, expect, it } from 'vitest';
import PromptsSubPane from '../components/workbench/tools/PromptsSubPane.svelte';

async function readTokensCssSource(): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (filePath: string, encoding: 'utf-8') => string;
  };
  return fsMod.readFileSync('src/styles/tokens.css', 'utf-8');
}

describe('BF-342: Narrow-width prompt card overflow guard & solid/vibrancy desktop surface CSS', () => {
  it('PromptsSubPane renders narrow-width card title, category tag, body, and action controls cleanly', () => {
    render(PromptsSubPane, {
      projects: [],
      bots: [],
      selectedProjId: 'all',
      selectedScope: 'all',
      prompts: [
        {
          id: 'p-1',
          title: '非常长的三栏窄宽验收测试提示词标题验证不溢出',
          category: '验收模板',
          content: '确保在三栏并排窄宽时分类标签不会竖排单字且右侧操作组自动换行。',
          projId: 'all',
          scope: 'all',
        },
      ],
      onChangeProj: () => {},
      onChangeScope: () => {},
      onUpdatePrompts: () => {},
    });

    const card = screen.getByTestId('prompt-card-p-1');
    expect(card.classList.contains('bf-prompt-card')).toBe(true);
    expect(card.querySelector('.bf-prompt-title-grp .bf-tools-tag')?.textContent).toContain('验收模板');
    expect(card.textContent).toContain('非常长的三栏窄宽验收测试提示词标题验证不溢出');
    expect(card.querySelectorAll('button').length).toBeGreaterThanOrEqual(2);
  });

  it('tokens.css removes Windows Mica rules while preserving solid and macOS vibrancy surface tokens', async () => {
    const tokensSource = await readTokensCssSource();
    const materials = Array.from(tokensSource.matchAll(/data-desktop-material=['"]([^'"]+)['"]/g), (m) => m[1]);
    expect(Array.from(new Set(materials)).sort()).toEqual(['solid', 'vibrancy']);
    expect(tokensSource).not.toContain('--color-mica-glass');
    expect(tokensSource).not.toContain('--blur-mica');

    const vibrancyStart = tokensSource.indexOf("html[data-desktop-material='vibrancy']");
    expect(vibrancyStart).toBeGreaterThan(-1);
    const solidStart = tokensSource.indexOf("html[data-desktop-material='solid']");
    expect(solidStart).toBeGreaterThan(vibrancyStart);

    const vibrancyBlock = tokensSource.slice(vibrancyStart, solidStart);
    expect(vibrancyBlock).toContain('text-rendering: optimizeLegibility;');
    expect(vibrancyBlock).toContain('-webkit-font-smoothing: antialiased;');
    expect(vibrancyBlock).toContain('--color-bg-sidebar: rgba(255, 255, 255, 0.92);');
    expect(vibrancyBlock).toContain('--color-bg-sidebar: rgba(26, 26, 30, 0.78);');
  });

  it('BF-369: real CSS cascade ensures solid & macOS vibrancy beat generic Electron fallback on both light and dark themes', async () => {
    const tokensSource = await readTokensCssSource();
    const styleEl = document.createElement('style');
    styleEl.textContent = tokensSource;
    document.head.appendChild(styleEl);
    const html = document.documentElement;
    try {
      const styleRules = Array.from(styleEl.sheet?.cssRules ?? []).filter(
        (r): r is CSSStyleRule => r instanceof CSSStyleRule,
      );
      const fallbackRule = styleRules.find(
        (r) =>
          /data-desktop=['"]electron['"]/.test(r.selectorText) &&
          /data-theme=['"]light['"]/.test(r.selectorText),
      );
      expect(fallbackRule).toBeTruthy();

      html.dataset.desktop = 'electron';
      html.dataset.desktopMaterial = 'solid';
      html.dataset.theme = 'light';
      expect(html.matches(fallbackRule!.selectorText)).toBe(false);
      const lightSolidStyle = getComputedStyle(html);
      expect(lightSolidStyle.getPropertyValue('--color-bg-shell').trim()).toBe('#f5f5f5');
      expect(lightSolidStyle.getPropertyValue('--color-bg-rail').trim()).toBe('#efefef');
      expect(lightSolidStyle.getPropertyValue('--color-bg-sidebar').trim()).toBe('#f7f7f7');
      expect(lightSolidStyle.getPropertyValue('--color-bg-canvas').trim()).toBe('#ffffff');

      html.dataset.theme = 'dark';
      const darkSolidStyle = getComputedStyle(html);
      expect(darkSolidStyle.getPropertyValue('--color-bg-shell').trim()).toBe('#0d0d0d');
      expect(darkSolidStyle.getPropertyValue('--color-bg-rail').trim()).toBe('#121214');
      expect(darkSolidStyle.getPropertyValue('--color-bg-sidebar').trim()).toBe('#161618');
      expect(darkSolidStyle.getPropertyValue('--color-bg-canvas').trim()).toBe('#181818');

      html.dataset.desktopMaterial = 'vibrancy';
      html.dataset.theme = 'light';
      expect(html.matches(fallbackRule!.selectorText)).toBe(false);
      expect(getComputedStyle(html).getPropertyValue('--color-bg-sidebar').trim()).toBe('rgba(255, 255, 255, 0.92)');
    } finally {
      styleEl.remove();
      delete html.dataset.desktop;
      delete html.dataset.desktopMaterial;
      delete html.dataset.theme;
    }
  });
});
