/**
 * Pure placeholder, voice-status, and draft text-edit helpers for ComposerBar.
 * Extracted to keep ComposerBar.svelte safely below the 95% skirting threshold (BF-ARCH-05).
 */
import { t } from '../../lib/i18n/index.svelte';
import type { VoiceVisualPhase } from './voice_wave_meter';

export function resolveComposerPlaceholder(opts: {
  customPlaceholder?: string;
  isStreamingConv: boolean;
  supportsSteer: boolean;
  isBotBusyOtherConv: boolean;
}): string {
  if (opts.customPlaceholder) return opts.customPlaceholder;
  if (opts.isStreamingConv) {
    return opts.supportsSteer
      ? t('输入补充指示，Enter 立即插队介入，Alt+Enter 本轮后排队…')
      : t('Bot 运行中，Enter 直接发送（安全打断），Alt+Enter 本轮后排队…');
  }
  if (opts.isBotBusyOtherConv) {
    return t('Bot 在其他会话运行中，Enter 直接发送打断，Alt+Enter 排队等待…');
  }
  return t('输入消息，Enter 发送，Shift+Enter 换行…');
}

export function resolveVoiceStatusLabel(phase: VoiceVisualPhase): string {
  if (phase === 'transcribing') return t('听写中…');
  if (phase === 'speaking') return t('正在收音…');
  if (phase === 'listening') return t('聆听中…');
  return '';
}

export function insertPrefixAtCaret(draftText: string, prefix: '@' | '/', start?: number, end?: number): { next: string; caretPos: number } {
  const s = typeof start === 'number' && start >= 0 && start <= draftText.length ? start : draftText.length;
  const e = typeof end === 'number' && end >= s && end <= draftText.length ? end : s;
  const spacer = s > 0 && !/\s$/.test(draftText.slice(0, s)) ? ' ' : '';
  return { next: `${draftText.slice(0, s)}${spacer}${prefix}${draftText.slice(e)}`, caretPos: s + spacer.length + 1 };
}

export const appendPrefixToDraftText = (draftText: string, prefix: '@' | '/'): string => insertPrefixAtCaret(draftText, prefix).next;

export function replaceTrailingSlashCommand(draftText: string, cmdName: string): string {
  return draftText.replace(/(^|\s)\/[a-zA-Z0-9_-]*$/, `$1/${cmdName} `);
}

export function filterMentionCandidates<T extends { id: number; name: string; role?: string }>(
  pool: readonly T[], query: string, memberIds?: readonly number[] | null,
): T[] {
  const q = query.trim().toLowerCase(), memberSet = memberIds && memberIds.length > 0 ? new Set(memberIds) : null;
  return pool.filter((b) => (!memberSet || memberSet.has(b.id)) && (!q || b.name.toLowerCase().includes(q) || (b.role ?? '').toLowerCase().includes(q)));
}

export type MentionKeyOutcome =
  | { handled: false }
  | { handled: true; nextIndex?: number; pickIndex?: number; dismiss?: boolean };

export function resolveMentionMenuKeyDown(key: string, candidateCount: number, currentIndex: number): MentionKeyOutcome {
  if (candidateCount <= 0) return { handled: false };
  if (key === 'ArrowDown') return { handled: true, nextIndex: (currentIndex + 1) % candidateCount };
  if (key === 'ArrowUp') return { handled: true, nextIndex: (currentIndex - 1 + candidateCount) % candidateCount };
  if (key === 'Enter' || key === 'Tab') return { handled: true, pickIndex: currentIndex };
  if (key === 'Escape') return { handled: true, dismiss: true };
  return { handled: false };
}
