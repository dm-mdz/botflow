import {
  readSidebarTreeExpand,
  writeSidebarTreeExpand,
  type SidebarTreeExpandSnapshot,
} from './prefs.svelte';
import type { TreeExpandSeedResult } from '../view/sidebar/sidebar-tree-expand';

function hasPersistedEntries(snap: SidebarTreeExpandSnapshot | null): boolean {
  if (!snap) return false;
  return (
    Object.keys(snap.proj).length > 0 ||
    Object.keys(snap.lead).length > 0 ||
    snap.archivedOpen
  );
}

class SidebarTreeStore {
  projExpandOverrides = $state<Record<number, boolean>>({});
  leadExpandOverrides = $state<Record<number, boolean>>({});
  archivedOpen = $state<boolean>(false);
  initialExpandSeeded = $state<boolean>(false);

  readonly loadedConvProjects = new Set<number>();
  readonly touchedProjects = new Set<number>();
  readonly touchedLeads = new Set<number>();

  constructor() {
    this.hydrateFromPrefs();
  }

  private hydrateFromPrefs(): void {
    const saved = readSidebarTreeExpand();
    if (saved) {
      this.projExpandOverrides = { ...saved.proj };
      this.leadExpandOverrides = { ...saved.lead };
      this.archivedOpen = saved.archivedOpen;
      this.initialExpandSeeded = hasPersistedEntries(saved);
    } else {
      this.projExpandOverrides = {};
      this.leadExpandOverrides = {};
      this.archivedOpen = false;
      this.initialExpandSeeded = false;
    }
  }

  private persist(): void {
    writeSidebarTreeExpand({
      v: 1,
      proj: { ...this.projExpandOverrides },
      lead: { ...this.leadExpandOverrides },
      archivedOpen: this.archivedOpen,
    });
  }

  setProjExpanded(projId: number, next: boolean): void {
    this.touchedProjects.add(projId);
    this.projExpandOverrides = { ...this.projExpandOverrides, [projId]: next };
    this.persist();
  }

  setLeadExpanded(leadId: number, next: boolean): void {
    this.touchedLeads.add(leadId);
    this.leadExpandOverrides = { ...this.leadExpandOverrides, [leadId]: next };
    this.persist();
  }

  setArchivedOpen(next: boolean): void {
    this.archivedOpen = next;
    this.persist();
  }

  applySeeded(res: TreeExpandSeedResult): void {
    if (res.projChanged) this.projExpandOverrides = res.nextProj;
    if (res.leadChanged) this.leadExpandOverrides = res.nextLead;
    if (res.seededActive !== this.initialExpandSeeded) {
      this.initialExpandSeeded = res.seededActive;
    }
    if (res.projChanged || res.leadChanged) {
      this.persist();
    }
  }

  pruneStaleIds(
    validProjIds: ReadonlySet<number>,
    validLeadIds?: ReadonlySet<number>,
  ): void {
    let changed = false;
    let nextProj = this.projExpandOverrides;
    if (validProjIds.size > 0) {
      for (const key of Object.keys(this.projExpandOverrides)) {
        const id = Number(key);
        if (!validProjIds.has(id)) {
          if (nextProj === this.projExpandOverrides) nextProj = { ...this.projExpandOverrides };
          delete nextProj[id];
          this.touchedProjects.delete(id);
          changed = true;
        }
      }
    }
    let nextLead = this.leadExpandOverrides;
    if (validLeadIds && validLeadIds.size > 0) {
      for (const key of Object.keys(this.leadExpandOverrides)) {
        const id = Number(key);
        if (!validLeadIds.has(id)) {
          if (nextLead === this.leadExpandOverrides) nextLead = { ...this.leadExpandOverrides };
          delete nextLead[id];
          this.touchedLeads.delete(id);
          changed = true;
        }
      }
    }
    if (changed) {
      this.projExpandOverrides = nextProj;
      this.leadExpandOverrides = nextLead;
      if (Object.keys(nextProj).length === 0 && Object.keys(nextLead).length === 0) {
        this.initialExpandSeeded = false;
      }
      this.persist();
    }
  }

  reloadFromPrefs(): void {
    this.loadedConvProjects.clear();
    this.touchedProjects.clear();
    this.touchedLeads.clear();
    this.hydrateFromPrefs();
  }

  reset(): void {
    this.loadedConvProjects.clear();
    this.touchedProjects.clear();
    this.touchedLeads.clear();
    this.projExpandOverrides = {};
    this.leadExpandOverrides = {};
    this.archivedOpen = false;
    this.initialExpandSeeded = false;
  }
}

export const sidebarTreeStore = new SidebarTreeStore();
