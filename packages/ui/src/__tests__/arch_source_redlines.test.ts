import { describe, expect, it } from 'vitest';
import { MAX_INFLIGHT_SEGMENTS } from '../components/chat/voice_wave_meter';

async function readSrc(relPath: string): Promise<string> {
  const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
    readFileSync: (p: string, enc: 'utf8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf8');
}

async function listTestFiles(): Promise<string[]> {
  const fsMod = (await import(/* @vite-ignore */ ['node', 'fs'].join(':'))) as {
    readdirSync: (dir: string) => string[];
  };
  return fsMod.readdirSync('src/__tests__').filter((f) => f.endsWith('.test.ts'));
}

function lineCount(src: string): number {
  return src.trimEnd().split(/\r?\n/).length;
}

describe('Architecture source redlines (centralized meta-test, 0 ?raw)', () => {
  it('enforces zero setInterval in ChatPane, TurnProcessPanel, and ActivityRail', async () => {
    const [chatPane, turnPanel, rail] = await Promise.all([
      readSrc('src/components/chat/ChatPane.svelte'),
      readSrc('src/components/chat/TurnProcessPanel.svelte'),
      readSrc('src/shells/wide/sidebar/ActivityRail.svelte'),
    ]);
    expect(chatPane).not.toMatch(/\bsetInterval\s*\(/);
    expect(turnPanel).not.toMatch(/\bsetInterval\s*\(/);
    expect(rail).not.toMatch(/\bsetInterval\s*\(/);
  });

  it('enforces per-file line-count ceilings not separately capped by check_arch.py', async () => {
    const budgets: Array<[string, number]> = [
      ['src/components/chat/voice_session_controller.ts', 420],
      ['src/shells/wide/sidebar/ActivityRail.svelte', 450],
      ['src/bindings/stream.svelte.ts', 650],
      ['src/components/chat/MessageBubble.svelte', 580],
      ['src/shells/wide/sidebar/SidebarProjectTree.svelte', 540],
      ['src/bindings/prefs.svelte.ts', 445],
    ];
    for (const [file, maxLines] of budgets) {
      const src = await readSrc(file);
      expect(lineCount(src), `${file} exceeded ${maxLines}L`).toBeLessThanOrEqual(maxLines);
    }
  });

  it('enforces ComposerVoiceButton thin VoiceSessionController wiring (BF-867) & MAX_INFLIGHT_SEGMENTS === 3 constant', async () => {
    expect(MAX_INFLIGHT_SEGMENTS).toBe(3);
    const voiceBtnSrc = await readSrc('src/components/chat/ComposerVoiceButton.svelte');
    expect(voiceBtnSrc).toContain('VoiceSessionController');
    expect(voiceBtnSrc).not.toContain('getUserMedia');
  });

  it('preserves legacy-cleanup & zoom-safe structural redlines across desktop UI sources', async () => {
    const [chatStoreSrc, appSrc, expandSrc, homePaneSrc, promptsSrc, deviceCardSrc] = await Promise.all([
      readSrc('src/bindings/chat.svelte.ts'),
      readSrc('src/app/App.svelte'),
      readSrc('src/shells/wide/sidebar/sidebar_tree_expand.ts'),
      readSrc('src/shells/wide/home/HomePane.svelte'),
      readSrc('src/components/workbench/tools/PromptsSubPane.svelte'),
      readSrc('src/components/workbench/workbench/DeviceSquareCard.svelte'),
    ]);
    expect(chatStoreSrc).not.toContain('ACP_U_NOTICE');
    expect(appSrc).toContain('onCreateDirect={handleCreateDirect}');
    expect(appSrc).toContain('openOrCreateBotConv');
    expect(expandSrc).not.toMatch(/主控\|总监\|总管/);
    expect(expandSrc).not.toMatch(/薄主控\|总控\|总监/);
    expect(homePaneSrc).not.toMatch(/主控\|总监\|总管/);
    expect(homePaneSrc).not.toMatch(/薄主控\|总控\|总监/);
    expect(promptsSrc).toContain('.bf-prompt-card');
    expect(promptsSrc).toContain('overflow: hidden;');
    expect(promptsSrc).toContain('flex-wrap: wrap;');
    expect(promptsSrc).toContain('white-space: nowrap;');
    expect(deviceCardSrc).not.toContain('aspect-ratio: 1 / 1');
    expect(deviceCardSrc).toContain('flex: 1 0 auto');
    expect(deviceCardSrc).toContain('line-height: 1.35');
  });

  it('guarantees zero non-meta ?raw imports remain in src/__tests__ (only stores_core.test.ts allowed)', async () => {
    const files = await listTestFiles();
    const offenders: string[] = [];
    for (const f of files) {
      if (f === 'stores_core.test.ts' || f === 'arch_source_redlines.test.ts') continue;
      const content = await readSrc(`src/__tests__/${f}`);
      if (content.includes('?raw')) offenders.push(f);
    }
    expect(offenders).toEqual([]);
  });

  it('enforces SegmentedBar canonical --color-* theme tokens for dark-mode active stage visibility', async () => {
    const segSrc = await readSrc('src/components/common/SegmentedBar.svelte');
    expect(segSrc).toContain('var(--color-text-primary');
    expect(segSrc).toContain('var(--color-text-muted');
    expect(segSrc).toContain('var(--color-accent');
    expect(segSrc).toContain('var(--color-danger');
    expect(segSrc).not.toMatch(/var\(--(?:bf-text|bf-text-muted|bf-accent|bf-ok|bf-warn|bf-danger|bf-muted|muted)\b/);
  });
});
