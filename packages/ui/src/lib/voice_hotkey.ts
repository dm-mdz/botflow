export const DEFAULT_VOICE_HOTKEY = 'Alt+A';
const GLOBAL_DEDUP_MS = 150;
export type VoiceHotkeyErrorCode =
  | 'BARE_KEY' | 'MODIFIER_ONLY' | 'SHIFT_ONLY_PRINTABLE' | 'SYSTEM_RESERVED' | 'APP_CONFLICT';
export type VoiceHotkeyValidationResult =
  | { ok: true; canonical: string }
  | { ok: false; code: VoiceHotkeyErrorCode; message: string; conflictLabel?: string };
const SYMBOL_MAP: Readonly<Record<string, string>> = {
  Space: 'Space', Minus: '-', Equal: '=', Comma: ',', Period: '.', Slash: '/',
  Backquote: '`', BracketLeft: '[', BracketRight: ']', Semicolon: ';', Quote: "'", Backslash: '\\',
};
const CHAR_TO_TOKEN: Readonly<Record<string, string>> = {
  Plus: 'Equal', '+': 'Equal', '-': 'Minus', '=': 'Equal', ',': 'Comma', '.': 'Period',
  '/': 'Slash', '`': 'Backquote', ' ': 'Space',
};
const MOD_CODES = new Set(['AltLeft', 'AltRight', 'ControlLeft', 'ControlRight', 'ShiftLeft', 'ShiftRight', 'MetaLeft', 'MetaRight']);
const APP_CONFLICTS: ReadonlyArray<{ key: string; primary?: boolean; alt?: boolean; shift?: boolean; label: string }> = [
  { key: 'Equal', primary: true, label: '放大界面（+10%，上限 150%）' },
  { key: 'Minus', primary: true, label: '缩小界面（-10%，下限 70%）' },
  { key: '0', primary: true, label: '重置缩放至 100%' },
  { key: 'F', primary: true, label: '聚焦当前对话历史搜索或资料搜索框' },
  { key: 'B', primary: true, label: '展开或收起左侧 Bot 侧边栏' },
  { key: 'Comma', primary: true, label: '打开或关闭设置弹窗' },
  { key: 'Backquote', primary: true, label: '展开右侧工作台并切到终端页签' },
  { key: 'Slash', primary: true, label: '打开快捷键清单帮助弹层' },
  { key: 'Q', alt: true, label: '引用选中消息' },
  { key: 'L', primary: true, shift: true, label: '引用选中消息' },
];
interface ParsedHotkey { ctrl: boolean; alt: boolean; shift: boolean; meta: boolean; key: string }

function normalizeKeyToken(raw: string): string {
  const s = raw.trim();
  if (!s) return '';
  if (/^Key([A-Za-z])$/.test(s)) return s.slice(3).toUpperCase();
  if (/^Digit([0-9])$/.test(s)) return s.slice(5);
  if (/^[A-Za-z0-9]$/.test(s) || /^F([1-9]|10)$/i.test(s)) return s.toUpperCase();
  if (s in SYMBOL_MAP) return s;
  if (s in CHAR_TO_TOKEN) return CHAR_TO_TOKEN[s]!;
  return Object.keys(SYMBOL_MAP).find((v) => v.toLowerCase() === s.toLowerCase()) ?? '';
}

function parseVoiceHotkey(raw: string): ParsedHotkey | null {
  const parts = raw.trim().split('+').map((p) => p.trim()).filter(Boolean);
  let ctrl = false, alt = false, shift = false, meta = false, key = '';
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
  return key ? { ctrl, alt, shift, meta, key } : null;
}

function serializeParsed(p: ParsedHotkey): string {
  const m = [p.ctrl && 'Ctrl', p.alt && 'Alt', p.shift && 'Shift', p.meta && 'Meta'].filter(Boolean);
  return m.length > 0 ? `${m.join('+')}+${p.key}` : p.key;
}

export const normalizeVoiceHotkey = (raw: string | null | undefined): string =>
  raw && typeof raw === 'string' ? (parseVoiceHotkey(raw) ? serializeParsed(parseVoiceHotkey(raw)!) : '') : '';
export const parseStoredVoiceHotkey = (val: unknown): string =>
  typeof val !== 'string' ? DEFAULT_VOICE_HOTKEY : val.trim() ? normalizeVoiceHotkey(val) || DEFAULT_VOICE_HOTKEY : '';

export function keyEventToVoiceHotkey(ev: KeyboardEvent): string | null {
  if (!ev.code || MOD_CODES.has(ev.code)) return null;
  const key = normalizeKeyToken(ev.code);
  return key ? serializeParsed({ ctrl: Boolean(ev.ctrlKey), alt: Boolean(ev.altKey), shift: Boolean(ev.shiftKey), meta: Boolean(ev.metaKey), key }) : null;
}

export const isFunctionKeyToken = (key: string): boolean => /^F([1-9]|10)$/.test(key);

export function validateVoiceHotkey(raw: string, isMac = false): VoiceHotkeyValidationResult {
  const p = parseVoiceHotkey(raw);
  if (!p) return { ok: false, code: 'MODIFIER_ONLY', message: '请按下有效的功能键或带修饰键的组合' };
  const canonical = serializeParsed(p);
  const hasMod = p.ctrl || p.alt || p.meta;
  if (!isFunctionKeyToken(p.key) && !hasMod) {
    return p.shift
      ? { ok: false, code: 'SHIFT_ONLY_PRINTABLE', message: '字母/数字/空格快捷键必须包含 Alt / Ctrl / ⌘，不能仅使用 Shift' }
      : { ok: false, code: 'BARE_KEY', message: '字母/数字/空格快捷键必须包含 Alt / Ctrl / ⌘，不能仅按单键' };
  }
  if ((p.meta && !p.ctrl && !p.alt && !p.shift && 'QWHL'.includes(p.key) && p.key.length === 1) ||
      (p.alt && !p.ctrl && !p.meta && !p.shift && p.key === 'F4')) {
    return { ok: false, code: 'SYSTEM_RESERVED', message: `组合键 ${formatVoiceHotkeyLabel(canonical, isMac)} 为系统保留快捷键，请更换组合` };
  }
  for (const r of APP_CONFLICTS) {
    if (r.key !== p.key) continue;
    const hitPrimary = r.primary && (p.ctrl || p.meta) && !p.alt && Boolean(r.shift) === p.shift;
    const hitAlt = r.alt && p.alt && !p.ctrl && !p.meta && !p.shift;
    if (hitPrimary || hitAlt) return { ok: false, code: 'APP_CONFLICT', conflictLabel: r.label, message: `与「${r.label}」冲突，请更换组合键` };
  }
  return { ok: true, canonical };
}

export function matchVoiceHotkeyEvent(ev: KeyboardEvent, accel: string): boolean {
  const p = parseVoiceHotkey(accel);
  return Boolean(p && normalizeKeyToken(ev.code || '') === p.key && Boolean(ev.ctrlKey) === p.ctrl && Boolean(ev.altKey) === p.alt && Boolean(ev.shiftKey) === p.shift && Boolean(ev.metaKey) === p.meta);
}

export function formatVoiceHotkeyLabel(accel: string, isMac: boolean): string {
  const p = parseVoiceHotkey(accel);
  if (!p) return '未设置';
  const k = SYMBOL_MAP[p.key] ?? p.key;
  if (isMac) return `${p.ctrl ? '⌃' : ''}${p.alt ? '⌥' : ''}${p.shift ? '⇧' : ''}${p.meta ? '⌘' : ''}${k}`;
  return [...[p.ctrl && 'Ctrl', p.alt && 'Alt', p.shift && 'Shift', p.meta && 'Win'].filter(Boolean), k].join('+');
}

export function toElectronAccelerator(accel: string): string {
  const p = parseVoiceHotkey(accel);
  if (!p) return '';
  return [...[p.ctrl && 'Control', p.alt && 'Alt', p.shift && 'Shift', p.meta && 'Super'].filter(Boolean), p.key].join('+');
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

  setCaptureMode(active: boolean): void { this.captureDepth = active ? this.captureDepth + 1 : Math.max(0, this.captureDepth - 1); }
  isCaptureMode(): boolean { return this.captureDepth > 0; }
  registerTarget(target: VoiceHotkeyTarget): () => void {
    this.target = target;
    return () => { if (this.target === target) this.target = null; };
  }
  isRecordingOrStarting(): boolean { return Boolean(this.target && (this.target.isRecording() || this.target.isStarting())); }
  onNotice(cb: (msg: string) => void): () => void {
    this.noticeListeners.add(cb);
    return () => { this.noticeListeners.delete(cb); };
  }
  emitNotice(msg: string): void { for (const cb of this.noticeListeners) cb(msg); }
  triggerToggle(source: 'keydown' | 'global', now = Date.now()): boolean {
    if (this.isCaptureMode() || now - this.lastTriggerAtMs < GLOBAL_DEDUP_MS) return false;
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
