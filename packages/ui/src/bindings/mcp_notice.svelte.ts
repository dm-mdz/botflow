class McpNoticeStore {
  dirty = $state(false);

  markDirty(): void {
    this.dirty = true;
  }

  dismiss(): void {
    this.dirty = false;
  }
}

export const mcpNoticeStore = new McpNoticeStore();
