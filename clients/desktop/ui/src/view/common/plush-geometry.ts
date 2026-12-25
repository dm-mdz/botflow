import plushMetaRaw from '../../assets/plush/meta.json';

export type PlushEyeCoord = readonly [number, number, number, number];

interface PlushGeometryMeta {
  size: number;
  shapes: Readonly<Record<string, { eyes: readonly PlushEyeCoord[] }>>;
}

const META = plushMetaRaw as unknown as PlushGeometryMeta;

export const PLUSH_VIEWBOX_SIZE = META.size || 448;

const FALLBACK_EYES: readonly PlushEyeCoord[] = [
  [196.45, 238.41, 8.85, 16.91],
  [251.85, 238.41, 8.7, 16.91],
];

export function getShapeEyeCoords(shape: string): readonly PlushEyeCoord[] {
  const found = META.shapes[shape]?.eyes ?? META.shapes.cloud?.eyes;
  return found && found.length >= 2 ? found : FALLBACK_EYES;
}
