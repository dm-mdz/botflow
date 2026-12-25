import type { IconName } from './icon-paths.js';

export interface QuickReactionDef {
  readonly id: string;
  readonly icon: IconName;
  readonly label: string;
}

/**
 * P2-5: Linear SVG quick reactions (zero Unicode Emoji in production bundle).
 */
export const QUICK_REACTIONS: readonly QuickReactionDef[] = [
  { id: 'thumbs-up', icon: 'thumbs-up', label: '赞同' },
  { id: 'heart', icon: 'heart', label: '喜欢' },
  { id: 'sparkles', icon: 'sparkles', label: '庆祝' },
  { id: 'eye', icon: 'eye', label: '已看' },
  { id: 'check', icon: 'check', label: '收到' },
] as const;

export function resolveReactionDef(key: string): QuickReactionDef | null {
  return QUICK_REACTIONS.find((r) => r.id === key) ?? null;
}
