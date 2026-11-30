// Glue between the WebAssembly UI (watcher_emu.wasm) and the page: framebuffer, input, backend.
(async () => {
  const $ = (id) => document.getElementById(id);
  const KEY = { NEXT: 1, PREV: 2, OK: 3, BACK: 4, DOWN: 5, UP: 6 };
  const W = 412, H = 412;
  let ws = null;

  const M = await WatcherEmu({
    onSend: (json) => { if (DEBUG) console.log('UI ->', json); if (ws && ws.readyState === 1) ws.send('WLP1 ' + json); },
    onLed: (r, g, b) => {
      const on = r + g + b > 0;
      const c = `rgb(${Math.min(255, r * 4)},${Math.min(255, g * 4)},${Math.min(255, b * 4)})`;
      $('led').style.fill = on ? c : '';
      $('led').style.filter = on ? `drop-shadow(0 0 2px ${c})` : '';
    },
    onNote: (what) => setStatus(what),
  });
  window.__emu = M;  // for debugging from the console
  const DEBUG = new URLSearchParams(location.search).has('debug');

  // ---------------------------------------------------------------- themes
  // Picker beside the device; ?theme=<key> picks one on load (else the last one used in this browser).
  {
    const sel = $('theme');
    const n = M._emu_theme_count();
    const key = (i) => M.UTF8ToString(M._emu_theme_key(i));
    for (let i = 0; i < n; i++) sel.add(new Option(M.UTF8ToString(M._emu_theme_name(i)), String(i)));
    const show = (i) => {
      sel.value = String(i);
      $('themeBlurb').textContent = M.UTF8ToString(M._emu_theme_blurb(i));
    };
    const pick = (i, remember) => {
      M._emu_theme(i);
      show(i);
      if (remember) { try { localStorage.setItem('watcherTheme', key(i)); } catch (e) {} }
    };
    let want = new URLSearchParams(location.search).get('theme');
    if (!want) { try { want = localStorage.getItem('watcherTheme'); } catch (e) {} }
    let start = 0;
    for (let i = 0; i < n; i++) if (key(i) === want) start = i;
    if (start) M._emu_theme(start);
    show(start);
    sel.addEventListener('change', () => { pick(+sel.value, true); sel.blur(); });
    // Picked on the device (About > Theme): follow it here and remember it like a pick from the list.
    M.onThemeSaved = (k) => {
      for (let i = 0; i < n; i++) if (key(i) === k) show(i);
      try { localStorage.setItem('watcherTheme', k); } catch (e) {}
    };
  }

  // ---------------------------------------------------------------- framebuffer
  const ctx = $('screen').getContext('2d');
  const img = ctx.createImageData(W, H);
  const fbPtr = M._emu_framebuffer();
  function frame() {
    if (M._emu_take_dirty()) {
      img.data.set(M.HEAPU8.subarray(fbPtr, fbPtr + W * H * 4));
      ctx.putImageData(img, 0, 0);
    }
    requestAnimationFrame(frame);
  }
  requestAnimationFrame(frame);

  // ---------------------------------------------------------------- input
  const canvas = $('screen');
  const pos = (e) => {
    const r = canvas.getBoundingClientRect();
    return [Math.round((e.clientX - r.left) * W / r.width), Math.round((e.clientY - r.top) * H / r.height)];
  };
  let down = false;
  canvas.addEventListener('pointerdown', (e) => { down = true; canvas.setPointerCapture(e.pointerId); M._emu_touch(...pos(e), 1); });
  canvas.addEventListener('pointermove', (e) => { if (down) M._emu_touch(...pos(e), 1); });
  canvas.addEventListener('pointerup', (e) => { down = false; M._emu_touch(...pos(e), 0); });

  const wheel = $('wheel');
  let acc = 0;
  const onWheel = (e) => {
    e.preventDefault();
    acc += e.deltaY;
    // ~one knob detent per mouse-wheel notch (deltaY is usually 100 per notch; trackpads send less).
    const STEP = e.deltaMode === 1 ? 3 : 90;
    while (Math.abs(acc) >= STEP) {
      M._emu_key(acc > 0 ? KEY.NEXT : KEY.PREV);
      acc -= Math.sign(acc) * STEP;
    }
  };
  wheel.addEventListener('wheel', onWheel, { passive: false });
  let holdTimer = null, held = false;
  wheel.addEventListener('pointerdown', () => {
    wheel.classList.add('down');
    M._emu_key(KEY.DOWN);  // raw press state (knob test app indicator + 4 s hold)
    held = false;
    holdTimer = setTimeout(() => { held = true; M._emu_key(KEY.BACK); }, 800);  // firmware: long_press_time 800 ms
  });
  const release = () => {
    if (!wheel.classList.contains('down')) return;
    wheel.classList.remove('down');
    clearTimeout(holdTimer);
    M._emu_key(KEY.UP);
    if (!held) M._emu_key(KEY.OK);
  };
  wheel.addEventListener('pointerup', release);
  wheel.addEventListener('pointerleave', release);
  window.addEventListener('keydown', (e) => {
    if (['INPUT', 'BUTTON', 'SELECT'].includes(e.target.tagName)) return;
    const k = { ArrowDown: KEY.NEXT, ArrowRight: KEY.NEXT, ArrowUp: KEY.PREV, ArrowLeft: KEY.PREV, Enter: KEY.OK, ' ': KEY.OK, Escape: KEY.BACK, Backspace: KEY.BACK }[e.key];
    if (k) { e.preventDefault(); if (k === KEY.OK && !e.repeat) M._emu_key(KEY.DOWN); M._emu_key(k); }
  });
  window.addEventListener('keyup', (e) => {
    if (['INPUT', 'BUTTON', 'SELECT'].includes(e.target.tagName)) return;
    if (e.key === 'Enter' || e.key === ' ') M._emu_key(KEY.UP);
  });
  // Size: the device is laid out at 11.196 px/mm (screen pixel-exact); scale it to fit or to ~real size.
  const DEV_W = 739, DEV_H = 801, PX_PER_MM = 412 / 36.8;
  function applyZoom() {
    const mode = $('zoom').value;
    let s = 1;
    if (mode === 'fit') s = Math.min(1, (window.innerHeight - 48) / DEV_H, (window.innerWidth - 32) / DEV_W);
    if (mode === 'actual') s = (96 / 25.4) / PX_PER_MM;  // CSS mm (browsers assume 96 CSS px per inch)
    $('device').style.transform = `scale(${s})`;
    $('stage').style.width = DEV_W * s + 'px';
    $('stage').style.height = DEV_H * s + 'px';
  }
  // On-page knob buttons (same keys as the physical knob). The knob drawing animates too.
  for (const b of document.querySelectorAll('.knob-pad button')) {
    b.addEventListener('click', () => {
      const k = Number(b.dataset.key);
      M._emu_key(k);
      if (k === KEY.OK || k === KEY.BACK) {
        wheel.classList.add('down');
        setTimeout(() => wheel.classList.remove('down'), k === KEY.BACK ? 500 : 120);
      }
    });
  }
  $('zoom').onchange = applyZoom;
  window.addEventListener('resize', applyZoom);
  applyZoom();

  // ---------------------------------------------------------------- backend (bridge WebSocket)
  function setStatus(s) { $('status').textContent = s; }
  function toWasm(line) {
    const n = M.lengthBytesUTF8(line) + 1;
    const p = M._malloc(n);
    M.stringToUTF8(line, p, n);
    M._emu_on_line(p);
    M._free(p);
  }

  // Camera frames arrive as base64 JPEG chunks; decode in the browser and hand RGB565 to the UI.
  const parts = new Map();
  const off = document.createElement('canvas');
  async function onBlob(m) {
    const key = m.stream + '#' + m.frame;
    if (!parts.has(key)) parts.set(key, []);
    const arr = parts.get(key);
    arr[m.seq] = m.b64;
    if (arr.filter(Boolean).length < m.n) return;
    parts.delete(key);
    for (const k of parts.keys()) if (parts.size > 6) parts.delete(k);
    if (m.mime !== 'image/jpeg') return;
    const bytes = Uint8Array.from(atob(arr.join('')), (c) => c.charCodeAt(0));
    const bmp = await createImageBitmap(new Blob([bytes], { type: 'image/jpeg' }));
    // Frames keep their own size, as on the device: 240x240 for himax.camera (sensor option 0), up to 640x480
    // for toy.mirror's raw frames. Anything bigger is scaled down to 240x240.
    const big = bmp.width * bmp.height > 640 * 480;
    const fw = big ? 240 : bmp.width, fh = big ? 240 : bmp.height;
    off.width = fw; off.height = fh;
    const c2 = off.getContext('2d', { willReadFrequently: true });
    c2.drawImage(bmp, 0, 0, fw, fh);
    const px = c2.getImageData(0, 0, fw, fh).data;
    const ptr = M._emu_cam_buffer(fw, fh);
    const out = new Uint16Array(M.HEAPU8.buffer, ptr, fw * fh);
    for (let i = 0, j = 0; i < out.length; i++, j += 4) {
      out[i] = ((px[j] & 0xf8) << 8) | ((px[j + 1] & 0xfc) << 3) | (px[j + 2] >> 3);
    }
    M._emu_cam_show(fw, fh);
    // Now that frame m.frame is on screen, apply the detection boxes that belong to it.
    const b = pendingBoxes.get(m.frame);
    if (b) toWasm(b);
    for (const f of pendingBoxes.keys()) if (f <= m.frame) pendingBoxes.delete(f);
  }
  const pendingBoxes = new Map();

  function connect() {
    if (ws) ws.close();
    ws = new WebSocket($('url').value);
    setStatus('connecting…');
    ws.onmessage = (e) => {
      const line = e.data;
      if (DEBUG) console.log('<-', line.slice(0, 120));
      if (line.startsWith('#bridge ')) {
        const s = JSON.parse(line.slice(8));
        setStatus(`bridge: ${s.status}`);
        if (s.status.startsWith('connected')) M._emu_backend_up();
        return;
      }
      const i = line.indexOf('WLP1 ');
      if (i < 0) return;
      const json = line.slice(i + 5);
      if (json.includes('"t":"blob"')) { onBlob(JSON.parse(json)); return; }
      if (json.includes('"kind":"boxes"')) {  // defer until the matching JPEG is decoded
        const m = JSON.parse(json);  // ...but only for tests that send images (toy.eyes sends boxes alone)
        const withImages = m.test === 'himax.camera' || m.test === 'face.id' || m.test === 'face.enroll';
        if (withImages && m.frame !== undefined) { pendingBoxes.set(m.frame, json); return; }
      }
      if (json.includes('"platform"') && json.includes('"proto"')) {
        const p = JSON.parse(json).data?.platform;
        $('platformNote').className = 'note' + (p === 'sim' ? ' sim' : '');
        $('platformNote').textContent = p === 'sim' ? 'Backend: simulator. Every value on the screen is invented.'
          : p === 'qemu' ? 'Backend: firmware in QEMU. SoC tests really run, but their timings are not measurements.'
          : p === 'hw' ? 'Backend: a real Watcher over USB.' : '';
      }
      toWasm(json);
    };
    ws.onclose = () => setStatus('bridge closed');
    ws.onerror = () => setStatus('bridge unreachable: start it with  tools/lab.sh console --to sim');
  }
  $('url').value = `ws://${location.host || 'localhost:8800'}/ws`;
  $('connect').onclick = connect;
  if (location.host) connect();
})();
