// Home sensing: while the UI shows the home screen and USB power is present, face recognition runs on the
// HX6538 and the "Hey Rock" wake word on the microphone, in the background, and the UI shows what was seen
// or heard. It lives outside the test registry: it sends nothing to the host, and every test start pauses
// it completely first (lab_sense_pause), so test numbers are measured without it.
#pragma once
#include <stdbool.h>
#include "cJSON.h"

void lab_sense_init(void);           // start the manager task (hardware build; no-op in QEMU)
void lab_sense_set_wanted(bool on);  // UI: home screen shown (true) or left (false)
void lab_sense_pause(void);          // registry worker, before a test runs: stop and wait until fully stopped
bool lab_usb_power(void);            // VBUS present (debounced by the manager; read directly before it runs)

// The same face + wake-word load for a test (power.bench), whatever the screen and USB state. Notifies the UI
// like home sensing does. load_start returns false if neither part could start (no face firmware, no model).
bool lab_sense_load_start(void);
void lab_sense_load_stop(void);
// "face" / "wake" parts running, for notes
void lab_sense_parts(bool *face, bool *wake);

// Stats since boot (home.sense): sessions, seconds, face frames/fps, faces seen, recognised, wake detections,
// dropped mic blocks, Invoke time, task stack and internal RAM low-water marks.
void lab_sense_stats(cJSON *out);
