// @vitest-environment jsdom
import fs from 'node:fs';
import path from 'node:path';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { attachKeyboardAvoidance, readCssKeyboardHeightPx } from '../components/chat/chat_pane_keyboard';

describe('BF-1200: Android vivo IME open/dismiss smoothness (0 forced getComputedStyle reflows & 0 layout transitions)', () => {
  beforeEach(() => {
    document.documentElement.removeAttribute('data-bf-native-kb-owner');
    document.documentElement.removeAttribute('data-kb-open');
    document.documentElement.style.removeProperty('--bf-kb-inset');
    document.documentElement.style.removeProperty('--bf-kb-height');
  });

  afterEach(() => {
    document.documentElement.removeAttribute('data-bf-native-kb-owner');
    document.documentElement.removeAttribute('data-kb-open');
    document.documentElement.style.removeProperty('--bf-kb-inset');
    document.documentElement.style.removeProperty('--bf-kb-height');
    vi.restoreAllMocks();
  });

  it('reads :root --bf-kb-inset (open 301px & dismiss 0px) with ZERO getComputedStyle calls when native owns keyboard', () => {
    document.documentElement.dataset.bfNativeKbOwner = '1';
    document.documentElement.style.setProperty('--bf-kb-inset', '301px');
    document.documentElement.style.setProperty('--bf-kb-height', '301px');

    const el = document.createElement('div');
    document.body.appendChild(el);
    const csSpy = vi.spyOn(window, 'getComputedStyle');

    try {
      expect(readCssKeyboardHeightPx(el)).toBe(301);
      expect(csSpy).not.toHaveBeenCalled();

      // Dismiss to explicit 0px on :root -> still 0 getComputedStyle calls (no forced style recalc!)
      document.documentElement.style.setProperty('--bf-kb-inset', '0px');
      document.documentElement.style.setProperty('--bf-kb-height', '0px');
      expect(readCssKeyboardHeightPx(el)).toBe(0);
      expect(csSpy).not.toHaveBeenCalled();
    } finally {
      el.remove();
    }
  });

  it('deduplicates repeated dismiss/open bf-keyboard-inset events and clamps invalid/negative inputs cleanly', () => {
    document.documentElement.dataset.bfNativeKbOwner = '1';
    document.documentElement.style.setProperty('--bf-kb-inset', '0px');
    document.documentElement.style.setProperty('--bf-kb-height', '0px');

    const el = document.createElement('div');
    document.body.appendChild(el);
    const csSpy = vi.spyOn(window, 'getComputedStyle');
    const updates: Array<{ effectiveKbPx: number; grew: boolean }> = [];
    const detach = attachKeyboardAvoidance(el, (st, grew) => updates.push({ effectiveKbPx: st.effectiveKbPx, grew }));

    try {
      expect(updates).toEqual([{ effectiveKbPx: 0, grew: false }]);

      // Single-shot open -> 301px
      document.documentElement.style.setProperty('--bf-kb-inset', '301px');
      document.documentElement.style.setProperty('--bf-kb-height', '301px');
      window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 301 } }));
      expect(updates).toEqual([
        { effectiveKbPx: 0, grew: false },
        { effectiveKbPx: 301, grew: true },
      ]);

      // Single-shot dismiss -> 0px
      document.documentElement.style.setProperty('--bf-kb-inset', '0px');
      document.documentElement.style.setProperty('--bf-kb-height', '0px');
      window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 0 } }));
      // Duplicate 0px & negative/NaN boundary events produce ZERO extra updates
      window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: 0 } }));
      window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: -42 } }));
      window.dispatchEvent(new CustomEvent('bf-keyboard-inset', { detail: { insetPx: Number.NaN } }));

      expect(updates).toEqual([
        { effectiveKbPx: 0, grew: false },
        { effectiveKbPx: 301, grew: true },
        { effectiveKbPx: 0, grew: false },
      ]);
      expect(csSpy).not.toHaveBeenCalled();
    } finally {
      detach();
      el.remove();
    }
  });

  it('CSS guard: Android .bf-app and .ph-composer-wrap enforce transition:none (zero layout-property transition fighting OS IME)', () => {
    const appCss = fs.readFileSync(path.resolve(__dirname, '../styles/app.css'), 'utf8');
    const chatCss = fs.readFileSync(path.resolve(__dirname, '../shells/compact/compact_chat.css'), 'utf8');
    expect(appCss).toMatch(/html\[data-host-platform='android'\]\s+\.bf-app\s*\{\s*transition:\s*none;\s*\}/);
    expect(chatCss).toMatch(/html\[data-host-platform='android'\]\s+\.ph-composer-wrap\s*\{\s*transition:\s*none;\s*\}/);
  });
});
