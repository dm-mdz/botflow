/**
 * Pure L3-contract tree expand seed result shared between sidebar tree bindings and wide shell.
 */

export interface TreeExpandSeedResult {
  projChanged: boolean;
  leadChanged: boolean;
  nextProj: Record<number, boolean>;
  nextLead: Record<number, boolean>;
  seededActive: boolean;
}
