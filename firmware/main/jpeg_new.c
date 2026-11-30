// Espressif's esp_new_jpeg decoder, linked under "lab_"-prefixed names next to Seeed's esp_jpeg_simd (which defines
// the same jpeg_dec_* symbols with an older API). CMakeLists.txt renames every global the library defines
// (objcopy --redefine-syms) into libesp_new_jpeg_lab.a. This file maps the API names it uses onto those, and
// must not call anything else from the library: an unmapped name would bind to Seeed's function with the old ABI
// and no link error. Check with nm -u on jpeg_new.c.obj: only lab_jpeg_* names may appear.
#define jpeg_dec_open lab_jpeg_dec_open
#define jpeg_dec_parse_header lab_jpeg_dec_parse_header
#define jpeg_dec_get_outbuf_len lab_jpeg_dec_get_outbuf_len
#define jpeg_dec_get_process_count lab_jpeg_dec_get_process_count
#define jpeg_dec_process lab_jpeg_dec_process
#define jpeg_dec_close lab_jpeg_dec_close
#define jpeg_calloc_align lab_jpeg_calloc_align
#define jpeg_free_align lab_jpeg_free_align
#define esp_jpeg_get_version lab_esp_jpeg_get_version
#include "../managed_components/espressif__esp_new_jpeg/include/esp_jpeg_dec.h"

#include <string.h>
#include "esp_heap_caps.h"
#include "jpeg_new.h"

int lab_jpeg_new_decode(const uint8_t *in, int len, uint8_t *out, size_t max_px, int *w, int *h, bool block)
{
    jpeg_dec_config_t cfg = DEFAULT_JPEG_DEC_CONFIG();
    cfg.output_type = JPEG_PIXEL_FORMAT_RGB565_BE;
    cfg.block_enable = block;
    jpeg_dec_handle_t dec = NULL;
    if (jpeg_dec_open(&cfg, &dec) != JPEG_ERR_OK || !dec) return -1;
    jpeg_dec_io_t io = {.inbuf = (uint8_t *)in, .inbuf_len = len};
    jpeg_dec_header_info_t hdr;
    int ret = -1;
    uint8_t *blk = NULL;
    if (jpeg_dec_parse_header(dec, &io, &hdr) != JPEG_ERR_OK || (size_t)hdr.width * hdr.height > max_px) goto out;
    *w = hdr.width;
    *h = hdr.height;
    if (!block) {
        io.outbuf = out;
        ret = jpeg_dec_process(dec, &io) == JPEG_ERR_OK ? 0 : -1;
        goto out;
    }
    // Block mode: 8 or 16 rows at a time into internal RAM, then copied to the PSRAM frame. Separates the decoder's
    // compute from the cost of writing PSRAM.
    int blen = 0, n = 0;
    if (jpeg_dec_get_outbuf_len(dec, &blen) != JPEG_ERR_OK || blen <= 0 ||
        jpeg_dec_get_process_count(dec, &n) != JPEG_ERR_OK || n <= 0)
        goto out;
    blk = heap_caps_aligned_alloc(16, blen, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!blk) goto out;
    io.outbuf = blk;
    size_t off = 0, cap = max_px * 2;
    for (int i = 0; i < n; i++) {
        if (jpeg_dec_process(dec, &io) != JPEG_ERR_OK || off + io.out_size > cap) goto out;
        memcpy(out + off, blk, io.out_size);
        off += io.out_size;
    }
    ret = 0;
out:
    heap_caps_free(blk);
    jpeg_dec_close(dec);
    return ret;
}
