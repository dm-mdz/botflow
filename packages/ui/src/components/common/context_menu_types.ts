import type { IconName } from './icon_paths';

export interface ContextMenuItem {
  id: string;
  label?: string;
  icon?: IconName;
  divider?: boolean;
  danger?: boolean;
  disabled?: boolean;
  hint?: string;
  checked?: boolean;
  children?: readonly ContextMenuItem[];
  onClick?: () => void;
}
