// Scroll: type first. The items are a list in large Montserrat that scrolls through the middle of the screen;
// the line in the middle is the selection (48 px, with its icon and test count under it), the lines above and
// below shrink, fade and follow the round edge. A short arc on the right rim shows where you are in the list.
// Knob / swipe up-down: scroll. Tap a line: select it; tap the middle line: open. Included by ui_home.c.
#define SC_ROW 64      // px between lines, plus SC_GAP either side of the big middle line
#define SC_GAP 18
#define SC_SHOW 2.6f   // lines within this many steps of the middle are drawn
#define SC_RIM 192     // radius the lines (and the position arc) keep inside

static struct {
    glide_t g;
    lv_timer_t *tm;
    lv_obj_t *ic[N_GROUPS + 2], *nm[N_GROUPS + 2];
    lv_obj_t *sub_ic, *sub, *track, *thumb;
    int sub_for;  // item the sub line was built for (-1 none)
} SC;

static const lv_font_t *sc_font(float ao)
{
    return ao < 0.5f ? &lv_font_montserrat_48 : ao < 1.5f ? &lv_font_montserrat_28 : &lv_font_montserrat_20;
}

static void sc_layout(void)
{
    for (int i = 0; i < U.n_home; i++) {
        const float o = glide_off(&SC.g, i), ao = fabsf(o);
        const bool show = ao < SC_SHOW;
        set_hidden(SC.nm[i], !show);
        set_hidden(SC.ic[i], !show || ao < 0.5f);  // the middle line's icon sits on the line under it
        if (!show) continue;
        const lv_font_t *f = sc_font(ao);
        if (lv_obj_get_style_text_font(SC.nm[i], 0) != f) lv_obj_set_style_text_font(SC.nm[i], f, 0);
        home_icon_font(SC.ic[i], i, ao < 1.5f ? &lv_font_montserrat_28 : &lv_font_montserrat_20);
        const float sgn = o < 0 ? -1.0f : 1.0f;
        const float dy = o * SC_ROW + sgn * fminf(ao, 1.0f) * SC_GAP;
        const int y = SCR / 2 + (int)dy - (ao < 0.5f ? 14 : 0);
        const float half = sqrtf(fmaxf(0.0f, (float)(SC_RIM * SC_RIM) - dy * dy));
        int x = SCR / 2 - (int)half + 38 + (int)(ao * 6);
        const lv_opa_t opa = (lv_opa_t)(255 * clampf(1.0f - ao * 0.28f, 0, 1) * clampf((SC_SHOW - ao) * 2.0f, 0, 1));
        if (ao >= 0.5f) {
            lv_obj_set_style_text_opa(SC.ic[i], opa, 0);
            lv_obj_set_style_img_opa(SC.ic[i], opa, 0);
            lv_obj_align(SC.ic[i], LV_ALIGN_LEFT_MID, x, y - SCR / 2);
            x += ao < 1.5f ? 40 : 30;
        }
        lv_obj_set_style_text_color(SC.nm[i], hex(ao < 0.5f ? COL_TEXT : mix_col(COL_TEXT, COL_BG, 190)), 0);
        lv_obj_set_style_text_opa(SC.nm[i], opa, 0);
        lv_obj_align(SC.nm[i], LV_ALIGN_LEFT_MID, x, y - SCR / 2);
    }
    // The line under the middle item: its icon and test count, shown once the list has settled near it.
    const int sel = home_wrap((int)lroundf(SC.g.pos));
    const float near = fabsf(glide_off(&SC.g, sel));
    if (sel != SC.sub_for) {
        if (SC.sub_ic) lv_obj_del(SC.sub_ic);
        SC.sub_ic = home_icon(lv_obj_get_parent(SC.sub), sel, &lv_font_montserrat_20, home_col(sel));
        char t[32];
        home_sub_text(sel, t, sizeof(t));
        lv_label_set_text(SC.sub, t);
        SC.sub_for = sel;
    }
    const lv_opa_t sub_opa = (lv_opa_t)(255 * clampf(1.0f - near * 3.0f, 0, 1));
    lv_obj_set_style_text_opa(SC.sub_ic, sub_opa, 0);
    lv_obj_set_style_img_opa(SC.sub_ic, sub_opa, 0);
    lv_obj_set_style_text_opa(SC.sub, sub_opa, 0);
    lv_obj_align(SC.sub_ic, LV_ALIGN_LEFT_MID, 46, 26);
    lv_obj_align(SC.sub, LV_ALIGN_LEFT_MID, 46 + 30, 26);
    // Position arc on the right rim: 57 degrees of track, a 10 degree thumb.
    const float p = U.n_home > 1 ? clampf(fmodf(SC.g.pos + U.n_home * 8, U.n_home) / (U.n_home - 1), 0, 1) : 0;
    const int a0 = 331 + (int)(p * 47);
    lv_arc_set_bg_angles(SC.thumb, a0 % 360, (a0 + 10) % 360);
}

static void sc_tick(lv_timer_t *t)
{
    (void)t;
    const bool moving = glide_step(&SC.g, 11.0f);
    sc_layout();
    if (!moving) face_timer_stop(&SC.tm);
}

static lv_obj_t *sc_arc(lv_obj_t *s, uint32_t col)
{
    lv_obj_t *a = lv_arc_create(s);
    lv_obj_set_size(a, SC_RIM * 2 + 6, SC_RIM * 2 + 6);
    lv_obj_center(a);
    lv_obj_remove_style(a, NULL, LV_PART_KNOB);
    lv_obj_clear_flag(a, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(a, 5, LV_PART_MAIN);
    lv_obj_set_style_arc_color(a, hex(col), LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(a, true, LV_PART_MAIN);
    lv_obj_set_style_arc_opa(a, LV_OPA_TRANSP, LV_PART_INDICATOR);
    lv_obj_set_style_pad_all(a, 0, LV_PART_MAIN);
    lv_arc_set_bg_angles(a, 331, 29);
    return a;
}

static void sc_build(lv_obj_t *s)
{
    memset(&SC, 0, sizeof(SC));
    SC.sub_for = -1;
    glide_reset(&SC.g);
    if (!U.ntests) {
        home_waiting(s, COL_TEXT, COL_MUTED);
        return;
    }
    SC.track = sc_arc(s, COL_LINE);
    SC.thumb = sc_arc(s, COL_TEXT);
    for (int i = 0; i < U.n_home; i++) {
        SC.ic[i] = home_icon(s, i, &lv_font_montserrat_28, home_col(i));
        SC.nm[i] = label(s, home_name(i), &lv_font_montserrat_28, COL_TEXT);
        lv_obj_set_style_text_align(SC.nm[i], LV_TEXT_ALIGN_LEFT, 0);
        tap_item(SC.nm[i], i, 10);
    }
    // A wide invisible strip across the middle opens the selection (the middle line is also a tap target).
    lv_obj_t *mid = fbox(s, 340, 70, COL_BG, 0);
    lv_obj_set_style_bg_opa(mid, LV_OPA_TRANSP, 0);
    place(mid, SCR / 2, SCR / 2);
    home_clickable(mid, home_open_cb, NULL);
    SC.sub = label(s, "", &lv_font_montserrat_14, COL_MUTED);
    sc_layout();
}

static void sc_select(int dir)
{
    if (!U.ntests) return;
    glide_select(&SC.g, dir);
    face_timer_start(&SC.tm, sc_tick, 16);
}

static void sc_leave(void) { face_timer_stop(&SC.tm); }

// Group page: no boxes. Tests are lines of type with a hairline between them; the selected one gets a bar in
// the group colour down its left side and full-strength text, the others are dimmed. The title is 48 px.
static void sc_card(lv_obj_t *c, bool sel, uint32_t gcol)
{
    lv_obj_set_style_bg_opa(c, LV_OPA_TRANSP, 0);
    lv_obj_set_style_radius(c, 0, 0);
    lv_obj_set_style_border_side(c, sel ? LV_BORDER_SIDE_LEFT : LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(c, sel ? 4 : 1, 0);
    lv_obj_set_style_border_color(c, hex(sel ? gcol : COL_LINE), 0);
    lv_obj_set_style_text_opa(c, sel ? LV_OPA_COVER : 150, 0);  // inherited by the card's labels
}

static void sc_header(lv_obj_t *hdr, lv_obj_t *title, int grp)
{
    (void)hdr;
    (void)grp;
    lv_obj_set_style_text_font(title, &lv_font_montserrat_48, 0);
    lv_obj_set_style_text_color(title, hex(COL_TEXT), 0);
}

static const face_t k_face_scroll = {
    .key = "scroll", .build = sc_build, .select = sc_select, .leave = sc_leave, .icons_y = -178, .chip_y = 168,
    .card = sc_card, .header = sc_header,
};
