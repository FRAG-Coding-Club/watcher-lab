// Buddy: a character instead of a menu. Two big eyes look round, blink, glance up at the camera (top left of
// the Watcher) while someone is in view, and widen at the wake word. Turning the knob wakes a ring of dots round
// the rim; the eyes look at the dot you are on and a pill asks "<item>?". Two seconds after the last turn the
// ring fades out. Knob: turn = move round the ring, press = open (the first press only shows the ring if it is
// hidden). Touch: tap the eyes to show the ring, tap a dot to select it, tap the pill to open.
// Included by ui_home.c.
#define BD_EYE_W 96
#define BD_EYE_H 128
#define BD_EYE_DX 64     // eye centre from the vertical axis
#define BD_EYE_Y (SCR / 2 - 26)
#define BD_RING_R 180    // radius of the dot ring
#define BD_SHOW_MS 2000  // the ring stays this long after the last turn, then fades
#define BD_FADE_MS 500
#define BD_BLINK_EVERY 4200
#define BD_BLINK_MS 150

static struct {
    lv_timer_t *tm;
    lv_obj_t *eye[2], *iris[2], *pupil[2], *glint[2];
    lv_obj_t *dot[N_GROUPS + 2], *dot_ic[N_GROUPS + 2], *pill, *pill_lbl, *hint;
    uint32_t t0, turn_ms, seen_until, wide_until;
    float lx, ly;          // gaze, px from the eye centre (eased)
    lv_opa_t ring_opa;
    int ring_sel;          // selection the ring was last drawn for (-1 none)
    uint32_t iris_col;
} BD;

static float bd_ring_show(uint32_t now)
{
    if (!BD.turn_ms) return 0;
    const uint32_t since = now - BD.turn_ms;
    if (since < BD_SHOW_MS) return 1;
    return clampf(1.0f - (float)(since - BD_SHOW_MS) / BD_FADE_MS, 0, 1);
}

static void bd_ring_draw(float show)
{
    const lv_opa_t opa = (lv_opa_t)(255 * show);
    const bool redo = BD.ring_sel != U.home_sel;
    if (opa == BD.ring_opa && !redo) return;
    BD.ring_opa = opa;
    for (int i = 0; i < U.n_home; i++) {
        const bool sel = i == U.home_sel;
        if (redo) {
            lv_obj_set_size(BD.dot[i], sel ? 38 : 12, sel ? 38 : 12);
            set_hidden(BD.dot_ic[i], !sel);
            const float a = -(float)M_PI / 2 + 2 * (float)M_PI * i / U.n_home;
            place(BD.dot[i], SCR / 2 + (int)(BD_RING_R * cosf(a)), SCR / 2 + (int)(BD_RING_R * sinf(a)));
        }
        // Fade with per-part opacities, not style opa (which LVGL 8 draws through a layer for objects with children).
        set_hidden(BD.dot[i], opa == 0);
        lv_obj_set_style_bg_opa(BD.dot[i], sel ? opa : (lv_opa_t)(opa * 8 / 10), 0);
        lv_obj_set_style_text_opa(BD.dot_ic[i], opa, 0);
        lv_obj_set_style_img_opa(BD.dot_ic[i], opa, 0);
    }
    set_hidden(BD.pill, opa == 0);
    lv_obj_set_style_bg_opa(BD.pill, opa, 0);
    lv_obj_set_style_text_opa(BD.pill_lbl, opa, 0);
    if (redo) {
        lv_label_set_text_fmt(BD.pill_lbl, "%s?", home_name(U.home_sel));
        BD.ring_sel = U.home_sel;
    }
    lv_obj_set_style_text_opa(BD.hint, (lv_opa_t)(255 - opa), 0);
}

static void bd_hint_refresh(void)
{
    if (!U.ntests) return;  // keeps "waiting for tests..."
    const char *t = U.hs_state & 2 ? "say \"Hey Rock\"" : "turn the knob";
    if (strcmp(lv_label_get_text(BD.hint), t)) lv_label_set_text(BD.hint, t);
}

static void bd_tick(lv_timer_t *t)
{
    (void)t;
    const uint32_t now = lv_tick_get(), el = now - BD.t0;
    const float show = U.ntests ? bd_ring_show(now) : 0;
    // Where to look: the selected dot while the ring is up, the camera while someone is in view, else wander.
    float tx, ty;
    if (show > 0) {
        const float a = -(float)M_PI / 2 + 2 * (float)M_PI * U.home_sel / (U.n_home ? U.n_home : 1);
        tx = cosf(a) * 22;
        ty = sinf(a) * 24;
    } else if ((int32_t)(BD.seen_until - now) > 0) {
        tx = -18;
        ty = -22;
    } else {
        tx = sinf(el / 2100.0f) * 14;
        ty = sinf(el / 3300.0f) * 7;
    }
    BD.lx += (tx - BD.lx) * 0.25f;
    BD.ly += (ty - BD.ly) * 0.25f;
    const uint32_t cyc = el % BD_BLINK_EVERY;
    const float blink = cyc < BD_BLINK_MS ? 1.0f - fabsf((float)cyc - BD_BLINK_MS / 2.0f) / (BD_BLINK_MS / 2.0f) : 0;
    const bool wide = (int32_t)(BD.wide_until - now) > 0;
    const int w = BD_EYE_W + (wide ? 10 : 0);
    const int h = (int)((BD_EYE_H + (wide ? 16 : 0)) * (1.0f - blink * 0.92f));
    const uint32_t iris = show > 0 ? home_col(U.home_sel) : COL_LINE;
    for (int e = 0; e < 2; e++) {
        lv_obj_set_size(BD.eye[e], w, h);
        lv_obj_set_style_radius(BD.eye[e], h / 2 < 44 ? h / 2 : 44, 0);
        place(BD.eye[e], SCR / 2 + (e ? BD_EYE_DX : -BD_EYE_DX), BD_EYE_Y);
        const bool open = h > 30;
        set_hidden(BD.iris[e], !open);
        if (!open) continue;
        lv_obj_align(BD.iris[e], LV_ALIGN_CENTER, (int)BD.lx, (int)BD.ly);
        if (iris != BD.iris_col) lv_obj_set_style_bg_color(BD.iris[e], hex(iris), 0);
    }
    BD.iris_col = iris;
    bd_ring_draw(show);
    bd_hint_refresh();
}

static void bd_eyes_clicked(lv_event_t *e)
{
    (void)e;
    if (!home_tapped()) return;
    if (bd_ring_show(lv_tick_get()) > 0) ui_key(UI_KEY_OK);
    else if (U.ntests) BD.turn_ms = lv_tick_get();
}

static void bd_build(lv_obj_t *s)
{
    memset(&BD, 0, sizeof(BD));
    BD.t0 = lv_tick_get();
    BD.ring_sel = -1;
    BD.ring_opa = 1;  // force the first draw
    BD.iris_col = 0xffffffff;
    for (int e = 0; e < 2; e++) {
        lv_obj_t *eye = fbox(s, BD_EYE_W, BD_EYE_H, COL_TEXT, 44);
        lv_obj_set_style_clip_corner(eye, true, 0);
        lv_obj_set_ext_click_area(eye, 16);
        home_clickable(eye, bd_eyes_clicked, NULL);
        BD.eye[e] = eye;
        BD.iris[e] = circle(eye, 62, COL_LINE, LV_OPA_COVER);
        lv_obj_clear_flag(BD.iris[e], LV_OBJ_FLAG_CLICKABLE);
        BD.pupil[e] = circle(BD.iris[e], 34, COL_BG, LV_OPA_COVER);
        lv_obj_center(BD.pupil[e]);
        lv_obj_clear_flag(BD.pupil[e], LV_OBJ_FLAG_CLICKABLE);
        BD.glint[e] = circle(BD.iris[e], 12, 0xffffff, LV_OPA_COVER);
        lv_obj_clear_flag(BD.glint[e], LV_OBJ_FLAG_CLICKABLE);
        lv_obj_align(BD.glint[e], LV_ALIGN_CENTER, -9, -10);
    }
    BD.hint = label(s, U.ntests ? "" : LV_SYMBOL_REFRESH "  waiting for tests...", &lv_font_montserrat_14, COL_MUTED);
    lv_obj_align(BD.hint, LV_ALIGN_CENTER, 0, 120);
    for (int i = 0; i < U.n_home; i++) {
        BD.dot[i] = circle(s, 12, home_col(i), LV_OPA_COVER);
        BD.dot_ic[i] = home_icon(BD.dot[i], i, &lv_font_montserrat_20, COL_BG);
        lv_obj_center(BD.dot_ic[i]);
        tap_item(BD.dot[i], i, 10);
        lv_obj_add_flag(BD.dot[i], LV_OBJ_FLAG_HIDDEN);
    }
    BD.pill = fbox(s, 200, 42, COL_TEXT, 21);
    place(BD.pill, SCR / 2, SCR / 2 + 90);
    home_clickable(BD.pill, home_open_cb, NULL);
    BD.pill_lbl = label(BD.pill, "", &lv_font_montserrat_20, COL_BG);
    lv_label_set_long_mode(BD.pill_lbl, LV_LABEL_LONG_DOT);
    lv_obj_set_width(BD.pill_lbl, 184);
    lv_obj_center(BD.pill_lbl);
    lv_obj_add_flag(BD.pill, LV_OBJ_FLAG_HIDDEN);
    bd_tick(NULL);
    BD.tm = lv_timer_create(bd_tick, 33, NULL);
}

static void bd_select(int dir)
{
    (void)dir;
    BD.turn_ms = lv_tick_get();
}

// The first press with the ring hidden only shows it (so a press never opens something you can't see).
static bool bd_key(ui_key_t k)
{
    if (k == UI_KEY_OK && U.ntests && bd_ring_show(lv_tick_get()) <= 0) {
        BD.turn_ms = lv_tick_get();
        return true;
    }
    return false;
}

static void bd_leave(void) { face_timer_stop(&BD.tm); }

static void bd_sense(ui_sense_t kind, int value, const char *name)
{
    (void)name;
    const uint32_t now = lv_tick_get();
    if (kind == UI_SENSE_FACE) BD.seen_until = (value & 0xff) ? now + 1500 : now;
    else if (kind == UI_SENSE_WAKE) BD.wide_until = now + 900;
}

// Group page: outlined pills, no fill; the selected one gets a thicker cream outline. A small pair of Buddy's
// eyes sits over the title, looking down at the list.
static void bd_card(lv_obj_t *c, bool sel, uint32_t gcol)
{
    (void)gcol;
    lv_obj_set_style_bg_opa(c, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(c, 22, 0);
    lv_obj_set_style_border_width(c, sel ? 2 : 1, 0);
    lv_obj_set_style_border_color(c, hex(sel ? COL_TEXT : mix_col(COL_TEXT, COL_BG, 60)), 0);
}

static void bd_header(lv_obj_t *hdr, lv_obj_t *title, int grp)
{
    lv_obj_t *eyes = fbox(hdr, 52, 30, COL_BG, 0);
    lv_obj_set_style_bg_opa(eyes, LV_OPA_TRANSP, 0);
    for (int e = 0; e < 2; e++) {
        lv_obj_t *eye = fbox(eyes, 18, 26, COL_TEXT, 9);
        lv_obj_align(eye, LV_ALIGN_CENTER, e ? 13 : -13, 0);
        lv_obj_t *p = circle(eye, 10, GCOL(&k_groups[grp]), LV_OPA_COVER);
        lv_obj_clear_flag(p, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_align(p, LV_ALIGN_CENTER, 2, 5);
    }
    lv_obj_move_to_index(eyes, 0);
    lv_obj_set_style_text_color(title, hex(COL_TEXT), 0);
}

static const face_t k_face_buddy = {
    .key = "buddy", .build = bd_build, .select = bd_select, .leave = bd_leave, .sense = bd_sense,
    .on_key = bd_key, .icons_y = -178, .chip_y = 90, .card = bd_card, .header = bd_header,
};
