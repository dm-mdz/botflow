export type DeviceIconName = 'smartphone' | 'tablet' | 'hard-drive' | 'laptop' | 'server' | 'monitor';
export type OsBrandId = 'apple' | 'windows' | 'linux' | 'android' | 'harmonyos' | 'generic';

export interface DeviceIconInput {
  deviceId?: string | null; name?: string | null; deviceName?: string | null;
  hostname?: string | null; model?: string | null; osLabel?: string | null;
  os?: string | null; platform?: string | null; deviceType?: string | null;
  deviceFormFactor?: string | null; arch?: string | null; headless?: boolean;
}

const joinFields = (vals: readonly (string | null | undefined)[]): string =>
  vals.filter((v): v is string => typeof v === 'string' && v.trim().length > 0).join(' ').toLowerCase();

export function resolveDeviceIcon(node: DeviceIconInput | null | undefined): DeviceIconName {
  if (!node) return 'monitor';
  const formFactor = (node.deviceFormFactor ?? '').trim().toLowerCase();
  const primaryText = joinFields([node.hostname, node.deviceName, node.model, node.deviceType, node.name, node.deviceId]);
  const osText = joinFields([node.osLabel, node.os, node.platform]);
  const combined = `${primaryText} ${osText}`.trim();
  if (formFactor === 'tablet' || /\bipad\b|tablet|ipados/.test(combined)) return 'tablet';
  if (formFactor === 'phone' || /\biphone\b|\bphone\b|\bios\b|android|harmony/.test(combined)) return 'smartphone';
  if (/mac[\s_-]*mini|mac[\s_-]*studio|\bmini\b|\bstudio\b|\bnuc\b/.test(primaryText)) return 'hard-drive';
  if (/macbook|laptop|notebook/.test(primaryText)) return 'laptop';
  if (node.headless === true || /linux|server|ubuntu|debian|centos|fedora|alpine|rhel|rocky|archlinux/.test(combined)) return 'server';
  return 'monitor';
}

export function resolveDeviceOsBrand(node: DeviceIconInput | null | undefined): OsBrandId {
  if (!node) return 'generic';
  const text = joinFields([node.os, node.platform, node.osLabel, node.hostname, node.model, node.deviceName, node.name, node.deviceId]);
  if (!text) return 'generic';
  if (/harmony|ohos|openharmony|\bhbn-/i.test(text)) return 'harmonyos';
  if (/darwin|macos|mac\s*os|\bosx\b|\bios\b|ipados|\biphone\b|\bipad\b|macbook|mac[\s_-]*mini|mac[\s_-]*studio|\bimac\b/i.test(text)) return 'apple';
  if (/win32|win64|windows|\bwin1[01]\b|\bmsvc\b|\bmingw\b/i.test(text)) return 'windows';
  if (/android|\bvivo\b|xiaomi|pixel|originos/i.test(text)) return 'android';
  if (/linux|ubuntu|debian|centos|fedora|alpine|\barch\b|archlinux|\brhel\b|rocky/i.test(text)) return 'linux';
  return 'generic';
}
