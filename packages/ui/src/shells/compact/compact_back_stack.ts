export interface CompactBackDetail { source?: string; handled?: boolean; layer?: string; }

export const BACK_PRIORITY = { IMAGE_LIGHTBOX: 100, NESTED_MODAL: 90, CHAT_POPOVER: 80, TAB_SHEET: 75, SHELL_ROOT: 50 } as const;

type BackHandlerFn = () => boolean | string;
type LightboxBackFn = (ev: Event) => boolean;
interface BackEntry { readonly id: number; readonly priority: number; readonly layer: string; readonly handler: BackHandlerFn; }

const LIGHTBOX_BACK_KEY = Symbol.for('bf.lightbox.phoneBack');
let nextId = 1, listenerAttached = false;
const entries: BackEntry[] = [];

function onPhoneBack(ev: Event): void {
  if (ev.defaultPrevented) return;
  const lb = (window as unknown as Record<symbol, Set<LightboxBackFn> | undefined>)[LIGHTBOX_BACK_KEY];
  if (lb) for (const fn of lb) if (fn(ev)) return;
  const ordered = entries.slice().sort((a, b) => (b.priority !== a.priority ? b.priority - a.priority : b.id - a.id));
  for (const entry of ordered) {
    const res = entry.handler();
    if (res === true || (typeof res === 'string' && res.length > 0)) {
      ev.preventDefault();
      ev.stopImmediatePropagation?.();
      const detail = (ev as CustomEvent<CompactBackDetail>).detail;
      if (detail && typeof detail === 'object') {
        detail.handled = true;
        detail.layer = typeof res === 'string' ? res : entry.layer;
      }
      return;
    }
  }
}

export function registerCompactBackHandler(priority: number, layer: string, handler: BackHandlerFn): () => void {
  const entry: BackEntry = { id: nextId++, priority, layer, handler };
  entries.push(entry);
  if (!listenerAttached && typeof window !== 'undefined') {
    window.addEventListener('bf:phone-back', onPhoneBack, true);
    listenerAttached = true;
  }
  return () => {
    const idx = entries.indexOf(entry);
    if (idx >= 0) entries.splice(idx, 1);
    if (entries.length === 0 && listenerAttached && typeof window !== 'undefined') {
      window.removeEventListener('bf:phone-back', onPhoneBack, true);
      listenerAttached = false;
    }
  };
}
