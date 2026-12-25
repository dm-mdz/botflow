import type { MenuItemSpec } from '../../common/index.js';

export const FORBIDDEN_MAC_ZOOM_ROLES = new Set(['zoomin', 'zoomout', 'resetzoom']);
const roles = (...rs: string[]): MenuItemSpec[] => rs.map((r) => (r === '-' ? { type: 'separator' } : { role: r }));

export function buildMacMenuTemplate(appName = 'BotFlow'): MenuItemSpec[] {
  return [
    { label: appName, submenu: roles('about', '-', 'services', '-', 'hide', 'hideOthers', 'unhide', '-', 'quit') },
    { label: 'Edit', submenu: roles('undo', 'redo', '-', 'cut', 'copy', 'paste', 'pasteAndMatchStyle', 'delete', 'selectAll') },
    { label: 'View', submenu: roles('togglefullscreen') },
    { label: 'Window', submenu: roles('minimize', 'zoom', '-', 'front') },
  ];
}
export function findForbiddenMacZoomRoles(items: readonly MenuItemSpec[]): string[] {
  const hits: string[] = [];
  for (const item of items) {
    if (item.role && FORBIDDEN_MAC_ZOOM_ROLES.has(item.role.toLowerCase())) hits.push(item.role);
    if (item.submenu) hits.push(...findForbiddenMacZoomRoles(item.submenu));
  }
  return hits;
}
