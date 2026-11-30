// Elements: a periodic table of the lab on a light face. Every item is an element tile: its position number,
// its test count, a two-letter symbol ("Au" for Audio, pre-rendered at 72 px by ui/tools/make_element_glyphs.py),
// its name, and a band in its family colour (Core, In & out, Senses, Play, Lab). The tiles slide sideways; a
// legend under them lights the current family. Knob / swipe: slide. Tap a tile: select it; tap the middle
// tile: open. The family colours come from the theme's group colours. Included by ui_home.c.
#include "../element_glyphs.c"

#define EL_W 172
#define EL_H 200
#define EL_STEP 186          // px between tile centres
#define EL_Y (SCR / 2 - 14)  // tile centre
#define EL_GRID 24           // background grid pitch

// Symbol order: k_el_glyphs (group keys as in k_groups, then results, about).
static const char *const k_el_keys[] = {"system", "cpu", "memory", "io", "display", "audio", "storage",
                                        "radio", "vision", "identity", "toybox"};

typedef struct {
    const char *name;
    const char *keys;  // group keys in this family, space separated (Lab: Results and About)
} el_family_t;

static const el_family_t k_el_fams[] = {
    {"CORE", " system cpu memory "},
    {"IN & OUT", " io display audio storage radio "},
    {"SENSES", " vision identity "},
    {"PLAY", " toybox "},
    {"LAB", ""},
};
#define EL_NFAM (int)(sizeof(k_el_fams) / sizeof(k_el_fams[0]))

static struct {
    glide_t g;
    lv_timer_t *tm;
    lv_obj_t *tile[N_GROUPS + 2], *veil[N_GROUPS + 2], *fdot[EL_NFAM], *fname;
    int fam_for;
} EL;
static lv_color_t s_el_grid[EL_GRID * EL_GRID];
static lv_img_dsc_t s_el_grid_dsc;

static int el_glyph(int i)
{
    const int key = U.home_items[i];
    if (key == HOME_RESULTS) return 11;
    if (key == HOME_ABOUT) return 12;
    for (int k = 0; k < 11; k++) {
        if (!strcmp(k_groups[key].key, k_el_keys[k])) return k;
    }
    return 0;
}

static int el_family(int i)
{
    const int key = U.home_items[i];
    if (key < 0) return EL_NFAM - 1;
    char pat[24];
    snprintf(pat, sizeof(pat), " %s ", k_groups[key].key);
    for (int f = 0; f < EL_NFAM - 1; f++) {
        if (strstr(k_el_fams[f].keys, pat)) return f;
    }
    return EL_NFAM - 1;
}

// A family's colour: that of its first group in the theme (Lab: muted).
static uint32_t el_fam_col(int f)
{
    for (int i = 0; i < U.n_home; i++) {
        if (el_family(i) == f) return home_col(i);
    }
    return COL_MUTED;
}

static void el_layout(void)
{
    for (int i = 0; i < U.n_home; i++) {
        const float o = glide_off(&EL.g, i), ao = fabsf(o);
        const bool show = ao < 1.9f;
        set_hidden(EL.tile[i], !show);
        if (!show) continue;
        place(EL.tile[i], SCR / 2 + (int)(o * EL_STEP), EL_Y);
        // Side tiles fade behind a veil in the background colour. (Not style opa: on an object with children
        // LVGL 8 draws that through a layer, which left ghost tiles behind while sliding.)
        const lv_opa_t veil = (lv_opa_t)(255 * (1.0f - clampf(1.35f - ao * 0.8f, 0, 1)));
        lv_obj_set_style_bg_opa(EL.veil[i], veil, 0);
    }
    const int sel = home_wrap((int)lroundf(EL.g.pos)), f = el_family(sel);
    if (f != EL.fam_for) {
        for (int k = 0; k < EL_NFAM; k++) {
            const bool on = k == f;
            lv_obj_set_size(EL.fdot[k], on ? 14 : 8, on ? 14 : 8);
            lv_obj_set_style_bg_opa(EL.fdot[k], on ? LV_OPA_COVER : LV_OPA_40, 0);
            place(EL.fdot[k], SCR / 2 + (k - EL_NFAM / 2) * 24, SCR / 2 + 116);
        }
        lv_label_set_text(EL.fname, k_el_fams[f].name);
        lv_obj_set_style_text_color(EL.fname, hex(el_fam_col(f)), 0);
        EL.fam_for = f;
    }
}

static void el_tick(lv_timer_t *t)
{
    (void)t;
    const bool moving = glide_step(&EL.g, 10.0f);
    el_layout();
    if (!moving) face_timer_stop(&EL.tm);
}

static lv_obj_t *el_tile(lv_obj_t *s, int i)
{
    const uint32_t col = home_col(i);
    lv_obj_t *t = fbox(s, EL_W, EL_H, COL_PANEL, 12);
    lv_obj_set_style_border_width(t, 3, 0);
    lv_obj_set_style_border_color(t, hex(col), 0);
    lv_obj_set_style_border_post(t, true, 0);  // over the family band
    lv_obj_set_style_clip_corner(t, true, 0);
    char n[12];
    snprintf(n, sizeof(n), "%d", i + 1);
    lv_obj_t *num = label(t, n, &lv_font_montserrat_20, COL_TEXT);
    lv_obj_set_pos(num, 14, 10);
    if (U.home_items[i] != HOME_ABOUT) {
        snprintf(n, sizeof(n), "%d", home_ntests(i));
        lv_obj_t *cnt = label(t, n, &lv_font_montserrat_14, COL_MUTED);
        lv_obj_align(cnt, LV_ALIGN_TOP_RIGHT, -14, 13);
    }
    lv_obj_t *sym = lv_img_create(t);
    lv_img_set_src(sym, k_el_glyphs[el_glyph(i)]);
    icon_color(sym, COL_TEXT);
    lv_obj_align(sym, LV_ALIGN_CENTER, 0, -16);
    lv_obj_t *nm = label(t, home_name(i), &lv_font_montserrat_20, COL_TEXT);
    lv_obj_align(nm, LV_ALIGN_CENTER, 0, 42);
    lv_obj_t *band = fbox(t, EL_W, 30, col, 0);
    lv_obj_align(band, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_obj_t *fam = label(band, k_el_fams[el_family(i)].name, &lv_font_montserrat_14, 0xffffff);
    lv_obj_set_style_text_letter_space(fam, 2, 0);
    lv_obj_center(fam);
    EL.veil[i] = fbox(t, EL_W, EL_H, COL_BG, 0);  // over everything; el_layout sets its opacity
    lv_obj_set_style_bg_opa(EL.veil[i], LV_OPA_TRANSP, 0);
    tap_item(t, i, 0);
    return t;
}

static void el_build(lv_obj_t *s)
{
    memset(&EL, 0, sizeof(EL));
    EL.fam_for = -1;
    glide_reset(&EL.g);
    // Graph-paper background: one grid cell, tiled.
    const lv_color_t bg = hex(COL_BG), ln = hex(mix_col(COL_LINE, COL_BG, 120));
    for (int y = 0; y < EL_GRID; y++) {
        for (int x = 0; x < EL_GRID; x++) s_el_grid[y * EL_GRID + x] = (x == 0 || y == 0) ? ln : bg;
    }
    s_el_grid_dsc.header.cf = LV_IMG_CF_TRUE_COLOR;
    s_el_grid_dsc.header.w = EL_GRID;
    s_el_grid_dsc.header.h = EL_GRID;
    s_el_grid_dsc.data_size = sizeof(s_el_grid);
    s_el_grid_dsc.data = (const uint8_t *)s_el_grid;
    lv_obj_set_style_bg_img_src(s, &s_el_grid_dsc, 0);
    lv_obj_set_style_bg_img_tiled(s, true, 0);
    if (!U.ntests) {
        home_waiting(s, COL_TEXT, COL_MUTED);
        return;
    }
    lv_obj_t *title = label(s, "WATCHER LAB", &lv_font_montserrat_14, COL_MUTED);
    lv_obj_set_style_text_letter_space(title, 4, 0);
    place(title, SCR / 2, 60);
    for (int i = 0; i < U.n_home; i++) EL.tile[i] = el_tile(s, i);
    for (int k = 0; k < EL_NFAM; k++) {
        EL.fdot[k] = circle(s, 8, el_fam_col(k), LV_OPA_COVER);
        lv_obj_clear_flag(EL.fdot[k], LV_OBJ_FLAG_CLICKABLE);
    }
    EL.fname = label(s, "", &lv_font_montserrat_14, COL_TEXT);
    lv_obj_set_style_text_letter_space(EL.fname, 2, 0);
    lv_obj_align(EL.fname, LV_ALIGN_CENTER, 0, 138);
    el_layout();
}

static void el_select(int dir)
{
    if (!U.ntests) return;
    glide_select(&EL.g, dir);
    face_timer_start(&EL.tm, el_tick, 16);
}

static void el_leave(void)
{
    face_timer_stop(&EL.tm);
}

// Group page: white module cards with a hairline edge; the selected one is tinted with the family colour and
// outlined in it. The group's element symbol sits over the title.
static void el_card(lv_obj_t *c, bool sel, uint32_t gcol)
{
    lv_obj_set_style_radius(c, 12, 0);
    lv_obj_set_style_bg_color(c, hex(sel ? mix_col(gcol, COL_PANEL, 30) : COL_PANEL), 0);
    lv_obj_set_style_border_width(c, sel ? 3 : 1, 0);
    lv_obj_set_style_border_color(c, hex(sel ? gcol : COL_LINE), 0);
}

static void el_header(lv_obj_t *hdr, lv_obj_t *title, int grp)
{
    int k = 0;
    while (k < 11 && strcmp(k_groups[grp].key, k_el_keys[k])) k++;
    lv_obj_t *sym = lv_img_create(hdr);
    lv_img_set_src(sym, k_el_glyphs[k < 11 ? k : 0]);
    icon_color(sym, GCOL(&k_groups[grp]));
    lv_obj_move_to_index(sym, 0);
    lv_obj_set_style_text_color(title, hex(COL_TEXT), 0);
}

static const face_t k_face_elements = {
    .key = "elements", .build = el_build, .select = el_select, .leave = el_leave, .icons_y = -178, .chip_y = 166,
    .card = el_card, .header = el_header,
};
