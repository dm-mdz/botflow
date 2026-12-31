import { t } from '../../../lib/i18n/index.svelte';
import type { ProjectItem } from '../../../bindings/workspace.svelte';
import type { ContextMenuItem } from '../../../components/common';

export interface ProjectCtxCallbacks {
  closePopover: () => void;
  onEditProject?: ((proj: ProjectItem) => void) | undefined;
  onCopyProject?: ((proj: ProjectItem, mode: 'copy_team' | 'deep_copy') => void) | undefined;
  onShareStructure?: ((proj: ProjectItem) => void) | undefined;
  onImportStructure?: (() => void) | undefined;
  onArchive: (proj: ProjectItem) => void;
  onRestore: (proj: ProjectItem) => void;
  onDelete: (proj: ProjectItem) => void;
}

export function buildProjectCtxItems(
  proj: ProjectItem | null,
  cb: ProjectCtxCallbacks,
): ContextMenuItem[] {
  if (!proj) return [];
  if (proj.archived) {
    return [
      { id: 'restore', label: t('恢复项目'), icon: 'refresh', onClick: () => cb.onRestore(proj) },
      { id: 'div-arch', divider: true },
      {
        id: 'delete',
        label: t('删除项目'),
        icon: 'trash',
        danger: true,
        onClick: () => cb.onDelete(proj),
      },
    ];
  }
  return [
    ...(cb.onEditProject
      ? [
          {
            id: 'edit-proj',
            label: t('编辑项目'),
            icon: 'pencil' as const,
            onClick: () => {
              cb.closePopover();
              cb.onEditProject?.(proj);
            },
          },
        ]
      : []),
    {
      id: 'clone-struct',
      label: t('复制人员结构'),
      icon: 'copy',
      onClick: () => {
        cb.closePopover();
        cb.onCopyProject?.(proj, 'copy_team');
      },
    },
    {
      id: 'share-struct',
      label: t('分享人员结构'),
      icon: 'share',
      onClick: () => {
        cb.closePopover();
        cb.onShareStructure?.(proj);
      },
    },
    {
      id: 'import-struct',
      label: t('导入人员结构'),
      icon: 'download',
      onClick: () => {
        cb.closePopover();
        cb.onImportStructure?.();
      },
    },
    {
      id: 'deep-fork',
      label: t('深度复制（分叉）'),
      icon: 'layers',
      onClick: () => {
        cb.closePopover();
        cb.onCopyProject?.(proj, 'deep_copy');
      },
    },
    { id: 'div-proj', divider: true },
    { id: 'archive', label: t('归档项目'), icon: 'archive', onClick: () => cb.onArchive(proj) },
    {
      id: 'delete',
      label: t('删除项目'),
      icon: 'trash',
      danger: true,
      onClick: () => cb.onDelete(proj),
    },
  ];
}
