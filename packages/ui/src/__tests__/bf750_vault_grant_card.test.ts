import { fireEvent, render, waitFor } from '@testing-library/svelte';
import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  buildVaultGrantAnswerPayload,
  normalizeVaultGrantCardPayload,
  reduceVaultGrantCards,
  VAULT_APPROVAL_TIMEOUT_MS,
  type VaultGrantCardPayload,
} from '@botflow/core/state/vault';
import { rpcClient } from '../rpc/client';
import type { NativeHttpRequest } from '../rpc/host_bridge_types';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { todosStore } from '../bindings/todos.svelte';
import { workspaceStore } from '../bindings/workspace.svelte';
import VaultAutofillApprovalCard from '../components/common/VaultAutofillApprovalCard.svelte';
import { ApprovalsCenterPane } from '../components/workbench';

describe('BF-750 Vault Grant Card (4610 /action), remoteDeskStore 4620/4622/4617 & ApprovalsCenterPane(portrait)', () => {
  afterEach(() => {
    todosStore.resetForHostSwitch();
    remoteDeskStore.reset();
    delete (window as unknown as { bfHost?: unknown }).bfHost;
    vi.restoreAllMocks();
  });

  const makeCard = (overrides?: Partial<VaultGrantCardPayload>): VaultGrantCardPayload => ({
    todo_id: 'td_vault_01',
    kind: 'vault_grant_card',
    proj_id: 43430,
    bot_id: 93688,
    bot_name: '核心C研发-4',
    ref_id: 'asc_p8_prod',
    scope: 'appstoreconnect.apple.com',
    owner_device_id: 'mrzdeMac-Mini',
    target_device_id: 'powerpc-linux',
    usage_kind: 'vault_run',
    target_origin_or_cmd: 'xcrun altool',
    actions: ['allow_once', 'allow_bot', 'deny'],
    expires_ms: Date.now() + VAULT_APPROVAL_TIMEOUT_MS,
    ...overrides,
  });

  it('builds canonical 4610 payload with /todo_id + /action (ZERO answer key) and handles CAS dismissal', () => {
    expect(VAULT_APPROVAL_TIMEOUT_MS).toBe(120_000);
    const body = buildVaultGrantAnswerPayload('td_9f8a', 'allow_bot');
    expect(body).toEqual({ todo_id: 'td_9f8a', action: 'allow_bot' });
    expect('answer' in body).toBe(false);

    const normalized = normalizeVaultGrantCardPayload({
      todo_id: 'td_9f8a',
      kind: 'vault_grant_card',
      proj_id: 43430,
      bot_id: 93688,
      bot_name: '核心C研发-4',
      ref_id: 'asc_p8_prod',
      scope: 'appstoreconnect.apple.com',
      owner_device_id: 'mrzdeMac-Mini',
      target_device_id: 'mrzdeMac-Mini',
      usage_kind: 'vault_run',
      target_origin_or_cmd: 'xcrun altool',
      actions: ['allow_once', 'allow_bot', 'deny'],
      expires_ms: 1798192000000,
    });
    expect(normalized?.usage_kind).toBe('vault_run');

    const upserted = reduceVaultGrantCards([], { type: 'upsert', card: normalized! });
    expect(upserted).toHaveLength(1);
    const dismissed = reduceVaultGrantCards(upserted, { type: 'cas_settled', todoId: 'td_9f8a' });
    expect(dismissed).toHaveLength(0);
  });

  it('VaultAutofillApprovalCard submits 4610 /action allow_once (30m lease) & deny, omits permanent allow_bot per S1226-200321, and disables on 120s expiry', async () => {
    const callSpy = vi.spyOn(rpcClient, 'call').mockResolvedValue({ ok: true });
    const card = makeCard();
    const view = render(VaultAutofillApprovalCard, { card });
    expect(view.getByTestId('vault-grant-cross-device')).toBeTruthy();
    expect(view.queryByTestId('vault-grant-allow-bot')).toBeNull();
    expect(view.getByTestId('vault-grant-lease-note').textContent).toContain('30 分钟');
    expect(view.getByTestId('vault-grant-allow-once').textContent).toContain('30 分钟');

    await fireEvent.click(view.getByTestId('vault-grant-allow-once'));
    await waitFor(() => {
      expect(callSpy).toHaveBeenCalledWith('sec.todo.answer', {
        todo_id: 'td_vault_01',
        action: 'allow_once',
      });
    });
    view.unmount();

    const expiredCard = makeCard({ todo_id: 'td_exp', expires_ms: Date.now() - 1000 });
    const expView = render(VaultAutofillApprovalCard, { card: expiredCard });
    expect((expView.getByTestId('vault-grant-allow-once') as HTMLButtonElement).disabled).toBe(true);
    expect((expView.getByTestId('vault-grant-deny') as HTMLButtonElement).disabled).toBe(true);
  });

  it('remoteDeskStore loads mobile vault grants via 4620 and revokes via 4622/4617', async () => {
    const rpcCalls: Array<{ method: string; linkId: number; params: Record<string, unknown> }> = [];
    (window as unknown as { bfHost: unknown }).bfHost = {
      nativeHttpRequest: async (req: NativeHttpRequest) => {
        const rawBytes = Uint8Array.from(atob(req.bodyBase64 ?? ''), (c) => c.charCodeAt(0));
        const body = JSON.parse(new TextDecoder().decode(rawBytes)) as {
          method: string;
          linkId: number;
          params: Record<string, unknown>;
        };
        rpcCalls.push(body);
        if (body.linkId === 4620) {
          return {
            ok: true,
            status: 200,
            bodyText: JSON.stringify({
              ok: true,
              result: {
                ok: true,
                grants: [
                  {
                    grant_id: 'vg_1',
                    ref_id: 'asc_p8',
                    bot_id: 2,
                    caller_device_id: 'iphone-13',
                    target_device_id: 'mrzdeMac-Mini',
                    usage_kind: 'browser_autofill',
                    scope_pattern: 'https://demo.botflow.local/*',
                    mode: 'always',
                    expires_ms: 1798192000000,
                    created_ms: 1798100000000,
                    revoked_ms: 0,
                  },
                  {
                    grant_id: 'vg_99',
                    ref_id: 'k_orphan',
                    bot_id: 99,
                    usage_kind: 'vault_run',
                    scope_pattern: 'git.internal',
                    mode: 'always',
                  },
                  {
                    grant_id: 'sg_2',
                    ref_id: 'ssh_k',
                    bot_id: 1,
                    usage_kind: 'term_secret',
                    scope_pattern: 'git',
                    mode: 'always',
                    kind: 'sec_grant',
                  },
                ],
              },
            }),
          };
        }
        return { ok: true, status: 200, bodyText: JSON.stringify({ ok: true, result: { ok: true } }) };
      },
    };

    workspaceStore.bots = [
      { id: 1, projId: 43430, name: 'BotA', vaultFillTerm: true, vaultFillBrowser: false } as (typeof workspaceStore.bots)[number],
      { id: 2, projId: 43430, name: 'BotB', vaultFillTerm: false, vaultFillBrowser: false } as (typeof workspaceStore.bots)[number],
    ];

    const grants = await remoteDeskStore.refreshMobileVaultGrants();
    expect(grants).toHaveLength(3);
    const vg1 = grants.find((g) => g.grant_id === 'vg_1');
    const vg99 = grants.find((g) => g.grant_id === 'vg_99');
    const sg2 = grants.find((g) => g.grant_id === 'sg_2');
    expect(vg1?.bot_name).toBe('BotB');
    expect(vg1?.ref_id).toBe('asc_p8');
    expect(vg99?.ref_id).toBe('k_orphan');
    expect(sg2?.bot_name).toBe('BotA');

    await remoteDeskStore.revokeMobileVaultGrant(vg1!);
    await remoteDeskStore.revokeMobileVaultGrant(sg2!);

    expect(rpcCalls.some((c) => c.linkId === 4620 && c.method === 'sec.vault.grant.list')).toBe(true);
    expect(
      rpcCalls.some(
        (c) =>
          c.linkId === 4622 &&
          c.method === 'sec.vault.grant.revoke' &&
          c.params.grant_id === 'vg_1' &&
          c.params.bot_id === 2 &&
          c.params.ref_id === 'asc_p8',
      ),
    ).toBe(true);
    expect(rpcCalls.some((c) => c.linkId === 4617 && c.method === 'sec.grant.revoke')).toBe(true);
    expect(remoteDeskStore.mobileGrants.map((g) => g.grant_id)).toEqual(['vg_99']);
  });

  it('ApprovalsCenterPane(portraitMode=true) surfaces vault_grant_card and takeover todos (kind=takeover & browser_takeover)', async () => {
    todosStore.ingestTodoPush(makeCard() as unknown as Record<string, unknown>);
    todosStore.ingestTodoPush({
      todo_id: 'td_tk_1',
      proj_id: 43430,
      kind: 'takeover',
      title: '登录验证码接管',
      detail: '请在手机上完成验证码',
    });
    const onOpenTakeover = vi.fn();
    const view = render(ApprovalsCenterPane, { portraitMode: true, projId: 43430, onOpenTakeover });
    expect(view.getByTestId('vault-grant-card-td_vault_01')).toBeTruthy();
    const tkRow = view.getByTestId('approvals-pending-item-td_tk_1');
    const tkBtn = tkRow.querySelector('button');
    expect(tkBtn).toBeTruthy();
    await fireEvent.click(tkBtn!);
    expect(onOpenTakeover).toHaveBeenCalledTimes(1);
  });
});
