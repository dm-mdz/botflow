import {
  ACCESSORY_SLOTS,
  CANONICAL_DEFAULT_PLUSH_LOOK,
  DEFAULT_ACCESSORY_COLORS,
  type PlushAccessoryId,
  type PlushAccessorySlot,
  type PlushEyeId,
  type PlushEyewearId,
  type PlushLook,
  type PlushShapeId,
} from './plush_presets';

export interface PlushOption<T> {
  id: T;
  label: string;
}

export interface PlushColorSwatch {
  hex: string;
  label: string;
}

export const PLUSH_SHAPES: readonly PlushOption<PlushShapeId>[] = [
  { id: 'cloud', label: '云朵' },
  { id: 'round', label: '圆团' },
  { id: 'drop', label: '水滴' },
  { id: 'squircle', label: '方糖' },
  { id: 'hexagon', label: '六边形' },
  { id: 'hexagon_pointy', label: '尖六边形' },
  { id: 'diamond', label: '菱形' },
  { id: 'soft_triangle', label: '三角' },
  { id: 'flower6', label: '花朵' },
];

export const PLUSH_BODY_COLORS: readonly PlushColorSwatch[] = [
  { hex: '#4D8DFF', label: '晴空蓝' },
  { hex: '#FF8A3D', label: '暖阳橙' },
  { hex: '#C462E8', label: '丁香紫' },
  { hex: '#8BC34A', label: '青草绿' },
  { hex: '#12B5A5', label: '薄荷青' },
  { hex: '#E7B416', label: '向日黄' },
  { hex: '#F26B9A', label: '樱花粉' },
];

export const PLUSH_EYES: readonly PlushOption<PlushEyeId>[] = [
  { id: 'sparkle', label: '星星眼' },
  { id: 'smile', label: '笑眼' },
];

export const PLUSH_EYEWEAR: readonly PlushOption<PlushEyewearId>[] = [
  { id: null, label: '不戴' },
  { id: 'round', label: '圆框眼镜' },
  { id: 'square', label: '方框眼镜' },
];

export const PLUSH_HEAD_ACCESSORIES: readonly PlushOption<PlushAccessoryId | null>[] = [
  { id: null, label: '不戴' },
  { id: 'cap', label: '棒球帽' },
  { id: 'beanie', label: '针织帽' },
  { id: 'beret', label: '贝雷帽' },
  { id: 'beret_small', label: '小贝雷帽' },
];

export const PLUSH_NECK_ACCESSORIES: readonly PlushOption<PlushAccessoryId | null>[] = [
  { id: null, label: '不戴' },
  { id: 'scarf', label: '围巾' },
  { id: 'bowtie', label: '领结' },
];

export const PLUSH_TORSO_ACCESSORIES: readonly PlushOption<PlushAccessoryId | null>[] = [
  { id: null, label: '不戴' },
  { id: 'hoodie', label: '卫衣领口' },
  { id: 'vest', label: '马甲' },
];

const SLOT_Z_ORDER: Readonly<Record<PlushAccessorySlot, number>> = {
  torso: 0,
  neck: 1,
  head: 2,
};

export const PLUSH_ACCESSORY_SWATCHES: readonly PlushColorSwatch[] = [
  { hex: '#2B3A67', label: '藏青' },
  { hex: '#EFE3CB', label: '米白' },
  { hex: '#2F7D6D', label: '墨绿' },
  { hex: '#8E2D3C', label: '酒红' },
  { hex: '#D5A779', label: '驼色' },
  { hex: '#3A3F4B', label: '炭灰' },
  { hex: '#F5C542', label: '鹅黄' },
];

export function clonePlushLook(look: PlushLook): PlushLook {
  return {
    shape: look.shape,
    color: look.color,
    eyes: look.eyes,
    eyewear: look.eyewear ?? null,
    accessories: [...look.accessories],
    accessoryColors: { ...look.accessoryColors },
  };
}

export function defaultPlushLookFor(name: string, vendor?: string, seedId?: number | string): PlushLook {
  void name;
  void vendor;
  void seedId;
  return clonePlushLook(CANONICAL_DEFAULT_PLUSH_LOOK);
}

export function getWornAccessory(look: PlushLook, slot: PlushAccessorySlot): PlushAccessoryId | null {
  return look.accessories.find((id) => ACCESSORY_SLOTS[id] === slot) ?? null;
}

export function setSlotAccessory(
  look: PlushLook,
  slot: PlushAccessorySlot,
  nextId: PlushAccessoryId | null
): PlushLook {
  const kept = look.accessories.filter((id) => ACCESSORY_SLOTS[id] !== slot);
  const nextAccessories = (nextId ? [...kept, nextId] : kept).sort(
    (a, b) => SLOT_Z_ORDER[ACCESSORY_SLOTS[a]] - SLOT_Z_ORDER[ACCESSORY_SLOTS[b]]
  );
  const nextColors: Partial<Record<PlushAccessoryId, string>> = { ...look.accessoryColors };
  if (nextId && !nextColors[nextId]) {
    nextColors[nextId] = DEFAULT_ACCESSORY_COLORS[nextId];
  }
  return {
    ...look,
    accessories: nextAccessories,
    accessoryColors: nextColors,
  };
}

export function getAccessoryColor(look: PlushLook, id: PlushAccessoryId): string {
  return look.accessoryColors[id] ?? DEFAULT_ACCESSORY_COLORS[id];
}
