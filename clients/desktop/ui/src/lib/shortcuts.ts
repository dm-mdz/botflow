export type ShortcutActionId =
  | 'zoom.in'
  | 'zoom.out'
  | 'zoom.reset'
  | 'overlay.escape'
  | 'search.focus'
  | 'sidebar.toggle'
  | 'settings.toggle'
  | 'workbench.terminal'
  | 'shortcuts.help'
  | 'voice.toggle';

export interface RegisteredShortcut {
  readonly id: ShortcutActionId;
  readonly winLinuxLabel: string;
  readonly macLabel: string;
  readonly description: string;
  readonly allowInInput: boolean;
}

/**
 * Single source of truth for all keyboard shortcuts rendered in Settings and
 * bound by the global keydown dispatcher. Exactly 9 real listeners; zero fake shortcuts.
 */
export const REGISTERED_SHORTCUTS: readonly RegisteredShortcut[] = [
  {
    id: 'zoom.in',
    winLinuxLabel: 'Ctrl + Plus',
    macLabel: '⌘ + Plus',
    description: '放大界面（+10%，上限 150%）',
    allowInInput: true,
  },
  {
    id: 'zoom.out',
    winLinuxLabel: 'Ctrl + Minus',
    macLabel: '⌘ + Minus',
    description: '缩小界面（-10%，下限 70%）',
    allowInInput: true,
  },
  {
    id: 'zoom.reset',
    winLinuxLabel: 'Ctrl + 0',
    macLabel: '⌘ + 0',
    description: '重置缩放至 100%',
    allowInInput: true,
  },
  {
    id: 'overlay.escape',
    winLinuxLabel: 'Esc',
    macLabel: 'Esc',
    description: '关闭顶层浮层、弹窗或退出工作台全屏',
    allowInInput: true,
  },
  {
    id: 'search.focus',
    winLinuxLabel: 'Ctrl + F',
    macLabel: '⌘ + F',
    description: '聚焦当前对话历史搜索或资料搜索框',
    allowInInput: true,
  },
  {
    id: 'sidebar.toggle',
    winLinuxLabel: 'Ctrl + B',
    macLabel: '⌘ + B',
    description: '展开或收起左侧 Bot 侧边栏',
    allowInInput: false,
  },
  {
    id: 'settings.toggle',
    winLinuxLabel: 'Ctrl + ,',
    macLabel: '⌘ + ,',
    description: '打开或关闭设置弹窗',
    allowInInput: false,
  },
  {
    id: 'workbench.terminal',
    winLinuxLabel: 'Ctrl + `',
    macLabel: '⌘ + `',
    description: '展开右侧工作台并切到终端页签',
    allowInInput: false,
  },
  {
    id: 'shortcuts.help',
    winLinuxLabel: 'Ctrl + /',
    macLabel: '⌘ + /',
    description: '打开快捷键清单帮助弹层',
    allowInInput: false,
  },
  {
    id: 'voice.toggle',
    winLinuxLabel: 'Alt+A',
    macLabel: '⌥A',
    description: '开始或停止语音输入',
    allowInInput: true,
  },
] as const;

export type ShortcutHandlers = Partial<Record<ShortcutActionId, () => void>>;

function isEditableElement(target: EventTarget | null): boolean {
  if (!(target instanceof HTMLElement)) return false;
  const tag = target.tagName;
  if (tag === 'INPUT' || tag === 'TEXTAREA' || tag === 'SELECT') return true;
  if (target.isContentEditable) return true;
  return false;
}

export function matchShortcutAction(e: KeyboardEvent): ShortcutActionId | null {
  if (e.isComposing || e.keyCode === 229) return null;

  if (e.key === 'Escape' && !e.ctrlKey && !e.metaKey && !e.altKey) {
    return 'overlay.escape';
  }

  const mod = (e.ctrlKey || e.metaKey) && !e.altKey;
  if (!mod) return null;

  const key = e.key;
  if (key === '+' || key === '=' || e.code === 'Equal' || e.code === 'NumpadAdd') {
    return 'zoom.in';
  }
  if (key === '-' || key === '_' || e.code === 'Minus' || e.code === 'NumpadSubtract') {
    return 'zoom.out';
  }
  if (key === '0' || e.code === 'Digit0' || e.code === 'Numpad0') {
    return 'zoom.reset';
  }
  if (key.toLowerCase() === 'f') {
    return 'search.focus';
  }
  if (key.toLowerCase() === 'b') {
    return 'sidebar.toggle';
  }
  if (key === ',' || e.code === 'Comma') {
    return 'settings.toggle';
  }
  if (key === '`' || key === '~' || e.code === 'Backquote') {
    return 'workbench.terminal';
  }
  if (key === '/' || key === '?' || e.code === 'Slash') {
    return 'shortcuts.help';
  }
  return null;
}

export function installShortcutBus(handlers: ShortcutHandlers): () => void {
  const onKeyDown = (e: KeyboardEvent) => {
    const action = matchShortcutAction(e);
    if (!action) return;

    const spec = REGISTERED_SHORTCUTS.find((s) => s.id === action);
    if (!spec) return;

    if (isEditableElement(e.target) && !spec.allowInInput) {
      return;
    }

    const handler = handlers[action];
    if (!handler) return;

    e.preventDefault();
    handler();
  };

  window.addEventListener('keydown', onKeyDown);
  return () => {
    window.removeEventListener('keydown', onKeyDown);
  };
}
