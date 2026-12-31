/**
 * Pure L3-contract plush avatar look types and JSON serializer/parser.
 * Zero DOM or Svelte dependencies; shared by account bindings and UI components.
 */

export type PlushShapeId =
  | 'cloud'
  | 'round'
  | 'drop'
  | 'squircle'
  | 'hexagon'
  | 'hexagon_pointy'
  | 'diamond'
  | 'soft_triangle'
  | 'flower6';

export type PlushEyeId = 'sparkle' | 'smile';
export type PlushEyewearId = 'round' | 'square' | null;
export type PlushAccessoryId =
  | 'cap'
  | 'beanie'
  | 'beret'
  | 'beret_small'
  | 'scarf'
  | 'bowtie'
  | 'hoodie'
  | 'vest';

export interface PlushLook {
  shape: PlushShapeId;
  color: string;
  eyes: PlushEyeId;
  eyewear?: 'round' | 'square' | null;
  accessories: readonly PlushAccessoryId[];
  accessoryColors: Readonly<Partial<Record<PlushAccessoryId, string>>>;
}

const VALID_SHAPES: ReadonlySet<string> = new Set([
  'cloud',
  'round',
  'drop',
  'squircle',
  'hexagon',
  'hexagon_pointy',
  'diamond',
  'soft_triangle',
  'flower6',
]);
const VALID_EYES: ReadonlySet<string> = new Set(['sparkle', 'smile']);
const VALID_ACCESSORIES: ReadonlySet<string> = new Set([
  'cap',
  'beanie',
  'beret',
  'beret_small',
  'scarf',
  'bowtie',
  'hoodie',
  'vest',
]);
const HEX_COLOR_RE = /^#[0-9a-fA-F]{6}$/;

function extractAccessoryColors(
  raw: unknown,
): Partial<Record<PlushAccessoryId, string>> {
  const out: Partial<Record<PlushAccessoryId, string>> = {};
  if (!raw || typeof raw !== 'object') {
    return out;
  }
  for (const [k, v] of Object.entries(raw as Record<string, unknown>)) {
    if (VALID_ACCESSORIES.has(k) && typeof v === 'string' && HEX_COLOR_RE.test(v)) {
      out[k as PlushAccessoryId] = v;
    }
  }
  return out;
}

export function parsePlushLookJson(raw?: string | null): PlushLook | null {
  if (!raw || typeof raw !== 'string') {
    return null;
  }
  const trimmed = raw.trim();
  if (!trimmed || trimmed === '{}') {
    return null;
  }
  try {
    const parsed = JSON.parse(trimmed) as Record<string, unknown>;
    const candidate = (
      parsed.plush && typeof parsed.plush === 'object' ? parsed.plush : parsed
    ) as Record<string, unknown>;
    const shape =
      typeof candidate.shape === 'string' && VALID_SHAPES.has(candidate.shape)
        ? (candidate.shape as PlushShapeId)
        : null;
    const color =
      typeof candidate.color === 'string' && HEX_COLOR_RE.test(candidate.color)
        ? candidate.color
        : null;
    if (!shape || !color) {
      return null;
    }
    const eyes: PlushEyeId =
      typeof candidate.eyes === 'string' && VALID_EYES.has(candidate.eyes)
        ? (candidate.eyes as PlushEyeId)
        : 'sparkle';
    const eyewear: PlushEyewearId =
      candidate.eyewear === 'round' || candidate.eyewear === 'square' ? candidate.eyewear : null;
    const accessories = Array.isArray(candidate.accessories)
      ? candidate.accessories.filter(
          (a): a is PlushAccessoryId => typeof a === 'string' && VALID_ACCESSORIES.has(a),
        )
      : [];
    const accessoryColors = extractAccessoryColors(candidate.accessoryColors);
    return { shape, color, eyes, eyewear, accessories, accessoryColors };
  } catch {
    return null;
  }
}

export function serializePlushLook(look: PlushLook): string {
  return JSON.stringify({
    kind: 'plush',
    plush: {
      shape: look.shape,
      color: look.color,
      eyes: look.eyes,
      eyewear: look.eyewear ?? null,
      accessories: [...look.accessories],
      accessoryColors: { ...look.accessoryColors },
    },
  });
}
