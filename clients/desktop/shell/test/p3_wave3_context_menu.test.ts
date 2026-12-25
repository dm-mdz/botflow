import { EventEmitter } from 'node:events';
import { describe, expect, it, vi } from 'vitest';
import {
  attachNativeContextMenu,
  buildNativeContextMenuTemplate,
  type ElectronModuleLike,
} from '../common/electron-entry.js';
import type { BrowserWindowLike, MenuItemSpec } from '../common/index.js';

function makeContextWindow() {
  const wcEmitter = new EventEmitter();
  const winEmitter = new EventEmitter();
  const win: BrowserWindowLike = {
    webContents: Object.assign(
      {
        send: vi.fn(),
        setZoomFactor: vi.fn(),
        getZoomFactor: () => 1,
        getURL: () => 'http://127.0.0.1:41688',
        loadURL: vi.fn(),
        capturePage: vi.fn(),
        executeJavaScript: vi.fn(),
      },
      {
        on: (ev: string, fn: (...args: unknown[]) => void) => {
          wcEmitter.on(ev, fn);
        },
      },
    ),
    show: vi.fn(),
    hide: vi.fn(),
    focus: vi.fn(),
    restore: vi.fn(),
    minimize: vi.fn(),
    maximize: vi.fn(),
    unmaximize: vi.fn(),
    isMaximized: () => false,
    isMinimized: () => false,
    close: vi.fn(),
    destroy: vi.fn(),
    on: (ev, fn) => {
      winEmitter.on(ev, fn);
    },
  };
  return { win, wcEmitter };
}

describe('P3 Wave 3 Shell: Electron native copy/paste context-menu', () => {
  it('builds Chinese edit menu (cut/copy/paste/separator/selectAll) when isEditable is true', () => {
    const items = buildNativeContextMenuTemplate({
      isEditable: true,
      selectionText: '',
      editFlags: { canCut: false, canCopy: false, canPaste: true, canSelectAll: true },
    });
    expect(items).toEqual([
      { label: '剪切', role: 'cut', enabled: false },
      { label: '复制', role: 'copy', enabled: false },
      { label: '粘贴', role: 'paste', enabled: true },
      { type: 'separator' },
      { label: '全选', role: 'selectAll', enabled: true },
    ]);
  });

  it('builds Chinese copy-only menu when non-editable text is selected', () => {
    const items = buildNativeContextMenuTemplate({
      isEditable: false,
      selectionText: '  BotFlow 选中文本  ',
    });
    expect(items).toEqual([{ label: '复制', role: 'copy' }]);
  });

  it('returns empty template when non-editable and no trimmed selection exists', () => {
    expect(buildNativeContextMenuTemplate({ isEditable: false, selectionText: '   \n\t  ' })).toEqual([]);
    expect(buildNativeContextMenuTemplate({})).toEqual([]);
  });

  it('attaches webContents context-menu listener and pops up only when non-empty', () => {
    const { win, wcEmitter } = makeContextWindow();
    const popup = vi.fn();
    const builtTemplates: MenuItemSpec[][] = [];
    const menuApi: ElectronModuleLike['Menu'] = {
      buildFromTemplate: vi.fn((tpl: MenuItemSpec[]) => {
        builtTemplates.push(tpl);
        return { popup };
      }),
      setApplicationMenu: vi.fn(),
    };

    attachNativeContextMenu(win, menuApi);

    // 1. Blank area -> no popup
    wcEmitter.emit('context-menu', {}, { isEditable: false, selectionText: '   ' });
    expect(menuApi.buildFromTemplate).not.toHaveBeenCalled();
    expect(popup).not.toHaveBeenCalled();

    // 2. Selected text -> copy menu pops up on window
    wcEmitter.emit('context-menu', {}, { isEditable: false, selectionText: 'Hello BotFlow' });
    expect(builtTemplates).toHaveLength(1);
    expect(builtTemplates[0]).toEqual([{ label: '复制', role: 'copy' }]);
    expect(popup).toHaveBeenCalledTimes(1);
    expect(popup).toHaveBeenLastCalledWith({ window: win });

    // 3. Editable input -> full cut/copy/paste/separator/selectAll menu
    wcEmitter.emit('context-menu', {}, { isEditable: true, selectionText: 'abc' });
    expect(builtTemplates).toHaveLength(2);
    expect(builtTemplates[1]?.map((i) => i.role ?? i.type)).toEqual([
      'cut',
      'copy',
      'paste',
      'separator',
      'selectAll',
    ]);
    expect(popup).toHaveBeenCalledTimes(2);
  });
});
