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
  'cap' | 'beanie' | 'beret' | 'beret_small' | 'scarf' | 'bowtie' | 'hoodie' | 'vest';

export type PlushRoleId = 'director' | 'writer' | 'visual' | 'editor' | 'audio' | 'qa' | 'dev';
export type BotAvatarTone = 'blue' | 'orange' | 'purple' | 'green' | 'teal' | 'yellow' | 'pink';

const ALL_ROLES: readonly PlushRoleId[] = [
  'director',
  'writer',
  'visual',
  'editor',
  'audio',
  'qa',
  'dev',
];

const TONE_TO_ROLE: Readonly<Record<BotAvatarTone, PlushRoleId>> = {
  blue: 'director',
  orange: 'writer',
  purple: 'visual',
  green: 'editor',
  teal: 'audio',
  yellow: 'dev',
  pink: 'visual',
};

export function resolvePlushRole(
  name: string,
  vendor?: string,
  tone?: BotAvatarTone,
  seedId?: string | number,
): PlushRoleId {
  if (tone) return TONE_TO_ROLE[tone];
  const lower = name.toLowerCase();
  if (name.includes('总监') || name.includes('管理') || lower.includes('director')) {
    return 'director';
  }
  if (name.includes('编导') || name.includes('文案') || lower.includes('writer')) return 'writer';
  if (
    name.includes('画面') ||
    name.includes('考据') ||
    name.includes('调色') ||
    lower.includes('visual')
  ) {
    return 'visual';
  }
  if (name.includes('剪辑') || name.includes('包装') || lower.includes('editor')) return 'editor';
  if (name.includes('声音') || name.includes('动效') || lower.includes('audio')) return 'audio';
  if (name.includes('质检') || name.includes('审核') || lower.includes('qa')) return 'qa';
  if (name.includes('开发') || name.includes('工程') || lower.includes('dev')) return 'dev';
  if (vendor === 'agy') return 'director';
  if (vendor === 'claude') return 'writer';
  if (vendor === 'codex') return 'editor';
  if (vendor === 'deepseek') return 'audio';
  if (vendor === 'opencode') return 'dev';
  let hash = typeof seedId === 'number' && Number.isFinite(seedId) ? Math.abs(seedId) : 0;
  for (let i = 0; i < name.length; i += 1) {
    hash = (hash * 31 + name.charCodeAt(i)) >>> 0;
  }
  return ALL_ROLES[hash % ALL_ROLES.length] ?? 'director';
}

export interface PlushLook {
  shape: PlushShapeId;
  color: string;
  eyes: PlushEyeId;
  eyewear?: 'round' | 'square' | null;
  accessories: readonly PlushAccessoryId[];
  accessoryColors: Readonly<Partial<Record<PlushAccessoryId, string>>>;
}

export type PlushAccessorySlot = 'head' | 'neck' | 'torso';

export const ACCESSORY_SLOTS: Readonly<Record<PlushAccessoryId, PlushAccessorySlot>> = {
  cap: 'head',
  beanie: 'head',
  beret: 'head',
  beret_small: 'head',
  scarf: 'neck',
  bowtie: 'neck',
  hoodie: 'torso',
  vest: 'torso',
};

export const DEFAULT_ACCESSORY_COLORS: Readonly<Record<PlushAccessoryId, string>> = {
  cap: '#2B3A67',
  beanie: '#EFE3CB',
  beret: '#2F7D6D',
  beret_small: '#8E2D3C',
  scarf: '#D5A779',
  bowtie: '#8E2D3C',
  hoodie: '#3F5E8C',
  vest: '#272639',
};

export const CANONICAL_DEFAULT_PLUSH_LOOK: PlushLook = {
  shape: 'cloud',
  color: '#4D8DFF',
  eyes: 'sparkle',
  eyewear: null,
  accessories: [],
  accessoryColors: {},
};

export const ROLE_PLUSH_PRESETS: Readonly<Record<PlushRoleId, PlushLook>> = {
  director: {
    shape: 'cloud',
    color: '#4D8DFF',
    eyes: 'sparkle',
    accessories: ['cap', 'vest'],
    accessoryColors: { cap: '#2B3A67', vest: '#272639' },
  },
  writer: {
    shape: 'cloud',
    color: '#FF8A3D',
    eyes: 'sparkle',
    accessories: ['beanie', 'scarf'],
    accessoryColors: { beanie: '#2B3A67', scarf: '#D5A779' },
  },
  visual: {
    shape: 'round',
    color: '#C462E8',
    eyes: 'sparkle',
    accessories: ['beret', 'bowtie'],
    accessoryColors: { beret: '#EFE3CB', bowtie: '#FF8FA3' },
  },
  editor: {
    shape: 'squircle',
    color: '#8BC34A',
    eyes: 'sparkle',
    accessories: ['cap', 'hoodie'],
    accessoryColors: { cap: '#3A3F4B', hoodie: '#3A3F4B' },
  },
  audio: {
    shape: 'cloud',
    color: '#12B5A5',
    eyes: 'smile',
    accessories: ['scarf'],
    accessoryColors: { scarf: '#EFE3CB' },
  },
  qa: {
    shape: 'soft_triangle',
    color: '#4D8DFF',
    eyes: 'sparkle',
    accessories: ['vest'],
    accessoryColors: { vest: '#F5C542' },
  },
  dev: {
    shape: 'drop',
    color: '#E7B416',
    eyes: 'sparkle',
    accessories: ['beanie'],
    accessoryColors: { beanie: '#2F7D6D' },
  },
};

export function plushLookKey(look: PlushLook): string {
  const acc = look.accessories
    .map(
      (id) => `${id}=${(look.accessoryColors[id] ?? DEFAULT_ACCESSORY_COLORS[id]).toUpperCase()}`,
    )
    .join(',');
  return `${look.shape}|${look.color.toUpperCase()}|${look.eyes}|${look.eyewear ?? ''}|${acc}`;
}

const VALID_SHAPES = new Set<string>([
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
const VALID_EYES = new Set<string>(['sparkle', 'smile']);
const VALID_ACCESSORIES = new Set<string>(Object.keys(ACCESSORY_SLOTS));

export function parsePlushLookJson(raw?: string | null): PlushLook | null {
  if (!raw || typeof raw !== 'string') return null;
  const trimmed = raw.trim();
  if (!trimmed || trimmed === '{}') return null;
  try {
    const parsed = JSON.parse(trimmed) as Record<string, unknown>;
    const candidate = (
      parsed.plush && typeof parsed.plush === 'object' ? parsed.plush : parsed
    ) as Record<string, unknown>;
    const shape = typeof candidate.shape === 'string' && VALID_SHAPES.has(candidate.shape)
      ? (candidate.shape as PlushShapeId)
      : null;
    const color =
      typeof candidate.color === 'string' && /^#[0-9a-fA-F]{6}$/.test(candidate.color)
        ? candidate.color
        : null;
    if (!shape || !color) return null;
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
    const accessoryColors: Partial<Record<PlushAccessoryId, string>> = {};
    if (candidate.accessoryColors && typeof candidate.accessoryColors === 'object') {
      for (const [k, v] of Object.entries(candidate.accessoryColors as Record<string, unknown>)) {
        if (VALID_ACCESSORIES.has(k) && typeof v === 'string' && /^#[0-9a-fA-F]{6}$/.test(v)) {
          accessoryColors[k as PlushAccessoryId] = v;
        }
      }
    }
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

export const CANONICAL_DEFAULT_AVATAR_JSON: string = serializePlushLook(
  CANONICAL_DEFAULT_PLUSH_LOOK,
);
