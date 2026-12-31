export function clearOnDestroy(node: HTMLInputElement) {
  return {
    destroy(): void {
      node.value = '';
    },
  };
}
