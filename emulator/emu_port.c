// Platform hooks for the browser emulator. Backend messages go to JavaScript, which relays them
// over the bridge WebSocket to the simulator or to firmware running in QEMU.
#include <emscripten.h>
#include "ui.h"
#include "ui_port.h"

EM_JS(void, js_send, (const char *json), { Module.onSend(UTF8ToString(json)); });
EM_JS(void, js_led, (int r, int g, int b), { if (Module.onLed) Module.onLed(r, g, b); });
EM_JS(void, js_note, (const char *what), { if (Module.onNote) Module.onNote(UTF8ToString(what)); });
EM_JS(void, js_theme_saved, (const char *key), { if (Module.onThemeSaved) Module.onThemeSaved(UTF8ToString(key)); });

// Theremin synth with WebAudio: one oscillator into one gain, created on first use. Changes glide with
// setTargetAtTime so touch moves (every ~30 ms) don't click. The device's "soft square" is a plain
// square here. A touch is a user gesture, so the context is resumed on every call until it runs; a
// capture-phase listener also resumes it inside the next pointer/key event (Safari wants that).
EM_JS(void, js_synth, (double hz, double amp, int wave), {
  var S = Module.synth;
  if (!S) {
    if (amp <= 0) return;  // nothing to silence yet
    var AC = window.AudioContext || window.webkitAudioContext;
    if (!AC) return;
    var ctx = new AC();
    var osc = ctx.createOscillator();
    var gain = ctx.createGain();
    gain.gain.value = 0;
    osc.connect(gain);
    gain.connect(ctx.destination);
    osc.start();
    S = Module.synth = { ctx: ctx, osc: osc, gain: gain, wave: -1 };
    var unlock = function () { if (ctx.state !== 'running') ctx.resume(); };
    ['pointerdown', 'pointerup', 'keydown'].forEach(function (t) { window.addEventListener(t, unlock, true); });
  }
  if (S.ctx.state !== 'running' && amp > 0) S.ctx.resume();
  if (wave !== S.wave) {
    S.osc.type = ['sine', 'triangle', 'square', 'sawtooth'][wave & 3];
    S.wave = wave;
  }
  var t = S.ctx.currentTime;
  if (hz > 0) S.osc.frequency.setTargetAtTime(hz, t, 0.012);
  // Square and saw are much louder than sine at the same peak: level them out.
  var level = amp * [0.3, 0.3, 0.12, 0.14][wave & 3];
  S.gain.gain.setTargetAtTime(level, t, amp > 0 ? 0.015 : 0.05);
});

void ui_port_send(const char *json) { js_send(json); }
void ui_port_app_event(const char *json) { (void)json; }
void ui_port_app_result(const char *json) { (void)json; }
void ui_port_led(uint8_t r, uint8_t g, uint8_t b) { js_led(r, g, b); }
void ui_port_theme_saved(const char *key) { js_theme_saved(key); }
void ui_port_synth(float hz, float amp, int wave) { js_synth((double)hz, (double)amp, wave); }
void ui_port_power_off(void) { js_note("power off (emulated)"); }
void ui_port_restart(void) { js_note("restart (emulated)"); }
const char *ui_port_name(void) { return "Browser emulator"; }
const char *ui_port_platform(void) { return "emu"; }
uint32_t ui_port_free_internal_kb(void) { return 0; }
uint32_t ui_port_free_psram_kb(void) { return 0; }
bool ui_port_direct_image(const void *img, int w, int h, const int16_t (*span)[2], const int (*skip)[4], int nskip)
{
    (void)img, (void)w, (void)h, (void)span, (void)skip, (void)nskip;
    return false;  // LVGL draws the image
}
bool ui_port_touch_info(ui_touch_info_t *out)
{
    (void)out;
    return false;  // the mouse: LVGL's single pointer, no strength
}
void ui_port_home_sense(bool on) { (void)on; }

// Fake home-sensing events from the page (Module.ccall('emu_sense', null, ['number','number','string'], [1, 1, 'Alex'])):
// kind 0 state, 1 face, 2 wake word. For checking the home effects without a Watcher.
EMSCRIPTEN_KEEPALIVE void emu_sense(int kind, int value, const char *name)
{
    ui_sense_event((ui_sense_t)kind, value, name && name[0] ? name : NULL);
}

// Themes from the page (emu.js: theme picker and ?theme=<key>).
EMSCRIPTEN_KEEPALIVE int emu_theme_count(void) { return ui_theme_count(); }
EMSCRIPTEN_KEEPALIVE const char *emu_theme_key(int i) { return ui_theme_key(i); }
EMSCRIPTEN_KEEPALIVE const char *emu_theme_name(int i) { return ui_theme_name(i); }
EMSCRIPTEN_KEEPALIVE const char *emu_theme_blurb(int i) { return ui_theme_blurb(i); }
EMSCRIPTEN_KEEPALIVE void emu_theme(int i) { ui_set_theme(i); }
