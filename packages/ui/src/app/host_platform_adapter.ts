/**
 * Browser host platform & document visibility adapter for App assembly layer.
 * Isolates window.bfHost & document.visibilityState outside packages/core (v3.0 §1.1).
 * Dependency boundary: browser DOM globals and @botflow/core/transport types only.
 */
import type { HostPlatformKind, NativeClipboardImageResult } from '@botflow/core/transport';
import { normalizeHostPlatformKind } from '@botflow/core/transport';
import { getRawHostApi, hostBridge as baseHostBridge } from '../rpc/host_bridge';
export * from '../rpc/host_bridge';
export type * from '../rpc/host_bridge_types';
export type { NativeClipboardImageResult };

export type AdaptedHostBridge = typeof baseHostBridge & {
  readonly nativeReadClipboardImage?: () => Promise<NativeClipboardImageResult | null>;
};

export const hostBridge: AdaptedHostBridge = Object.create(baseHostBridge, {
  nativeReadClipboardImage: {
    enumerable: true,
    configurable: true,
    get(): (() => Promise<NativeClipboardImageResult | null>) | undefined {
      const fn = getRawHostApi()?.nativeReadClipboardImage;
      return typeof fn === 'function' ? () => fn() : undefined;
    },
  },
});

export interface HostPlatformSnapshot {
  readonly platform: HostPlatformKind;
  readonly isControlOnly: boolean;
  readonly isVisible: boolean;
}

export function readWindowBfHost(): Record<string, unknown> | null {
  if (typeof window === 'undefined') return null;
  const raw = (window as unknown as { bfHost?: unknown }).bfHost;
  return raw && typeof raw === 'object' ? (raw as Record<string, unknown>) : null;
}

export function readHostPlatformSnapshot(): HostPlatformSnapshot {
  const raw = readWindowBfHost();
  const rawHostPlatform = typeof raw?.hostPlatform === 'string' ? raw.hostPlatform : undefined;
  const platform = normalizeHostPlatformKind(rawHostPlatform);
  const isControlOnly = Boolean(raw?.isControlOnly);
  const isVisible = typeof document === 'undefined' ? true : document.visibilityState !== 'hidden';
  return { platform, isControlOnly, isVisible };
}

export function subscribeDocumentVisibility(onVisibleChange: (visible: boolean) => void): () => void {
  if (typeof document === 'undefined') return () => {};
  const handler = (): void => {
    onVisibleChange(document.visibilityState !== 'hidden');
  };
  document.addEventListener('visibilitychange', handler);
  return () => {
    document.removeEventListener('visibilitychange', handler);
  };
}

export function extractClipboardPasteFiles(data: DataTransfer | null | undefined): File[] {
  if (!data) return [];
  const rawFiles = Array.from(data.files ?? []).filter(
    (f): f is File => Boolean(f && (f.size > 0 || f.type || f.name)),
  );
  if (rawFiles.length > 0) return rawFiles;
  const out: File[] = [];
  for (const item of Array.from(data.items ?? [])) {
    if (item.kind !== 'file') continue;
    const f = item.getAsFile();
    if (f && (f.size > 0 || f.type || f.name)) out.push(f);
  }
  return out;
}

export function decodeBase64ClipboardImageToFile(
  payload: Pick<NativeClipboardImageResult, 'name' | 'mime' | 'dataBase64'> | null | undefined,
): File | null {
  const raw = typeof payload?.dataBase64 === 'string' ? payload.dataBase64.trim() : '';
  if (!raw || typeof atob !== 'function') return null;
  const match = /^data:([^;,]+);base64,(.*)$/is.exec(raw);
  const b64 = (match ? match[2] : raw).replace(/\s+/g, '');
  if (!b64) return null;
  try {
    const bin = atob(b64);
    if (!bin.length) return null;
    const bytes = new Uint8Array(bin.length);
    for (let i = 0; i < bin.length; i += 1) bytes[i] = bin.charCodeAt(i);
    const mime = (payload?.mime?.trim() || match?.[1]?.trim() || 'image/png').toLowerCase();
    const ext = mime.includes('jpeg') || mime.includes('jpg') ? 'jpg' : mime.includes('webp') ? 'webp' : 'png';
    return new File([bytes], payload?.name?.trim() || `pasted-image.${ext}`, { type: mime });
  } catch {
    return null;
  }
}

export async function readNativeClipboardImageFile(): Promise<File | null> {
  const reader = hostBridge.nativeReadClipboardImage;
  if (typeof reader !== 'function') return null;
  try {
    const res = await reader();
    return res?.ok && !res.empty && res.dataBase64 ? decodeBase64ClipboardImageToFile(res) : null;
  } catch {
    return null;
  }
}

const PASTE_GESTURE_DEDUPE_MS = 300;

export function createCompactPasteController(opts: {
  isDisabled: () => boolean;
  onAddFiles: (files: FileList | File[], kind: 'image' | 'file' | 'audio') => void;
}): {
  attachNativeListener: () => () => void;
  handlePaste: (ev: ClipboardEvent) => void;
} {
  let lastImageAttachMs = Number.NEGATIVE_INFINITY;
  const emitFiles = (files: File[], kind: 'image' | 'file' | 'audio'): void => {
    const now = Date.now();
    if (kind === 'image') {
      if (now - lastImageAttachMs < PASTE_GESTURE_DEDUPE_MS) return;
      lastImageAttachMs = now;
    }
    opts.onAddFiles(files, kind);
  };
  return {
    attachNativeListener(): () => void {
      if (typeof window === 'undefined') return () => {};
      const handler = (ev: Event): void => {
        if (opts.isDisabled()) return;
        const file = decodeBase64ClipboardImageToFile((ev as CustomEvent<NativeClipboardImageResult>).detail);
        if (file) emitFiles([file], 'image');
      };
      window.addEventListener('bf:native-paste-image', handler);
      return () => window.removeEventListener('bf:native-paste-image', handler);
    },
    handlePaste(ev: ClipboardEvent): void {
      if (opts.isDisabled()) return;
      const files = extractClipboardPasteFiles(ev.clipboardData);
      if (files.length > 0) {
        ev.preventDefault();
        emitFiles(files, files.every((f) => f.type.startsWith('image/')) ? 'image' : 'file');
        return;
      }
      if (!(ev.clipboardData?.getData('text/plain') || '').trim()) {
        void readNativeClipboardImageFile().then((file) => {
          if (file) emitFiles([file], 'image');
        });
      }
    },
  };
}
