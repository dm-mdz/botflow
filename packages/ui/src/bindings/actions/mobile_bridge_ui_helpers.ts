/**
 * Pure UI formatting & attachment helpers for canonical mobile 6-bridge actions (`v3:201`).
 * Re-exported by `mobile_bridge_actions.ts` so callers import from a single canonical SSOT.
 */
import type {
  MediaPickUploadReceipt,
  MobileBridgeResult,
  QrScanPayload,
} from '@botflow/core/transport';
import type { DraftAttachment } from '../drafts.svelte';

export interface BridgeNoticeBanner {
  readonly status: string;
  readonly text: string;
  readonly showManualBtn?: boolean;
}

export function parseQrPairPrefill(rawText: string): { host: string; port?: number } | null {
  const trimmed = rawText.trim();
  if (!trimmed) return null;
  if (trimmed.startsWith('{')) {
    try {
      const parsed = JSON.parse(trimmed) as { host?: unknown; port?: unknown };
      if (typeof parsed.host === 'string' && parsed.host.trim()) {
        const portNum = Number(parsed.port);
        return {
          host: parsed.host.trim(),
          ...(Number.isInteger(portNum) && portNum > 0 && portNum <= 65535 ? { port: portNum } : {}),
        };
      }
    } catch {
      return null;
    }
  }
  try {
    const u = new URL(trimmed.includes('://') ? trimmed : `http://${trimmed}`);
    if (u.hostname) {
      const portNum = u.port ? Number(u.port) : undefined;
      return {
        host: u.hostname,
        ...(portNum && Number.isInteger(portNum) && portNum > 0 && portNum <= 65535
          ? { port: portNum }
          : {}),
      };
    }
  } catch {
    return null;
  }
  return null;
}

export function formatMediaBridgeOutcome(
  res: MobileBridgeResult<MediaPickUploadReceipt>,
  en: boolean,
): { notice: BridgeNoticeBanner | null; triggerWebFallback: boolean } {
  if (res.ok || res.errorCode === 'cancelled') {
    return { notice: null, triggerWebFallback: false };
  }
  if (res.errorCode === 'unsupported_on_host') {
    return {
      triggerWebFallback: true,
      notice: {
        status: 'unsupported_on_host',
        text: en
          ? 'Native media picker is unavailable on this host; falling back to browser file picker.'
          : '当前宿主不支持原生媒体选择器，已降级为浏览器文件选择。',
      },
    };
  }
  if (res.errorCode === 'permission_denied') {
    return {
      triggerWebFallback: false,
      notice: {
        status: 'permission_denied',
        text: en
          ? 'Media permission denied. Please enable Photos/Files access in OS Settings.'
          : '相册或文件权限被拒绝，请在系统设置中开启访问权限。',
      },
    };
  }
  return {
    triggerWebFallback: false,
    notice: {
      status: res.errorCode,
      text: res.message || (en ? 'Native media upload failed' : '原生媒体上传失败'),
    },
  };
}

export function formatQrBridgeOutcome(
  res: MobileBridgeResult<QrScanPayload>,
  en: boolean,
): {
  notice: BridgeNoticeBanner | null;
  prefill: { host: string; port?: number } | null;
  triggerManualPair: boolean;
} {
  if (res.ok) {
    return {
      prefill: parseQrPairPrefill(res.data.rawText),
      triggerManualPair: false,
      notice: {
        status: 'scanned',
        text: en ? `QR scanned: ${res.data.rawText}` : `已扫描配对二维码：${res.data.rawText}`,
        showManualBtn: false,
      },
    };
  }
  if (res.errorCode === 'cancelled') {
    return { notice: null, prefill: null, triggerManualPair: false };
  }
  if (res.errorCode === 'unsupported_on_host') {
    return {
      prefill: null,
      triggerManualPair: true,
      notice: {
        status: 'unsupported_on_host',
        text: en
          ? 'Native QR scanner is unavailable on this host; switched to manual pairing.'
          : '当前宿主不支持原生扫码，已降级为手动输入配对码入网。',
        showManualBtn: true,
      },
    };
  }
  if (res.errorCode === 'permission_denied') {
    return {
      prefill: null,
      triggerManualPair: false,
      notice: {
        status: 'permission_denied',
        text: en
          ? 'Camera permission denied. Enable Camera access in OS Settings or pair manually.'
          : '相机权限被拒绝，请在系统设置中开启相机权限，或改用手动配对。',
        showManualBtn: true,
      },
    };
  }
  return {
    prefill: null,
    triggerManualPair: false,
    notice: {
      status: res.errorCode,
      text:
        res.message ||
        (en ? 'QR scan failed. Try manual pairing.' : '扫码失败，请重试或改用手动配对。'),
      showManualBtn: true,
    },
  };
}

export function buildNativeMediaDraftAttachment(
  receipt: MediaPickUploadReceipt & { readonly uploadedHostDeviceId?: string },
  optsOrHost?: string | { readonly uploadedHostDeviceId?: string },
): DraftAttachment {
  const id = `ph-nat-${Date.now()}-${Math.random().toString(36).slice(2, 6)}`;
  const isInline =
    receipt.deliveryTarget === 'inline_base64' || (Boolean(receipt.dataBase64) && !receipt.path);
  if (isInline) {
    return {
      id,
      name: receipt.name,
      mime: receipt.mimeType,
      sizeBytes: receipt.sizeBytes,
      dataBase64: receipt.dataBase64 ?? '',
      deliveryMode: 'inline',
      origin: 'inline_memory',
    };
  }
  const fallbackHost =
    typeof optsOrHost === 'string' ? optsOrHost : optsOrHost?.uploadedHostDeviceId;
  const uploadedHost = (receipt.uploadedHostDeviceId ?? fallbackHost ?? '').trim();
  return {
    id,
    name: receipt.name,
    mime: receipt.mimeType,
    sizeBytes: receipt.sizeBytes,
    localPath: receipt.path,
    deliveryMode: 'path_ref',
    origin: 'uploaded_remote',
    ...(uploadedHost ? { uploadedHostDeviceId: uploadedHost } : {}),
    ...(receipt.sha256 ? { remoteSha256: receipt.sha256 } : {}),
    ...(receipt.attachmentId ? { remoteAttachmentId: receipt.attachmentId } : {}),
  };
}
