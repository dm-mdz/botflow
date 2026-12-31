import uiPkg from '../../../package.json';
import { DEFAULT_ACCESSORY_COLORS, type PlushAccessoryId, type PlushLook } from './plush_presets';

export const SYSTEM_MASCOT_COLOR = '#FF8A3D';
export const SYSTEM_MASCOT_SHAPE = 'cloud' as const;
export const SYSTEM_MASCOT_EYES = 'sparkle' as const;
export const SYSTEM_MASCOT_ACCESSORIES: readonly PlushAccessoryId[] = [
  'scarf',
  'bowtie',
  'beret',
  'cap',
  'beanie',
  'hoodie',
  'vest',
  'beret_small',
];

export function parseMajorMinor(versionStr?: string | null): { major: number; minor: number } {
  const raw = typeof versionStr === 'string' ? versionStr.trim().replace(/^v/i, '') : '';
  const match = /^(\d+)\.(\d+)/.exec(raw);
  if (!match) return { major: 3, minor: 0 };
  const major = Number(match[1]);
  const minor = Number(match[2]);
  if (!Number.isSafeInteger(major) || !Number.isSafeInteger(minor) || major < 0 || minor < 0) {
    return { major: 3, minor: 0 };
  }
  return { major, minor };
}

export function resolveSystemMascotAccessory(version?: string | null): PlushAccessoryId {
  const { major, minor } = parseMajorMinor(version ?? uiPkg.version);
  return SYSTEM_MASCOT_ACCESSORIES[(major * 31 + minor) % SYSTEM_MASCOT_ACCESSORIES.length] ?? 'hoodie';
}

export function getSystemMascotLook(version?: string | null): PlushLook {
  const accessory = resolveSystemMascotAccessory(version);
  return {
    shape: SYSTEM_MASCOT_SHAPE,
    color: SYSTEM_MASCOT_COLOR,
    eyes: SYSTEM_MASCOT_EYES,
    eyewear: null,
    accessories: [accessory],
    accessoryColors: { [accessory]: DEFAULT_ACCESSORY_COLORS[accessory] },
  };
}

const jsonCache = new Map<string, string>();

export function getSystemMascotAvatarJson(version?: string | null): string {
  const resolvedVer = version ?? uiPkg.version ?? '3.1.0';
  const cached = jsonCache.get(resolvedVer);
  if (cached) return cached;
  const json = JSON.stringify(getSystemMascotLook(resolvedVer));
  jsonCache.set(resolvedVer, json);
  return json;
}
