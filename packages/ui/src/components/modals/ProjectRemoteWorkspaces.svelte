<script lang="ts">
  import { untrack } from 'svelte';
  import { t } from '../../lib/i18n/index.svelte';
import { callWorkspaceRpc } from '../../bindings/actions/workspace_rpc_actions';
  import { clusterStore } from '../../bindings/cluster.svelte';
  import type { ProjectItem } from '../../bindings/workspace.svelte';

  interface WorkspaceRpcReply {
    ok?: boolean;
    device_id?: string;
    os_kind?: string;
    proj_uid?: string;
    local_work_dir?: string;
    exists?: boolean;
    path_exists?: boolean;
  }

  interface RemoteWsEntry {
    path: string;
    loaded: boolean;
    exists: boolean;
    saving: boolean;
    msg: string | null;
    isError: boolean;
  }

  interface Props {
    open: boolean;
    project: ProjectItem | null;
  }

  let { open, project }: Props = $props();
  let remoteWsMap = $state<Record<string, RemoteWsEntry>>({});

  const remoteNodes = $derived(
    clusterStore.getDesktopComputeNodes().filter((n) => n.online && !n.isLocal),
  );

  function resolveProjectUid(proj: ProjectItem | null): string {
    if (!proj) return '';
    if (proj.projUid && proj.projUid.trim().length > 0) return proj.projUid.trim();
    const localId = clusterStore.status.localDeviceId || 'dev_local';
    return `${localId}:proj:${proj.id}`;
  }

  $effect(() => {
    const isOpen = open;
    const curProject = project;
    const nodes = remoteNodes;
    if (!isOpen || !curProject) {
      untrack(() => {
        remoteWsMap = {};
      });
      return;
    }
    const projUid = resolveProjectUid(curProject);
    if (!projUid || nodes.length === 0) {
      untrack(() => {
        remoteWsMap = {};
      });
      return;
    }
    const initMap: Record<string, RemoteWsEntry> = {};
    for (const n of nodes) {
      initMap[n.deviceId] = {
        path: '',
        loaded: false,
        exists: false,
        saving: false,
        msg: null,
        isError: false,
      };
    }
    untrack(() => {
      remoteWsMap = initMap;
    });
    for (const n of nodes) {
      void callWorkspaceRpc<WorkspaceRpcReply>('dev.workspace.get', {
          device_id: n.deviceId,
          proj_uid: projUid,
        })
        .then((res) => {
          remoteWsMap = {
            ...remoteWsMap,
            [n.deviceId]: {
              path: res?.local_work_dir ?? '',
              loaded: true,
              exists: Boolean(res?.exists ?? res?.path_exists),
              saving: false,
              msg: null,
              isError: false,
            },
          };
        })
        .catch(() => {
          remoteWsMap = {
            ...remoteWsMap,
            [n.deviceId]: {
              ...(remoteWsMap[n.deviceId] ?? { path: '', exists: false, saving: false }),
              loaded: true,
              msg: '读取远端路径失败',
              isError: true,
            },
          };
        });
    }
  });

  async function saveRemoteWorkspace(nodeId: string): Promise<void> {
    if (!project) return;
    const projUid = resolveProjectUid(project);
    const cur = remoteWsMap[nodeId];
    if (!projUid || !cur || cur.saving) return;
    remoteWsMap = {
      ...remoteWsMap,
      [nodeId]: { ...cur, saving: true, msg: null, isError: false },
    };
    try {
      const res = await callWorkspaceRpc<WorkspaceRpcReply>('dev.workspace.set', {
        device_id: nodeId,
        proj_uid: projUid,
        local_work_dir: cur.path.trim(),
      });
      const savedPath = res?.local_work_dir ?? cur.path.trim();
      const exists = Boolean(res?.exists ?? res?.path_exists);
      remoteWsMap = {
        ...remoteWsMap,
        [nodeId]: {
          path: savedPath,
          loaded: true,
          exists,
          saving: false,
          msg: !savedPath ? '已清除' : exists ? '已保存并验证存在' : '已保存（目录尚未在远端存在）',
          isError: Boolean(savedPath && !exists),
        },
      };
    } catch (err) {
      remoteWsMap = {
        ...remoteWsMap,
        [nodeId]: {
          ...cur,
          saving: false,
          msg: err instanceof Error ? err.message : '保存远端路径失败',
          isError: true,
        },
      };
    }
  }

  export async function saveAllLoaded(): Promise<void> {
    if (!project) return;
    const projUid = resolveProjectUid(project);
    if (!projUid || remoteNodes.length === 0) return;
    for (const n of remoteNodes) {
      const entry = remoteWsMap[n.deviceId];
      if (entry && entry.loaded) {
        await callWorkspaceRpc('dev.workspace.set', {
            device_id: n.deviceId,
            proj_uid: projUid,
            local_work_dir: entry.path.trim(),
          })
          .catch(() => undefined);
      }
    }
  }
</script>

{#if project && remoteNodes.length > 0}
  <div class="bf-mf-field" data-testid="proj-remote-workspaces">
    <span>其他在线电脑的本机目录（供该电脑上的 Bot 执行）</span>
    {#each remoteNodes as node (node.deviceId)}
      {@const entry = remoteWsMap[node.deviceId]}
      {@const osLabel = node.osLabel || 'remote'}
      <div class="bf-mf-row" data-testid="proj-remote-ws-{node.deviceId}">
        <span class="bf-mf-node-tag">{node.name} ({osLabel})</span>
        <input
          type="text"
          class="bf-mf-in bf-mf-grow"
          data-testid="proj-remote-ws-input-{node.deviceId}"
          placeholder="输入该电脑上的项目工作目录路径"
          value={entry?.path ?? ''}
          disabled={!entry?.loaded || entry?.saving}
          oninput={(ev) => {
            const val = (ev.currentTarget as HTMLInputElement).value;
            remoteWsMap = {
              ...remoteWsMap,
              [node.deviceId]: {
                ...(remoteWsMap[node.deviceId] ?? {
                  loaded: true,
                  exists: false,
                  saving: false,
                  msg: null,
                  isError: false,
                }),
                path: val,
              },
            };
          }}
        />
        <button
          type="button"
          class="bf-mf-sec"
          data-testid="proj-remote-ws-save-{node.deviceId}"
          disabled={!entry?.loaded || entry?.saving}
          onclick={() => void saveRemoteWorkspace(node.deviceId)}
        >
          {entry?.saving ? '保存中…' : '保存'}
        </button>
      </div>
      {#if entry?.msg}
        <span
          class={entry.isError ? 'bf-mf-err' : 'bf-mf-hint'}
          data-testid="proj-remote-ws-msg-{node.deviceId}"
        >
          {entry.msg}
        </span>
      {:else if entry?.loaded && entry.path.trim()}
        <span
          class={entry.exists ? 'bf-mf-hint' : 'bf-mf-err'}
          data-testid="proj-remote-ws-status-{node.deviceId}"
        >
          {entry.exists ? t('路径有效') : t('路径不存在')}
        </span>
      {/if}
    {/each}
  </div>
{/if}
