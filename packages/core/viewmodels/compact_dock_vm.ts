export type PhoneTabId = 'bots' | 'approvals' | 'home' | 'library' | 'devices';

export const PHONE_DOCK_LONG_PRESS_MS = 320 as const;

export interface PhoneDockTabItem {
  readonly id: PhoneTabId;
  readonly icon: string;
  readonly labelZh: string;
  readonly labelEn: string;
  readonly isCenter: boolean;
  readonly badgeCount: number;
}

export interface PhoneDockVm {
  readonly visible: boolean;
  readonly activeTab: PhoneTabId;
  readonly items: readonly PhoneDockTabItem[];
}

/**
 * Pure FE-L2 VM for the 2+1+2 solid opaque PhoneBottomDock (S3 §2.2).
 * Hides automatically when keyboardHeight > 0 to eliminate double-bottom whitespace.
 */
export function derivePhoneDockVm(input: {
  readonly activeTab: PhoneTabId;
  readonly pendingApprovals: number;
  readonly busyBots: number;
  readonly keyboardHeight: number;
}): PhoneDockVm {
  const approvals = Math.max(0, Math.floor(input.pendingApprovals));
  const busy = Math.max(0, Math.floor(input.busyBots));
  return {
    visible: input.keyboardHeight <= 0,
    activeTab: input.activeTab,
    items: [
      { id: 'bots', icon: 'bot', labelZh: '机器人', labelEn: 'Bots', isCenter: false, badgeCount: busy },
      { id: 'approvals', icon: 'shield', labelZh: '待办', labelEn: 'Approvals', isCenter: false, badgeCount: approvals },
      { id: 'home', icon: 'sparkles', labelZh: '总控', labelEn: 'Home', isCenter: true, badgeCount: 0 },
      { id: 'library', icon: 'folder', labelZh: '文件', labelEn: 'Files', isCenter: false, badgeCount: 0 },
      { id: 'devices', icon: 'monitor', labelZh: '设备', labelEn: 'Devices', isCenter: false, badgeCount: 0 },
    ],
  };
}
