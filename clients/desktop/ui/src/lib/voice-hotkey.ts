export const DEFAULT_VOICE_HOTKEY = 'Alt+A';
const GLOBAL_DEDUP_MS = 150;

export type VoiceHotkeyErrorCode =
  | 'BARE_KEY'
  | 'MODIFIER_ONLY'
  | 'SHIFT_ONLY_PRINTABLE'
  | 'SYSTEM_RESERVED'
  | 'APP_CONFLICT';

export type VoiceHotkeyValidationResult =
  | { ok: true; canonical: string }
  | { ok: false; code: VoiceHotkeyErrorCode; message: string; conflictLabel?: string };

const CODE_TO_KEY_TOKEN: Readonly<Record<string, string>> = {
  Space: 'Space',
  Minus: 'Minus',
  Equal: 'Equal',
  Comma: 'Comma',
  Period: 'Period',
  Slash: 'Slash',
  Backquote: 'Backquote',
  BracketLeft: 'BracketLeft',
  BracketRight: 'BracketRight',
  Semicolon: 'Semicolon',
  Quote: 'Quote',
  Backslash: 'Backslash',
};

const KEY_TOKEN_TO_DISPLAY: Readonly<Record<string, string>> = {
  Space: 'Space',
  Minus: '-',
  Equal: '=',
  Comma: ',',
  Period: '.',
  Slash: '/',
  Backquote: '`',
  BracketLeft: '[',
  BracketRight: ']',
  Semicolon: ';',
  Quote: "'",
  Backslash: '\\',
};

const MODIFIER_CODES = new Set([
  'AltLeft',
  'AltRight',
  'ControlLeft',
  'ControlRight',
  'ShiftLeft',
  'ShiftRight',
  'MetaLeft',
  'MetaRight',
]);

const MOD_ORDER = ['Ctrl', 'Alt', 'Shift', 'Meta'] as const;
type ModToken = (typeof MOD_ORDER)[number];

interface ParsedHotkey {
  ctrl: boolean;
  alt: boolean;
  shift: boolean;
  meta: boolean;
  key: string;
}

function normalizeKeyToken(raw: string): string {
  const s = raw.trim();
  if (!s) return '';
  if (/^Key([A-Za-z])$/.test(s)) return s.slice(3).toUpperCase();
  if (/^Digit([0-9])$/.test(s)) return s.slice(5);
  if (/^[A-Za-z0-9]$/.test(s)) return s.toUpperCase();
  if (/^F([1-9]|10)$/i.test(s)) return s.toUpperCase();
  if (s in CODE_TO_KEY_TOKEN) return CODE_TO_KEY_TOKEN[s]!;
  if (s === 'Plus' || s === '+') return 'Equal';
  if (s === '-') return 'Minus';
  if (s === '=') return 'Equal';
  if (s === ',') return 'Comma';
  if (s === '.') return 'Period';
  if (s === '/') return 'Slash';
  if (s === '`') return 'Backquote';
  if (s === ' ') return 'Space';
  const exact = Object.values(CODE_TO_KEY_TOKEN).find((v) => v.toLowerCase() === s.toLowerCase());
  return exact ?? '';
}

function parseVoiceHotkey(raw: string): ParsedHotkey | null {
  const trimmed = raw.trim();
  if (!trimmed) return null;
  const parts = trimmed.split('+').map((p) => p.trim()).filter(Boolean);
  if (parts.length === 0) return null;
  let ctrl = false;
  let alt = false;
  let shift = false;
  let meta = false;
  let key = '';
  for (const part of parts) {
    const low = part.toLowerCase();
    if (low === 'ctrl' || low === 'control') ctrl = true;
    else if (low === 'alt' || low === 'option' || low === 'opt') alt = true;
    else if (low === 'shift') shift = true;
    else if (low === 'meta' || low === 'cmd' || low === 'command' || low === 'super') meta = true;
    else {
      if (key) return null;
      key = normalizeKeyToken(part);
      if (!key) return null;
    }
  }
  if (!key) return null;
  return { ctrl, alt, shift, meta, key };
}

function serializeParsedHotkey(parsed: ParsedHotkey): string {
  const mods: ModToken[] = [];
  if (parsed.ctrl) mods.push('Ctrl');
  if (parsed.alt) mods.push('Alt');
  if (parsed.shift) mods.push('Shift');
  if (parsed.meta) mods.push('Meta');
  return mods.length > 0 ? `${mods.join('+')}+${parsed.key}` : parsed.key;
}

export function normalizeVoiceHotkey(raw: string | null | undefined): string {
  if (!raw || typeof raw !== 'string') return '';
  const parsed = parseVoiceHotkey(raw);
  return parsed ? serializeParsedHotkey(parsed) : '';
}

export function parseStoredVoiceHotkey(val: unknown): string {
  if (val === undefined) return DEFAULT_VOICE_HOTKEY;
  if (typeof val !== 'string') return DEFAULT_VOICE_HOTKEY;
  const trimmed = val.trim();
  return trimmed ? normalizeVoiceHotkey(trimmed) || DEFAULT_VOICE_HOTKEY : '';
}

export function keyEventToVoiceHotkey(ev: KeyboardEvent): string | null {
  const code = ev.code || '';
  if (!code || MODIFIER_CODES.has(code)) return null;
  const key = normalizeKeyToken(code);
  if (!key) return null;
  return serializeParsedHotkey({
    ctrl: Boolean(ev.ctrlKey),
    alt: Boolean(ev.altKey),
    shift: Boolean(ev.shiftKey),
    meta: Boolean(ev.metaKey),
    key,
  });
}

export function isFunctionKeyToken(key: string): boolean {
  return /^F([1-9]|10)$/.test(key);
}

const APP_CONFLICTS: ReadonlyArray<{
  key: string;
  requiresPrimaryMod?: boolean;
  requiresAlt?: boolean;
  requiresShift?: boolean;
  label: string;
}> = [
  { key: 'Equal', requiresPrimaryMod: true, label: '放大界面（+10%，上限 150%）' },
  { key: 'Minus', requiresPrimaryMod: true, label: '缩小界面（-10%，下限 70%）' },
  { key: '0', requiresPrimaryMod: true, label: '重置缩放至 100%' },
  { key: 'F', requiresPrimaryMod: true, label: '聚焦当前对话历史搜索或资料搜索框' },
  { key: 'B', requiresPrimaryMod: true, label: '展开或收起左侧 Bot 侧边栏' },
  { key: 'Comma', requiresPrimaryMod: true, label: '打开或关闭设置弹窗' },
  { key: 'Backquote', requiresPrimaryMod: true, label: '展开右侧工作台并切到终端页签' },
  { key: 'Slash', requiresPrimaryMod: true, label: '打开快捷键清单帮助弹层' },
  { key: 'Q', requiresAlt: true, label: '引用选中消息' },
  { key: 'L', requiresPrimaryMod: true, requiresShift: true, label: '引用选中消息' },
];

export function validateVoiceHotkey(raw: string, isMac = false): VoiceHotkeyValidationResult {
  const parsed = parseVoiceHotkey(raw);
  if (!parsed) {
    return { ok: false, code: 'MODIFIER_ONLY', message: '请按下有效的功能键或带修饰键的组合' };
  }
  const canonical = serializeParsedHotkey(parsed);
  const fnKey = isFunctionKeyToken(parsed.key);
  const hasNonShiftMod = parsed.ctrl || parsed.alt || parsed.meta;

  if (!fnKey) {
    if (!hasNonShiftMod && !parsed.shift) {
      return {
        ok: false,
        code: 'BARE_KEY',
        message: '字母/数字/空格快捷键必须包含 Alt / Ctrl / ⌘，不能仅按单键',
      };
    }
    if (!hasNonShiftMod && parsed.shift) {
      return {
        ok: false,
        code: 'SHIFT_ONLY_PRINTABLE',
        message: '字母/数字/空格快捷键必须包含 Alt / Ctrl / ⌘，不能仅使用 Shift',
      };
    }
  }

  const sysReserved =
    (parsed.meta && !parsed.ctrl && !parsed.alt && !parsed.shift && ['Q', 'W', 'H', 'L'].includes(parsed.key)) ||
    (parsed.alt && !parsed.ctrl && !parsed.meta && !parsed.shift && parsed.key === 'F4');
  if (sysReserved) {
    return {
      ok: false,
      code: 'SYSTEM_RESERVED',
      message: `组合键 ${formatVoiceHotkeyLabel(canonical, isMac)} 为系统保留快捷键，请更换组合`,
    };
  }

  for (const rule of APP_CONFLICTS) {
    if (rule.key !== parsed.key) continue;
    if (rule.requiresPrimaryMod) {
      const primaryOnly = (parsed.ctrl || parsed.meta) && !parsed.alt;
      const shiftMatch = Boolean(rule.requiresShift) === parsed.shift;
      if (primaryOnly && shiftMatch) {
        return {
          ok: false,
          code: 'APP_CONFLICT',
          conflictLabel: rule.label,
          message: `与「${rule.label}」冲突，请更换组合键`,
        };
      }
    } else if (rule.requiresAlt) {
      if (parsed.alt && !parsed.ctrl && !parsed.meta && !parsed.shift) {
        return {
          ok: false,
          code: 'APP_CONFLICT',
          conflictLabel: rule.label,
          message: `与「${rule.label}」冲突，请更换组合键`,
        };
      }
    }
  }

  return { ok: true, canonical };
}

export function matchVoiceHotkeyEvent(ev: KeyboardEvent, accel: string): boolean {
  const parsed = parseVoiceHotkey(accel);
  if (!parsed) return false;
  const evKey = normalizeKeyToken(ev.code || '');
  if (!evKey || evKey !== parsed.key) return false;
  return (
    Boolean(ev.ctrlKey) === parsed.ctrl &&
    Boolean(ev.altKey) === parsed.alt &&
    Boolean(ev.shiftKey) === parsed.shift &&
    Boolean(ev.metaKey) === parsed.meta
  );
}

export function formatVoiceHotkeyLabel(accel: string, isMac: boolean): string {
  const parsed = parseVoiceHotkey(accel);
  if (!parsed) return '未设置';
  const keyDisp = KEY_TOKEN_TO_DISPLAY[parsed.key] ?? parsed.key;
  if (isMac) {
    const mods = `${parsed.ctrl ? '⌃' : ''}${parsed.alt ? '⌥' : ''}${parsed.shift ? '⇧' : ''}${parsed.meta ? '⌘' : ''}`;
    return `${mods}${keyDisp}`;
  }
  const parts: string[] = [];
  if (parsed.ctrl) parts.push('Ctrl');
  if (parsed.alt) parts.push('Alt');
  if (parsed.shift) parts.push('Shift');
  if (parsed.meta) parts.push('Win');
  parts.push(keyDisp);
  return parts.join('+');
}

export function toElectronAccelerator(accel: string): string {
  const parsed = parseVoiceHotkey(accel);
  if (!parsed) return '';
  const parts: string[] = [];
  if (parsed.ctrl) parts.push('Control');
  if (parsed.alt) parts.push('Alt');
  if (parsed.shift) parts.push('Shift');
  if (parsed.meta) parts.push('Super');
  parts.push(parsed.key);
  return parts.join('+');
}

export interface VoiceHotkeyTarget {
  isRecording(): boolean;
  isStarting(): boolean;
  getConvId(): number;
  toggleFromHotkey(source: 'keydown' | 'global'): void;
  cancelFromHotkey(): void;
}

class VoiceHotkeyBus {
  private captureDepth = 0;
  private target: VoiceHotkeyTarget | null = null;
  private lastTriggerAtMs = 0;
  private noticeListeners = new Set<(msg: string) => void>();

  setCaptureMode(active: boolean): void {
    this.captureDepth = active ? this.captureDepth + 1 : Math.max(0, this.captureDepth - 1);
  }

  isCaptureMode(): boolean {
    return this.captureDepth > 0;
  }

  registerTarget(target: VoiceHotkeyTarget): () => void {
    this.target = target;
    return () => {
      if (this.target === target) this.target = null;
    };
  }

  isRecordingOrStarting(): boolean {
    return Boolean(this.target && (this.target.isRecording() || this.target.isStarting()));
  }

  onNotice(cb: (msg: string) => void): () => void {
    this.noticeListeners.add(cb);
    return () => { this.noticeListeners.delete(cb); };
  }

  emitNotice(msg: string): void {
    for (const cb of this.noticeListeners) cb(msg);
  }

  triggerToggle(source: 'keydown' | 'global', now = Date.now()): boolean {
    if (this.isCaptureMode()) return false;
    if (now - this.lastTriggerAtMs < GLOBAL_DEDUP_MS) return false;
    this.lastTriggerAtMs = now;
    if (!this.target || (!this.target.isRecording() && !this.target.isStarting() && this.target.getConvId() <= 0)) {
      this.emitNotice('请先进入对话再使用语音快捷键');
      return false;
    }
    this.target.toggleFromHotkey(source);
    return true;
  }

  cancelActiveRecording(): boolean {
    if (!this.isRecordingOrStarting()) return false;
    this.target?.cancelFromHotkey();
    return true;
  }

  reset(): void {
    this.captureDepth = 0;
    this.target = null;
    this.lastTriggerAtMs = 0;
  }
}

export const voiceHotkeyBus = new VoiceHotkeyBus();
