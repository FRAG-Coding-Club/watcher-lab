# Watcher Lab vendored copy

Seeed SenseCAP-Watcher-Firmware `components/sscma_client` (commit 8e37f7c) with Seeed PR #70 applied
(https://github.com/Seeed-Studio/SenseCAP-Watcher-Firmware/pull/70, open as of 2026-11-16): aligns the
SPI DMA rx length, drains the reply queue on init, adds an event-drop hook. Needed for the larger
face-mode replies (128-d embeddings) from the sscma_face Himax firmware.

Watcher Lab fix (2026-11-20): `sscma_client_get_model()` cleared `model.classes[]` with `memset` before
reading the class names again, leaking the previous strings on every uncached `AT+MODEL?` (about 60 B per
call with the pet model). Seen as a slow internal-RAM drift while the Toybox's Himax toys switched models.
The old strings are now freed first (both the old and the new model-info formats), and `fetch_string_common`
frees a string whose field is missing from a reply instead of dropping the pointer.
