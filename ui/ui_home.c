// ------------------------------------------------------------------ home: one model, many faces
// Included by ui.c (it shares U, T and ui.c's helpers; no build file lists it).
//
// Home is a list of items: every group that has tests, then Results, then About. ui.c owns that list and the
// selection (U.home_items, U.home_sel), opens the selected item, and routes the knob and sensing here. A face
// (ui/faces/*.c) only draws the list, shows the selection moving, and decorates sensing events. The greeting
// chip ("Hi, <name>", "Hi, Stranger", the wake word) and the watching / listening icons are shared: every face
// gets them, at the place it asks for.
//
// To add a face:
//   1. write ui/faces/<name>.c defining `static const face_t k_face_<name>` (copy faces/scroll.c for a start);
//   2. include it below and add it to k_faces, in the order of the face enum in ui_themes.h;
//   3. add the enum value and give it a theme (a palette row in k_themes with .face set).

typedef struct face_s {
    const char *key;
    void (*build)(lv_obj_t *s);  // build home on screen s; U.home_items / n_home / home_sel are ready
    void (*select)(int dir);     // U.home_sel changed: +1 / -1 = one knob step, 0 = a jump (a tap)
    void (*leave)(void);         // home is going: delete the face's timers and animations (objects go with the screen)
    // Optional. Sensing on top of the shared chip: FACE (value = faces in view | UI_FACE_STRANGER, name = who, or
    // value 0 when they leave), WAKE (name = the wake word).
    void (*sense)(ui_sense_t kind, int value, const char *name);
    bool (*on_key)(ui_key_t k);  // optional: return true to take a key before the default handling
    int icons_y, chip_y;         // shared sensing icons and greeting chip: y offset from the screen centre
    // Optional: the face's look on the group page (ui.c build_group). card styles one test card (bg, radius,
    // border) when it is built and whenever the selection moves; header decorates the page title (hdr is a
    // centred flex column holding title and the summary line; grp indexes k_groups). Without them the page is
    // the classic one: panel cards, a group-coloured outline on the selected card.
    void (*card)(lv_obj_t *card, bool sel, uint32_t gcol);
    void (*header)(lv_obj_t *hdr, lv_obj_t *title, int grp);
} face_t;

// ---------------------------------------------------------------- the model, for faces

static int home_wrap(int i) { return U.n_home ? ((i % U.n_home) + U.n_home) % U.n_home : 0; }

static const char *home_name(int i)
{
    const int key = U.home_items[i];
    return key >= 0 ? k_groups[key].name : key == HOME_RESULTS ? "Results" : "About";
}

static const char *home_sym(int i)
{
    const int key = U.home_items[i];
    return key >= 0 ? k_groups[key].sym : key == HOME_RESULTS ? LV_SYMBOL_LIST : LV_SYMBOL_SETTINGS;
}

static uint32_t home_col(int i)
{
    const int key = U.home_items[i];
    return key >= 0 ? GCOL(&k_groups[key]) : COL_MUTED;
}

// Tests in the group; for Results the runs this session; 0 for About.
static int home_ntests(int i)
{
    const int key = U.home_items[i];
    if (key == HOME_RESULTS) return U.nhist;
    if (key < 0) return 0;
    int n = 0;
    for (int t = 0; t < U.ntests; t++) n += !strcmp(U.tests[t].group, k_groups[key].key);
    return n;
}

// The line under the name: "4 tests", "3 this session", the backend.
static void home_sub_text(int i, char *out, size_t n)
{
    const int key = U.home_items[i], c = home_ntests(i);
    if (key >= 0) snprintf(out, n, "%d test%s", c, c == 1 ? "" : "s");
    else if (key == HOME_RESULTS) snprintf(out, n, "%d this session", c);
    else snprintf(out, n, "%s", U.have_hello ? U.platform : "connecting...");
}

// Colour a group icon, whether it is a symbol label or an alpha-only image (which takes img_recolor).
static void icon_color(lv_obj_t *o, uint32_t col)
{
    lv_obj_set_style_text_color(o, hex(col), 0);
    lv_obj_set_style_img_recolor(o, hex(col), 0);
    lv_obj_set_style_img_recolor_opa(o, LV_OPA_COVER, 0);
}

// An item's icon: its symbol in `font`, or its image (Toybox) at 20 or 48 px, whichever suits the font.
static lv_obj_t *home_icon(lv_obj_t *parent, int i, const lv_font_t *font, uint32_t col)
{
    const int key = U.home_items[i];
    lv_obj_t *o;
    if (key >= 0 && k_groups[key].img20) {
        o = lv_img_create(parent);
        lv_img_set_src(o, font->line_height > 40 ? k_groups[key].img48 : k_groups[key].img20);
    } else {
        o = label(parent, home_sym(i), font, col);
    }
    icon_color(o, col);
    return o;
}

// Resize an icon made by home_icon for item i: a symbol takes the font, an image switches between 20 and 48 px.
static void home_icon_font(lv_obj_t *o, int i, const lv_font_t *font)
{
    if (lv_obj_check_type(o, &lv_label_class)) {
        if (lv_obj_get_style_text_font(o, 0) != font) lv_obj_set_style_text_font(o, font, 0);
        return;
    }
    const int key = U.home_items[i];
    if (key < 0 || !k_groups[key].img20) return;
    const void *src = font->line_height > 40 ? k_groups[key].img48 : k_groups[key].img20;
    if (lv_img_get_src(o) != src) lv_img_set_src(o, src);
}

static void home_select(int dir)
{
    if (U.home_face) U.home_face->select(dir);
}

// A tapped item: open it if it is already selected, else select it.
static void home_tap(int i)
{
    if (i == U.home_sel) {
        ui_key(UI_KEY_OK);
    } else {
        U.home_sel = i;
        home_select(0);
    }
}

// Shared "nothing to show yet" text for faces (the backend hasn't sent its test list).
static lv_obj_t *home_waiting(lv_obj_t *s, uint32_t col, uint32_t dim)
{
    lv_obj_t *box = lv_obj_create(s);
    lv_obj_remove_style_all(box);
    lv_obj_set_size(box, 300, 120);
    lv_obj_center(box);
    lv_obj_t *t = label(box, "Watcher Lab", &lv_font_montserrat_28, col);
    lv_obj_align(t, LV_ALIGN_CENTER, 0, -14);
    lv_obj_t *w = label(box, LV_SYMBOL_REFRESH "  waiting for tests...", &lv_font_montserrat_14, dim);
    lv_obj_align(w, LV_ALIGN_CENTER, 0, 24);
    return box;
}

// ---------------------------------------------------------------- glide: a selection that eases into place
// For faces that slide: pos is fractional while moving, target is where it is going (in items, not wrapped,
// so a step from the last item to the first keeps going the same way).

typedef struct {
    float pos, target;
    uint32_t ms;
} glide_t;

static void glide_reset(glide_t *g)
{
    g->pos = g->target = (float)U.home_sel;
    g->ms = 0;
}

static void glide_select(glide_t *g, int dir)
{
    if (dir) {
        g->target += (float)dir;
    } else {  // a jump: the shortest way round to the new selection
        const int n = U.n_home ? U.n_home : 1;
        float d = (float)U.home_sel - g->target;
        d -= n * floorf(d / n + 0.5f);
        g->target += d;
    }
    g->ms = 0;
}

// Move toward the target; true while still moving. rate: fraction-per-second constant (higher = snappier).
static bool glide_step(glide_t *g, float rate)
{
    const uint32_t now = lv_tick_get();
    const float dt = g->ms ? (float)(now - g->ms) / 1000.0f : 0.016f;
    g->ms = now;
    g->pos += (g->target - g->pos) * (1.0f - expf(-fminf(dt, 0.1f) * rate));
    if (fabsf(g->target - g->pos) < 0.002f) {
        glide_reset(g);  // settle on the wrapped selection
        return false;
    }
    return true;
}

// Item i's offset from the glide position, wrapped into [-n/2, n/2).
static float glide_off(const glide_t *g, int i)
{
    const int n = U.n_home ? U.n_home : 1;
    float o = (float)i - g->pos;
    o -= n * floorf(o / n + 0.5f);
    return o;
}

static float clampf(float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; }

// ---------------------------------------------------------------- small building blocks for faces

// A plain filled box (no theme styles, not clickable, not scrollable).
static lv_obj_t *fbox(lv_obj_t *parent, int w, int h, uint32_t bg, int radius)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, hex(bg), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(o, radius, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    return o;
}

// Centre an object on screen point (x, y).
static void place(lv_obj_t *o, int x, int y) { lv_obj_align(o, LV_ALIGN_CENTER, x - SCR / 2, y - SCR / 2); }

static void face_timer_start(lv_timer_t **t, lv_timer_cb_t cb, uint32_t ms)
{
    if (!*t) *t = lv_timer_create(cb, ms, NULL);
}

static void face_timer_stop(lv_timer_t **t)
{
    if (*t) lv_timer_del(*t);
    *t = NULL;
}

static void set_hidden(lv_obj_t *o, bool hide)
{
    if (hide) lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_clear_flag(o, LV_OBJ_FLAG_HIDDEN);
}

// Taps, not drags. LVGL clicks an object when the finger lifts on it, even after a drag it did not take as a
// swipe, so a sloppy swipe across the centre, a tile or the board would open it. Home touch targets register
// with home_clickable, and their click handlers start with `if (!home_tapped()) return;`.
#define HOME_TAP_SLOP 24  // px the finger may move between press and lift
static lv_point_t s_home_press;

static void home_press_cb(lv_event_t *e)
{
    (void)e;
    lv_indev_t *in = lv_indev_get_act();
    if (in) lv_indev_get_point(in, &s_home_press);
}

static bool home_tapped(void)
{
    lv_indev_t *in = lv_indev_get_act();
    if (!in) return true;
    lv_point_t p;
    lv_indev_get_point(in, &p);
    return LV_ABS(p.x - s_home_press.x) < HOME_TAP_SLOP && LV_ABS(p.y - s_home_press.y) < HOME_TAP_SLOP;
}

static void home_clickable(lv_obj_t *o, lv_event_cb_t cb, void *user)
{
    lv_obj_add_flag(o, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(o, home_press_cb, LV_EVENT_PRESSED, NULL);
    lv_obj_add_event_cb(o, cb, LV_EVENT_CLICKED, user);
}

static void tap_item_cb(lv_event_t *e)
{
    if (home_tapped()) home_tap((int)(intptr_t)lv_event_get_user_data(e));
}

// Make o a touch target for home item i (tap = select, tap again = open).
static void tap_item(lv_obj_t *o, int i, int ext)
{
    lv_obj_set_ext_click_area(o, ext);
    home_clickable(o, tap_item_cb, (void *)(intptr_t)i);
}

static void home_open_cb(lv_event_t *e)
{
    (void)e;
    if (home_tapped()) ui_key(UI_KEY_OK);
}

// ---------------------------------------------------------------- the faces

#include "faces/classic.c"
#include "faces/scroll.c"
#include "faces/bubbles.c"
#include "faces/buddy.c"
#include "faces/flap.c"
#include "faces/elements.c"

static const face_t *const k_faces[UI_N_FACES] = {
    [FACE_CLASSIC] = &k_face_classic,
    [FACE_SCROLL] = &k_face_scroll,
    [FACE_BUBBLES] = &k_face_bubbles,
    [FACE_BUDDY] = &k_face_buddy,
    [FACE_FLAP] = &k_face_flap,
    [FACE_ELEMENTS] = &k_face_elements,
};

// The current theme's face (also used off home: the group page asks it for its card style).
static const face_t *theme_face(void)
{
    return T->face < UI_N_FACES && k_faces[T->face] ? k_faces[T->face] : &k_face_classic;
}

// ---------------------------------------------------------------- shared sensing: icons, greeting chip, LED
// The firmware runs face recognition and the "Hey Rock" wake word while home is shown on USB power
// (lab_sense.c) and reports through ui_sense_event. Every face gets a greeting chip ("Hi, <name>" in the pass
// colour, "Hi, Stranger" in accent2, the wake word in amber with an amber LED blink) and small eye / mic icons
// showing what is running. Faces add their own effects through face_t.sense.
#define HS_FACE_STALE_MS 2500  // no face report for this long: nobody there (reports come every second)
#define HS_CHIP_MS 3000

static void hs_icons_refresh(void)
{
    if (!U.hs_icons) return;
    char t[24] = "";
    if (U.hs_state & 1) strcat(t, LV_SYMBOL_EYE_OPEN);
    if ((U.hs_state & 3) == 3) strcat(t, "  ");
    if (U.hs_state & 2) strcat(t, LV_SYMBOL_AUDIO);
    lv_label_set_text(U.hs_icons, t);
}

static void hs_chip_show(const char *text, uint32_t col)
{
    if (!U.hs_chip) return;
    lv_label_set_text(U.hs_chip, text);
    lv_obj_set_style_text_color(U.hs_chip, hex(col), 0);
    lv_obj_set_style_border_color(U.hs_chip, hex(col), 0);
    lv_obj_clear_flag(U.hs_chip, LV_OBJ_FLAG_HIDDEN);
    U.hs_chip_until = lv_tick_get() + HS_CHIP_MS;
}

static void face_sense(ui_sense_t kind, int value, const char *name)
{
    if (U.home_face && U.home_face->sense) U.home_face->sense(kind, value, name);
}

static void hs_tick(lv_timer_t *t)
{
    (void)t;
    const uint32_t now = lv_tick_get();
    if (U.hs_faces && now - U.hs_face_ms > HS_FACE_STALE_MS) {
        U.hs_faces = 0;
        face_sense(UI_SENSE_FACE, 0, NULL);
    }
    if (U.hs_chip && U.hs_chip_until && (int32_t)(now - U.hs_chip_until) >= 0) {
        U.hs_chip_until = 0;
        lv_obj_add_flag(U.hs_chip, LV_OBJ_FLAG_HIDDEN);
    }
    if (U.hs_led_until && (int32_t)(now - U.hs_led_until) >= 0) {
        U.hs_led_until = 0;
        ui_port_led(0, 0, 0);
    }
}

// Built after the face, so the chip and icons sit on top of it.
static void hs_build(lv_obj_t *s, int icons_y, int chip_y)
{
    U.hs_icons = label(s, "", &lv_font_montserrat_14, COL_MUTED);
    lv_obj_align(U.hs_icons, LV_ALIGN_CENTER, 0, icons_y);
    hs_icons_refresh();
    U.hs_chip = label(s, "", &lv_font_montserrat_14, COL_TEXT);
    lv_obj_set_style_bg_color(U.hs_chip, hex(COL_BG), 0);
    lv_obj_set_style_bg_opa(U.hs_chip, LV_OPA_COVER, 0);
    lv_obj_set_style_radius(U.hs_chip, R(12), 0);
    lv_obj_set_style_border_width(U.hs_chip, 1, 0);
    lv_obj_set_style_pad_hor(U.hs_chip, 10, 0);
    lv_obj_set_style_pad_ver(U.hs_chip, 3, 0);
    lv_obj_align(U.hs_chip, LV_ALIGN_CENTER, 0, chip_y);
    lv_obj_add_flag(U.hs_chip, LV_OBJ_FLAG_HIDDEN);
    U.hs_chip_until = 0;
    U.hs_faces = 0;
    U.hs_timer = lv_timer_create(hs_tick, 200, NULL);
}

// Leaving home (go() calls this on every screen change): the face that built it tears down first, then the
// shared parts. Its objects go with the screen.
static void hs_leave(void)
{
    if (U.home_face) U.home_face->leave();
    U.home_face = NULL;
    if (U.hs_timer) {
        lv_timer_del(U.hs_timer);
        U.hs_timer = NULL;
    }
    U.hs_chip = U.hs_icons = NULL;
    if (U.hs_led_until) {
        U.hs_led_until = 0;
        ui_port_led(0, 0, 0);
    }
}

void ui_sense_event(ui_sense_t kind, int value, const char *name)
{
    if (kind == UI_SENSE_STATE) {
        U.hs_state = value;
        hs_icons_refresh();
        if (!value) face_sense(UI_SENSE_FACE, 0, NULL);
        return;
    }
    if (U.scr != SCR_HOME || !U.hs_timer) return;
    const uint32_t now = lv_tick_get();
    if (kind == UI_SENSE_FACE) {
        const int n = value & 0xff;
        const bool known = name && name[0], stranger = !known && (value & UI_FACE_STRANGER);
        U.hs_faces = n;
        U.hs_face_ms = now;
        // Greet once per arrival: by name, or "Stranger" once nobody enrolled has matched for a while.
        const char *key = known ? name : stranger ? "\x01stranger" : NULL;
        if (key && strcmp(U.hs_greeted, key)) {
            char t[48];
            snprintf(t, sizeof(t), "Hi, %s", known ? name : "Stranger");
            hs_chip_show(t, known ? COL_PASS : COL_ACCENT2);
            snprintf(U.hs_greeted, sizeof(U.hs_greeted), "%s", key);
        }
        if (!n) U.hs_greeted[0] = 0;  // nobody there: greet again next time
    } else if (kind == UI_SENSE_WAKE) {
        char t[48];
        snprintf(t, sizeof(t), LV_SYMBOL_AUDIO "  %s", name && name[0] ? name : "wake word");
        hs_chip_show(t, COL_WARN);
        ui_port_led(40, 22, 0);
        U.hs_led_until = now + 500;
    }
    face_sense(kind, value, name);
}

// ---------------------------------------------------------------- build

static void build_home(lv_obj_t *s)
{
    U.n_home = 0;
    for (int g = 0; g < N_GROUPS; g++) {
        for (int i = 0; i < U.ntests; i++) {
            if (!strcmp(U.tests[i].group, k_groups[g].key)) {
                U.home_items[U.n_home++] = g;
                break;
            }
        }
    }
    U.home_items[U.n_home++] = HOME_RESULTS;
    U.home_items[U.n_home++] = HOME_ABOUT;
    if (U.home_sel >= U.n_home) U.home_sel = 0;

    const face_t *f = theme_face();
    U.home_face = f;
    f->build(s);
    hs_build(s, f->icons_y, f->chip_y);
}
