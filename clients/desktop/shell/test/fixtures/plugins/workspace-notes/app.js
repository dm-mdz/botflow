(function initWorkspaceNotes() {
  'use strict';

  const projMetaEl = document.getElementById('wn-proj-meta');
  const projNameEl = document.getElementById('wn-proj-name');
  const projPathEl = document.getElementById('wn-proj-path');
  const statusEl = document.getElementById('wn-status');
  const editorEl = document.getElementById('wn-editor');
  const footEl = document.getElementById('wn-foot');
  const copyBtn = document.getElementById('wn-copy-btn');
  const clearBtn = document.getElementById('wn-clear-btn');

  const notesByProject = new Map();
  let currentKey = 'default';

  const params = new URLSearchParams(window.location.search);
  const initialTheme = params.get('theme') === 'light' ? 'light' : 'dark';
  document.body.setAttribute('data-theme', initialTheme);

  function setFooter(msg) {
    if (footEl) footEl.textContent = msg;
  }

  function applyProjectContext(ctx) {
    const theme = ctx.theme === 'light' ? 'light' : 'dark';
    document.body.setAttribute('data-theme', theme);
    const nextKey = ctx.projId ? `proj:${ctx.projId}` : 'default';
    if (editorEl && currentKey !== nextKey) {
      notesByProject.set(currentKey, editorEl.value);
      currentKey = nextKey;
      editorEl.value = notesByProject.get(currentKey) || '';
    }
    if (projNameEl) projNameEl.textContent = ctx.projName || (ctx.projId ? `项目 #${ctx.projId}` : '未选择');
    if (projPathEl) projPathEl.textContent = ctx.projPath || '—';
    if (projMetaEl) {
      projMetaEl.textContent = ctx.projId
        ? `已同步上下文（项目 #${ctx.projId} · ${ctx.locale || 'zh-CN'}）`
        : '已连接宿主，当前未绑定具体项目';
    }
    if (statusEl) statusEl.textContent = '上下文已同步';
  }

  if (editorEl) {
    editorEl.addEventListener('input', function () {
      notesByProject.set(currentKey, editorEl.value);
      setFooter(`已更新（${editorEl.value.length} 字符）`);
    });
  }

  if (copyBtn && editorEl) {
    copyBtn.addEventListener('click', function () {
      const text = editorEl.value;
      if (!text) {
        setFooter('暂无可复制内容');
        return;
      }
      if (navigator.clipboard && typeof navigator.clipboard.writeText === 'function') {
        navigator.clipboard.writeText(text).then(
          function () {
            setFooter('已复制到剪贴板');
          },
          function () {
            setFooter('剪贴板不可用，请手动复制');
          },
        );
      } else {
        setFooter('当前环境不支持自动复制');
      }
    });
  }

  if (clearBtn && editorEl) {
    clearBtn.addEventListener('click', function () {
      editorEl.value = '';
      notesByProject.delete(currentKey);
      setFooter('已清空当前项目速记');
    });
  }

  window.addEventListener('message', function (ev) {
    if (!ev.data || typeof ev.data !== 'object') return;
    if (ev.data.type === 'bf:context:update' && ev.data.protocolVersion === 1) {
      applyProjectContext(ev.data);
    }
  });

  if (window.parent && window.parent !== window) {
    window.parent.postMessage({ type: 'bf:plugin:ready', protocolVersion: 1 }, '*');
  }
})();
