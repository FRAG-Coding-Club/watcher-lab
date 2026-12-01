// Watcher Lab dashboard. Speaks WLP v1 (protocol/PROTOCOL.md) over a bridge WebSocket
// or directly over Web Serial. Data from "qemu" or "sim" platforms is always flagged.
const $ = (id) => document.getElementById(id);
const PREFIX = 'WLP1 ';
const NOT_MEASURED = {
  sim: 'SIMULATOR: every number on this page is invented. Use it to try the UI, not to judge the hardware.',
  qemu: 'QEMU: functional checks only. Timings come from an emulator and are NOT measurements of the ESP32-S3.',
  emu: 'Browser emulator: measured in the browser, not on the device.',
};

const state = {
  conn: null,
  hello: null,
  tests: [],
  selected: null,
  running: null,
  nextId: 1,
  pending: new Map(),
  results: loadResults(),
  blobs: new Map(),
  viz: null,
};

// ------------------------------------------------------------------ transports
class BridgeConn {
  constructor(url, onLine, onStatus) {
    this.ws = new WebSocket(url);
    this.ws.onmessage = (e) => {
      if (e.data.startsWith('#bridge ')) {
        const s = JSON.parse(e.data.slice(8));
        onStatus(s.status);
        if (s.status.startsWith('connected')) this.onDeviceUp?.();
      } else onLine(e.data);
    };
    this.ws.onclose = () => onStatus('bridge closed');
    this.ws.onerror = () => onStatus('bridge unreachable (is tools/lab.sh console running?)');
  }
  send(text) { this.ws.send(text); }
  async setBaud() {}
  close() { this.ws.close(); }
}

class SerialConn {
  static async open(onLine, onStatus) {
    const port = await navigator.serial.requestPort();
    await port.open({ baudRate: 115200, bufferSize: 1 << 16 });
    // DTR/RTS drive reset/boot on the Watcher's USB-UART bridge: keep them released.
    await port.setSignals({ dataTerminalReady: false, requestToSend: false });
    const c = new SerialConn();
    c.port = port; c.onLine = onLine; c.onStatus = onStatus;
    c.loop();
    onStatus('connected over Web Serial');
    return c;
  }
  async loop() {
    const dec = new TextDecoder();
    let buf = '';
    while (this.port.readable) {
      this.reader = this.port.readable.getReader();
      try {
        for (;;) {
          const { value, done } = await this.reader.read();
          if (done) break;
          buf += dec.decode(value, { stream: true });
          let i;
          while ((i = buf.indexOf('\n')) >= 0) {
            this.onLine(buf.slice(0, i).replace(/\r$/, ''));
            buf = buf.slice(i + 1);
          }
        }
      } catch (e) { this.onStatus('serial error: ' + e.message); }
      finally { this.reader.releaseLock(); }
      if (this.reopening) await this.reopening;
      else break;
    }
  }
  async send(text) {
    const w = this.port.writable.getWriter();
    await w.write(new TextEncoder().encode(text + '\n'));
    w.releaseLock();
  }
  async setBaud(rate) {
    this.reopening = (async () => {
      await this.reader?.cancel();
      await this.port.close();
      await this.port.open({ baudRate: rate, bufferSize: 1 << 16 });
      await this.port.setSignals({ dataTerminalReady: false, requestToSend: false });
    })();
    await this.reopening;
    this.reopening = null;
    this.loop();
  }
  close() { this.port.close(); }
}

// ------------------------------------------------------------------ protocol
function onLine(line) {
  const i = line.indexOf(PREFIX);
  if (i < 0) { log(line); return; }
  if (i > 0) log(line.slice(0, i));
  let m;
  try { m = JSON.parse(line.slice(i + PREFIX.length)); } catch { log('[bad WLP] ' + line); return; }
  if (m.t === 'res') {
    const p = state.pending.get(m.id);
    if (p) { state.pending.delete(m.id); m.ok ? p.resolve(m.data || {}) : p.reject(new Error(m.err)); }
  } else if (m.t === 'evt') onEvent(m);
  else if (m.t === 'blob') onBlob(m);
  else if (m.t === 'result') onResult(m);
}

function request(op, params = {}, timeout = 6000) {
  const id = state.nextId++;
  const msg = PREFIX + JSON.stringify({ id, op, ...params });
  return new Promise((resolve, reject) => {
    state.pending.set(id, { resolve, reject });
    state.conn.send(msg);
    setTimeout(() => { if (state.pending.delete(id)) reject(new Error(op + ' timed out')); }, timeout);
  });
}

async function handshake() {
  for (let i = 0; i < 8; i++) {
    try { state.hello = await request('hello', {}, 2500); break; } catch { /* device may still be booting */ }
  }
  if (!state.hello) { setStatus('no response from device'); return; }
  const { tests } = await request('list');
  state.tests = tests;
  renderDevice();
  renderCatalog();
  $('runAllBtn').disabled = false;
  $('baudSel').value = String(state.hello.baud || 115200);
  $('baudSel').disabled = state.hello.platform !== 'hw';  // baud is meaningless over QEMU/sim TCP
}

// Link speed: the device switches after acknowledging; Web Serial reopens the port at the new
// rate, and the bridge follows the switch on its own.
$('baudSel').onchange = async () => {
  const rate = Number($('baudSel').value);
  try {
    await request('baud', { rate });
    await state.conn.setBaud(rate);
    await new Promise((r) => setTimeout(r, 200));
    state.hello = await request('hello');
    setStatus(`link at ${rate} baud`);
  } catch (e) {
    setStatus('baud switch failed: ' + e.message);
  }
};

// ------------------------------------------------------------------ connection UI
function setStatus(s) { $('connStatus').textContent = s; }

$('bridgeUrl').value = `ws://${location.host || 'localhost:8800'}/ws`;
$('connMode').onchange = () => $('bridgeUrl').classList.toggle('hidden', $('connMode').value !== 'bridge');
$('connectBtn').onclick = async () => {
  state.conn?.close?.();
  state.hello = null;
  if ($('connMode').value === 'serial') {
    if (!('serial' in navigator)) { setStatus('Web Serial needs Chrome or Edge'); return; }
    try { state.conn = await SerialConn.open(onLine, setStatus); handshake(); }
    catch (e) { setStatus('serial: ' + e.message); }
  } else {
    state.conn = new BridgeConn($('bridgeUrl').value, onLine, setStatus);
    state.conn.onDeviceUp = () => handshake();
  }
};

function renderDevice() {
  const h = state.hello;
  const banner = $('platformBanner');
  banner.className = 'banner ' + h.platform;
  banner.textContent = NOT_MEASURED[h.platform] || 'Real hardware: results are measurements.';
  $('deviceCard').classList.remove('muted');
  $('deviceCard').innerHTML =
    `<span class="chip ${h.platform}">${h.platform}</span> ${h.chip} ×${h.cores} @ ${h.cpu_mhz} MHz<br>` +
    `Flash ${h.flash_mb} MB · PSRAM ${h.psram_mb} MB · IDF ${h.idf}<br>` +
    `Firmware ${h.fw} · up ${(h.uptime_ms / 1000).toFixed(0)} s`;
}

function renderCatalog() {
  const root = $('catalog');
  root.innerHTML = '';
  const groups = {};
  for (const t of state.tests) (groups[t.group] ||= []).push(t);
  for (const [g, list] of Object.entries(groups)) {
    const div = document.createElement('div');
    div.className = 'group';
    div.innerHTML = `<p class="group-title">${g}</p>`;
    for (const t of list) {
      const row = document.createElement('div');
      row.className = 'test' + (t.available ? '' : ' unavailable') + (state.selected?.id === t.id ? ' active' : '');
      row.title = t.available ? t.desc : t.why_unavailable;
      const last = [...state.results].reverse().find((r) => r.test === t.id);
      row.innerHTML = `<span class="name">${t.title}</span>` +
        (last ? `<span class="chip ${last.status}">${last.status}</span>` : `<span class="chip">${t.kind}</span>`);
      row.onclick = () => select(t);
      div.appendChild(row);
    }
    root.appendChild(div);
  }
}

function select(t) {
  state.selected = t;
  $('stageTitle').textContent = `${t.title}  ·  ${t.id}`;
  $('stageDesc').textContent = t.available ? t.desc : `${t.desc} (Unavailable: ${t.why_unavailable})`;
  const form = $('argsForm');
  form.innerHTML = '';
  for (const [name, spec] of Object.entries(t.args || {})) {
    if (spec.type === 'choice') {
      const opts = spec.choices.map((c) => `<option value="${c}"${c === spec.default ? ' selected' : ''}>${c}</option>`).join('');
      form.insertAdjacentHTML('beforeend', `<label>${name}<select data-arg="${name}" data-kind="str">${opts}</select></label>`);
    } else if (spec.type === 'string') {
      form.insertAdjacentHTML('beforeend', `<label>${name}<input type="text" data-arg="${name}" data-kind="str" value="${spec.default}" style="width:110px"></label>`);
    } else {
      form.insertAdjacentHTML('beforeend',
        `<label>${name}<input type="number" data-arg="${name}" value="${spec.default}" min="${spec.min ?? ''}" max="${spec.max ?? ''}"></label>`);
    }
  }
  $('runBtn').disabled = !t.available || !!state.running;
  const pre = PRE_VIZ[ALIAS[t.id] || t.id];
  if (pre && t.available && !state.running) { $('viz').innerHTML = ''; state.viz = pre($('viz'), t); }
  renderCatalog();
}

// ------------------------------------------------------------------ running
$('runBtn').onclick = () => runTest(state.selected);
$('stopBtn').onclick = () => request('stop').catch(() => {});

function readArgs() {
  const args = {};
  for (const el of $('argsForm').querySelectorAll('[data-arg]')) args[el.dataset.arg] = el.dataset.kind === 'str' ? el.value : Number(el.value);
  return args;
}

let runResolve = null;
async function runTest(t, args) {
  if (!t?.available) return null;
  state.running = t.id;
  $('runBtn').disabled = true;
  $('stopBtn').disabled = false;
  setProgress(0, 'starting…');
  $('metrics').innerHTML = '';
  if (!PRE_VIZ[ALIAS[t.id] || t.id]) setupViz(t);
  const done = new Promise((r) => { runResolve = r; });
  try {
    await request('run', { test: t.id, args: args ?? readArgs() });
  } catch (e) {
    setProgress(0, 'error: ' + e.message);
    finish();
    return null;
  }
  return done;
}

function finish() {
  state.running = null;
  $('runBtn').disabled = !state.selected?.available;
  $('stopBtn').disabled = true;
}

function setProgress(pct, msg) {
  $('progressBar').style.width = pct + '%';
  $('progressMsg').textContent = msg || '';
}

function onEvent(e) {
  if (e.kind === 'progress') setProgress(e.pct, `${e.msg} (${e.pct}%)`);
  else { if (state.viz?.onEvent) state.viz.onEvent(e); if (state.running) setProgress(100, 'live'); }
}

function onBlob(b) {
  const key = `${b.stream}#${b.frame}`;
  let parts = state.blobs.get(key);
  if (!parts) { parts = []; state.blobs.set(key, parts); }
  parts[b.seq] = b.b64;
  if (parts.filter(Boolean).length === b.n) {
    state.blobs.delete(key);
    state.viz?.onBlob?.(b, parts.join(''));
  }
  for (const k of state.blobs.keys()) if (state.blobs.size > 8) state.blobs.delete(k);
}

function onResult(r) {
  r.time = new Date().toISOString();
  state.results.push(r);
  saveResults();
  renderResults();
  if (r.test === state.running || r.test === state.selected?.id) {
    setProgress(100, `${r.status} in ${r.duration_ms} ms`);
    renderMetrics(r);
  }
  state.viz?.onResult?.(r);
  finish();
  renderCatalog();
  runResolve?.(r);
  runResolve = null;
}

$('runAllBtn').onclick = async () => {
  $('runAllBtn').disabled = true;
  for (const t of state.tests) {
    if (!t.available || t.kind === 'stream' || t.kind === 'demo') continue;
    if (t.id === 'face.enroll') continue;  // it saves the face of whoever is in view: run it on its own
    select(t);
    await runTest(t, {});
  }
  $('runAllBtn').disabled = false;
};

// ------------------------------------------------------------------ metrics + results
const fmt = (v) => (Math.abs(v) >= 1000 ? v.toLocaleString(undefined, { maximumFractionDigits: 0 })
  : Math.abs(v) >= 10 ? v.toFixed(1) : v.toFixed(3).replace(/\.?0+$/, ''));

function renderMetrics(r) {
  const prev = [...state.results].reverse().find((x) => x !== r && x.test === r.test && x.platform === r.platform && x.status === 'pass');
  const nm = r.platform in NOT_MEASURED;
  const box = $('metrics');
  box.innerHTML = '';
  for (const m of r.metrics || []) {
    let delta = '';
    const pm = prev?.metrics?.find((x) => x.name === m.name);
    if (pm && pm.value && m.better) {
      const d = (m.value - pm.value) / Math.abs(pm.value) * 100;
      const good = (m.better === 'higher') === (d > 0);
      if (Math.abs(d) >= 0.5) delta = `<div class="delta ${good ? 'good' : 'bad'}">${d > 0 ? '+' : ''}${d.toFixed(1)}% vs last run</div>`;
    }
    box.insertAdjacentHTML('beforeend',
      `<div class="metric${nm ? ' notmeasured' : ''}" title="${nm ? 'not a measurement (' + r.platform + ')' : ''}">` +
      `<div class="label">${m.name.replaceAll('_', ' ')}</div>` +
      `<div class="value">${fmt(m.value)}<small>${m.unit || ''}</small></div>${delta}</div>`);
  }
  if (r.data) box.insertAdjacentHTML('beforeend', `<div class="metric" style="grid-column:1/-1"><div class="label">details</div><pre style="margin:6px 0 0;white-space:pre-wrap;font-size:12px">${escapeHtml(JSON.stringify(r.data, null, 1))}</pre></div>`);
  if (r.notes) box.insertAdjacentHTML('beforeend', `<div class="note" style="grid-column:1/-1">${escapeHtml(r.notes)}</div>`);
  if (r.error) box.insertAdjacentHTML('beforeend', `<div class="note err" style="grid-column:1/-1">${escapeHtml(r.error)}</div>`);
}

function metricsSummary(r) {
  return (r.metrics || []).slice(0, 4).map((m) => `${m.name} ${fmt(m.value)}${m.unit ? ' ' + m.unit : ''}`).join(' · ');
}

function renderResults() {
  const body = $('resultsBody');
  body.innerHTML = '';
  for (const r of [...state.results].reverse().slice(0, 200)) {
    body.insertAdjacentHTML('beforeend',
      `<tr><td>${new Date(r.time).toLocaleTimeString()}</td><td>${r.test}</td>` +
      `<td><span class="chip ${r.status}">${r.status}</span></td>` +
      `<td><span class="chip ${r.platform}">${r.platform}</span></td>` +
      `<td class="metrics-cell">${escapeHtml(metricsSummary(r))}</td></tr>`);
  }
}

function loadResults() { try { return JSON.parse(localStorage.getItem('watcherLabResults') || '[]'); } catch { return []; } }
function saveResults() { try { localStorage.setItem('watcherLabResults', JSON.stringify(state.results.slice(-500))); } catch { /* storage unavailable */ } }

function download(name, text, type) {
  const a = document.createElement('a');
  a.href = URL.createObjectURL(new Blob([text], { type }));
  a.download = name;
  a.click();
}
$('exportJson').onclick = () => download('watcher-lab-results.json', JSON.stringify({ device: state.hello, results: state.results }, null, 2), 'application/json');
$('exportMd').onclick = () => {
  const lines = ['# Watcher Lab results', '', '| Time | Test | Status | Source | Metrics |', '|---|---|---|---|---|'];
  for (const r of state.results) lines.push(`| ${r.time} | \`${r.test}\` | ${r.status} | ${r.platform}${r.platform in NOT_MEASURED ? ' (not a measurement)' : ''} | ${metricsSummary(r).replaceAll('|', '/')} |`);
  download('watcher-lab-results.md', lines.join('\n') + '\n', 'text/markdown');
};
$('clearResults').onclick = () => { state.results = []; saveResults(); renderResults(); renderCatalog(); };
$('clearLog').onclick = () => { $('log').textContent = ''; };

function log(s) {
  const el = $('log');
  el.textContent += s + '\n';
  if (el.textContent.length > 60000) el.textContent = el.textContent.slice(-40000);
  el.scrollTop = el.scrollHeight;
}
function escapeHtml(s) { return String(s).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c])); }

// ------------------------------------------------------------------ live visualizations
function canvas(w, h, cls = '') {
  const c = document.createElement('canvas');
  const dpr = window.devicePixelRatio || 1;
  c.width = w * dpr; c.height = h * dpr;
  c.style.width = w + 'px'; c.style.height = h + 'px';
  if (cls) c.className = cls;
  const g = c.getContext('2d');
  g.scale(dpr, dpr);
  return [c, g];
}

function stat(label) {
  const d = document.createElement('div');
  d.className = 'stat';
  d.innerHTML = `<b>–</b><span class="muted">${label}</span>`;
  return [d, (v) => { d.querySelector('b').textContent = v; }];
}

function lineChart(w, h, { min, max, unit }) {
  const [c, g] = canvas(w, h);
  const pts = [];
  return {
    el: c,
    push(v) {
      pts.push(v);
      if (pts.length > 240) pts.shift();
      g.clearRect(0, 0, w, h);
      g.strokeStyle = '#243041'; g.lineWidth = 1; g.fillStyle = '#8a99ad'; g.font = '11px sans-serif';
      for (let k = 0; k <= 4; k++) {
        const y = 8 + (h - 16) * k / 4;
        g.beginPath(); g.moveTo(36, y); g.lineTo(w, y); g.stroke();
        g.fillText(Math.round(max - (max - min) * k / 4) + (k === 0 ? ' ' + unit : ''), 0, y + 4);
      }
      g.strokeStyle = '#3ba7ff'; g.lineWidth = 2; g.beginPath();
      pts.forEach((p, i) => {
        const x = 36 + (w - 36) * i / 239;
        const y = 8 + (h - 16) * (1 - (Math.min(max, Math.max(min, p)) - min) / (max - min));
        i ? g.lineTo(x, y) : g.moveTo(x, y);
      });
      g.stroke();
    },
  };
}

const VIZ = {
  'himax.camera'(root) {
    const [c, g] = canvas(360, 360);
    c.style.borderRadius = '12px';
    const [fpsEl, setFps] = stat('frames/s delivered');
    const [kbEl, setKb] = stat('KB per JPEG');
    root.append(c, fpsEl, kbEl);
    let boxes = [], dims = { w: 240, h: 240 }, times = [];
    const img = new Image();
    return {
      onEvent(e) { if (e.kind === 'boxes') { boxes = e.boxes || []; dims = { w: e.w, h: e.h }; } },
      onBlob(b, b64) {
        setKb((b64.length * 0.75 / 1024).toFixed(1));
        img.onload = () => {
          g.drawImage(img, 0, 0, 360, 360);
          const sx = 360 / dims.w, sy = 360 / dims.h;
          g.lineWidth = 3; g.font = 'bold 14px sans-serif';
          for (const bx of boxes) {
            // SSCMA boxes are centre-based (x, y = centre).
            const x = (bx.x - bx.w / 2) * sx, y = (bx.y - bx.h / 2) * sy;
            g.strokeStyle = '#7cf0c4'; g.strokeRect(x, y, bx.w * sx, bx.h * sy);
            g.fillStyle = '#7cf0c4'; g.fillText(`#${bx.target} ${bx.score}%`, x + 4, y - 6 < 12 ? y + 16 : y - 6);
          }
          const now = performance.now();
          times.push(now);
          times = times.filter((t) => now - t < 2000);
          setFps((times.length / 2).toFixed(1));
        };
        img.src = 'data:image/jpeg;base64,' + b64;
      },
    };
  },
  'mic.spectrum'(root) {
    const [c, g] = canvas(560, 260);
    const [domEl, setDom] = stat('dominant Hz');
    root.append(c, domEl);
    return {
      onEvent(e) {
        if (e.kind !== 'spectrum') return;
        setDom(Math.round(e.dominant_hz));
        g.clearRect(0, 0, 560, 260);
        const n = e.bins.length, bw = 560 / n;
        e.bins.forEach((db, i) => {
          const v = Math.max(0, Math.min(1, (db + 90) / 90));
          const hgt = v * 240;
          const grad = g.createLinearGradient(0, 260, 0, 260 - hgt);
          grad.addColorStop(0, '#3ba7ff'); grad.addColorStop(1, '#7cf0c4');
          g.fillStyle = grad;
          g.fillRect(i * bw + 1, 250 - hgt, bw - 2, hgt);
        });
        g.fillStyle = '#8a99ad'; g.font = '11px sans-serif';
        g.fillText(`${e.f_lo} Hz`, 2, 258); g.fillText(`${e.f_hi / 1000} kHz (log scale)`, 450, 258);
      },
    };
  },
  'mic.level'(root) {
    const chart = lineChart(560, 220, { min: -90, max: 0, unit: 'dBFS' });
    const [lvlEl, setLvl] = stat('dBFS RMS');
    root.append(chart.el, lvlEl);
    return { onEvent(e) { if (e.name === 'rms_dbfs') for (const v of e.v) { chart.push(v); setLvl(v.toFixed(1)); } } };
  },
  'lcd.showcase'(root) {
    const chart = lineChart(560, 220, { min: 0, max: 60, unit: 'fps' });
    const [fEl, setF] = stat('LVGL frames/s');
    root.append(chart.el, fEl);
    return { onEvent(e) { if (e.name === 'fps') for (const v of e.v) { chart.push(v); setF(v.toFixed(0)); } } };
  },
  'touch.trace'(root) {
    const [c, g] = canvas(300, 300, 'round');
    const [nEl, setN] = stat('touch reports');
    root.append(c, nEl);
    let n = 0;
    return {
      onEvent(e) {
        if (e.kind !== 'touch') return;
        g.fillStyle = 'rgba(0,0,0,0.03)'; g.fillRect(0, 0, 300, 300);
        g.fillStyle = '#7cf0c4';
        for (let i = 0; i + 1 < e.xy.length; i += 2) {
          g.beginPath(); g.arc(e.xy[i] * 300 / 412, e.xy[i + 1] * 300 / 412, 3, 0, Math.PI * 2); g.fill();
        }
        n += e.xy.length / 2; setN(n);
      },
    };
  },
  'wake.word'(root) {
    const lamp = document.createElement('div');
    lamp.className = 'wake-lamp';
    lamp.textContent = 'listening…';
    const chart = lineChart(420, 180, { min: 0, max: 32, unit: 'ms/frame' });
    const list = document.createElement('div');
    list.className = 'wake-list muted';
    root.append(lamp, chart.el, list);
    let n = 0;
    return {
      onEvent(e) {
        if (e.kind === 'wake_ready') lamp.textContent = `say “${e.word.replace(',', ' ')}”`;
        if (e.kind === 'series' && e.name === 'frame_ms') for (const v of e.v) chart.push(v);
        if (e.kind === 'wake') {
          n++;
          lamp.classList.add('hit');
          lamp.textContent = `${e.word.replace(',', ' ')}!`;
          setTimeout(() => lamp.classList.remove('hit'), 900);
          list.insertAdjacentHTML('afterbegin', `<div>#${n} at ${(e.t_ms / 1000).toFixed(1)} s` +
            (e.onset_to_detect_ms != null ? ` · ${e.onset_to_detect_ms} ms after speech onset` : '') + '</div>');
        }
      },
    };
  },
  'knob.input'(root) {
    const [c, g] = canvas(260, 260, 'round');
    const [pEl, setP] = stat('position');
    const [bEl, setB] = stat('presses');
    root.append(c, pEl, bEl);
    let pos = 0, presses = 0, flash = 0;
    const draw = () => {
      g.clearRect(0, 0, 260, 260);
      g.strokeStyle = '#243041'; g.lineWidth = 14; g.beginPath(); g.arc(130, 130, 100, 0, Math.PI * 2); g.stroke();
      const a = -Math.PI / 2 + pos * Math.PI / 12;
      g.strokeStyle = flash > 0 ? '#ffb547' : '#3ba7ff';
      g.beginPath(); g.arc(130, 130, 100, -Math.PI / 2, a, pos < 0); g.stroke();
      g.fillStyle = '#e6edf5'; g.beginPath(); g.arc(130 + 100 * Math.cos(a), 130 + 100 * Math.sin(a), 10, 0, Math.PI * 2); g.fill();
    };
    draw();
    return {
      onEvent(e) {
        if (e.kind !== 'input') return;
        if (e.src === 'knob') pos = e.pos; else if (e.down) { presses++; flash = 1; setTimeout(() => { flash = 0; draw(); }, 200); }
        setP(pos); setB(presses); draw();
      },
    };
  },
};

// Views shown as soon as a test is selected (they need input before running).
const PRE_VIZ = {
  'wake.eval'(root, t) {
    root.innerHTML = `<div class="clip-tools">
      <p class="muted">Give the device a clip, then it runs WakeNet on it. Any audio file works; it is converted to 16 kHz mono here.</p>
      <div class="actions">
        <button class="btn" id="recBtn">Record 2.5 s from this computer</button>
        <label class="btn">Choose audio file<input type="file" id="clipFile" accept="audio/*" hidden></label>
      </div>
      <canvas id="clipWave" width="560" height="90"></canvas>
      <p id="clipMsg" class="muted"></p>
    </div>`;
    const msg = (m) => { root.querySelector('#clipMsg').textContent = m; };
    const go = async (audioBuf) => {
      const pcm = await to16kMono(audioBuf);
      drawWave(root.querySelector('#clipWave'), pcm);
      msg(`uploading ${(pcm.length / 16000).toFixed(1)} s…`);
      await uploadClip(pcm, (p) => msg(`uploading ${p}%`));
      msg('running WakeNet on the device…');
      const r = await runTest(t);
      const m = Object.fromEntries((r?.metrics || []).map((x) => [x.name, x.value]));
      msg(r?.status !== 'pass' ? `${r?.status}: ${r?.error || r?.notes}` :
        m.detected ? `Detected at ${Math.round(m.first_detect_at)} ms into the clip.` : 'Not detected.');
    };
    root.querySelector('#clipFile').onchange = async (e) => {
      const f = e.target.files[0];
      if (f) go(await decode(await f.arrayBuffer())).catch((err) => msg(err.message));
    };
    root.querySelector('#recBtn').onclick = async () => {
      try {
        const stream = await navigator.mediaDevices.getUserMedia({ audio: { echoCancellation: false, noiseSuppression: false, autoGainControl: false } });
        const rec = new MediaRecorder(stream);
        const chunks = [];
        rec.ondataavailable = (e) => chunks.push(e.data);
        rec.onstop = async () => {
          stream.getTracks().forEach((tr) => tr.stop());
          go(await decode(await new Blob(chunks).arrayBuffer())).catch((err) => msg(err.message));
        };
        rec.start();
        msg('recording… say the wake word now');
        setTimeout(() => rec.stop(), 2500);
      } catch (err) { msg('microphone: ' + err.message); }
    };
    return null;
  },
};

async function decode(arrayBuf) {
  const ctx = new AudioContext();
  try { return await ctx.decodeAudioData(arrayBuf); } finally { ctx.close(); }
}

async function to16kMono(buf) {
  const off = new OfflineAudioContext(1, Math.ceil(buf.duration * 16000), 16000);
  const src = off.createBufferSource();
  src.buffer = buf;
  src.connect(off.destination);
  src.start();
  const out = (await off.startRendering()).getChannelData(0);
  const pcm = new Int16Array(out.length);
  for (let i = 0; i < out.length; i++) pcm[i] = Math.max(-32768, Math.min(32767, Math.round(out[i] * 32767)));
  if (pcm.length > 15 * 16000) throw new Error('clip longer than 15 s');
  return pcm;
}

async function uploadClip(pcm, onPct) {
  const bytes = new Uint8Array(pcm.buffer);
  const CH = 1536, n = Math.ceil(bytes.length / CH);
  for (let seq = 0; seq < n; seq++) {
    let bin = '';
    for (const b of bytes.subarray(seq * CH, (seq + 1) * CH)) bin += String.fromCharCode(b);
    // Chunks are idempotent by seq: retry a few times if a line gets lost on the serial link.
    for (let attempt = 0; ; attempt++) {
      try { await request('upload', { seq, n, b64: btoa(bin) }, 5000); break; }
      catch (e) { if (attempt >= 3) throw e; }
    }
    onPct(Math.round((seq + 1) / n * 100));
  }
}

function drawWave(c, pcm) {
  const g = c.getContext('2d');
  g.clearRect(0, 0, c.width, c.height);
  g.strokeStyle = '#3ba7ff';
  g.beginPath();
  const step = Math.max(1, Math.floor(pcm.length / c.width));
  for (let x = 0; x < c.width; x++) {
    let mx = 0;
    for (let i = x * step; i < (x + 1) * step && i < pcm.length; i++) mx = Math.max(mx, Math.abs(pcm[i]));
    const h = mx / 32768 * c.height / 2;
    g.moveTo(x, c.height / 2 - h); g.lineTo(x, c.height / 2 + h);
  }
  g.stroke();
}

const ALIAS = { 'wake.custom': 'wake.word', 'face.id': 'himax.camera', 'face.enroll': 'himax.camera', 'wake.custom_eval': 'wake.eval' };
function setupViz(t) {
  const root = $('viz');
  root.innerHTML = '';
  const make = VIZ[ALIAS[t.id] || t.id];
  if (make) state.viz = make(root);
  else {
    root.innerHTML = `<div class="empty muted">${t.kind === 'demo' ? 'Watch and listen to the device.' : 'Running… results appear below.'}</div>`;
    state.viz = null;
  }
}

renderResults();
