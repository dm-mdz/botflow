/**
 * Shared M4 media lightbox operations for LocalMediaGallery & CompactImageLightbox:
 * unified original-file download/save, error sanitization (incl. DIRECT_DOWNLOAD_EXCEEDS_50MIB),
 * zoom stepping, and zero-leak HTMLVideoElement decoder teardown.
 */
import { savePreviewFileToHost } from './local_media';
import {
  formatLightboxSaveError,
  releaseVideoElement,
  type LightboxSaveErrorBanner,
} from './local_media_gallery_helpers';

export { formatLightboxSaveError, releaseVideoElement, type LightboxSaveErrorBanner };

const RAW_CODE_PREFIX_RE = /\b(?:DM|BF)_[A-Z0-9_]+\b:?\s*/g;

export interface LightboxSaveOriginalRequest {
  readonly tokenUrl: string;
  readonly fileName: string;
  readonly mimeType?: string;
  readonly sizeBytes?: number;
  readonly reissueToken?: () => Promise<string | null>;
  readonly resolveTokenUrl?: () => Promise<string>;
  readonly canOpenLocalExternal: boolean;
  readonly isVideo?: boolean;
  readonly isEn?: boolean;
}

export interface LightboxSaveOriginalResult {
  readonly ok: boolean;
  readonly errorBanner: LightboxSaveErrorBanner | null;
  readonly errorText: string | null;
}

export function sanitizeLightboxErrorText(
  raw: string | undefined,
  opts?: { isEn?: boolean; isVideo?: boolean },
): string {
  const cleaned = (raw ?? '').replace(RAW_CODE_PREFIX_RE, '').trim();
  if (cleaned) return cleaned;
  if (opts?.isEn) {
    return opts.isVideo ? 'Failed to save video, please try again' : 'Save failed, please try again';
  }
  return opts?.isVideo ? '保存原视频失败，请稍后重试' : '保存原图失败，请稍后重试';
}

export function nextLightboxZoomStep(current: number, steps: readonly number[]): number {
  const idx = steps.findIndex((s) => Math.abs(s - current) < 0.01);
  return steps[(idx + 1) % steps.length] ?? steps[0] ?? 1;
}

export async function executeLightboxSaveOriginal(
  req: LightboxSaveOriginalRequest,
): Promise<LightboxSaveOriginalResult> {
  const fallbackMissing = req.isVideo
    ? (req.isEn ? 'Original video unavailable' : '暂无法获取原视频地址')
    : (req.isEn ? 'Original image unavailable' : '暂无法获取原图地址');

  try {
    const resolvedUrl = req.tokenUrl || (req.resolveTokenUrl ? await req.resolveTokenUrl() : '');
    if (!resolvedUrl && !req.reissueToken) {
      return {
        ok: false,
        errorBanner: { message: fallbackMissing, showLocalOpenAction: req.canOpenLocalExternal },
        errorText: fallbackMissing,
      };
    }
    const res = await savePreviewFileToHost({
      tokenUrl: resolvedUrl,
      fileName: req.fileName || (req.isVideo ? 'video.mp4' : 'image'),
      mimeType: req.mimeType,
      sizeBytes: req.sizeBytes,
      reissueToken: req.reissueToken,
    });
    if (res.ok) {
      return { ok: true, errorBanner: null, errorText: null };
    }
    const banner = formatLightboxSaveError(res, req.canOpenLocalExternal);
    const errorText =
      res.errorCode === 'DIRECT_DOWNLOAD_EXCEEDS_50MIB' ||
      res.errorCode === 'SERVER_BUSY' ||
      res.errorCode === 'EMPTY_DOWNLOAD_BODY'
        ? banner.message
        : sanitizeLightboxErrorText(res.error, { isEn: req.isEn, isVideo: req.isVideo });
    return { ok: false, errorBanner: banner, errorText };
  } catch (err) {
    const msg = err instanceof Error ? err.message : undefined;
    const banner = formatLightboxSaveError({ error: msg ?? '保存图片失败' }, req.canOpenLocalExternal);
    return {
      ok: false,
      errorBanner: banner,
      errorText: sanitizeLightboxErrorText(msg, { isEn: req.isEn, isVideo: req.isVideo }),
    };
  }
}
