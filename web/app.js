'use strict';

(() => {
  const UNITS = ['B', 'KB', 'MB', 'GB', 'TB'];
  const SVG_NS = 'http://www.w3.org/2000/svg';
  const MINUTE = 60 * 1000;
  const HOUR = 60 * MINUTE;
  const DAY = 24 * HOUR;
  const AUTO_REFRESH_MS = 20000;

  const FILE_CATEGORIES = [
    ['image', ['png', 'jpg', 'jpeg', 'gif', 'webp', 'svg', 'bmp', 'avif', 'ico', 'heic']],
    ['doc', ['pdf', 'doc', 'docx', 'xls', 'xlsx', 'ppt', 'pptx', 'txt', 'md', 'csv', 'rtf', 'odt', 'ods']],
    ['archive', ['zip', 'rar', '7z', 'tar', 'gz', 'bz2', 'xz']],
    ['media', ['mp3', 'wav', 'ogg', 'flac', 'mp4', 'webm', 'mov', 'mkv', 'avi']],
    ['code', ['js', 'mjs', 'ts', 'json', 'html', 'htm', 'css', 'xml', 'yaml', 'yml', 'py', 'cpp', 'cc', 'c', 'h', 'hpp', 'java', 'go', 'rs', 'sh', 'sql']],
  ].map(([category, extensions]) => [category, new Set(extensions)]);

  const elements = {
    serverStatus: document.getElementById('serverStatus'),
    statusText: document.getElementById('statusText'),
    statCount: document.getElementById('statCount'),
    statTotal: document.getElementById('statTotal'),
    statLimit: document.getElementById('statLimit'),
    fileCountBadge: document.getElementById('fileCountBadge'),
    limitPill: document.getElementById('limitPill'),
    dropzone: document.getElementById('dropzone'),
    fileInput: document.getElementById('fileInput'),
    queueSection: document.getElementById('queueSection'),
    queueSummary: document.getElementById('queueSummary'),
    queueList: document.getElementById('queueList'),
    filesBody: document.getElementById('filesBody'),
    searchInput: document.getElementById('searchInput'),
    refreshBtn: document.getElementById('refreshBtn'),
    toastHost: document.getElementById('toastHost'),
  };

  const state = {
    files: [],
    totalSize: 0,
    maxUploadBytes: null,
    loading: false,
    loadError: '',
    search: '',
    fetching: false,
    reloadQueued: false,
    reloadQueuedSilent: true,
  };

  const upload = {
    queue: [],
    active: null,
    xhr: null,
    nextId: 1,
    batchDone: 0,
    batchFailed: 0,
    batchPending: false,
    refreshTimer: null,
  };

  let dragDepth = 0;

  function createIcon(name, extraClass = '') {
    const svg = document.createElementNS(SVG_NS, 'svg');
    svg.setAttribute('class', extraClass ? `icon ${extraClass}` : 'icon');
    svg.setAttribute('aria-hidden', 'true');
    svg.setAttribute('focusable', 'false');
    const use = document.createElementNS(SVG_NS, 'use');
    use.setAttribute('href', `#icon-${name}`);
    svg.appendChild(use);
    return svg;
  }

  function setConnection(connected) {
    elements.serverStatus.classList.remove('status--pending');
    elements.serverStatus.classList.toggle('status--ok', connected);
    elements.serverStatus.classList.toggle('status--error', !connected);
    elements.statusText.textContent = connected ? '服务运行中' : '连接失败';
  }

  function formatSize(bytes) {
    const value = Number(bytes);
    if (!Number.isFinite(value) || value < 0) return '—';
    if (value < 1024) return `${Math.round(value)} B`;
    let scaled = value;
    let unit = 0;
    while (scaled >= 1024 && unit < UNITS.length - 1) {
      scaled /= 1024;
      unit += 1;
    }
    const digits = scaled >= 100 ? 0 : scaled >= 10 ? 1 : 2;
    const text = scaled
      .toFixed(digits)
      .replace(/\.0+$/, '')
      .replace(/(\.\d*[1-9])0+$/, '$1');
    return `${text} ${UNITS[unit]}`;
  }

  function formatFullDate(seconds) {
    const date = new Date(Number(seconds) * 1000);
    if (Number.isNaN(date.getTime())) return '未知时间';
    try {
      return new Intl.DateTimeFormat('zh-CN', {
        year: 'numeric',
        month: 'long',
        day: 'numeric',
        hour: '2-digit',
        minute: '2-digit',
      }).format(date);
    } catch (_) {
      return date.toLocaleString();
    }
  }

  function formatRelativeTime(seconds) {
    const date = new Date(Number(seconds) * 1000);
    if (Number.isNaN(date.getTime())) return '未知时间';
    const diff = Date.now() - date.getTime();
    if (diff >= 0 && diff < MINUTE) return '刚刚';
    if (diff >= 0 && diff < HOUR) return `${Math.floor(diff / MINUTE)} 分钟前`;
    if (diff >= 0 && diff < DAY) return `${Math.floor(diff / HOUR)} 小时前`;
    if (diff >= 0 && diff < 7 * DAY) return `${Math.floor(diff / DAY)} 天前`;
    const now = new Date();
    const pad = (part) => String(part).padStart(2, '0');
    if (date.getFullYear() === now.getFullYear()) {
      return `${pad(date.getMonth() + 1)}-${pad(date.getDate())} ${pad(date.getHours())}:${pad(date.getMinutes())}`;
    }
    return `${date.getFullYear()}-${pad(date.getMonth() + 1)}-${pad(date.getDate())}`;
  }

  function badgeInfo(name) {
    const dot = name.lastIndexOf('.');
    const extension = dot > 0 ? name.slice(dot + 1).toLowerCase() : '';
    const label = /^[a-z0-9]{1,4}$/.test(extension) ? extension.toUpperCase() : 'FILE';
    let category = 'other';
    for (const [candidate, extensions] of FILE_CATEGORIES) {
      if (extensions.has(extension)) {
        category = candidate;
        break;
      }
    }
    return { label, category };
  }

  function createFileBadge(name, small = false) {
    const { label, category } = badgeInfo(name);
    const badge = document.createElement('span');
    badge.className = `file-badge file-badge--${category}${small ? ' file-badge--sm' : ''}`;
    badge.setAttribute('aria-hidden', 'true');
    badge.textContent = label;
    return badge;
  }

  function queueStatusText(item) {
    if (item.status === 'queued') return '等待上传';
    if (item.status === 'uploading') {
      return item.phase === 'processing' ? '正在保存到服务器…' : '正在上传';
    }
    if (item.status === 'done') {
      if (item.serverName && item.serverName !== item.file.name) {
        return `上传完成，已保存为 ${item.serverName}`;
      }
      return '上传完成';
    }
    if (item.status === 'error') return item.error || '上传失败';
    return '';
  }

  function updateQueueProgress(item) {
    const refs = item.refs;
    if (!refs) return;
    const percent = Math.min(100, Math.max(0, Number(item.progress) || 0));
    if (refs.bar) refs.bar.style.width = `${percent}%`;
    if (refs.progress) refs.progress.setAttribute('aria-valuenow', String(Math.round(percent)));
    if (refs.percent) {
      if (item.status === 'uploading') {
        refs.percent.textContent = item.phase === 'processing' ? '保存中' : `${Math.round(percent)}%`;
      }
    }
    if (refs.status) refs.status.textContent = queueStatusText(item);
  }

  function makeQueueButton(label, ariaLabel, onClick, emphasize) {
    const button = document.createElement('button');
    button.type = 'button';
    button.className = `btn btn-small ${emphasize ? 'btn-primary' : 'btn-secondary'}`;
    button.textContent = label;
    button.setAttribute('aria-label', ariaLabel);
    button.addEventListener('click', onClick);
    return button;
  }

  function createQueueItem(item) {
    const row = document.createElement('li');
    row.className = `queue-item queue-item--${item.status}`;
    row.appendChild(createFileBadge(item.file.name, true));

    const main = document.createElement('div');
    main.className = 'queue-main';

    const top = document.createElement('div');
    top.className = 'queue-row';
    const name = document.createElement('span');
    name.className = 'queue-name';
    const displayName = item.status === 'done' && item.serverName
      ? item.serverName
      : item.file.name;
    name.textContent = displayName;
    name.title = displayName;
    const percent = document.createElement('span');
    percent.className = 'queue-percent';
    if (item.status === 'uploading') {
      percent.textContent = item.phase === 'processing' ? '保存中' : `${Math.round(item.progress)}%`;
    } else if (item.status === 'done') {
      percent.textContent = '完成';
    }
    top.append(name, percent);
    main.appendChild(top);

    const progress = document.createElement('div');
    progress.className = 'progress';
    progress.setAttribute('role', 'progressbar');
    progress.setAttribute('aria-label', `上传进度：${item.file.name}`);
    progress.setAttribute('aria-valuemin', '0');
    progress.setAttribute('aria-valuemax', '100');
    progress.setAttribute('aria-valuenow', String(Math.round(item.progress || 0)));
    const bar = document.createElement('div');
    bar.className = 'progress-bar';
    const width = item.status === 'done'
      ? 100
      : item.status === 'uploading'
        ? Math.min(100, Math.max(0, item.progress || 0))
        : 0;
    bar.style.width = `${width}%`;
    progress.appendChild(bar);
    main.appendChild(progress);

    const foot = document.createElement('div');
    foot.className = 'queue-foot';
    const meta = document.createElement('div');
    meta.className = 'queue-meta';
    const size = document.createElement('span');
    size.textContent = formatSize(item.file.size);
    const status = document.createElement('span');
    status.className = 'queue-status';
    status.textContent = queueStatusText(item);
    meta.append(size, status);
    foot.appendChild(meta);

    const actions = document.createElement('div');
    actions.className = 'queue-actions';
    if (item.status === 'queued') {
      actions.appendChild(makeQueueButton('取消', `取消上传 ${item.file.name}`, () => cancelItem(item), false));
    } else if (item.status === 'uploading' && item.phase !== 'processing') {
      actions.appendChild(makeQueueButton('取消', `取消上传 ${item.file.name}`, () => cancelItem(item), false));
    } else if (item.status === 'error') {
      if (item.retryable) {
        actions.appendChild(makeQueueButton('重试', `重试上传 ${item.file.name}`, () => retryItem(item), true));
      }
      actions.appendChild(makeQueueButton('移除', `移除 ${item.file.name}`, () => removeQueueItem(item), false));
    }
    if (actions.childElementCount > 0) foot.appendChild(actions);
    main.appendChild(foot);
    row.appendChild(main);

    item.refs = { bar, progress, percent, status, name };
    return row;
  }

  function updateQueueSummary() {
    let uploading = 0;
    let queued = 0;
    let failed = 0;
    let done = 0;
    for (const item of upload.queue) {
      if (item.status === 'uploading') uploading += 1;
      else if (item.status === 'queued') queued += 1;
      else if (item.status === 'error') failed += 1;
      else if (item.status === 'done') done += 1;
    }
    const parts = [];
    if (uploading > 0) parts.push(`${uploading} 个上传中`);
    if (queued > 0) parts.push(`${queued} 个等待`);
    if (failed > 0) parts.push(`${failed} 个失败`);
    const total = upload.queue.length;
    const text = parts.length > 0
      ? parts.join(' · ')
      : (total > 0 && done === total ? '全部完成' : '');
    elements.queueSummary.textContent = text;
  }

  function renderQueue() {
    elements.queueSection.hidden = upload.queue.length === 0;
    elements.queueList.replaceChildren();
    if (upload.queue.length === 0) {
      elements.queueSummary.textContent = '';
      return;
    }
    for (const item of upload.queue) {
      elements.queueList.appendChild(createQueueItem(item));
    }
    updateQueueSummary();
  }

  function removeQueueItem(item) {
    const index = upload.queue.indexOf(item);
    if (index === -1) return;
    upload.queue.splice(index, 1);
    renderQueue();
  }

  function retryItem(item) {
    if (item.status !== 'error' || !item.retryable) return;
    item.status = 'queued';
    item.progress = 0;
    item.phase = '';
    item.error = '';
    upload.batchPending = true;
    renderQueue();
    pumpUploads();
  }

  function cancelItem(item) {
    if (item.status === 'queued') {
      removeQueueItem(item);
      pumpUploads();
      return;
    }
    if (
      item.status === 'uploading'
      && item.phase !== 'processing'
      && upload.active === item
      && upload.xhr
    ) {
      upload.xhr.abort();
    }
  }

  function failActiveUpload(item, message, retryable = true) {
    if (upload.active !== item) return;
    item.status = 'error';
    item.phase = '';
    item.error = message;
    item.retryable = retryable;
    upload.batchFailed += 1;
    upload.active = null;
    upload.xhr = null;
    renderQueue();
    pumpUploads();
  }

  function startUpload(item) {
    upload.active = item;
    item.status = 'uploading';
    item.phase = 'sending';
    item.progress = 0;
    item.error = '';
    renderQueue();

    const xhr = new XMLHttpRequest();
    upload.xhr = xhr;
    const form = new FormData();
    form.append('file', item.file, item.file.name);

    xhr.open('POST', '/api/upload');
    xhr.responseType = 'text';

    xhr.upload.addEventListener('progress', (event) => {
      if (upload.active !== item || item.status !== 'uploading') return;
      if (!event.lengthComputable) return;
      item.progress = Math.min(99, Math.max(0, Math.round((event.loaded / event.total) * 100)));
      updateQueueProgress(item);
    });

    xhr.upload.addEventListener('load', () => {
      if (upload.active !== item || item.status !== 'uploading') return;
      item.phase = 'processing';
      item.progress = 100;
      renderQueue();
    });

    xhr.addEventListener('load', () => {
      if (upload.active !== item) return;
      let payload = null;
      try {
        payload = JSON.parse(xhr.responseText);
      } catch (_) {
        payload = null;
      }
      if (xhr.status >= 200 && xhr.status < 300) {
        item.status = 'done';
        item.phase = '';
        item.progress = 100;
        item.serverName = payload && Array.isArray(payload.uploaded)
          && payload.uploaded[0] && typeof payload.uploaded[0].name === 'string'
          ? payload.uploaded[0].name
          : item.file.name;
        item.error = '';
        upload.batchDone += 1;
        upload.active = null;
        upload.xhr = null;
        renderQueue();
        scheduleRefresh();
        window.setTimeout(() => removeQueueItem(item), 2600);
        pumpUploads();
        return;
      }
      let message = `服务器返回 ${xhr.status}`;
      if (payload && typeof payload.error === 'string' && payload.error) {
        message = payload.error;
      }
      const retryable = xhr.status === 0 || xhr.status === 408 || xhr.status >= 500;
      failActiveUpload(item, message, retryable);
    });

    xhr.addEventListener('error', () => {
      failActiveUpload(item, '网络错误：无法连接服务器，或上传被中断。', true);
    });

    xhr.addEventListener('abort', () => {
      if (upload.active !== item) return;
      upload.active = null;
      upload.xhr = null;
      removeQueueItem(item);
      pumpUploads();
    });

    try {
      xhr.send(form);
    } catch (_) {
      failActiveUpload(item, '无法开始上传，请重试。', true);
    }
  }

  function pumpUploads() {
    if (upload.active) return;
    const next = upload.queue.find((item) => item.status === 'queued');
    if (next) {
      startUpload(next);
      return;
    }
    if (!upload.batchPending) return;
    const done = upload.batchDone;
    const failed = upload.batchFailed;
    upload.batchPending = false;
    upload.batchDone = 0;
    upload.batchFailed = 0;
    if (done > 0 && failed === 0) {
      showToast(`已上传 ${done} 个文件`, 'success');
    } else if (done > 0) {
      showToast(`已上传 ${done} 个，${failed} 个失败`, 'error');
    } else if (failed > 0) {
      showToast(`${failed} 个文件上传失败`, 'error');
    }
  }

  function openFilePicker() {
    elements.fileInput.click();
  }

  function addFiles(fileList) {
    const incoming = Array.from(fileList || []);
    if (incoming.length === 0) return;
    upload.batchPending = true;
    for (const file of incoming) {
      const item = {
        id: upload.nextId++,
        file,
        status: 'queued',
        progress: 0,
        phase: '',
        error: '',
        serverName: '',
        retryable: true,
        refs: null,
      };
      if (
        typeof state.maxUploadBytes === 'number'
        && state.maxUploadBytes > 0
        && file.size > state.maxUploadBytes
      ) {
        item.status = 'error';
        item.phase = '';
        item.error = `文件超过单文件上限（${formatSize(state.maxUploadBytes)}）`;
        item.retryable = false;
        upload.batchFailed += 1;
      }
      upload.queue.push(item);
    }
    renderQueue();
    pumpUploads();
  }

  function updateStats() {
    elements.statCount.textContent = String(state.files.length);
    elements.statTotal.textContent = formatSize(state.totalSize);
    elements.fileCountBadge.textContent = String(state.files.length);
    if (
      typeof state.maxUploadBytes === 'number'
      && state.maxUploadBytes > 0
    ) {
      const label = formatSize(state.maxUploadBytes);
      elements.statLimit.textContent = label;
      elements.limitPill.textContent = `单文件 ≤ ${label}`;
    } else {
      elements.statLimit.textContent = '—';
      elements.limitPill.textContent = '单文件 ≤ —';
    }
  }

  function createState({
    spinner = false,
    icon = '',
    tone = '',
    title = '',
    text = '',
    actionLabel = '',
    onAction = null,
  }) {
    const wrap = document.createElement('div');
    wrap.className = 'state';
    const art = document.createElement('div');
    art.className = `state-art${tone ? ` state-art--${tone}` : ''}`;
    if (spinner) {
      const spinnerElement = document.createElement('span');
      spinnerElement.className = 'spinner';
      spinnerElement.setAttribute('aria-hidden', 'true');
      art.appendChild(spinnerElement);
    } else {
      art.appendChild(createIcon(icon, 'state-icon'));
    }
    wrap.appendChild(art);

    const heading = document.createElement('p');
    heading.className = 'state-title';
    heading.textContent = title;
    wrap.appendChild(heading);

    if (text) {
      const paragraph = document.createElement('p');
      paragraph.className = 'state-text';
      paragraph.textContent = text;
      wrap.appendChild(paragraph);
    }

    if (actionLabel && typeof onAction === 'function') {
      const button = document.createElement('button');
      button.type = 'button';
      button.className = 'btn btn-secondary';
      button.textContent = actionLabel;
      button.addEventListener('click', onAction);
      wrap.appendChild(button);
    }
    return wrap;
  }

  function createFileRow(file) {
    const row = document.createElement('div');
    row.className = 'file-row';
    row.setAttribute('role', 'listitem');
    row.appendChild(createFileBadge(file.name));

    const href = `/files/${encodeURIComponent(file.name)}`;
    const main = document.createElement('div');
    main.className = 'file-main';
    const nameLink = document.createElement('a');
    nameLink.className = 'file-name';
    nameLink.href = href;
    nameLink.download = file.name;
    nameLink.textContent = file.name;
    nameLink.title = file.name;

    const meta = document.createElement('div');
    meta.className = 'file-meta';
    const size = document.createElement('span');
    size.textContent = formatSize(file.size);
    const dot = document.createElement('span');
    dot.className = 'meta-dot';
    dot.setAttribute('aria-hidden', 'true');
    dot.textContent = '·';
    const time = document.createElement('span');
    time.textContent = formatRelativeTime(file.modified);
    time.title = formatFullDate(file.modified);
    meta.append(size, dot, time);
    main.append(nameLink, meta);
    row.appendChild(main);

    const download = document.createElement('a');
    download.className = 'btn-download';
    download.href = href;
    download.download = file.name;
    download.title = '下载';
    download.setAttribute('aria-label', `下载 ${file.name}`);
    download.appendChild(createIcon('download'));
    const downloadLabel = document.createElement('span');
    downloadLabel.className = 'btn-download-label';
    downloadLabel.textContent = '下载';
    download.appendChild(downloadLabel);
    row.appendChild(download);
    return row;
  }

  function renderFiles() {
    const host = elements.filesBody;
    host.replaceChildren();

    if (state.loading && state.files.length === 0) {
      host.appendChild(createState({ spinner: true, title: '正在读取文件列表…' }));
      return;
    }
    if (state.loadError && state.files.length === 0) {
      host.appendChild(createState({
        icon: 'alert',
        tone: 'danger',
        title: '加载文件列表失败',
        text: state.loadError,
        actionLabel: '重试',
        onAction: () => loadFiles(),
      }));
      return;
    }
    if (state.files.length === 0) {
      host.appendChild(createState({
        icon: 'inbox',
        tone: 'accent',
        title: '还没有文件',
        text: '上传第一个文件后，它会出现在这里。',
        actionLabel: '上传文件',
        onAction: openFilePicker,
      }));
      return;
    }

    const query = state.search.trim().toLowerCase();
    const visibleFiles = query
      ? state.files.filter((file) => file.name.toLowerCase().includes(query))
      : state.files;

    if (visibleFiles.length === 0) {
      host.appendChild(createState({
        icon: 'search',
        title: '没有找到匹配的文件',
        text: `没有文件名包含“${state.search.trim()}”，换个关键词试试。`,
      }));
      return;
    }

    const list = document.createElement('div');
    list.className = 'file-list';
    list.setAttribute('role', 'list');
    for (const file of visibleFiles) {
      list.appendChild(createFileRow(file));
    }
    host.appendChild(list);
  }

  function setRefreshBusy(busy, spin = true) {
    elements.refreshBtn.disabled = busy;
    elements.refreshBtn.classList.toggle('is-spinning', busy && spin);
  }

  async function loadFiles({ silent = false } = {}) {
    if (state.fetching) {
      state.reloadQueued = true;
      if (!silent) state.reloadQueuedSilent = false;
      return;
    }
    state.fetching = true;
    const hadFiles = state.files.length > 0;

    if (!silent) {
      state.loading = true;
      if (!hadFiles) {
        state.loadError = '';
        renderFiles();
      }
    }
    setRefreshBusy(true, !silent);

    try {
      const response = await fetch('/api/files', {
        cache: 'no-store',
        headers: { Accept: 'application/json' },
      });
      if (!response.ok) {
        let message = `服务器返回 ${response.status}`;
        try {
          const errorPayload = await response.json();
          if (errorPayload && typeof errorPayload.error === 'string') {
            message = errorPayload.error;
          }
        } catch (_) {
          // Keep the status-based message when the body is not JSON.
        }
        throw new Error(message);
      }
      const payload = await response.json();
      if (!payload || !Array.isArray(payload.files)) {
        throw new Error('服务器返回的数据格式不正确');
      }

      const files = [];
      for (const value of payload.files) {
        if (!value || typeof value.name !== 'string' || value.name.length === 0) continue;
        const size = Number(value.size);
        const modified = Number(value.modified);
        files.push({
          name: value.name,
          size: Number.isFinite(size) && size >= 0 ? size : 0,
          modified: Number.isFinite(modified) ? modified : 0,
        });
      }

      state.files = files;
      const payloadTotal = Number(payload.totalSize);
      state.totalSize = Number.isFinite(payloadTotal)
        ? payloadTotal
        : files.reduce((total, file) => total + file.size, 0);
      const maximum = Number(payload.maxUploadBytes);
      if (Number.isFinite(maximum) && maximum > 0) {
        state.maxUploadBytes = maximum;
      }
      state.loadError = '';
      state.loading = false;
      setConnection(true);
      updateStats();
      renderFiles();
    } catch (error) {
      state.loading = false;
      state.loadError = error instanceof Error && error.message
        ? error.message
        : '无法连接服务器';
      setConnection(false);
      if (!hadFiles) {
        renderFiles();
      }
      if (!silent && hadFiles) {
        showToast(`刷新失败：${state.loadError}`, 'error');
      }
    } finally {
      state.fetching = false;
      setRefreshBusy(false);
      if (state.reloadQueued) {
        const nextSilent = state.reloadQueuedSilent;
        state.reloadQueued = false;
        state.reloadQueuedSilent = true;
        loadFiles({ silent: nextSilent });
      }
    }
  }

  function dismissToast(toast) {
    if (!toast.isConnected) return;
    toast.classList.add('is-leaving');
    window.setTimeout(() => toast.remove(), 180);
  }

  function showToast(message, type = 'info') {
    const toast = document.createElement('div');
    toast.className = `toast toast--${type}`;
    const dot = document.createElement('span');
    dot.className = 'toast-dot';
    dot.setAttribute('aria-hidden', 'true');
    const text = document.createElement('span');
    text.className = 'toast-text';
    text.textContent = message;
    const close = document.createElement('button');
    close.type = 'button';
    close.className = 'toast-close';
    close.setAttribute('aria-label', '关闭通知');
    close.appendChild(createIcon('x'));
    close.addEventListener('click', () => dismissToast(toast));
    toast.append(dot, text, close);
    elements.toastHost.appendChild(toast);
    while (elements.toastHost.childElementCount > 3) {
      elements.toastHost.firstElementChild.remove();
    }
    window.setTimeout(() => dismissToast(toast), type === 'error' ? 6000 : 4000);
  }

  function scheduleRefresh() {
    if (upload.refreshTimer !== null) return;
    upload.refreshTimer = window.setTimeout(() => {
      upload.refreshTimer = null;
      loadFiles({ silent: true });
    }, 250);
  }

  function isFileDrag(event) {
    const transfer = event.dataTransfer;
    if (!transfer) return false;
    return Array.from(transfer.types || []).includes('Files');
  }

  function clearDragState() {
    dragDepth = 0;
    document.body.classList.remove('is-dragging');
  }

  function onDragEnter(event) {
    if (!isFileDrag(event)) return;
    event.preventDefault();
    dragDepth += 1;
    document.body.classList.add('is-dragging');
  }

  function onDragOver(event) {
    if (!isFileDrag(event)) return;
    event.preventDefault();
    if (event.dataTransfer) event.dataTransfer.dropEffect = 'copy';
  }

  function onDragLeave() {
    dragDepth = Math.max(0, dragDepth - 1);
    if (dragDepth === 0) clearDragState();
  }

  function onDrop(event) {
    if (!isFileDrag(event)) return;
    event.preventDefault();
    clearDragState();
    if (event.dataTransfer && event.dataTransfer.files && event.dataTransfer.files.length > 0) {
      addFiles(event.dataTransfer.files);
    }
  }

  function bindEvents() {
    elements.dropzone.addEventListener('click', openFilePicker);
    elements.dropzone.addEventListener('keydown', (event) => {
      if (event.key === 'Enter' || event.key === ' ') {
        event.preventDefault();
        openFilePicker();
      }
    });
    elements.fileInput.addEventListener('change', () => {
      if (elements.fileInput.files && elements.fileInput.files.length > 0) {
        addFiles(elements.fileInput.files);
      }
      elements.fileInput.value = '';
    });
    elements.searchInput.addEventListener('input', () => {
      state.search = elements.searchInput.value;
      renderFiles();
    });
    elements.refreshBtn.addEventListener('click', () => loadFiles());

    window.addEventListener('dragenter', onDragEnter);
    window.addEventListener('dragover', onDragOver);
    window.addEventListener('dragleave', onDragLeave);
    window.addEventListener('drop', onDrop);
    window.addEventListener('dragend', clearDragState);
    window.addEventListener('blur', clearDragState);

    document.addEventListener('visibilitychange', () => {
      if (!document.hidden) loadFiles({ silent: true });
    });
    window.setInterval(() => {
      if (document.hidden) return;
      if (state.fetching || state.loading) return;
      if (upload.active || upload.queue.some((item) => item.status === 'queued')) return;
      loadFiles({ silent: true });
    }, AUTO_REFRESH_MS);
  }

  function init() {
    bindEvents();
    updateStats();
    loadFiles();
  }

  init();
})();
