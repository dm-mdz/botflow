import { render } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import { draftsStore } from '../bindings/drafts.svelte';
import { routerStore } from '../bindings/router.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import { normalizeBot } from '../bindings/workspace_normalizers';
import ComposerBar from '../components/chat/ComposerBar.svelte';
import { sanitizeStrictHtml } from '../components/common/markdown_sanitize';

describe('BF-685 zero-blur composer focus (caret + CJK IME) & single-document DOMPurify reuse', () => {
  afterEach(() => {
    vi.useRealTimers();
    document.body.innerHTML = '';
    draftsStore.clear(9901);
  });

  it('keeps focused ComposerBar textarea active across >5s idle, preserving mid-draft caret and CJK IME', async () => {
    vi.useFakeTimers();
    routerStore.activePane = 'chat';
    const bot = normalizeBot({
      id: 9901,
      proj_id: 1,
      name: 'TestBot',
      vendor: 'claude',
      model: 'claude-sonnet-4',
      perm_mode: 'default',
      is_manager: false,
    });
    workspaceStore.bots = [bot];
    draftsStore.setText(9901, 'AC');

    const view = render(ComposerBar, { convId: 9901, botId: 9901 });
    const ta = view.getByTestId('composer-textarea') as HTMLTextAreaElement;
    ta.focus();
    ta.setSelectionRange(1, 1);
    expect(document.activeElement).toBe(ta);

    // Advance well past old 4000ms idle threshold: textarea MUST stay focused & keep caret at offset 1
    vi.advanceTimersByTime(10_000);
    expect(document.activeElement).toBe(ta);
    expect(ta.selectionStart).toBe(1);
    expect(ta.selectionEnd).toBe(1);

    // Inserting "B" at preserved caret produces "ABC" (not "ACB")
    const before = ta.value.slice(0, ta.selectionStart);
    const after = ta.value.slice(ta.selectionEnd);
    ta.value = `${before}B${after}`;
    ta.setSelectionRange(2, 2);
    ta.dispatchEvent(new Event('input', { bubbles: true }));
    expect(ta.value).toBe('ABC');
    expect(draftsStore.get(9901).text).toBe('ABC');

    // CJK IME sequence after >5s idle hits focused textarea (never blurred to BODY)
    vi.advanceTimersByTime(6_000);
    expect(document.activeElement).toBe(ta);
    let compStartedOnTextarea = false;
    ta.addEventListener('compositionstart', () => { compStartedOnTextarea = true; }, { once: true });
    ta.dispatchEvent(new KeyboardEvent('keydown', { key: 'Process', keyCode: 229, bubbles: true }));
    ta.dispatchEvent(new CompositionEvent('compositionstart', { data: '', bubbles: true }));
    ta.value = 'ABC中';
    ta.setSelectionRange(4, 4);
    ta.dispatchEvent(new Event('input', { bubbles: true }));
    ta.dispatchEvent(new CompositionEvent('compositionend', { data: '中', bubbles: true }));
    expect(compStartedOnTextarea).toBe(true);
    expect(document.activeElement).toBe(ta);
    expect(draftsStore.get(9901).text).toBe('ABC中');

    view.unmount();
  });

  it('sanitizes HTML strictly across repeated calls while reusing one inert HTMLDocument', () => {
    const createSpy = vi.spyOn(document.implementation, 'createHTMLDocument');
    const out1 = sanitizeStrictHtml('<p style="color:red">hi <script>alert(1)</script><a href="javascript:alert(1)">bad</a></p>');
    const out2 = sanitizeStrictHtml('<p><a href="https://example.com">ok</a><img src="https://example.com/a.png" onerror="x()"></p>');
    const out3 = sanitizeStrictHtml('<form name="childNodes"><input type="text" value="x"><input type="checkbox" checked onclick="x()"></form>');

    expect(out1).not.toContain('<script');
    expect(out1).not.toContain('style=');
    expect(out1).not.toContain('javascript:');
    expect(out2).toContain('href="https://example.com"');
    expect(out2).toContain('rel="noopener noreferrer"');
    expect(out2).not.toContain('onerror');
    expect(out3).not.toContain('<form');
    expect(out3).not.toContain('type="text"');
    expect(out3).toContain('type="checkbox"');
    expect(out3).toContain('disabled=""');
    expect(createSpy.mock.calls.length).toBeLessThanOrEqual(1);
    createSpy.mockRestore();
  });
});
