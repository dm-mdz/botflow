export type DeviceIconName =
  | 'smartphone'
  | 'tablet'
  | 'hard-drive'
  | 'laptop'
  | 'server'
  | 'monitor';

export interface DeviceIconInput {
  deviceId?: string | null;
  name?: string | null;
  deviceName?: string | null;
  hostname?: string | null;
  model?: string | null;
  osLabel?: string | null;
  os?: string | null;
  platform?: string | null;
  deviceType?: string | null;
  deviceFormFactor?: string | null;
  arch?: string | null;
  headless?: boolean;
}

/**
 * Resolve physical form-factor Lucide icon name for a cluster/compute device node.
 * Checks raw hostname/deviceName/model ahead of generic localized display labels (e.g. "本机电脑").
 */
export function resolveDeviceIcon(node: DeviceIconInput | null | undefined): DeviceIconName {
  if (!node) return 'monitor';

  const formFactor = (node.deviceFormFactor ?? '').trim().toLowerCase();
  const primaryText = [
    node.hostname,
    node.deviceName,
    node.model,
    node.deviceType,
    node.name,
    node.deviceId,
  ]
    .filter((v): v is string => typeof v === 'string' && v.trim().length > 0)
    .join(' ')
    .toLowerCase();
  const osText = [node.osLabel, node.os, node.platform]
    .filter((v): v is string => typeof v === 'string' && v.trim().length > 0)
    .join(' ')
    .toLowerCase();
  const combined = `${primaryText} ${osText}`.trim();

  // 1. Tablet (iPad / Tablet)
  if (formFactor === 'tablet' || /\bipad\b|tablet|ipados/.test(combined)) {
    return 'tablet';
  }

  // 2. Smartphone (iPhone / Android / HarmonyOS phone — excluding tablet/iPad)
  if (
    formFactor === 'phone' ||
    /\biphone\b|\bphone\b|\bios\b|android|harmony/.test(combined)
  ) {
    return 'smartphone';
  }

  // 3. Compact desktop / Mini PC (Mac mini, Mac Studio, Intel NUC)
  if (/mac[\s_-]*mini|mac[\s_-]*studio|\bmini\b|\bstudio\b|\bnuc\b/.test(primaryText)) {
    return 'hard-drive';
  }

  // 4. Laptop (MacBook, Laptop, Notebook)
  if (/macbook|laptop|notebook/.test(primaryText)) {
    return 'laptop';
  }

  // 5. Rack / Linux server
  if (
    node.headless === true ||
    /linux|server|ubuntu|debian|centos|fedora|alpine|rhel|rocky|archlinux/.test(combined)
  ) {
    return 'server';
  }

  // 6. Desktop / iMac / Windows / default
  return 'monitor';
}
