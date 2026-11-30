// Bubbles: a honeycomb of round buttons, one per item, in the item's colour. The honeycomb pans so the selected
// bubble sits in the middle at full size; bubbles further out shrink, and those past the rim are hidden. A pill
// at the bottom names the selection. Knob / swipe: pan to the next bubble. Tap a bubble: select it; tap the
// selected one: open. Included by ui_home.c.
#define BB_D 92      // px between neighbouring bubble centres
#define BB_RMAX 50
#define BB_RMIN 12
#define BB_CY (SCR / 2 - 12)  // centre of the honeycomb (a little above the screen centre, clear of the pill)
#define BB_PILL_Y (SCR / 2 + 152)
#define BB_PILL_TOP (BB_PILL_Y - 26)

static struct {
    glide_t g;
    lv_timer_t *tm;
    lv_obj_t *b[N_GROUPS + 2], *ic[N_GROUPS + 2], *ring, *pill, *name, *sub;
    int pill_for;
} BB;

// Honeycomb cell i: the centre, then a ring of 6, then the 6 cells between the outer corners (13 in all).
static void bb_hex(int i, float *x, float *y)
{
    if (i == 0) {
        *x = *y = 0;
    } else if (i <= 6) {
        const float a = (float)(i - 1) * (float)M_PI / 3.0f;
        *x = cosf(a);
        *y = sinf(a);
    } else {
        const float a = (float)M_PI / 6.0f + (float)(i - 7) * (float)M_PI / 3.0f;
        *x = sqrtf(3.0f) * cosf(a);
        *y = sqrtf(3.0f) * sinf(a);
    }
}

static const lv_font_t *bb_font(float r)
{
    return r >= 42 ? &lv_font_montserrat_48 : r >= 27 ? &lv_font_montserrat_28 : r >= 18 ? &lv_font_montserrat_20
                                                                                       : &lv_font_montserrat_14;
}

static void bb_layout(void)
{
    // Pan along the straight line between the two cells the position lies between.
    const int n = U.n_home;
    const float fr = BB.g.pos - floorf(BB.g.pos);
    float ax, ay, bx, by;
    bb_hex(home_wrap((int)floorf(BB.g.pos)), &ax, &ay);
    bb_hex(home_wrap((int)floorf(BB.g.pos) + 1), &bx, &by);
    const float cx = ax + (bx - ax) * fr, cy = ay + (by - ay) * fr;
    const int sel = home_wrap((int)lroundf(BB.g.pos));
    for (int i = 0; i < n; i++) {
        float hx, hy;
        bb_hex(i, &hx, &hy);
        const float x = SCR / 2 + (hx - cx) * BB_D, y = BB_CY + (hy - cy) * BB_D;
        const float d = hypotf(x - SCR / 2, y - BB_CY);
        const float r = clampf(BB_RMAX - d * 0.1f - d * d * 0.00055f, BB_RMIN, BB_RMAX);
        // Hidden past the rim, and under the name pill (anything reaching below BB_PILL_TOP).
        const bool show = d + r < 214 && y + r * 0.6f < BB_PILL_TOP;
        set_hidden(BB.b[i], !show);
        if (!show) continue;
        const int dia = (int)(2 * r);
        lv_obj_set_size(BB.b[i], dia, dia);
        place(BB.b[i], (int)x, (int)y);
        home_icon_font(BB.ic[i], i, bb_font(r));
        lv_obj_center(BB.ic[i]);
        set_hidden(BB.ic[i], r < 16);
        if (i == sel) {
            lv_obj_set_size(BB.ring, dia + 12, dia + 12);
            place(BB.ring, (int)x, (int)y);
        }
    }
    if (sel != BB.pill_for) {
        char t[32];
        home_sub_text(sel, t, sizeof(t));
        lv_label_set_text(BB.name, home_name(sel));
        lv_label_set_text(BB.sub, t);
        BB.pill_for = sel;
    }
}

static void bb_tick(lv_timer_t *t)
{
    (void)t;
    const bool moving = glide_step(&BB.g, 9.0f);
    bb_layout();
    if (!moving) face_timer_stop(&BB.tm);
}

static void bb_build(lv_obj_t *s)
{
    memset(&BB, 0, sizeof(BB));
    BB.pill_for = -1;
    glide_reset(&BB.g);
    if (!U.ntests) {
        home_waiting(s, COL_TEXT, COL_MUTED);
        return;
    }
    BB.ring = circle(s, 100, COL_BG, LV_OPA_TRANSP);
    lv_obj_set_style_border_width(BB.ring, 3, 0);
    lv_obj_set_style_border_color(BB.ring, hex(COL_TEXT), 0);
    lv_obj_set_style_border_opa(BB.ring, LV_OPA_90, 0);
    lv_obj_clear_flag(BB.ring, LV_OBJ_FLAG_CLICKABLE);
    for (int i = 0; i < U.n_home; i++) {
        BB.b[i] = circle(s, 40, home_col(i), LV_OPA_COVER);
        BB.ic[i] = home_icon(BB.b[i], i, &lv_font_montserrat_28, COL_BG);
        lv_obj_center(BB.ic[i]);
        tap_item(BB.b[i], i, 4);
    }
    BB.pill = fbox(s, 190, 52, COL_BG, 26);
    lv_obj_set_style_bg_opa(BB.pill, LV_OPA_80, 0);
    place(BB.pill, SCR / 2, BB_PILL_Y);
    BB.name = label(BB.pill, "", &lv_font_montserrat_20, COL_TEXT);
    lv_obj_align(BB.name, LV_ALIGN_CENTER, 0, -9);
    BB.sub = label(BB.pill, "", &lv_font_montserrat_14, COL_MUTED);
    lv_obj_align(BB.sub, LV_ALIGN_CENTER, 0, 13);
    bb_layout();
}

static void bb_select(int dir)
{
    if (!U.ntests) return;
    glide_select(&BB.g, dir);
    face_timer_start(&BB.tm, bb_tick, 16);
}

static void bb_leave(void) { face_timer_stop(&BB.tm); }

// Group page: soft rounded cards tinted with the group colour (stronger on the selected one, which also gets a
// white ring like the selected bubble on home), and the group's bubble over the title.
static void bb_card(lv_obj_t *c, bool sel, uint32_t gcol)
{
    lv_obj_set_style_bg_color(c, hex(mix_col(gcol, COL_BG, sel ? 92 : 38)), 0);
    lv_obj_set_style_radius(c, 24, 0);
    lv_obj_set_style_border_width(c, sel ? 2 : 0, 0);
    lv_obj_set_style_border_color(c, hex(COL_TEXT), 0);
}

static void bb_header(lv_obj_t *hdr, lv_obj_t *title, int grp)
{
    lv_obj_t *b = circle(hdr, 60, GCOL(&k_groups[grp]), LV_OPA_COVER);
    lv_obj_clear_flag(b, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *ic;
    if (k_groups[grp].img20) {
        ic = lv_img_create(b);
        lv_img_set_src(ic, k_groups[grp].img20);
    } else {
        ic = label(b, k_groups[grp].sym, &lv_font_montserrat_28, COL_BG);
    }
    icon_color(ic, COL_BG);
    lv_obj_center(ic);
    lv_obj_move_to_index(b, 0);
    lv_obj_set_style_text_color(title, hex(COL_TEXT), 0);
}

static const face_t k_face_bubbles = {
    .key = "bubbles", .build = bb_build, .select = bb_select, .leave = bb_leave, .icons_y = -190, .chip_y = 116,
    .card = bb_card, .header = bb_header,
};
