import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import {
  buildAdvanceVaultLeaseReq,
  buildVaultGrantDecisionWithLeaseReq,
  evaluateVaultLeaseStatus,
  findActiveVaultLease,
  formatVaultLeaseRemaining,
  normalizeVaultGrantCardPayload,
  normalizeVaultLeaseList,
  normalizeVaultLeaseRecord,
  VAULT_LEASE_TTL_MS,
  VAULT_LEASE_TTL_SEC,
} from '@botflow/core/state/vault';
import { deriveVaultGrantCardVm } from '@botflow/core/viewmodels';
import { rpcClient } from '../rpc/client';
import { remoteDeskStore } from '../bindings/remote_desk.svelte';
import { vaultStore } from '../bindings/vault.svelte';

describe('T4-R2-S1 Vault S1226-200321 Role-Agnostic 30-Min (1800s) Lease Core & Bindings', () => {
  const BASE_NOW = 1_798_344_000_000;

  beforeEach(() => {
    vaultStore.reset();
    vi.restoreAllMocks();
  });

  afterEach(() => {
    vaultStore.reset();
    vi.restoreAllMocks();
  });

  it('enforces exact 30-minute (1800s) lease boundary: active at 1799s, expired & needsReapproval at 1800s', () => {
    expect(VAULT_LEASE_TTL_SEC).toBe(1800);
    expect(VAULT_LEASE_TTL_MS).toBe(1_800_000);

    const lease = normalizeVaultLeaseRecord(
      {
        grant_id: 'g-30m-1',
        ref_id: 'ref-github-pat',
        scope_pattern: 'https://github.com',
        usage_kind: 'browser_autofill',
        bot_id: 93686,
        granted_at_ms: BASE_NOW,
        ttl_sec: 1800,
        origin: 'advance',
      },
      BASE_NOW,
    )!;

    expect(lease.roleAgnostic).toBe(true);
    expect(lease.ttlSec).toBe(1800);
    expect(lease.expiresAtMs).toBe(BASE_NOW + 1_800_000);
    expect(lease.origin).toBe('advance');

    const at1799s = evaluateVaultLeaseStatus(lease, BASE_NOW + 1_799_000);
    expect(at1799s.active).toBe(true);
    expect(at1799s.status).toBe('active');
    expect(at1799s.remainingSec).toBe(1);
    expect(at1799s.needsReapproval).toBe(false);

    const at1800s = evaluateVaultLeaseStatus(lease, BASE_NOW + 1_800_000);
    expect(at1800s.active).toBe(false);
    expect(at1800s.status).toBe('expired');
    expect(at1800s.remainingSec).toBe(0);
    expect(at1800s.needsReapproval).toBe(true);

    expect(formatVaultLeaseRemaining(1799, false)).toBe('29分59秒');
    expect(formatVaultLeaseRemaining(1799, true)).toBe('29m 59s');
    expect(formatVaultLeaseRemaining(0, false)).toBe('已过期');
    expect(formatVaultLeaseRemaining(0, true)).toBe('Expired');
  });

  it('matches active leases role-agnostically across bots and stays compatible with both fb942e77 & #41874 payloads', () => {
    // Legacy fb942e77 payload (no expires_at_ms / ttl_sec) defaults to 30m from created_ms
    const legacyRows = normalizeVaultLeaseList(
      {
        grants: [
          {
            grant_id: 'legacy-g1',
            bot_id: 101,
            ref_id: 'ref-prod-ssh',
            scope_pattern: 'ssh://prod',
            usage_kind: 'term_secret',
            created_ms: BASE_NOW,
          },
        ],
      },
      BASE_NOW,
    );
    expect(legacyRows).toHaveLength(1);
    expect(legacyRows[0]?.expiresAtMs).toBe(BASE_NOW + VAULT_LEASE_TTL_MS);

    // #41874 explicit 4620 lease payload (wildcard usage_kind='*' & scope_pattern='*')
    const modernRows = normalizeVaultLeaseList(
      {
        ok: true,
        role_agnostic: true,
        default_lease_ttl_sec: 1800,
        grants: [
          {
            grant_id: 'mod-g2',
            bot_id: 202,
            ref_id: 'ref-prod-ssh',
            scope_pattern: '*',
            usage_kind: '*',
            mode: 'lease',
            created_ms: BASE_NOW + 60_000,
            expires_ms: BASE_NOW + 60_000 + VAULT_LEASE_TTL_MS,
            remaining_ms: VAULT_LEASE_TTL_MS,
            expired: false,
            revoked_ms: 0,
          },
        ],
      },
      BASE_NOW + 60_000,
    );

    // Role-agnostic lookup finds latest active lease (wildcard '*' matches term_secret)
    const active = findActiveVaultLease(
      [...legacyRows, ...modernRows],
      { refId: 'ref-prod-ssh', usageKind: 'term_secret' },
      BASE_NOW + 120_000,
    );
    expect(active?.grantId).toBe('mod-g2');
    expect(active?.roleAgnostic).toBe(true);
    expect(active?.mode).toBe('lease');
  });

  it('builds exact BE #41874 wire payloads for 4609/4610/4620/4621/4622 & updates VaultStore + RemoteDeskStore', async () => {
    const req4621 = buildAdvanceVaultLeaseReq({
      refId: 'ref-aws-key',
      scope: 'https://console.aws.amazon.com',
      usageKind: 'vault_run',
    });
    expect(req4621).toEqual({
      ref_id: 'ref-aws-key',
      scope_pattern: 'https://console.aws.amazon.com',
      usage_kind: 'vault_run',
      mode: 'lease',
      ttl_sec: 1800,
    });

    const req4621Default = buildAdvanceVaultLeaseReq({ refId: 'ref-any' });
    expect(req4621Default).toEqual({
      ref_id: 'ref-any',
      usage_kind: '*',
      scope_pattern: '*',
      mode: 'lease',
      ttl_sec: 1800,
    });

    const req4610 = buildVaultGrantDecisionWithLeaseReq({ todoId: 'todo-99', approve: true });
    expect(req4610).toEqual({
      todo_id: 'todo-99',
      action: 'allow_30m',
    });
    const req4610Deny = buildVaultGrantDecisionWithLeaseReq({ todoId: 'todo-99', approve: false });
    expect(req4610Deny).toEqual({
      todo_id: 'todo-99',
      action: 'deny',
    });

    const parsedCard = normalizeVaultGrantCardPayload(
      {
        todo_id: 'todo-99',
        kind: 'vault_grant_card',
        proj_id: 43430,
        bot_id: 7,
        bot_name: 'Worker',
        ref_id: 'ref-aws-key',
        scope: 'https://console.aws.amazon.com',
        owner_device_id: 'dev-owner-1',
        target_device_id: 'dev-target-1',
        usage_kind: '*',
        target_origin_or_cmd: 'aws sts get-caller-identity',
        pre_request: true,
        reason: 'Deploy check',
        lease_ttl_sec: 1800,
        actions: ['allow_30m', 'allow_once', 'deny'],
        expires_ms: BASE_NOW + 60_000,
      },
      BASE_NOW,
    )!;
    expect(parsedCard.pre_request).toBe(true);
    expect(parsedCard.reason).toBe('Deploy check');
    expect(parsedCard.lease_ttl_sec).toBe(1800);
    expect(parsedCard.usage_kind).toBe('*');
    expect(parsedCard.actions).toEqual(['allow_30m', 'allow_once', 'deny']);

    const callSpy = vi.spyOn(rpcClient, 'call').mockImplementation(async (method) => {
      if (method === 'sec.vault.grant.set') {
        return {
          ok: true,
          grant_id: 'lease-adv-1',
          mode: 'lease',
          expires_ms: BASE_NOW + VAULT_LEASE_TTL_MS,
          lease_ttl_sec: 1800,
        };
      }
      if (method === 'sec.vault.grant.list') {
        return {
          ok: true,
          role_agnostic: true,
          default_lease_ttl_sec: 1800,
          grants: [
            {
              grant_id: 'lease-adv-1',
              ref_id: 'ref-aws-key',
              bot_id: 7,
              scope_pattern: 'https://console.aws.amazon.com',
              usage_kind: 'vault_run',
              mode: 'lease',
              created_ms: BASE_NOW,
              expires_ms: BASE_NOW + VAULT_LEASE_TTL_MS,
              remaining_ms: VAULT_LEASE_TTL_MS,
              expired: false,
              revoked_ms: 0,
            },
          ],
        };
      }
      return { ok: true };
    });

    const created = await vaultStore.requestAdvanceLease(
      { refId: 'ref-aws-key', scope: 'https://console.aws.amazon.com', usageKind: 'vault_run' },
      BASE_NOW,
    );
    expect(created.grantId).toBe('lease-adv-1');
    expect(vaultStore.hasActiveLease('ref-aws-key', 'vault_run', BASE_NOW + 1000)).toBe(true);
    expect(vaultStore.getLeaseSummary('ref-aws-key', 'vault_run', BASE_NOW + VAULT_LEASE_TTL_MS).needsReapproval).toBe(true);

    await vaultStore.answerLeaseApprovalTodo('todo-99', true);
    expect(callSpy).toHaveBeenCalledWith('sec.todo.answer', { todo_id: 'todo-99', action: 'allow_30m' });

    const remoteLease = await remoteDeskStore.grantVaultLease30m({ refId: 'ref-aws-key', botId: 7 });
    expect(remoteLease).toMatchObject({ ok: true, grantId: 'lease-adv-1', mode: 'lease', leaseTtlSec: 1800 });
    const mobileGrants = await remoteDeskStore.refreshMobileVaultGrants();
    expect(mobileGrants[0]).toMatchObject({
      grant_id: 'lease-adv-1',
      mode: 'lease',
      expires_ms: BASE_NOW + VAULT_LEASE_TTL_MS,
      remaining_ms: VAULT_LEASE_TTL_MS,
      expired: false,
    });

    await vaultStore.revokeLease('lease-adv-1');
    expect(callSpy).toHaveBeenCalledWith('sec.vault.grant.revoke', expect.objectContaining({ grant_id: 'lease-adv-1' }));
    expect(vaultStore.hasActiveLease('ref-aws-key', 'vault_run', BASE_NOW + 1000)).toBe(false);

    const cardVm = deriveVaultGrantCardVm(parsedCard, BASE_NOW, false);
    expect(cardVm.leaseTtlSec).toBe(1800);
    expect(cardVm.roleAgnostic).toBe(true);
    expect(cardVm.preRequest).toBe(true);
    expect(cardVm.reason).toBe('Deploy check');
    expect(cardVm.leaseBadgeZh).toContain('30 分钟');
  });
});
