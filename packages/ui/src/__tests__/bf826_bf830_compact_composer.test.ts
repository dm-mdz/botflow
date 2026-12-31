import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { cleanup, fireEvent, render, screen } from '@testing-library/svelte';
import { tick } from 'svelte';
import type { DraftAttachment } from '../bindings/drafts.svelte';
import CompactChatComposer from '../shells/compact/CompactChatComposer.svelte';
import { resetTestHarness } from './test_harness';

async function readSrc(relPath: string): Promise<string> {
  const fsModName = ['node', 'fs'].join(':');
  const fsMod = (await import(/* @vite-ignore */ fsModName)) as {
    readFileSync: (p: string, enc: 'utf-8') => string;
  };
  return fsMod.readFileSync(relPath, 'utf-8');
}

describe('BF-826 / BF-830 / vivo NEW-1: CompactChatComposer multiline, attachments, active-only glow & mobile zero-backdrop-filter', () => {
  beforeEach(() => {
    resetTestHarness();
  });

  afterEach(() => {
    cleanup();
    vi.restoreAllMocks();
  });

  it('BF-826: auto-grows textarea from 34px up to 124px (overflow-y hidden -> auto) and renders removable attachment pills', async () => {
    const removed: string[] = [];
    const attachments: DraftAttachment[] = [
      { id: 'att-1', name: 'quarterly_engineering_report_2026.pdf', mime: 'application/pdf', sizeBytes: 42_000 },
      { id: 'att-2', name: 'notes.txt', mime: 'text/plain', sizeBytes: 120 },
      { id: 'att-3', name: 'diagram.png', mime: 'image/png', sizeBytes: 8_400 },
    ];

    const view = render(CompactChatComposer, {
      props: {
        convId: 830,
        projId: 1,
        draftText: 'line1',
        attachments,
        isStreaming: false,
        sending: false,
        sendError: null,
        modelChipLabel: 'Gemini',
        permLabel: '标准审批',
        onDraftChange: vi.fn(),
        onSend: vi.fn(),
        onStop: vi.fn(),
        onRemoveAttachment: (id: string) => removed.push(id),
      },
    });
    await tick();

    const ta = screen.getByTestId('phone-composer-input') as HTMLTextAreaElement;
    let fakeScrollHeight = 110;
    Object.defineProperty(ta, 'scrollHeight', { configurable: true, get: () => fakeScrollHeight });
    await fireEvent.input(ta, { target: { value: 'l1\nl2\nl3\nl4' } });
    expect(ta.style.height).toBe('110px');
    expect(ta.style.overflowY).toBe('hidden');

    fakeScrollHeight = 160;
    await fireEvent.input(ta, { target: { value: 'l1\nl2\nl3\nl4\nl5\nl6' } });
    expect(ta.style.height).toBe('124px');
    expect(ta.style.overflowY).toBe('auto');

    // All 3 attachments render inside canonical ComposerAttachmentsBar with removable buttons
    const bar = screen.getByTestId('phone-composer-attachments');
    expect(bar.textContent).toContain('quarterly_engineering_report_2026.pdf');
    expect(bar.textContent).toContain('notes.txt');
    await fireEvent.click(screen.getByTestId('composer-att-remove-att-1'));
    expect(removed).toEqual(['att-1']);
    view.unmount();
  });

  it('BF-830 / BF-860 & vivo NEW-1 CSS contracts: unified 1:1 active-only 1.5px voice spin on Desktop & Mobile (0 idle CPU, 0 foggy ::after halo), and 0 mobile modal backdrop-filter', async () => {
    const compactCss = await readSrc('src/shells/compact/compact_chat.css');
    const desktopComposerCss = await readSrc('src/components/chat/composer_bar.css');
    const modalShellSrc = await readSrc('src/components/common/ModalShell.svelte');
    const avatarCss = await readSrc('src/components/common/bot_avatar.css');
    const pairModalCss = await readSrc('src/components/modals/control_only_pair_modal.css');

    // BF-830 / BF-860: unified 1:1 clean 1.5px active-only voice spin on Mobile compact_chat.css (0 foggy ::after halo / breathe blur)
    expect(compactCss).toContain('@property --ph-voice-angle');
    expect(compactCss).toContain('@keyframes ph-capsule-spin');
    expect(compactCss).not.toContain('ph-capsule-breathe');
    expect(compactCss).not.toMatch(/\.phone-capsule[^{]*::after/);
    expect(compactCss).not.toMatch(/\.phone-capsule\.is-voice-[a-z-]+\s*\{[^}]*box-shadow/);
    expect(compactCss).toContain('content: none;');
    expect(compactCss).toContain('animation: ph-capsule-spin 4.6s linear infinite;');
    expect(compactCss).toContain('animation: ph-capsule-spin 2.2s linear infinite;');
    expect(compactCss).toContain('animation: ph-capsule-spin 1.6s linear infinite;');
    expect(compactCss).toContain('html.bf-window-hidden .phone-capsule::before');
    expect(compactCss).toContain('@media (prefers-reduced-motion: reduce)');
    expect(compactCss).toContain('.phone-capsule .bf-voice-btn { width: 34px; height: 34px; }');
    expect(compactCss).toContain('border-radius: 24px;');
    expect(compactCss).toContain('max-height: 124px;');
    const compactInfRules = Array.from(compactCss.matchAll(/([^{}@]+)\{([^{}]*infinite[^{}]*)\}/g));
    expect(compactInfRules).toHaveLength(3);
    for (const [, sel, body] of compactInfRules) {
      expect(sel.trim()).toMatch(/^\.phone-capsule\.is-voice-(listening|speaking|transcribing)::before$/);
      expect(body).toMatch(/animation:\s*ph-capsule-spin\s+(4\.6s|2\.2s|1\.6s)\s+linear\s+infinite\s*;/);
    }

    // BF-860: matching active-only 1.5px voice spin on Desktop composer_bar.css (0 idle CPU, paused when hidden/reduced-motion)
    expect(desktopComposerCss).toContain('@property --bf-voice-angle');
    expect(desktopComposerCss).toContain('@keyframes bf-angle-spin');
    expect(desktopComposerCss).toContain('animation: bf-angle-spin 4.6s linear infinite;');
    expect(desktopComposerCss).toContain('animation: bf-angle-spin 2.2s linear infinite;');
    expect(desktopComposerCss).toContain('animation: bf-angle-spin 1.6s linear infinite;');
    expect(desktopComposerCss).toContain('html.bf-window-hidden .bf-cp-box::before');
    expect(desktopComposerCss).toContain('@media (prefers-reduced-motion: reduce)');
    expect(desktopComposerCss).not.toMatch(/\.bf-cp-box[^{]*::after/);

    // vivo NEW-1: mobile 0 backdrop-filter + occluded pause + contain: layout style paint
    expect(modalShellSrc).toContain('bf-occluded-pause');
    expect(modalShellSrc).toContain('backdrop-filter: none;');
    expect(avatarCss).toContain('contain: layout style paint;');
    expect(avatarCss).toContain('html.bf-occluded-pause .bf-avatar');
    expect(pairModalCss).toContain("html[data-host-platform='android'] .bf-pair-overlay");
    expect(pairModalCss).toContain('backdrop-filter: none;');
  });
});
