import test from 'node:test';
import assert from 'node:assert/strict';
import { readFile } from 'node:fs/promises';
import { setTimeout as delay } from 'node:timers/promises';
import { SourceTextModule } from 'node:vm';
import { Window } from 'happy-dom';

// Exercise the shipped bundle with an in-memory DOM and fake device responses.
// This covers application behavior; it is not a browser layout or keyboard rendering test.
const html = await readFile(new URL('../dist/index.html', import.meta.url), 'utf8');
const bundle = html.match(/<script type="module"[^>]*>([\s\S]*?)<\/script>/)[1];
const css = [...html.matchAll(/<style[^>]*>([\s\S]*?)<\/style>/g)]
  .map((match) => match[1])
  .join('\n');
const schema = await readFile(new URL('../src/api/configSchema.ts', import.meta.url), 'utf8');
const components = JSON.parse(schema.match(/COMPONENT_FIELDS = ([\s\S]*?) as const/)[1]);
const groups = JSON.parse(schema.match(/GROUP_FIELDS = ([\s\S]*?) as const/)[1]);
const pageTitles = {
  status: 'System Status',
  basic: 'Basic Settings',
  llm: 'LLM',
  im: 'IM',
  webreq: 'Network & Search Config',
  memory: 'Memory Files',
  services: 'Services',
  files: 'Files',
  schedules: 'Scheduled Tasks',
  rules: 'Event Rules',
};
// Global long-term journal with an update, a tombstone and a torn trailing line.
const MEMORY_JOURNAL = [
  '{"t":"put","id":"g-0","content":"Prefers tea","tags":["preference"],"keywords":[],"source":"manual","seq":0}',
  '{"t":"put","id":"g-1","content":"Lives in Shanghai","tags":[],"keywords":[],"source":"extracted","seq":1}',
  '{"t":"put","id":"g-0","content":"Prefers green tea","tags":["preference"],"keywords":[],"source":"manual","seq":0}',
  '{"t":"del","id":"g-1"}',
  '{"t":"put","id":"g-2","content":"tor',
].join('\n');

async function until(check, label) {
  for (let i = 0; i < 150; ++i) {
    if (check()) return;
    await delay(20);
  }
  assert.fail(`Timed out: ${label}`);
}

async function setup(width, page = 'basic', approval = undefined, config = {}, device = {}) {
  const w = new Window({
    url: `http://device.test/?lang=en#${page}`,
    settings: { disableJavaScriptFileLoading: true, disableCSSFileLoading: true },
  });
  w.happyDOM.setViewport({ width, height: 800 });
  const errors = [];
  w.addEventListener('error', (event) => {
    errors.push(String(event.error ?? event.message));
    event.preventDefault();
  });
  w.confirm = () => true;
  w.marked = { parse: (text) => `<p>${text}</p>` };
  w.DOMPurify = { sanitize: (text) => text };
  w.WebSocket = class {
    static OPEN = 1;
    static CLOSING = 2;
    readyState = 1;
    constructor() {
      w.setTimeout(() => this.onopen?.(), 0);
    }
    send(data) {
      const { session } = JSON.parse(data);
      queueMicrotask(() => this.onmessage?.({
        data: JSON.stringify({ type: 'subscribed', session, boot_id: 'ui-test' }),
      }));
    }
    close() {
      this.readyState = 3;
    }
  };
  const viewport = new w.EventTarget();
  Object.assign(viewport, { height: 800, width, scale: 1, offsetTop: 0 });
  Object.defineProperty(w, 'visualViewport', { value: viewport });
  const values = Object.fromEntries(
    Object.values(components)
      .flat()
      .map((key) => [key, '']),
  );
  Object.assign(values, {
    ap_behavior: 'keep',
    time_timezone: 'UTC0',
    ui_language: 'zh-cn',
    scheduler_enabled: 'true',
    time_sync_enabled: 'true',
    mcp_server_enabled: 'true',
    xiaozhi_enabled: 'true',
    xiaozhi_wake_enabled: 'true',
    xiaozhi_ota_url: 'https://voice.example.invalid/ota/',
    llm_backend_type: 'openai_compatible',
    llm_model: 'demo',
    llm_base_url: 'https://example.invalid',
    llm_api_key: '********',
    llm_auth_type: 'bearer',
    llm_timeout_ms: '120000',
    llm_max_tokens: '8192',
    llm_default_image_max_bytes: '524288',
    llm_reasoning_effort: 'medium',
    llm_supports_vision: 'false',
    llm_image_remote_url_only: 'false',
    qq_msg_type: '0',
    search_provider: 'brave',
    wechat_base_url: 'https://example.invalid',
    wechat_cdn_base_url: 'https://example.invalid',
    ...config,
  });
  const revisions = Object.fromEntries(Object.keys(components).map((key) => [key, 0]));
  const metadata = () => ({
    providers: Object.keys(components).map((id) => ({
      id,
      group: Object.keys(groups).find((group) => groups[group].includes(components[id][0])),
      fields: components[id],
      available: true,
      apply_mode: id === 'lua_modules' ? 'restart' : 'runtime',
      revision: revisions[id],
      active_revision: revisions[id],
      state: 'applied',
      error: '',
    })),
  });
  const requests = [];
  let holdWrite;
  let statusHandler;
  let uploadHandler;
  let modelResponse = () => ({ models: ['model-b', 'model-a'], truncated: false });
  let operation = 0;
  const respond = (value, status = 200) =>
    new w.Response(typeof value === 'string' ? value : JSON.stringify(value), {
      status,
      headers: { 'Content-Type': typeof value === 'string' ? 'text/plain' : 'application/json' },
    });
  w.fetch = async (input, options = {}) => {
    const url = new URL(String(input), w.location.href);
    assert.equal(
      url.hostname,
      'device.test',
      'Tests must not contact a real device or external service',
    );
    const path = url.pathname;
    requests.push({ path, search: url.search, method: options.method ?? 'GET', body: options.body });
    if (device.fetch) {
      const custom = await device.fetch({ path, url, options, respond, metadata, values });
      if (custom) return custom;
    }
    if (path === '/api/llm/models') {
      const result = await modelResponse(JSON.parse(options.body));
      return respond(result.body ?? result, result.status ?? 200);
    }
    if (path === '/api/status') {
      if (statusHandler) {
        const custom = await statusHandler();
        if (custom) return custom;
      }
      return respond({
        board: 'esp_box_3',
        firmware_version: '0.1.0-test',
        runtime_ready: true,
        boot_id: 'ui-test',
        wifi_connected: true,
        ip: '192.0.2.1',
        ap_active: false,
        ap_ssid: '',
        ap_ip: '',
        wifi_mode: 'sta',
        storage_base_path: '/data',
        memory: {
          internal_free: 150000,
          internal_min_free: 100000,
          internal_largest_block: 70000,
          psram_free: 10000000,
          http_stack_free: 9000,
        },
        automation: { router: true, scheduler: true },
        xiaozhi: {
          state: values.xiaozhi_enabled !== 'true' ? 'disabled' : 'ready',
          wake_active: values.xiaozhi_enabled === 'true' && values.xiaozhi_wake_enabled === 'true',
          error: 'ESP_OK',
        },
      });
    }
    if (path === '/api/automation/rules')
      return respond({
        revision: '1',
        rules: [
          {
            id: 'morning_notify',
            match: { event_type: 'schedule', event_key: 'morning' },
            consume_on_match: true,
            actions: [
              { type: 'im_send', input: { channel: 'web', chat_id: 'one', message: 'Hi' } },
            ],
          },
        ],
      });
    if (path === '/api/automation/schedules')
      return respond({
        enabled: true,
        now_ms: '1790000000000',
        items: [
          {
            id: 'morning',
            enabled: true,
            kind: 'cron',
            start_at_ms: '0',
            end_at_ms: '0',
            interval_ms: '0',
            cron_expr: '0 9 * * *',
            max_runs: 0,
            event_type: 'schedule',
            event_key: 'morning',
            source_channel: 'time',
            chat_id: '',
            content_type: 'trigger',
            session_policy: 'trigger',
            text: 'morning',
            payload_json: '{}',
            status: 'scheduled',
            next_fire_ms: '1790010000000',
            last_fire_ms: '0',
            last_success_ms: '0',
            last_error_code: 0,
            run_count: 0,
            missed_count: 0,
          },
        ],
      });
    if (path === '/api/config') {
      if (options.method === 'POST') {
        const patch = JSON.parse(options.body);
        Object.assign(values, patch);
        ++operation;
        return respond(
          { operation_id: operation, done: true, ok: true, error: '', _meta: metadata() },
          202,
        );
      }
      return respond({ ...values, _meta: metadata() });
    }
    // Per-kind memory stores are created lazily, so a fresh device has no such directory.
    if (path === '/api/files' && options.method === 'DELETE') return respond({ ok: true });
    if (path === '/api/files' && url.searchParams.get('path') === '/agent/long_term/a')
      return respond('Directory not found', 404);
    if (path === '/api/files')
      return respond({
        path: url.searchParams.get('path'),
        entries: [{ name: 'user.md', path: '/agent/profile/user.md', is_dir: false, size: 10 }],
        next_offset: null,
      });
    if (path === '/api/files/upload') {
      if (holdWrite) await holdWrite;
      if (uploadHandler) {
        const result = await uploadHandler(url, options.body);
        if (result?.status && result.status >= 400) return respond(result.body ?? '', result.status);
      }
      return respond({ ok: true });
    }
    if (path === '/files/agent/long_term/g/memory_records.jsonl') return respond(MEMORY_JOURNAL);
    if (path.startsWith('/files/')) return respond('Original memory text');
    if (path === '/api/wechat/login/status') return respond({ active: false, completed: false });
    if (path === '/api/webim/sessions')
      return respond({
        items: [
          {
            session: 'one',
            title: 'First conversation',
            source: 'web',
            alias: '',
            chat_id: '',
            activity_order: 1,
            reply_channel: 'web',
            can_send: true,
            run_state: 'idle',
          },
        ],
        has_more: false,
        next_cursor: 0,
        boot_id: 'ui-test',
      });
    if (path === '/api/webim/send') {
      const { text } = JSON.parse(options.body);
      if (approval && !['确认 4821', '取消'].includes(text)) return respond({ error: 'invalid_request' }, 400);
      approval = undefined;
      return respond({ boot_id: 'ui-test', session_id: 1 }, 202);
    }
    if (path === '/api/webim/sessions/one/messages')
      return respond({
        approval,
        messages: [{ seq: 1, role: 'assistant', text: 'Hello' }],
        total: 1,
        revision: 1,
        has_more: false,
        next_before: 0,
        run_state: 'idle',
        boot_id: 'ui-test',
      });
    throw new Error(`Missing fake response: ${path}`);
  };
  w.XMLHttpRequest = class {
    upload = {};
    status = 0;
    responseText = '';
    open(method, url) {
      this._method = method;
      this._url = String(url);
    }
    getResponseHeader(name) {
      return name.toLowerCase() === 'content-type' ? 'application/json' : null;
    }
    async send(body) {
      const url = new URL(this._url, w.location.href);
      requests.push({ path: url.pathname, search: url.search, method: this._method, body });
      const size = body?.size ?? 0;
      this.upload.onprogress?.({
        loaded: Math.floor(size / 2),
        total: size,
        lengthComputable: size > 0,
      });
      if (holdWrite) await holdWrite;
      if (uploadHandler) {
        const result = await uploadHandler(url, body);
        if (result?.networkError) {
          this.onerror?.();
          return;
        }
        if (result?.status && result.status >= 400) {
          this.status = result.status;
          this.responseText =
            typeof result.body === 'string' ? result.body : JSON.stringify(result.body ?? {});
          this.onload?.();
          return;
        }
      }
      this.status = 200;
      this.responseText = JSON.stringify({ ok: true });
      this.onload?.();
    }
  };
  w.document.head.innerHTML = `<style>${css}</style>`;
  w.document.body.innerHTML = '<div id="root"></div>';
  try {
    const module = new SourceTextModule(bundle, {
      context: w,
      initializeImportMeta(meta) {
        meta.url = w.location.href;
        meta.resolve = (specifier) => new URL(specifier, w.location.href).href;
      },
    });
    await module.link((specifier) => {
      throw new Error(`Unexpected external module: ${specifier}`);
    });
    await module.evaluate();
    await until(
      () => w.document.querySelector('.shell-header, .setup-card'),
      'application mounted',
    );
  } catch (error) {
    await w.happyDOM.abort();
    w.close();
    throw new Error(`${error.message}\n${errors.join('\n')}`, { cause: error });
  }
  await delay(60);
  return {
    w,
    errors,
    requests,
    values,
    viewport,
    modelResponse(handler) {
      modelResponse = handler;
    },
    holdWrites(promise) {
      holdWrite = promise;
    },
    setStatusHandler(handler) {
      statusHandler = handler;
    },
    setUploadHandler(handler) {
      uploadHandler = handler;
    },
    async close() {
      await w.happyDOM.abort();
      w.close();
    },
  };
}

for (const width of [360, 1440])
  test(`All pages mount and preserve one shell at ${width}px`, async () => {
    const app = await setup(width);
    try {
      for (const page of [
        'status',
        'basic',
        'llm',
        'im',
        'webreq',
        'memory',
        'services',
        'files',
        'schedules',
        'rules',
        'webim',
      ]) {
        app.w.location.hash = page;
        await until(
          () =>
            page === 'webim'
              ? app.w.document.querySelector('.web-chat')
              : app.w.document.querySelector('.page-header-title')?.textContent ===
                pageTitles[page],
          `${page} mounted`,
        );
        await delay(60);
        assert.equal(app.w.document.querySelectorAll('.shell-header').length, 1, page);
        if (page === 'status') {
          assert.match(app.w.document.body.textContent, /esp_box_3/);
          assert.match(app.w.document.body.textContent, /0\.1\.0-test/);
        }
        if (page === 'webim') assert.ok(app.w.document.querySelector('.chat-input'));
        if (page === 'schedules')
          assert.match(app.w.document.body.textContent, /Handled by\s*morning_notify/);
        if (page === 'rules')
          assert.match(app.w.document.body.textContent, /Triggered by\s*morning/);
        assert.deepEqual(app.errors, [], page);
      }
      app.w.location.hash = 'start';
      await until(() => app.w.document.querySelector('.setup-body'), 'setup wizard scroller');
      assert.ok(app.w.document.querySelector('.setup-actions'));
      assert.deepEqual(app.errors, []);
    } finally {
      await app.close();
    }
  });

test('Basic settings saves the device language independently of the web language', async () => {
  const app = await setup(390);
  try {
    const doc = app.w.document;
    const select = [...doc.querySelectorAll('select')].find((el) => el.querySelector('option[value="zh-cn"]'));
    assert.equal(select.value, 'zh-cn');
    select.value = 'en';
    select.dispatchEvent(new app.w.Event('input', { bubbles: true }));
    const save = () => [...doc.querySelectorAll('button')].find((item) => item.textContent === 'Save Tab');
    await until(() => save() && !save().disabled, 'language selection changed');
    save().click();
    await until(() => app.values.ui_language === 'en', 'device language saved');
    const write = app.requests.find((r) => r.path === '/api/config' && r.method === 'POST');
    assert.deepEqual(JSON.parse(write.body), { ui_language: 'en', _revisions: { system_ui: 0 } });
    assert.ok(doc.body.textContent.includes('Device interface language'));
    assert.deepEqual(app.errors, []);
  } finally {
    await app.close();
  }
});

test('Services manages voice settings without starting a conversation', async () => {
  const app = await setup(390, 'services');
  try {
    const doc = app.w.document;
    const button = (name) => [...doc.querySelectorAll('button')].find((item) => item.textContent === name);
    const toggle = [...doc.querySelectorAll('label')].find((label) => label.textContent === 'Xiaozhi voice');
    assert.equal(button('Start conversation'), undefined);
    assert.equal(toggle.querySelector('input').checked, true);
    const wake = [...doc.querySelectorAll('label')].find((label) => label.textContent.startsWith('Voice wake-up'));
    assert.equal(wake.querySelector('input').checked, true);
    await until(() => doc.body.textContent.includes('Listening locally'), 'wake detector active by default');
    wake.querySelector('input').click();
    await until(() => button('Save Tab') && !button('Save Tab').disabled, 'wake settings edited');
    button('Save Tab').click();
    await until(() => !doc.body.textContent.includes('Listening locally'), 'wake detector disabled');
    assert.equal(app.values.xiaozhi_wake_enabled, 'false');
    assert.deepEqual(app.errors, []);
  } finally {
    await app.close();
  }
});

test('Dialogs close on backdrop clicks but not on drags that end on the backdrop', async () => {
  const app = await setup(1440, 'schedules');
  try {
    const { w } = app;
    const newTask = () =>
      [...w.document.querySelectorAll('.page-header button')].find(
        (button) => button.textContent.includes('New task') && !button.disabled,
      );
    await until(newTask, 'schedules loaded');
    newTask().click();
    await until(() => w.document.querySelector('dialog[open] input'), 'editor opened');
    const dialog = w.document.querySelector('dialog[open]');
    const backdrop = { bubbles: true, clientX: -5, clientY: -5 };
    const input = dialog.querySelector('input');
    input.dispatchEvent(new w.PointerEvent('pointerdown', { bubbles: true }));
    dialog.dispatchEvent(new w.MouseEvent('click', backdrop));
    await delay(20);
    assert.equal(dialog.open, true, 'drag from inside must keep the dialog open');
    dialog.dispatchEvent(new w.PointerEvent('pointerdown', backdrop));
    dialog.dispatchEvent(new w.MouseEvent('click', backdrop));
    await until(() => !w.document.querySelector('dialog[open]'), 'backdrop click closes');
    assert.deepEqual(app.errors, []);
  } finally {
    await app.close();
  }
});

test('LLM settings and wizard use only the credential providers offered by firmware', async () => {
  for (const supported of [false, true]) {
    const app = await setup(390, 'llm', undefined, {
      llm_endpoint_provider: supported ? 'static' : undefined,
    });
    try {
      const doc = app.w.document;
      const button = (name) => [...doc.querySelectorAll('button')].find((item) => item.textContent === name);
      const trial = () => button('Trial (OpenAI + Qwen)');
      await until(() => button('OpenAI'), 'LLM settings loaded');
      assert.equal(!!trial(), supported);
      if (supported) {
        trial().click();
        assert.match(doc.body.textContent, /device-chat/);
        assert.equal(doc.querySelector('input[type=password]'), null);
        await until(() => button('Save Tab') && !button('Save Tab').disabled, 'Trial save enabled');
        button('Save Tab').click();
        await until(() => app.values.llm_endpoint_provider === 'trial', 'Trial applied');
        assert.equal(app.values.llm_api_key, '');
        assert.equal(app.values.llm_base_url, '');
        assert.equal(app.values.llm_auth_type, '');
        assert.equal(app.values.llm_model, 'device-chat');
        assert.equal(app.values.llm_backend_type, 'openai_compatible');
      }
      app.w.location.hash = 'start';
      await until(() => doc.querySelector('.setup-body') && button('OpenAI'), 'wizard loaded');
      assert.equal(!!trial(), supported);
      if (supported) {
        assert.match(doc.body.textContent, /device-chat/);
        button('OpenAI').click();
        assert.equal(doc.querySelector('input[type=password]').value, '');
      }
      assert.deepEqual(app.errors, []);
    } finally {
      await app.close();
    }
  }
});

test('Mobile edits mount the save bar outside the page scroller', async () => {
  const app = await setup(390);
  try {
    await until(
      () => app.w.document.querySelectorAll('.form-field input').length > 0,
      'settings loaded',
    );
    assert.equal(app.w.document.querySelector('.app-footer .save-panel'), null);
    const input = app.w.document.querySelector('.form-field input');
    input.value = 'new-network';
    input.dispatchEvent(new app.w.Event('input', { bubbles: true }));
    await until(() => app.w.document.querySelector('.app-footer .save-panel'), 'save bar');
    assert.equal(app.w.document.querySelector('.app-main .save-panel'), null);
    const discard = [...app.w.document.querySelectorAll('.app-footer button')].find((button) =>
      button.textContent.includes('Discard'),
    );
    assert.ok(discard);
    discard.click();
    await until(
      () => !app.w.document.querySelector('.app-footer .save-panel'),
      'save bar dismissed',
    );
    assert.deepEqual(app.errors, []);
  } finally {
    await app.close();
  }
});

test('Basic settings resumes a pending configuration on a new page and tolerates a lost poll', async () => {
  let polls = 0;
  const device = {
    fetch({ path, url, respond, metadata, values }) {
      if (path === '/api/config') {
        const meta = metadata();
        if (polls < 2) meta.pending_operation_id = 31;
        return respond({ ...values, wifi_ssid: polls < 2 ? '' : 'enrolled', _meta: meta });
      }
      if (path === '/api/config/operations') {
        assert.equal(url.searchParams.get('operation_id'), '31');
        if (++polls === 1) throw new TypeError('channel changed');
        return respond({ operation_id: 31, ok: true, done: true, _meta: metadata() });
      }
    },
  };
  const app = await setup(390, 'basic', undefined, {}, device);
  try {
    const doc = app.w.document;
    assert.match(doc.body.textContent, /Connecting to Wi-Fi/);
    await until(() => doc.querySelector('.form-field input')?.value === 'enrolled', 'refreshed SSID');
    assert.equal(polls, 2);
    assert.equal(app.requests.some(r => r.method === 'POST'), false);
    assert.deepEqual(app.errors, []);
  } finally {
    await app.close();
  }
});

for (const lostResponse of [false, true]) {
  test(`First Wi-Fi failure keeps the saved password baseline (lost response: ${lostResponse})`, async () => {
    let writes = 0;
    let lostRead = false;
    const device = {
      fetch({ path, options, respond, metadata, values }) {
        if (path === '/api/status') {
          return respond({ boot_id: 'ui-test', wifi_connected: false, sta_ssid: values.wifi_ssid,
            sta_error: writes === 1 ? 'ESP_ERR_WIFI_PASSWORD' : '', ap_active: true, automation: {} });
        }
        if (path !== '/api/config') return;
        if (options.method === 'POST') {
          const patch = JSON.parse(options.body);
          ++writes;
          values.wifi_ssid = patch.wifi_ssid ?? values.wifi_ssid;
          values.wifi_password = patch.wifi_password ? '********' : '';
        }
        if (lostResponse && writes === 1 && options.method !== 'POST' && !lostRead) {
          lostRead = true;
          throw new app.w.TypeError('still reconnecting');
        }
        const meta = metadata();
        const wifi = meta.providers.find(item => item.id === 'wifi');
        wifi.revision = writes;
        if (writes === 1) Object.assign(wifi, { state: 'failed', retrying: true, error: 'ESP_ERR_WIFI_PASSWORD' });
        if (options.method === 'POST') {
          if (lostResponse && writes === 1) throw new TypeError('channel changed after commit');
          return respond({ operation_id: writes, ok: writes !== 1, done: true, error: wifi.error, _meta: meta }, 202);
        }
        return respond({ ...values, _meta: meta });
      },
    };
    const app = await setup(390, 'basic', undefined, {}, device);
    try {
      const doc = app.w.document;
      const fields = doc.querySelectorAll('.form-field input');
      const edit = (index, value) => {
        fields[index].value = value;
        fields[index].dispatchEvent(new app.w.Event('input', { bubbles: true }));
      };
      const save = () => [...doc.querySelectorAll('button')].find(button => button.textContent === 'Save Tab');
      edit(0, 'first');
      edit(1, 'test-password');
      save().click();
      await until(() => fields[1].value === '********', 'masked saved password');
      assert.match(doc.body.textContent, /Wi-Fi authentication failed/);
      assert.match(doc.body.textContent, /will retry/);
      assert.equal(writes, 1);
      edit(1, '');
      save().click();
      await until(() => writes === 2, 'password cleared');
      const posts = app.requests.filter(r => r.method === 'POST');
      assert.deepEqual(JSON.parse(posts[1].body), { wifi_password: '', _revisions: { wifi: 1 } });
      assert.deepEqual(app.errors, []);
    } finally {
      await app.close();
    }
  });
}

test('A late lease clears the enrollment failure before a later disconnect', async () => {
  let connected = false;
  let confirmed = false;
  const device = {
    fetch({ path, respond, metadata, values }) {
      if (path === '/api/status') {
        return respond({ boot_id: 'ui-test', wifi_connected: connected, sta_ssid: 'home',
          ip: '10.0.0.5', ap_active: true, automation: {} });
      }
      if (path === '/api/config') {
        const meta = metadata();
        confirmed ||= connected;
        Object.assign(meta.providers.find(item => item.id === 'wifi'), confirmed
          ? { state: 'applied', revision: 1, active_revision: 1 }
          : { state: 'failed', revision: 1, active_revision: 0, retrying: true, error: 'ESP_ERR_TIMEOUT' });
        return respond({ ...values, wifi_ssid: 'home', _meta: meta });
      }
    },
  };
  const app = await setup(390, 'basic', undefined, {}, device);
  try {
    const doc = app.w.document;
    assert.match(doc.body.textContent, /Connection timed out/);
    connected = true;
    doc.dispatchEvent(new app.w.Event('visibilitychange'));
    await until(() => confirmed && doc.body.textContent.includes('Connected to home'), 'late connection');
    connected = false;
    doc.dispatchEvent(new app.w.Event('visibilitychange'));
    await until(() => doc.body.textContent.includes('Connecting to Wi-Fi'), 'new attempt');
    assert.doesNotMatch(doc.body.textContent, /Connection timed out/);
    assert.deepEqual(app.errors, []);
  } finally {
    await app.close();
  }
});

test('Basic settings separates the current network from a failed switch after reopening', async () => {
  const device = {
    fetch({ path, respond, metadata, values }) {
      if (path === '/api/status') {
        return respond({ boot_id: 'ui-test', wifi_connected: true, sta_ssid: 'original',
          ip: '10.0.0.5', ap_active: true, automation: {} });
      }
      if (path === '/api/config') {
        const meta = metadata();
        Object.assign(meta.providers.find(item => item.id === 'wifi'), {
          state: 'failed', revision: 2, active_revision: 2, error: 'ESP_ERR_WIFI_PASSWORD',
        });
        return respond({ ...values, wifi_ssid: 'original', _meta: meta });
      }
    },
  };
  const app = await setup(390, 'basic', undefined, {}, device);
  try {
    const text = app.w.document.body.textContent;
    assert.match(text, /Connected to original at 10.0.0.5/);
    assert.match(text, /The last Wi-Fi change failed. Wi-Fi authentication failed/);
    assert.doesNotMatch(text, /will retry/);
    assert.deepEqual(app.errors, []);
  } finally {
    await app.close();
  }
});

for (const width of [390, 1440]) {
  test(`Web IM isolates new conversations and sends across repeated creation at ${width}px`, async () => {
    const histories = new Map();
    const device = {
      fetch({ path, options, respond }) {
        if (path === '/api/webim/sessions') {
          if (options.method !== 'POST') return respond({ items: [], has_more: false, next_cursor: 0, boot_id: 'ui-test' });
          const session = 'created-' + histories.size;
          histories.set(session, []);
          return respond({ session, title: session, source: 'web', activity_order: histories.size,
            can_send: true, run_state: 'idle', reply_channel: 'web' }, 201);
        }
        if (path === '/api/webim/send') {
          const { session, text } = JSON.parse(options.body);
          histories.get(session).push({ seq: 1, role: 'user', text }, { seq: 2, role: 'assistant', text: 'done' });
          return respond({ boot_id: 'ui-test', session_id: histories.size }, 202);
        }
        if (path.endsWith('/messages')) {
          const messages = histories.get(path.split('/').at(-2));
          return respond({ messages, total: messages.length, revision: 1, has_more: false, next_before: 0,
            run_state: 'idle', boot_id: 'ui-test' });
        }
      },
    };
    const app = await setup(width, 'webim', undefined, {}, device);
    try {
      const doc = app.w.document;
      for (const text of ['first', 'second', 'third']) {
        const fresh = [...doc.querySelectorAll('button')].find(button =>
          button.textContent === 'New conversation' || button.getAttribute('aria-label') === 'New conversation');
        fresh.click();
        assert.equal(doc.querySelectorAll('.chat-message').length, 0);
        const input = doc.querySelector('.chat-input');
        assert.equal(input.value, '');
        input.value = text;
        input.dispatchEvent(new app.w.Event('input', { bubbles: true }));
        const send = doc.querySelector('.chat-send');
        assert.equal(send.disabled, false);
        send.click();
        await until(() => doc.querySelector('.chat-message-assistant')?.textContent === 'done', 'reply received');
        assert.equal(doc.querySelector('.chat-message-user').textContent, text);
      }
      assert.equal(histories.size, 3);
      assert.deepEqual(app.errors, []);
    } finally {
      await app.close();
    }
  });
}

test('Web IM restores saved replies and notices without showing tool results as user bubbles', async () => {
  const messages = [
    { seq: 1, role: 'user', text: 'Check the board' },
    { seq: 2, role: 'user', text: '[detached:results]\n\n[detached:completed]\ntool: lua_exec\ncall_id: one\nresult:\n{"ok":true}' },
    { seq: 3, role: 'assistant', text: 'Board ready' },
  ];
  const app = await setup(1440, 'webim', undefined, {}, {
    fetch({ path, respond }) {
      if (path.endsWith('/messages')) {
        return respond({ messages, notices: [{ id: 1, after: 2, text: 'Connected' }],
          total: messages.length, revision: 1, has_more: false, next_before: 0,
          run_state: 'idle', boot_id: 'ui-test' });
      }
    },
  });
  try {
    const doc = app.w.document;
    await until(() => doc.querySelector('[data-role="assistant"]'), 'saved answer');
    assert.deepEqual([...doc.querySelectorAll('.chat-message')].map(row => [row.dataset.role, row.textContent]), [
      ['user', 'Check the board'],
      ['notice', 'Connected'],
      ['assistant', 'Board ready'],
    ]);
    assert.deepEqual(app.errors, []);
  } finally {
    await app.close();
  }
});

test('Web IM keeps ordinary drafts and confirms the current operation by text only', async () => {
  for (const text of ['确认 4821', '取消']) {
    const op = text === '取消'
      ? { api: 'storage.format_data', arguments: '{"data_root":"/data","restart":true}', detail: '/data' }
      : { api: 'system.restart', arguments: '{"delay_ms":500,"reason":"web test"}', detail: 'web test' };
    const app = await setup(390, 'webim', { request_id: 4294967295, code: 4821, api: op.api, arguments: op.arguments });
    try {
      if (text === '取消') {
        Object.defineProperty(app.w, 'sessionStorage', { get() { throw new Error('Storage disabled'); } });
      }
      const prompt = () => app.w.document.querySelector('[data-role="approval"]');
      await until(() => prompt()?.textContent.includes(op.detail), 'operation prompt');
      assert.ok(prompt().textContent.includes('确认 4821'));
      assert.equal(prompt().querySelector('button'), null);
      const input = app.w.document.querySelector('.chat-input');
      const send = value => {
        input.value = value;
        input.dispatchEvent(new app.w.Event('input', { bubbles: true }));
        app.w.document.querySelector('.chat-send').click();
      };
      for (const value of ['why?', '确认 4820']) {
        send(value);
        await until(() => !app.w.document.querySelector('.chat-send').disabled, 'reply rejected');
        assert.equal(input.value, value);
        assert.ok(prompt());
      }
      send(text);
      await until(() => !prompt(), 'decision accepted');
      const posts = app.requests.filter(r => r.method === 'POST');
      assert.equal(posts.length, 3);
      assert.ok(posts.every(r => r.path === '/api/webim/send'));
      const bodies = posts.map(r => JSON.parse(r.body));
      assert.equal(new Set(bodies.map(b => b.client_message_id)).size, 3);
      assert.equal(new Set(bodies.map(b => b.client_id)).size, 1);
      assert.match(bodies[0].client_id, /^[0-9a-f]{32}$/);
      assert.deepEqual(bodies.map(({ client_id, client_message_id, ...rest }) => rest),
        ['why?', '确认 4820', text].map(text => ({ session: 'one', files: [], request_id: 4294967295, boot_id: 'ui-test', text })));
    } finally {
      await app.close();
    }
  }
});

test('Mobile chat changes views without losing its draft; Enter adds a newline', async () => {
  const app = await setup(390, 'webim');
  try {
    await until(() => app.w.document.querySelector('.chat-input'), 'composer');
    await delay(80);
    const input = app.w.document.querySelector('.chat-input');
    input.value = 'Unsent draft';
    input.dispatchEvent(new app.w.Event('input', { bubbles: true }));
    const enter = new app.w.KeyboardEvent('keydown', {
      key: 'Enter',
      bubbles: true,
      cancelable: true,
    });
    input.dispatchEvent(enter);
    assert.equal(enter.defaultPrevented, false);
    app.w.document.querySelector('.shell-header [aria-label="Conversations"]').click();
    await until(() => app.w.document.querySelector('.chat-sessions'), 'conversation list');
    assert.equal(app.w.document.querySelector('.chat-conversation').hidden, true);
    app.w.document.querySelector('[aria-label="Back to conversation"]').click();
    await until(() => !app.w.document.querySelector('.chat-sessions'), 'back to conversation');
    assert.equal(app.w.document.querySelector('.chat-input').value, 'Unsent draft');
    assert.deepEqual(app.errors, []);
  } finally {
    await app.close();
  }
});

test('Visible viewport changes resize the shared shell without changing zoom', async () => {
  const app = await setup(390);
  try {
    const input = app.w.document.querySelector('.form-field input');
    input.focus();
    app.viewport.height = 420;
    app.viewport.dispatchEvent(new app.w.Event('resize'));
    await until(
      () => app.w.document.documentElement.style.getPropertyValue('--app-height') === '420px',
      'keyboard viewport',
    );
    assert.equal(app.w.document.documentElement.dataset.keyboard, 'true');
    app.viewport.scale = 1.5;
    app.viewport.height = 300;
    app.viewport.dispatchEvent(new app.w.Event('resize'));
    await delay(40);
    assert.equal(app.w.document.documentElement.style.getPropertyValue('--app-height'), '420px');
    assert.deepEqual(app.errors, []);
  } finally {
    await app.close();
  }
});

test('Desktop Enter keeps its send shortcut without intercepting Shift or IME', async () => {
  const app = await setup(1440, 'webim');
  try {
    const input = app.w.document.querySelector('.chat-input');
    for (const [options, prevented] of [
      [{}, true],
      [{ shiftKey: true }, false],
      [{ isComposing: true }, false],
    ]) {
      const event = new app.w.KeyboardEvent('keydown', {
        key: 'Enter',
        bubbles: true,
        cancelable: true,
        ...options,
      });
      input.dispatchEvent(event);
      assert.equal(event.defaultPrevented, prevented);
    }
    assert.equal(
      app.requests.filter((request) => request.method === 'POST').length,
      0,
      'Empty drafts are never sent',
    );
    assert.deepEqual(app.errors, []);
  } finally {
    await app.close();
  }
});

test('Saving memory keeps edits made during the request unsaved', async () => {
  const app = await setup(390, 'memory');
  let release;
  try {
    const input = app.w.document.querySelector('textarea[aria-label="User Info"]');
    assert.ok(input);
    const edit = (value) => {
      input.value = value;
      input.dispatchEvent(new app.w.Event('input', { bubbles: true }));
    };
    edit('Submitted memory');
    app.holdWrites(
      new Promise((resolve) => {
        release = resolve;
      }),
    );
    const save = () =>
      [...app.w.document.querySelectorAll('.app-footer button')].find(
        (button) => button.textContent === 'Save changes',
      );
    await until(() => save(), 'memory save actions');
    save().click();
    await until(
      () => app.requests.some((request) => request.path === '/api/files/upload'),
      'memory write',
    );
    edit('Still typing');
    release();
    await until(() => save() && !save().disabled, 'new edits remain unsaved');
    const write = app.requests.find((request) => request.path === '/api/files/upload');
    assert.equal(await write.body.text(), 'Submitted memory');
    [...app.w.document.querySelectorAll('.app-footer button')]
      .find((button) => button.textContent === 'Discard')
      .click();
    assert.equal(input.value, 'Submitted memory');
    assert.deepEqual(app.errors, []);
  } finally {
    release?.();
    await app.close();
  }
});

test('Memory page replays the long-term journal and rejects oversized profiles', async () => {
  const app = await setup(390, 'memory');
  try {
    const longTerm = () => app.w.document.querySelector('textarea[aria-label="Long-term Memory"]');
    await until(() => longTerm(), 'long-term memory rendered');
    assert.equal(longTerm().value, '# Global\n- Prefers green tea [preference]');
    assert.ok(longTerm().readOnly);

    const input = app.w.document.querySelector('textarea[aria-label="User Info"]');
    input.value = 'x'.repeat(8193);
    input.dispatchEvent(new app.w.Event('input', { bubbles: true }));
    const save = () =>
      [...app.w.document.querySelectorAll('.app-footer button')].find(
        (button) => button.textContent === 'Save changes',
      );
    await until(() => save(), 'memory save actions');
    save().click();
    await until(
      () => app.w.document.body.textContent.includes('8192-byte limit'),
      'oversized profile rejected',
    );
    assert.ok(!app.requests.some((request) => request.path === '/api/files/upload'));
    assert.deepEqual(app.errors, []);
  } finally {
    await app.close();
  }
});

test('File editor preserves newer text and confirms before discarding it', async () => {
  const app = await setup(390, 'files');
  let release;
  try {
    [...app.w.document.querySelectorAll('button')]
      .find((button) => button.textContent === 'Dev Mode')
      .click();
    app.w.document.querySelector('.file-entry-name').click();
    await until(
      () => app.w.document.querySelector('.file-editor-input')?.value === 'Original memory text',
      'file loaded',
    );
    const input = app.w.document.querySelector('.file-editor-input');
    assert.equal(input.closest('dialog').open, true);
    const edit = (value) => {
      input.value = value;
      input.dispatchEvent(new app.w.Event('input', { bubbles: true }));
    };
    edit('Submitted file');
    app.holdWrites(
      new Promise((resolve) => {
        release = resolve;
      }),
    );
    const save = () =>
      [...app.w.document.querySelectorAll('.file-editor-modal .modal-actions button')].find(
        (button) => button.textContent === 'Save',
      );
    save().click();
    await until(
      () => app.requests.some((request) => request.path === '/api/files/upload'),
      'file write',
    );
    edit('Newer file text');
    release();
    await until(() => save() && !save().disabled, 'newer file stays editable');
    assert.equal(input.value, 'Newer file text');
    assert.equal(
      await app.requests.find((request) => request.path === '/api/files/upload').body.text(),
      'Submitted file',
    );
    app.w.confirm = () => false;
    app.w.document.querySelector('.file-editor-modal [aria-label="Close"]').click();
    assert.equal(input.closest('dialog').open, true);
    app.w.confirm = () => true;
    app.w.document.querySelector('.file-editor-modal [aria-label="Close"]').click();
    await until(() => !app.w.document.querySelector('.file-editor-input'), 'editor closed');
    assert.deepEqual(app.errors, []);
  } finally {
    release?.();
    await app.close();
  }
});

test('Single file upload displays progress and blocks concurrent writes', async () => {
  const app = await setup(1440, 'files');
  let release;
  try {
    const { w } = app;
    [...w.document.querySelectorAll('button')]
      .find((button) => button.textContent === 'Dev Mode')
      .click();
    const fileInput = [...w.document.querySelectorAll('input[type="file"]')].find(
      (input) => !input.webkitdirectory,
    );
    assert.ok(fileInput, 'single file input');
    const file = new w.File(['0123456789'], 'demo.bin');
    Object.defineProperty(fileInput, 'files', { value: [file], configurable: true });
    fileInput.dispatchEvent(new w.Event('change', { bubbles: true }));
    app.holdWrites(
      new Promise((resolve) => {
        release = resolve;
      }),
    );
    const uploadBtn = () =>
      [...w.document.querySelectorAll('button')].find((button) => button.textContent === 'Upload');
    uploadBtn().click();
    await until(
      () => w.document.body.textContent.includes('Uploading /demo.bin'),
      'upload progress shown',
    );
    assert.match(w.document.body.textContent, /50%/);
    assert.equal(uploadBtn().disabled, true);
    release();
    await until(
      () => !w.document.body.textContent.includes('Uploading /demo.bin'),
      'upload progress cleared',
    );
    assert.equal(uploadBtn().disabled, false);
    assert.match(w.document.body.textContent, /Upload completed/);
    assert.deepEqual(app.errors, []);
  } finally {
    release?.();
    await app.close();
  }
});

for (const page of ['llm', 'start']) {
  test(`Model discovery uses unsaved configuration and preserves manual input on ${page}`, async () => {
    const app = await setup(390, page);
    try {
      const { w } = app;
      await until(() => w.document.querySelector('.model-field input'), 'model field');
      const input = w.document.querySelector('.model-field input');
      const button = w.document.querySelector('.model-field .model-fetch-button');
      const edit = (element, value) => {
        element.value = value;
        element.dispatchEvent(new w.Event('input', { bubbles: true }));
      };
      edit(input, 'manual-model');
      const key = [...w.document.querySelectorAll('input')].find(
        (element) => element.type === 'password',
      );
      assert.ok(key, 'API key field');
      edit(key, 'unsaved-key');
      const writesBefore = app.requests.filter(
        (r) => r.path === '/api/config' && r.method === 'POST',
      ).length;
      button.click();
      await until(() => w.document.querySelector('.model-field [role="status"]'), 'models fetched');
      assert.equal(
        w.document.querySelectorAll('.model-field input').length,
        1,
        'one editable field',
      );
      assert.equal(w.document.querySelector('.model-field select'), null);
      input.focus();
      if (page === 'llm') {
        w.document.querySelector('.model-field button[aria-label="Choose a model"]').click();
      } else {
        input.dispatchEvent(new w.KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true }));
      }
      await until(
        () => w.document.querySelectorAll('.model-field [role="option"]').length === 2,
        'model suggestions',
      );
      assert.equal(input.value, 'manual-model', 'fetching never overwrites the model');
      assert.deepEqual(
        [...w.document.querySelectorAll('.model-field [role="option"]')].map((o) =>
          o.textContent.trim(),
        ),
        ['model-a', 'model-b'],
      );
      assert.equal(
        JSON.parse(app.requests.find((r) => r.path === '/api/llm/models').body).api_key,
        'unsaved-key',
      );
      assert.ok(
        app.requests.filter((r) => r.path === '/api/config' && r.method === 'POST').length ===
          writesBefore,
        'query does not save',
      );
      w.document.querySelector('.model-field [role="option"]').click();
      assert.equal(input.value, 'model-a', 'clicking a suggestion updates the same field');
      edit(input, '-b');
      await until(
        () => w.document.querySelectorAll('.model-field [role="option"]').length === 1,
        'filtered candidates',
      );
      input.dispatchEvent(new w.KeyboardEvent('keydown', { key: 'Enter', bubbles: true }));
      assert.equal(input.value, 'model-b', 'Enter selects the filtered candidate');
      edit(input, 'model-a');
      input.dispatchEvent(new w.KeyboardEvent('keydown', { key: 'Escape', bubbles: true }));
      assert.equal(input.value, 'model-a', 'closing the list preserves manual input');
      assert.equal(input.getAttribute('aria-expanded'), 'false');
      app.modelResponse(() => ({ status: 502, body: { error: 'unsupported' } }));
      button.click();
      await until(
        () => w.document.querySelector('.model-field [role="alert"]'),
        'discovery failure',
      );
      assert.match(
        w.document.querySelector('.model-field [role="alert"]').textContent,
        /does not support/,
      );
      assert.equal(input.value, 'model-a');
      edit(input, 'other-manual-model');
      assert.equal(input.value, 'other-manual-model');
      assert.deepEqual(app.errors, []);
    } finally {
      await app.close();
    }
  });
}

test('Changing discovery credentials clears candidates and ignores an older response', async () => {
  const app = await setup(390, 'llm');
  let release;
  try {
    const { w } = app;
    const button = w.document.querySelector('.model-field .model-fetch-button');
    const key = [...w.document.querySelectorAll('input')].find(
      (element) => element.type === 'password',
    );
    button.click();
    await until(() => w.document.querySelector('.model-field [role="status"]'), 'models fetched');
    const input = w.document.querySelector('.model-field input');
    input.dispatchEvent(new w.KeyboardEvent('keydown', { key: 'ArrowDown', bubbles: true }));
    await until(
      () => w.document.querySelector('.model-field [role="option"]'),
      'initial suggestions',
    );
    app.modelResponse(
      () =>
        new Promise((resolve) => {
          release = resolve;
        }),
    );
    button.click();
    await until(() => release, 'pending discovery');
    key.value = 'different-key';
    key.dispatchEvent(new w.Event('input', { bubbles: true }));
    assert.equal(w.document.querySelectorAll('.model-field [role="option"]').length, 0);
    release({ models: ['stale-model'], truncated: false });
    await delay(80);
    assert.equal(w.document.querySelectorAll('.model-field [role="option"]').length, 0);
    assert.equal(w.document.querySelector('.model-field [role="status"]'), null);
    app.modelResponse(() => ({ models: [], truncated: false }));
    button.click();
    await until(() => w.document.querySelector('.model-field [role="status"]'), 'empty list');
    assert.match(w.document.querySelector('.model-field [role="status"]').textContent, /No models/);
    assert.deepEqual(app.errors, []);
  } finally {
    release?.({ models: [], truncated: false });
    await app.close();
  }
});

test('Large file upload chunks by 32 KiB, retries transient failures and cleans up fatal errors', async () => {
  const app = await setup(1440, 'files');
  try {
    const { w } = app;
    [...w.document.querySelectorAll('button')]
      .find((button) => button.textContent === 'Dev Mode')
      .click();
    const fileInput = [...w.document.querySelectorAll('input[type="file"]')].find(
      (input) => !input.webkitdirectory,
    );
    const totalSize = 80 * 1024;
    const bytes = new Uint8Array(totalSize);
    for (let i = 0; i < totalSize; i++) bytes[i] = (i * 13 + 7) & 0xff;
    const file = new w.File([bytes], 'large.bin');

    const receivedChunks = new Map();
    let failedSecondChunkOnce = false;
    app.setUploadHandler(async (url, body) => {
      const offset = Number(url.searchParams.get('offset') ?? '0');
      if (offset === 32768 && !failedSecondChunkOnce) {
        failedSecondChunkOnce = true;
        return { networkError: true };
      }
      receivedChunks.set(offset, new Uint8Array(await body.arrayBuffer()));
      return { status: 200 };
    });

    Object.defineProperty(fileInput, 'files', { value: [file], configurable: true });
    fileInput.dispatchEvent(new w.Event('change', { bubbles: true }));
    const uploadBtn = () =>
      [...w.document.querySelectorAll('button')].find((button) => button.textContent === 'Upload');
    uploadBtn().click();
    await until(
      () => w.document.body.textContent.includes('Upload completed'),
      'chunked upload complete',
    );

    const uploads = app.requests.filter((request) => request.path === '/api/files/upload');
    assert.deepEqual(
      uploads.map((request) => request.search),
      [
        '?path=%2Flarge.bin&offset=0&total=81920',
        '?path=%2Flarge.bin&offset=32768',
        '?path=%2Flarge.bin&offset=32768',
        '?path=%2Flarge.bin&offset=65536',
      ],
    );
    const reassembled = new Uint8Array(totalSize);
    for (const [offset, chunk] of receivedChunks) reassembled.set(chunk, offset);
    assert.deepEqual(reassembled, bytes);

    // Non-retryable 507 on a later chunk stops immediately and deletes partial file.
    app.requests.length = 0;
    app.setUploadHandler(async (url) => {
      const offset = Number(url.searchParams.get('offset') ?? '0');
      if (offset === 32768) {
        return { status: 507, body: { error: 'Insufficient storage space' } };
      }
      return { status: 200 };
    });
    Object.defineProperty(fileInput, 'files', { value: [file], configurable: true });
    fileInput.dispatchEvent(new w.Event('change', { bubbles: true }));
    uploadBtn().click();
    await until(
      () => w.document.body.textContent.includes('Insufficient storage space'),
      'insufficient storage toast shown',
    );
    assert.ok(
      app.requests.some(
        (request) => request.path === '/api/files' && request.method === 'DELETE',
      ),
      'partial upload cleaned up on failure',
    );
    assert.deepEqual(app.errors, []);
  } finally {
    await app.close();
  }
});

test('ConnectionOverlay opens only after 3 consecutive status poll failures', async () => {
  const app = await setup(1440, 'status');
  try {
    const { w } = app;
    const refreshBtn = () =>
      [...w.document.querySelectorAll('button')].find(
        (button) => button.textContent === 'Reload Status',
      );
    await until(() => refreshBtn(), 'status page mounted');

    let failStatus = true;
    app.setStatusHandler(async () => {
      if (failStatus) throw new Error('Simulated timeout');
      return null;
    });

    refreshBtn().click();
    await delay(50);
    assert.equal(w.document.querySelector('.connection-dialog'), null, '1st failure stays connected');

    refreshBtn().click();
    await delay(50);
    assert.equal(w.document.querySelector('.connection-dialog'), null, '2nd failure stays connected');

    refreshBtn().click();
    await until(
      () => w.document.querySelector('.connection-dialog'),
      '3rd failure opens ConnectionOverlay',
    );

    failStatus = false;
    w.document.querySelector('.connection-dialog button').click();
    await until(
      () => !w.document.querySelector('.connection-dialog'),
      'successful retry closes ConnectionOverlay',
    );
    assert.deepEqual(app.errors, []);
  } finally {
    await app.close();
  }
});
