import { hostBridge } from '../rpc/host_bridge';

export async function copyTextToClipboard(text: string): Promise<boolean> {
  if (
    typeof window !== 'undefined' &&
    typeof (window as { bfHost?: { writeClipboardText?: unknown } }).bfHost?.writeClipboardText === 'function'
  ) {
    const res = await hostBridge.writeClipboardText?.(text);
    return Boolean(res?.ok);
  }
  try {
    if (typeof navigator !== 'undefined' && navigator.clipboard?.writeText) {
      await navigator.clipboard.writeText(text);
      return true;
    }
  } catch (err) {
    // Fall through to legacy DOM / Electron execCommand fallback on hosts without native bridge.
    void err;
  }
  if (typeof document !== 'undefined' && typeof document.execCommand === 'function') {
    const el = document.createElement('textarea');
    el.value = text;
    el.setAttribute('readonly', 'true');
    el.style.position = 'fixed';
    el.style.top = '0';
    el.style.left = '0';
    el.style.opacity = '0';
    el.style.pointerEvents = 'none';
    document.body.appendChild(el);
    try {
      el.focus({ preventScroll: true });
      el.select();
      if (typeof el.setSelectionRange === 'function') {
        el.setSelectionRange(0, text.length);
      }
      if (typeof document.createRange === 'function' && typeof window !== 'undefined' && window.getSelection) {
        const range = document.createRange();
        range.selectNodeContents(el);
        const sel = window.getSelection();
        if (sel) {
          sel.removeAllRanges();
          sel.addRange(range);
        }
        if (typeof el.setSelectionRange === 'function') {
          el.setSelectionRange(0, text.length);
        }
      }
      return document.execCommand('copy');
    } catch {
      return false;
    } finally {
      document.body.removeChild(el);
    }
  }
  return false;
}
