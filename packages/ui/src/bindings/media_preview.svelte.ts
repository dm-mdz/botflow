import type { FilePreviewKind } from '../lib/file_types';

export interface MediaPreviewTarget {
  path: string;
  name: string;
  kind: FilePreviewKind;
  url: string;
  originalUrl?: string;
  preferOriginal?: boolean;
  gallery?: readonly MediaPreviewTarget[];
  galleryIndex?: number;
  posterUrl?: string;
  durationSec?: number;
  width?: number;
  height?: number;
  sizeBytes?: number;
  projId?: number;
  convId?: number;
  botId?: number;
  attachId?: number;
  sha256?: string;
  deviceId?: string;
  mimeType?: string;
}

class MediaPreviewStore {
  lightbox = $state<MediaPreviewTarget | null>(null);
  workbenchFile = $state<MediaPreviewTarget | null>(null);
  openLightbox(target: MediaPreviewTarget): void { this.lightbox = target; }
  closeLightbox(): void { this.lightbox = null; }
  openWorkbenchFile(target: MediaPreviewTarget): void { this.workbenchFile = target; }
  clearWorkbenchFile(): void { this.workbenchFile = null; }
  reset(): void {
    this.lightbox = null;
    this.workbenchFile = null;
  }
}

export const mediaPreviewStore = new MediaPreviewStore();
