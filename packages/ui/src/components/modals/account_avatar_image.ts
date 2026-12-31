import {
  TARGET_AVATAR_IMAGE_B64_BYTES,
  isAllowedAvatarMime,
  serializeAccountImageAvatar,
  type AccountAvatarMime,
} from '../../bindings/account.svelte';

export interface CompressedAvatarResult {
  readonly mime: AccountAvatarMime;
  readonly dataB64: string;
  readonly avatarJson: string;
  readonly dimension: number;
  readonly bytes: number;
}

const MAX_INPUT_FILE_BYTES = 16 * 1024 * 1024;
const DIMENSIONS = [256, 192, 128] as const;
const ENCODE_LADDER: ReadonlyArray<{ mime: AccountAvatarMime; quality: number }> = [
  { mime: 'image/webp', quality: 0.86 },
  { mime: 'image/webp', quality: 0.74 },
  { mime: 'image/jpeg', quality: 0.84 },
  { mime: 'image/jpeg', quality: 0.72 },
  { mime: 'image/jpeg', quality: 0.58 },
];

function extractDataUrlParts(dataUrl: string): { mime: AccountAvatarMime; b64: string } | null {
  const match = /^data:(image\/(?:webp|jpeg|png));base64,([A-Za-z0-9+/=]+)$/.exec(dataUrl);
  if (!match) return null;
  const mime = match[1]!;
  const b64 = match[2]!;
  if (!isAllowedAvatarMime(mime)) return null;
  return { mime, b64 };
}

function loadImageElement(file: File): Promise<HTMLImageElement> {
  return new Promise((resolve, reject) => {
    const objectUrl =
      typeof URL !== 'undefined' && typeof URL.createObjectURL === 'function'
        ? URL.createObjectURL(file)
        : null;
    if (!objectUrl) {
      reject(new Error('当前环境不支持图片加载'));
      return;
    }
    const img = new Image();
    const cleanup = (): void => {
      URL.revokeObjectURL(objectUrl);
    };
    img.onload = () => {
      cleanup();
      resolve(img);
    };
    img.onerror = () => {
      cleanup();
      reject(new Error('无法读取该图片文件，请选择有效的 PNG / JPG / WebP 图片'));
    };
    img.src = objectUrl;
  });
}

export function drawCenterCroppedSquare(
  source: CanvasImageSource & {
    naturalWidth?: number;
    naturalHeight?: number;
    width?: number;
    height?: number;
  },
  dim: number,
): HTMLCanvasElement {
  const sw = source.naturalWidth || source.width || dim;
  const sh = source.naturalHeight || source.height || dim;
  const side = Math.max(1, Math.min(sw, sh));
  const sx = Math.floor((sw - side) / 2);
  const sy = Math.floor((sh - side) / 2);

  const canvas = document.createElement('canvas');
  canvas.width = dim;
  canvas.height = dim;
  const ctx = canvas.getContext('2d');
  if (!ctx) throw new Error('浏览器画布初始化失败');
  ctx.imageSmoothingEnabled = true;
  ctx.imageSmoothingQuality = 'high';
  ctx.clearRect(0, 0, dim, dim);
  ctx.drawImage(source, sx, sy, side, side, 0, 0, dim, dim);
  return canvas;
}

export async function compressAvatarImageFile(file: File): Promise<CompressedAvatarResult> {
  const rawType = file.type.trim().toLowerCase();
  if (!isAllowedAvatarMime(rawType)) {
    throw new Error('仅支持 PNG、JPG、WebP 格式图片（不支持 SVG 等矢量格式）');
  }
  if (file.size > MAX_INPUT_FILE_BYTES) {
    throw new Error('图片过大，请选择 16MB 以内的图片');
  }

  const img = await loadImageElement(file);
  for (const dim of DIMENSIONS) {
    const canvas = drawCenterCroppedSquare(img, dim);
    try {
      for (const step of ENCODE_LADDER) {
        const dataUrl = canvas.toDataURL(step.mime, step.quality);
        const parts = extractDataUrlParts(dataUrl);
        if (!parts) continue;
        if (parts.b64.length <= TARGET_AVATAR_IMAGE_B64_BYTES) {
          const avatarJson = serializeAccountImageAvatar(parts.mime, parts.b64);
          return {
            mime: parts.mime,
            dataB64: parts.b64,
            avatarJson,
            dimension: dim,
            bytes: Math.floor((parts.b64.length * 3) / 4),
          };
        }
      }
    } finally {
      canvas.width = 0;
      canvas.height = 0;
    }
  }
  throw new Error('图片压缩后仍超出 96KB 限制，请换一张更简洁的图片');
}
