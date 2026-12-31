/**
 * Workbench domain barrel exports: files, tasks, tools, vault, and right-side workbench panes.
 */
export { default as AfarRemoteHost } from './workbench/AfarRemoteHost.svelte';
export { default as ApprovalsCenterPane } from './tasks/ApprovalsCenterPane.svelte';
export { default as BotDynamicTab } from './workbench/BotDynamicTab.svelte';
export { default as BrowserTab } from './workbench/BrowserTab.svelte';
export { default as DeviceRemoteDeskPopover } from './workbench/DeviceRemoteDeskPopover.svelte';
export { default as DeviceSquareCard } from './workbench/DeviceSquareCard.svelte';
export { default as FilesPane } from './files/FilesPane.svelte';
export { default as MediaPreviewTab } from './workbench/MediaPreviewTab.svelte';
export { default as SchedulesTab } from './tasks/SchedulesTab.svelte';
export { default as TakeoverSurface } from './workbench/TakeoverSurface.svelte';
export { default as TaskModal } from './tasks/TaskModal.svelte';
export { default as TasksPane } from './tasks/TasksPane.svelte';
export { default as TerminalTab } from './workbench/TerminalTab.svelte';
export { default as ToolsPluginsPane } from './tools/ToolsPluginsPane.svelte';
export { default as WorkbenchPane } from './workbench/WorkbenchPane.svelte';
export * from './workbench/browser_cdp_sync.svelte';
export * from './files/file_attach_helpers';
export * from './files/files_thumb_queue';
export * from './workbench/bot_devices_helpers';
export * from './workbench/device_remote_desk_helpers';
export * from './workbench/term_errors';
