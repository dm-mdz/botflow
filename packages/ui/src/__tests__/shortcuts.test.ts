import { fireEvent, render, screen } from '@testing-library/svelte';
import { describe, expect, it, vi } from 'vitest';
import { installShortcutBus, REGISTERED_SHORTCUTS } from '../lib/shortcuts';
import PrefsSettingsPane from '../components/settings/settings/PrefsSettingsPane.svelte';
import { mockHostBridge } from './test_harness';

describe('Shortcut bus (10 real listeners, zero fake shortcuts)', () => {
  it('contains exactly 10 registered real shortcuts (incl. voice.toggle) and excludes banned fake shortcuts', () => {
    expect(REGISTERED_SHORTCUTS).toHaveLength(10);
    const labels = REGISTERED_SHORTCUTS.map((s) => `${s.winLinuxLabel} ${s.macLabel}`).join(' | ');
    expect(labels).not.toMatch(/Ctrl \+ N|Ctrl\+N/i);
    expect(labels).not.toMatch(/Ctrl \+ K|Ctrl\+K/i);
    expect(labels).not.toMatch(/Ctrl \+ O|Ctrl\+O/i);
    expect(labels).not.toMatch(/\bF11\b/i);
    expect(labels).not.toMatch(/Ctrl \+ W|Ctrl\+W/i);
  });

  it('dispatches all 9 real shortcuts and respects IME isComposing & editable-input guards', () => {
    const handlers = {
      'zoom.in': vi.fn(),
      'zoom.out': vi.fn(),
      'zoom.reset': vi.fn(),
      'overlay.escape': vi.fn(),
      'search.focus': vi.fn(),
      'sidebar.toggle': vi.fn(),
      'settings.toggle': vi.fn(),
      'workbench.terminal': vi.fn(),
      'shortcuts.help': vi.fn(),
    };
    const uninstall = installShortcutBus(handlers);

    try {
      window.dispatchEvent(new KeyboardEvent('keydown', { key: '+', ctrlKey: true }));
      window.dispatchEvent(new KeyboardEvent('keydown', { key: '-', ctrlKey: true }));
      window.dispatchEvent(new KeyboardEvent('keydown', { key: '0', ctrlKey: true }));
      window.dispatchEvent(new KeyboardEvent('keydown', { key: 'Escape' }));
      window.dispatchEvent(new KeyboardEvent('keydown', { key: 'f', ctrlKey: true }));
      window.dispatchEvent(new KeyboardEvent('keydown', { key: 'b', ctrlKey: true }));
      window.dispatchEvent(new KeyboardEvent('keydown', { key: ',', ctrlKey: true }));
      window.dispatchEvent(new KeyboardEvent('keydown', { key: '`', ctrlKey: true }));
      window.dispatchEvent(new KeyboardEvent('keydown', { key: '/', ctrlKey: true }));

      for (const fn of Object.values(handlers)) {
        expect(fn).toHaveBeenCalledTimes(1);
      }

      // IME composing must be ignored
      const composingEv = new KeyboardEvent('keydown', { key: 'Escape', isComposing: true });
      window.dispatchEvent(composingEv);
      expect(handlers['overlay.escape']).toHaveBeenCalledTimes(1);

      // Inside <input>, Ctrl+B must NOT trigger sidebar toggle, while Ctrl+F DOES trigger search
      const input = document.createElement('input');
      document.body.appendChild(input);
      input.dispatchEvent(new KeyboardEvent('keydown', { key: 'b', ctrlKey: true, bubbles: true }));
      expect(handlers['sidebar.toggle']).toHaveBeenCalledTimes(1);
      input.dispatchEvent(new KeyboardEvent('keydown', { key: 'f', ctrlKey: true, bubbles: true }));
      expect(handlers['search.focus']).toHaveBeenCalledTimes(2);
      input.remove();
    } finally {
      uninstall();
    }
  });

  it('renders exactly REGISTERED_SHORTCUTS in PrefsSettingsPane shortcuts list', async () => {
    mockHostBridge({ windowChromeStyle: 'win' });
    render(PrefsSettingsPane);
    const list = screen.getByTestId('settings-shortcuts-list');
    const rows = list.querySelectorAll('[data-testid="settings-shortcut-row"]');
    expect(rows.length).toBe(10);
    expect(list.textContent).not.toContain('Ctrl + N');
    expect(list.textContent).not.toContain('Ctrl + K');
    expect(list.textContent).not.toContain('F11');
  });
});
