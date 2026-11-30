// Visual themes for the on-device UI. Included by ui.c only (the data is static).
// Theme 0 is the original look and the default; ui_set_theme() switches at runtime.
//
// Colour roles every theme must keep apart (ui.c relies on them):
//   bg      also the text colour on accent-filled buttons and on the selected home dot
//   line    also used as deliberately dim text (the "?" card, pong scores)
//   pass    must differ from accent2: a recognised face is a pass-coloured halo, a stranger accent2
//   fail / warn must stay readable on panel
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define UI_THEME_GROUPS 11  // one colour per k_groups entry, same order

// Home faces (ui_home.c, ui/faces/*.c): the layout of the home screen. A theme pairs a palette with a face; the
// other screens (group page, tests, results, about) are shared and follow the palette.
enum { FACE_CLASSIC, FACE_SCROLL, FACE_BUBBLES, FACE_BUDDY, FACE_FLAP, FACE_ELEMENTS, UI_N_FACES };

typedef struct {
    const char *key, *name, *blurb;
    bool dark;  // LVGL's default theme in dark or light mode (scrollbars, default widgets)
    uint32_t bg, panel, line, text, muted, accent, accent2, pass, fail, warn, sim;
    // system, cpu, memory, io, display, audio, storage, radio, vision, identity, toybox
    uint32_t groups[UI_THEME_GROUPS];
    uint8_t radius;     // corner radii of cards, buttons and chips, in % of the original (0 = square)
    uint8_t edge;       // outline width on panels, cards and buttons (0 = filled panels only)
    uint32_t edge_col;  // outline colour
    uint8_t ring;       // width of the rim progress ring (original 8)
    uint8_t face;       // home face (FACE_*)
} ui_theme_t;

static const ui_theme_t k_themes[] = {
    {
        "midnight", "Midnight", "The original: deep navy, blue and mint accents, one colour per group.", true,
        0x0b0f14, 0x161e29, 0x263243, 0xe6edf5, 0x8a99ad, 0x3ba7ff, 0x7cf0c4, 0x38d27a, 0xff5d5d, 0xffb547, 0xd36bff,
        {0x3ba7ff, 0x7cf0c4, 0xffb547, 0xff7a7a, 0xd36bff, 0x5ad1ff, 0xb0e05a, 0x6b8bff, 0xff9f43, 0x38d27a, 0xff6bd6},
        100, 0, 0x263243, 8, FACE_CLASSIC,
    },
    {
        "paper", "Paper", "Light: warm paper, ink text, terracotta and blue-ink accents, thin rules.", false,
        0xece5d8, 0xfbf7f0, 0xd3c8b6, 0x2b2620, 0x7a6f62, 0xc4532d, 0x2a6fb0, 0x2e8b57, 0xc0392b, 0xa86a12, 0x8e44ad,
        {0x2f5d8a, 0x2f7d6d, 0xb7791f, 0xc4532d, 0x8e44ad, 0x1f7a9c, 0x5f7f1e, 0x4a5fb0, 0xd2691e, 0x2e8b57, 0xc2185b},
        100, 1, 0xd3c8b6, 6, FACE_CLASSIC,
    },
    {
        "phosphor", "Phosphor", "Green-screen terminal: black glass, green glow, square corners, outlined boxes.", true,
        0x020a04, 0x061a0c, 0x14522a, 0x8dffa8, 0x45b064, 0x39ff6a, 0xd2ff5a, 0x39ff6a, 0xff5a3c, 0xffc23a, 0x4fd8ff,
        {0x39ff6a, 0x8dffa8, 0x2ee85c, 0xb0ff80, 0x5cff8a, 0x39ffb0, 0x9dff4f, 0x6dffc8, 0xd2ff5a, 0x39ff6a, 0x8cffa0},
        0, 2, 0x14522a, 4, FACE_CLASSIC,
    },
    {
        "synthwave", "Synthwave", "Night drive: violet sky, hot magenta and cyan neon, round outlined panels.", true,
        0x12052b, 0x220b47, 0x3d1a6e, 0xf7e9ff, 0xa68bc9, 0xff3cac, 0x2de2e6, 0x9dff5c, 0xff4f6d, 0xffb03a, 0xb967ff,
        {0xff3cac, 0x2de2e6, 0xffd23f, 0xff6b3d, 0xb967ff, 0x4dd7ff, 0x9dff5c, 0x7a7cff, 0xff9a3c, 0xf9f871, 0xff71ce},
        140, 2, 0x6a2bb0, 6, FACE_CLASSIC,
    },
    {
        "frost", "Frost", "Soft arctic slate with pastel accents, extra-round shapes and a heavy rim.", true,
        0x2e3440, 0x3b4252, 0x4c566a, 0xeceff4, 0xa3adbf, 0x88c0d0, 0xb48ead, 0xa3be8c, 0xbf616a, 0xebcb8b, 0x5e81ac,
        {0x81a1c1, 0x88c0d0, 0xebcb8b, 0xd08770, 0xb48ead, 0x8fbcbb, 0xa3be8c, 0x5e81ac, 0xe5a07a, 0x9fd4a3, 0xd58fb5},
        160, 0, 0x4c566a, 10, FACE_CLASSIC,
    },
    {
        "ember", "Ember", "Warm and low-blue for the bedside: charcoal brown, amber and gold.", true,
        0x140c08, 0x241812, 0x3d2a1f, 0xffe9d6, 0xb08d74, 0xff8a3d, 0xffd166, 0x9ccf5a, 0xff5a4e, 0xffb84d, 0xe07bd8,
        {0xff8a3d, 0xffd166, 0xffb347, 0xff6f59, 0xe07bd8, 0xffa07a, 0xc9d65a, 0xf4a259, 0xff9f43, 0x9ccf5a, 0xff7aa8},
        100, 0, 0x3d2a1f, 8, FACE_CLASSIC,
    },
    {
        "studio", "Studio", "Hi-fi minimal: true black, white type, one orange accent, hairlines, crisp corners.", true,
        0x000000, 0x111111, 0x2c2c2c, 0xffffff, 0x8c8c8c, 0xff6a13, 0xffffff, 0x4cd964, 0xff3b30, 0xffcc00, 0xbdbdbd,
        {0xededed, 0xededed, 0xededed, 0xededed, 0xededed, 0xededed, 0xededed, 0xededed, 0xededed, 0xededed, 0xff6a13},
        30, 1, 0x3a3a3a, 3, FACE_CLASSIC,
    },
    // ---- faces: each pairs a new home layout with its own palette (the other screens follow the palette)
    {
        "scroll", "Scroll", "Type first: a big list that scrolls through the middle of the screen and hugs the round edge.", true,
        0x000000, 0x141414, 0x2a2a2a, 0xffffff, 0x8a8a8a, 0xffffff, 0x7cf0c4, 0x38d27a, 0xff5d5d, 0xffb547, 0xd36bff,
        {0x3ba7ff, 0x7cf0c4, 0xffb547, 0xff7a7a, 0xd36bff, 0x5ad1ff, 0xb0e05a, 0x6b8bff, 0xff9f43, 0x38d27a, 0xff6bd6},
        60, 0, 0x2a2a2a, 5, FACE_SCROLL,
    },
    {
        "bubbles", "Bubbles", "A honeycomb of round buttons: the middle one is big, the ones near the edge shrink away.", true,
        0x05070a, 0x121820, 0x26303c, 0xffffff, 0x8d96a3, 0x3ba7ff, 0x7cf0c4, 0x38d27a, 0xff5d5d, 0xffb547, 0xd36bff,
        {0x3ba7ff, 0x7cf0c4, 0xffb547, 0xff7a7a, 0xd36bff, 0x5ad1ff, 0xb0e05a, 0x6b8bff, 0xff9f43, 0x38d27a, 0xff6bd6},
        160, 0, 0x26303c, 8, FACE_BUBBLES,
    },
    {
        "buddy", "Buddy", "A character instead of a menu: two eyes that look round and greet you; turn the knob for the menu.", true,
        0x120d1c, 0x221a33, 0x3a2f52, 0xfff6ea, 0xa597b8, 0xffb86b, 0x7cf0c4, 0x9ce07a, 0xff6b7a, 0xffc94d, 0xd38bff,
        {0x6bb6ff, 0x7cf0c4, 0xffc46b, 0xff8a8a, 0xd38bff, 0x6ad8ff, 0xb8e070, 0x8a9bff, 0xffa95c, 0x9ce07a, 0xff86d8},
        140, 0, 0x3a2f52, 8, FACE_BUDDY,
    },
    {
        "flap", "Flap", "A split-flap departure board: the group, its tests and its status clatter round to new letters.", true,
        0x0a0a0a, 0x1a1a1a, 0x2e2e2e, 0xf2efe6, 0x8c8778, 0xf5b041, 0x7cf0c4, 0x9ee493, 0xff6b5b, 0xf5b041, 0xc79bff,
        {0xf5b041, 0xf5b041, 0xf5b041, 0xf5b041, 0xf5b041, 0xf5b041, 0xf5b041, 0xf5b041, 0xf5b041, 0xf5b041, 0xf5b041},
        20, 0, 0x2e2e2e, 4, FACE_FLAP,
    },
    {
        "elements", "Elements", "A periodic table of the lab on a light face: every group is an element tile in its family colour.", false,
        0xe9eef1, 0xffffff, 0xc9d2d9, 0x14202b, 0x5d6b78, 0x2f6fd6, 0xd9822b, 0x1f9d55, 0xc0392b, 0xa8650f, 0x8e44ad,
        {0x2f6fd6, 0x2f6fd6, 0x2f6fd6, 0xd9822b, 0xd9822b, 0xd9822b, 0xd9822b, 0xd9822b, 0x1f9d6a, 0x1f9d6a, 0xd23f8f},
        60, 1, 0xc9d2d9, 6, FACE_ELEMENTS,
    },
};

#define UI_N_THEMES ((int)(sizeof(k_themes) / sizeof(k_themes[0])))
