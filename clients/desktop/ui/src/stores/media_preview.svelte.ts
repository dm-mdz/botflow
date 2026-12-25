import type { FilePreviewKind } from '../lib/file-types';

export interface MediaPreviewTarget {
  path: string;
  name: string;
  kind: FilePreviewKind;
  url: string;
  originalUrl?: string;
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

  openLightbox(target: MediaPreviewTarget): void {
    this.lightbox = target;
  }

  closeLightbox(): void {
    this.lightbox = null;
  }

  openWorkbenchFile(target: MediaPreviewTarget): void {
    this.workbenchFile = target;
  }

  clearWorkbenchFile(): void {
    this.workbenchFile = null;
  }
}

export const mediaPreviewStore = new MediaPreviewStore();
