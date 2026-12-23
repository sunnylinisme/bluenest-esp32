const $ = (id) => document.getElementById(id);
const STATUS_POLL_MS = 2000;
let formHydrated = false;

function setMessage(text, tone = 'info') {
  const message = $('message');
  message.textContent = text;
  message.dataset.tone = tone;
}

function setBusy(id, busy, busyLabel) {
  const button = $(id);
  if (!button.dataset.label) button.dataset.label = button.textContent;
  button.dataset.busy = busy ? 'true' : 'false';
  const requiresMqtt = button.dataset.requiresMqtt === 'true';
  const mqttConnected = document.body?.dataset?.mqttConnected === 'true';
  button.disabled = busy || (requiresMqtt && !mqttConnected);
  button.textContent = busy ? busyLabel : button.dataset.label;
}

// Server error keys that need a Traditional Chinese explanation instead of the raw key.
const API_ERROR_MESSAGES = {
  'out of memory': '裝置可用記憶體不足，請重新啟動後再試。',
  'save failed': '設定儲存失敗，請查看裝置日誌。',
  'status unavailable': '暫時無法讀取裝置狀態。',
  'scan unavailable': '暫時無法掃描 Wi-Fi。',
  'invalid config': '設定內容不正確，請確認各欄位。',
  'invalid JSON': '要求內容格式不正確。',
  'AP interface required': '請直接從本設定頁操作，或連上裝置的設定 Wi-Fi 後再試。',
  'reconnect unavailable': '目前無法重新連線。',
  'enrollment unavailable': '目前無法開始 iPhone 配對。',
  'enrollment is not ready': '配對尚未就緒，請稍後再試。',
  'confirmation required': '請輸入完整的確認文字。',
  'reset failed': '重設設定失敗。',
  'restart unavailable': '目前無法重新啟動裝置。',
  'restart failed': '重新啟動裝置失敗。',
  'enrollment failed': '開始 iPhone 配對失敗。',
  'all-data reset unavailable': '目前無法清除所有資料。',
  'mqtt test unavailable': '目前無法測試 MQTT 連線。',
  'mqtt test failed': '測試 MQTT 連線失敗。',
  'mqtt broker is not connected': 'MQTT 伺服器尚未連線。',
  'AP interface check failed': '無法確認設定網路，請重新連線裝置的設定 Wi-Fi。',
  'Failed to fetch': '裝置連線中斷，請確認 Wi-Fi 連線後再試。',
  'Load failed': '裝置連線中斷，請確認 Wi-Fi 連線後再試。',
  'phone limit reached': '已達 3 支手機上限。',
  'invalid phone settings': '名稱或離家延遲不正確，請確認輸入。',
  'phone settings save failed': '手機設定儲存失敗，請稍後再試。',
  mqtt_password_required:
    '變更曾成功連線的 MQTT 伺服器位址或連接埠時，不會將舊密碼傳送到新伺服器。請重新輸入 MQTT 密碼。',
};

async function api(path, options = {}) {
  const response = await fetch(path, {
    headers: { 'content-type': 'application/json' },
    cache: 'no-store',
    ...options,
  });
  const body = await response.json().catch(() => ({}));
  if (!response.ok) {
    throw new Error(API_ERROR_MESSAGES[body.error] || body.error || response.statusText);
  }
  return body;
}

const delay = (milliseconds) =>
  new Promise((resolve) => setTimeout(resolve, milliseconds));

function deviceSuffix(apSsid) {
  const match = String(apSsid || '').match(/([0-9a-f]{4})$/i);
  return match ? match[1].toLowerCase() : 'c6';
}

function iphoneBluetoothName(apSsid, deviceFamily) {
  return `IOS-ANCS-${deviceFamily}-${deviceSuffix(apSsid).toUpperCase()}`;
}

function recommendedClientId(apSsid, deviceFamily) {
  return `ios_ancs_${deviceFamily.toLowerCase()}_${deviceSuffix(apSsid)}`;
}

function recommendedBaseTopic(apSsid, deviceFamily) {
  return `ios-ancs/${deviceFamily.toLowerCase()}-${deviceSuffix(apSsid)}`;
}

function updateTile(id, state, value, detail) {
  $(id).dataset.state = state;
  $(`${id}-value`).textContent = value;
  $(`${id}-detail`).textContent = detail;
}


function mqttEndpoint(config) {
  const host = config.mqtt_host || '尚未設定 MQTT 伺服器';
  const port = Number(config.mqtt_port || 1883);
  return `${host}:${port} · ${config.mqtt_tls ? 'TLS' : 'TCP'}`;
}

function mqttErrorDetail(system, config) {
  const endpoint = mqttEndpoint(config);
  const type = Number(system.mqtt_error_type || 0);
  const espError = Number(system.mqtt_last_esp_error || 0);
  const socketError = Number(system.mqtt_last_socket_errno || 0);
  const returnCode = Number(system.mqtt_connect_return_code || 0);
  const retrySeconds = Math.max(
    0,
    Math.round(Number(system.mqtt_retry_delay_ms || 0) / 1000),
  );
  const retry = retrySeconds > 0 ? ` · ${retrySeconds} 秒後重試` : '';

  if (type === 2) {
    if (returnCode === 4 || returnCode === 5) {
      return `${endpoint} · 使用者名稱或密碼遭拒${retry}`;
    }
    if (returnCode === 2) {
      return `${endpoint} · Client ID 遭拒${retry}`;
    }
    if (returnCode === 3) {
      return `${endpoint} · MQTT 伺服器無法使用${retry}`;
    }
    return `${endpoint} · MQTT 連線遭拒，代碼 ${returnCode}${retry}`;
  }

  if (type === 1 || espError || socketError) {
    if (espError === 32774 || socketError === 110) {
      return `${endpoint} · TCP 連線逾時${retry}`;
    }
    if (socketError === 111 || socketError === 61) {
      return `${endpoint} · 連接埠拒絕連線${retry}`;
    }
    if (socketError === 101 || socketError === 113) {
      return `${endpoint} · ESP32 無法透過目前網路連到伺服器${retry}`;
    }
    return `${endpoint} · 傳輸錯誤 ESP ${espError}, socket ${socketError}${retry}`;
  }

  return `${endpoint}${retry}`;
}

function hydrateForm(status, apName, deviceFamily) {
  if (formHydrated) return;
  const config = status.config || {};
  $('wifi-ssid-manual').value = config.wifi_ssid || '';
  $('mqtt-host').value = config.mqtt_host || '';
  $('mqtt-port').value = config.mqtt_port || 1883;
  $('mqtt-username').value = config.mqtt_username || '';
  $('mqtt-tls').checked = Boolean(config.mqtt_tls);
  $('mqtt-client-id').value =
    config.mqtt_client_id || recommendedClientId(apName, deviceFamily);
  $('mqtt-base-topic').value =
    config.mqtt_base_topic || recommendedBaseTopic(apName, deviceFamily);
  formHydrated = true;
}

const phoneRows = new Map();
let phoneListReady = false;
let delayHydrated = false;
let delaySaved = 120;
let delayDirty = false;

function renderPhones(status) {
  const phones = status.phones || [];
  const list = $('phone-list');
  if (!phoneListReady) { list.replaceChildren(); phoneListReady = true; }
  const liveIds = new Set(phones.map(phone => phone.id));
  for (const [id, row] of phoneRows) {
    if (!liveIds.has(id)) { row.wrap.remove(); phoneRows.delete(id); }
  }
  $('phone-count').textContent = phones.length + ' / ' + (status.max_phones || 4) + ' 支';
  delaySaved = status.away_delay_seconds || 120;
  if (!delayHydrated || (!delayDirty && document.activeElement !== $('away-delay'))) {
    $('away-delay').value = delaySaved;
  }
  delayHydrated = true;
  let empty = $('phones-empty');
  if (!phones.length && !empty) {
    empty = document.createElement('p'); empty.id = 'phones-empty';
    empty.textContent = '尚未配對手機。按「新增手機配對」開始。'; list.appendChild(empty);
  } else if (phones.length && empty) empty.remove();
  for (const phone of phones) {
    let row = phoneRows.get(phone.id);
    if (!row) {
      const wrap = document.createElement('div'); wrap.className = 'phone-row';
      const heading = document.createElement('div'); heading.className = 'phone-heading';
      const title = document.createElement('strong'); const state = document.createElement('span'); state.className = 'phone-state';
      heading.append(title, state);
      const controls = document.createElement('div'); controls.className = 'phone-name-row';
      const input = document.createElement('input'); input.maxLength = 64; input.autocomplete = 'off';
      input.setAttribute('aria-label', '手機名稱 ' + phone.id.slice(-4));
      const save = document.createElement('button'); save.type = 'button'; save.className = 'button button-secondary'; save.textContent = '儲存名稱';
      const unpair = document.createElement('button'); unpair.type = 'button'; unpair.className = 'button button-danger'; unpair.textContent = '解除配對';
      const detail = document.createElement('p'); detail.className = 'phone-detail';
      controls.append(input, save, unpair); wrap.append(heading, controls, detail); list.appendChild(wrap);
      row = {wrap, title, state, input, save, detail, dirty: false, saved: phone.name};
      input.value = phone.name;
      input.addEventListener('input', () => { row.dirty = input.value !== row.saved; });
      save.addEventListener('click', async () => {
        const name = input.value.trim();
        if (!name || new TextEncoder().encode(name).length > 64) { setMessage('請輸入手機名稱，最多 64 bytes（約 21 個中文字）。', 'error'); return; }
        save.disabled = true; save.textContent = '儲存中';
        try {
          await api('/api/phones', {method: 'POST', body: JSON.stringify({id: phone.id, name})});
          row.saved = name; row.dirty = false;
          setMessage('手機名稱已儲存，HA 名稱會同步更新。', 'success'); await loadStatus();
        } catch (error) { setMessage(API_ERROR_MESSAGES[error.message] || error.message, 'error'); }
        finally { save.disabled = false; save.textContent = '儲存名稱'; }
      });
      unpair.addEventListener('click', async () => {
        if (!window.confirm('確定解除「' + row.saved + '」的配對？\n解除後這支手機需要重新配對才能再偵測。')) return;
        unpair.disabled = true; unpair.textContent = '解除中';
        try {
          await api('/api/phones', {method: 'POST', body: JSON.stringify({id: phone.id, unpair: true})});
          setMessage('已送出解除配對；完成後這支手機會從清單與 HA 移除。', 'success'); await loadStatus();
        } catch (error) { setMessage(API_ERROR_MESSAGES[error.message] || error.message, 'error'); }
        finally { unpair.disabled = false; unpair.textContent = '解除配對'; }
      });
      row.unpair = unpair;
      phoneRows.set(phone.id, row);
    }
    row.title.textContent = phone.name;
    row.saved = phone.name;
    if (!row.dirty && document.activeElement !== row.input) row.input.value = phone.name;
    row.state.textContent = phone.state === 'home' ? '在家' : phone.state === 'not_home' ? '離家' : '確認中';
    row.state.dataset.state = phone.state;
    row.unpair.disabled = !!phone.unpair_pending;
    row.detail.textContent = phone.unpair_pending ? '正在解除此手機配對' : phone.connected ? '藍牙已連線' + signalText(phone.rssi, -70, -85) : phone.away_remaining_seconds > 0
      ? '藍牙未連線・' + phone.away_remaining_seconds + ' 秒後判定離家' : '藍牙未連線';
  }
}

function signalText(rssi, good, fair) {
  if (!rssi) return '';
  return '・訊號' + (rssi >= good ? '良好' : rssi >= fair ? '普通' : '偏弱') + '（' + rssi + ' dBm）';
}

function applyStatus(status) {
  const runtime = status.runtime || {}, system = status.system || {}, config = status.config || {};
  const phones = status.phones || [];
  const apName = runtime.ap_ssid || 'BlueNest-Setup';
  const family = status.device_family || 'ESP32';
  $('device-name').textContent = apName + ' · ' + (status.firmware_version || '');
  if (document.body?.dataset) document.body.dataset.mqttConnected = system.mqtt_connected ? 'true' : 'false';
  updateTile('status-wifi', runtime.sta_has_ip ? 'ready' : 'pending', runtime.sta_has_ip ? '已連線' : '連線中', (config.wifi_ssid || '尚未設定 Wi-Fi') + signalText(runtime.wifi_rssi, -65, -75));
  updateTile('status-mqtt', system.mqtt_connected ? 'ready' : 'pending', system.mqtt_connected ? '已連線' : '尚未連線', system.mqtt_connected ? mqttEndpoint(config) : mqttErrorDetail(system, config));
  const connected = phones.filter(phone => phone.connected).length;
  const home = phones.filter(phone => phone.state === 'home').length;
  updateTile('status-ble', connected ? 'ready' : 'neutral', connected + ' 支已連線', phones.length + ' 支已配對・最多 ' + (status.max_phones || 4) + ' 支');
  updateTile('status-home', home ? 'ready' : 'neutral', home + ' 支在家', '離家延遲 ' + (status.away_delay_seconds || 120) + ' 秒');
  renderPhones(status);
  hydrateForm(status, apName, family);
  $('ota-upload').disabled = status.ota_supported === false;
  $('ota-status').textContent = status.ota_supported === false
    ? '此裝置需先用刷機頁刷入一次新版才能線上更新。' : '';
  const enrollment = Number(system.enrollment_remaining_seconds || 0);
  $('ble-guidance').textContent = enrollment ? '請在手機的藍牙設定選取 BlueNest 開頭的裝置，再按「配對」。剩餘 ' + enrollment + ' 秒。' : '既有手機會自動重新連線；新增手機請按上方按鈕。';
  const enroll = $('start-enrollment');
  if (enroll.dataset.busy !== 'true') {
    enroll.disabled = phones.length >= (status.max_phones || 4);
    enroll.textContent = phones.length >= (status.max_phones || 4) ? '已達手機數量上限' : enrollment ? '重新開始配對' : '新增手機配對';
    enroll.dataset.label = enroll.textContent;
  }
  $('wifi-password-help').textContent = config.wifi_password_configured ? '已有儲存的密碼，僅在變更時重新輸入。' : '無密碼的網路請留空。';
  $('mqtt-password-help').textContent = config.mqtt_password_configured ? '密碼已儲存，留空可保留。變更伺服器位址或連接埠時須重新輸入。' : 'MQTT 伺服器不需密碼時請留空。';
  $('mqtt-ca-help').textContent = config.mqtt_ca_configured ? 'CA 憑證已儲存，留空可保留。' : '開啟 TLS 時需要 CA 憑證。';
  toggleTlsField();
}

async function loadStatus() {
  const status = await fetch('/api/status', { cache: 'no-store' }).then((response) => {
    if (!response.ok) throw new Error(API_ERROR_MESSAGES[response.statusText] || '無法讀取裝置狀態。');
    return response.json();
  });
  applyStatus(status);
  return status;
}

function toggleTlsField() {
  $('mqtt-ca-field').hidden = !$('mqtt-tls').checked;
}

async function runButton(id, busyLabel, action) {
  setBusy(id, true, busyLabel);
  try {
    await action();
  } catch (error) {
    setMessage(API_ERROR_MESSAGES[error.message] || error.message || '無法處理要求。', 'error');
  } finally {
    setBusy(id, false, busyLabel);
    loadStatus().catch(() => {});
  }
}

async function waitForMqttResult(maxAttempts = 16) {
  let latest = null;
  for (let attempt = 0; attempt < maxAttempts; attempt += 1) {
    await delay(1000);
    latest = await loadStatus();
    if (latest.system?.mqtt_connected) return latest;
    if (
      Number(latest.system?.mqtt_last_error_at_ms || 0) > 0 &&
      !latest.system?.mqtt_connecting
    ) {
      throw new Error(mqttErrorDetail(latest.system, latest.config || {}));
    }
  }
  throw new Error(
    latest
      ? `未收到 MQTT 伺服器回應。 ${mqttErrorDetail(latest.system || {}, latest.config || {})}`
      : '未收到 MQTT 伺服器回應。',
  );
}

$('refresh-status').addEventListener('click', () => runButton('refresh-status', '確認中', async () => {
  await loadStatus();
  setMessage('已重新讀取目前連線狀態。', 'success');
}));

$('scan-wifi').addEventListener('click', () => runButton('scan-wifi', '掃描中', async () => {
  const result = await fetch('/api/wifi/scan').then((response) => {
    if (!response.ok) throw new Error(response.statusText);
    return response.json();
  });
  const select = $('wifi-ssid');
  select.innerHTML = '';
  const aps = result.aps || [];
  if (aps.length === 0) {
    const option = document.createElement('option');
    option.value = '';
    option.textContent = '找不到 Wi-Fi 網路';
    select.appendChild(option);
    setMessage('找不到 Wi-Fi，可直接輸入 SSID。', 'error');
    return;
  }
  for (const ap of aps) {
    const option = document.createElement('option');
    option.value = ap.ssid;
    option.textContent = `${ap.ssid} · ${ap.rssi} dBm`;
    select.appendChild(option);
  }
  $('wifi-ssid-manual').value = '';
  setMessage(`${aps.length} 個 Wi-Fi 網路已找到。`, 'success');
}));

$('wifi-ssid').addEventListener('change', () => {
  if ($('wifi-ssid').value) $('wifi-ssid-manual').value = '';
});

$('wifi-ssid-manual').addEventListener('input', () => {
  if ($('wifi-ssid-manual').value.trim()) $('wifi-ssid').value = '';
});

$('mqtt-tls').addEventListener('change', toggleTlsField);

$('mqtt-config').addEventListener('submit', async (event) => {
  event.preventDefault();
  const ssid = $('wifi-ssid-manual').value.trim() || $('wifi-ssid').value;
  if (!ssid) {
    setMessage('請掃描要連線的 Wi-Fi，或直接輸入 SSID。', 'error');
    $('wifi-ssid').focus();
    return;
  }

  const payload = {
    wifi_ssid: ssid,
    wifi_password: $('wifi-password').value,
    mqtt_host: $('mqtt-host').value.trim(),
    mqtt_port: Number($('mqtt-port').value),
    mqtt_username: $('mqtt-username').value.trim(),
    mqtt_password: $('mqtt-password').value,
    mqtt_tls: $('mqtt-tls').checked,
    mqtt_ca: $('mqtt-ca').value.trim(),
    mqtt_client_id: $('mqtt-client-id').value.trim(),
    mqtt_base_topic: $('mqtt-base-topic').value.trim(),
  };

  await runButton('save-connect', '儲存中', async () => {
    await api('/api/config', { method: 'POST', body: JSON.stringify(payload) });
    formHydrated = false;
    setMessage('設定已儲存，正在連線。設定入口會保留 10 分鐘供測試；若連線失敗，會自動重新開啟設定 Wi-Fi，並在本頁顯示原因。', 'success');
    setTimeout(() => loadStatus().catch(() => {}), 1200);
  });
});

$('mqtt-test').addEventListener('click', () => runButton('mqtt-test', '確認連線中', async () => {
  await api('/api/mqtt/test', { method: 'POST', body: '{}' });
  setMessage('正在確認 MQTT 連線結果。', 'info');
  await waitForMqttResult();
  setMessage('MQTT 已連線，Home Assistant 裝置探索資訊已發布。', 'success');
}));

$('start-enrollment').addEventListener('click', () => runButton('start-enrollment', '開始配對中', async () => {
  await api('/api/ble/enroll', { method: 'POST', body: '{}' });
  const status = await loadStatus();
  void status;
  setMessage('已開始配對。請在手機的藍牙設定選取 BlueNest 開頭的裝置，再按「配對」。', 'success');
}));

$('away-delay').addEventListener('input', () => {
  delayDirty = Number($('away-delay').value) !== delaySaved;
});
$('save-delay').addEventListener('click', () => runButton('save-delay', '儲存中', async () => {
  const seconds = Number($('away-delay').value);
  if (!Number.isInteger(seconds) || seconds < 1 || seconds > 3600) throw new Error('離家延遲請輸入 1～3600 秒。');
  await api('/api/phones', {method: 'POST', body: JSON.stringify({away_delay_seconds: seconds})});
  delayDirty = false;
  await loadStatus();
  setMessage('離家延遲已儲存。', 'success');
}));

$('restart').addEventListener('click', () => runButton('restart', '正在要求重新啟動', async () => {
  await api('/api/restart', { method: 'POST', body: '{}' });
  setMessage('已要求裝置重新啟動。', 'success');
}));

$('reset-provisioning').addEventListener('click', () => {
  const confirmation = $('reset-confirmation').value;
  if (confirmation !== 'RESET PROVISIONING') {
    setMessage('請完整輸入 RESET PROVISIONING。', 'error');
    return;
  }
  runButton('reset-provisioning', '重設中', async () => {
    await api('/api/reset', {
      method: 'POST',
      body: JSON.stringify({ confirmation }),
    });
    $('reset-confirmation').value = '';
    formHydrated = false;
    setMessage('已重設 Wi-Fi 與 MQTT 設定。', 'success');
  });
});

$('reset-all-data').addEventListener('click', () => {
  const confirmation = $('reset-all-confirmation').value;
  if (confirmation !== 'RESET ALL DATA') {
    setMessage('請完整輸入 RESET ALL DATA。', 'error');
    return;
  }
  if (!window.confirm('確定完整重置？所有手機配對都會解除，需要重新設定 Wi-Fi、MQTT 並重新配對每支手機。')) return;
  runButton('reset-all-data', '重置中', async () => {
    await api('/api/reset', {
      method: 'POST',
      body: JSON.stringify({ confirmation, scope: 'all' }),
    });
    $('reset-all-confirmation').value = '';
    setMessage('已開始完整重置，裝置將重新啟動。請改連裝置的設定 Wi-Fi（http://192.168.4.1）重新設定。', 'success');
  });
});

loadStatus().catch((error) => setMessage(API_ERROR_MESSAGES[error.message] || error.message || '無法讀取裝置狀態。', 'error'));

if (typeof window !== 'undefined') {
  window.setInterval(() => {
    if (!document.hidden) loadStatus().catch(() => {});
  }, STATUS_POLL_MS);
}

$('ota-upload').addEventListener('click', () => runButton('ota-upload', '上傳中', async () => {
  const file = $('ota-file').files[0];
  if (!file) throw new Error('請先選擇韌體檔（.app.bin）。');
  const response = await fetch('/api/ota', {
    method: 'POST', body: file, cache: 'no-store',
    headers: { 'content-type': 'application/octet-stream' },
  });
  const body = await response.json().catch(() => ({}));
  if (!response.ok) throw new Error(body.error || response.statusText);
  setMessage(`已安裝 ${body.version}，裝置正在重新啟動，約 30 秒後自動重新整理。`, 'success');
  await delay(30000);
  location.reload();
}));
