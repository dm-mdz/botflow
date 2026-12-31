import { readFileSync } from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import * as composerFocus from '../components/chat/composer_focus';

describe('T1-FE-S3B OD-2: 30s forced composer idle blur removed (bf-window-hidden guards idle CPU)', () => {
  let ta: HTMLTextAreaElement;

  beforeEach(() => {
    vi.useFakeTimers();
    ta = document.createElement('textarea');
    ta.value = '';
    document.body.appendChild(ta);
  });

  afterEach(() => {
    ta.remove();
    vi.useRealTimers();
    vi.restoreAllMocks();
  });

  it('removes installIdleComposerBlur and IDLE_COMPOSER_BLUR_MS from composer_focus.ts & ComposerBar.svelte', () => {
    expect('installIdleComposerBlur' in composerFocus).toBe(false);
    expect('IDLE_COMPOSER_BLUR_MS' in composerFocus).toBe(false);

    const focusSrc = readFileSync(
      path.resolve(process.cwd(), 'src/components/chat/composer_focus.ts'),
      'utf8',
    );
    const barSrc = readFileSync(
      path.resolve(process.cwd(), 'src/components/chat/ComposerBar.svelte'),
      'utf8',
    );
    expect(focusSrc).not.toContain('installIdleComposerBlur');
    expect(focusSrc).not.toContain('IDLE_COMPOSER_BLUR_MS');
    expect(barSrc).not.toContain('installIdleComposerBlur');
  });

  it('keeps textarea focused across 60s idle while preserving installGlobalTypeToFocus', () => {
    let inserted = '';
    const detachType = composerFocus.installGlobalTypeToFocus({
      getTextarea: () => ta,
      isActive: () => true,
      isDisabled: () => false,
      isOverlayOpen: () => false,
      onInsertFirstChar: (ch) => {
        inserted += ch;
        ta.value = inserted;
      },
    });
    try {
      ta.focus();
      expect(document.activeElement).toBe(ta);
      vi.advanceTimersByTime(60_000);
      expect(document.activeElement).toBe(ta);

      // Manual blur + first keystroke still auto-focuses via installGlobalTypeToFocus
      ta.blur();
      expect(document.activeElement).not.toBe(ta);
      window.dispatchEvent(new KeyboardEvent('keydown', { key: 'k', bubbles: true, cancelable: true }));
      expect(document.activeElement).toBe(ta);
      expect(inserted).toBe('k');
    } finally {
      detachType();
    }
  });
});
