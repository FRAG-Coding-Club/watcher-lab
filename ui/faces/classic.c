// Classic: the original home. A ring of group dots round a large centre disc that names the selected group.
// Sensing: a halo round the disc for faces (green for an enrolled person, accent2 for anyone else) and two
// amber ripples for the wake word. Included by ui_home.c.
#define CL_RIPPLE_MS 900

static void cl_refresh(void)
{
    for (int i = 0; i < U.n_home; i++) {
        bool sel = i == U.home_sel;
        uint32_t col = home_col(i);
        lv_obj_t *d = U.home_dot[i];
        lv_obj_set_size(d, sel ? 56 : 40, sel ? 56 : 40);
        lv_obj_set_style_bg_color(d, hex(sel ? col : COL_PANEL), 0);
        lv_obj_set_style_border_width(d, sel ? 0 : 2, 0);
        lv_obj_set_style_border_color(d, hex(col), 0);
        icon_color(lv_obj_get_child(d, 0), sel ? COL_BG : col);
        double ang = -M_PI / 2 + 2 * M_PI * i / U.n_home;
        int r = 162;
        lv_obj_align(d, LV_ALIGN_CENTER, (int)(r * cos(ang)), (int)(r * sin(ang)));
    }
    int key = U.home_items[U.home_sel];
    bool img = key >= 0 && k_groups[key].img48;
    if (img) {
        lv_img_set_src(U.home_img, k_groups[key].img48);
        icon_color(U.home_img, GCOL(&k_groups[key]));
    }
    if (img) lv_obj_clear_flag(U.home_img, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_add_flag(U.home_img, LV_OBJ_FLAG_HIDDEN);
    if (img) lv_obj_add_flag(U.home_sym, LV_OBJ_FLAG_HIDDEN);
    else lv_obj_clear_flag(U.home_sym, LV_OBJ_FLAG_HIDDEN);
    char sub[32];
    home_sub_text(U.home_sel, sub, sizeof(sub));
    lv_label_set_text(U.home_sym, home_sym(U.home_sel));
    lv_obj_set_style_text_color(U.home_sym, hex(key >= 0 ? GCOL(&k_groups[key]) : COL_TEXT), 0);
    lv_label_set_text(U.home_name, home_name(U.home_sel));
    lv_label_set_text(U.home_sub, sub);
}


static void cl_ripple_exec(void *obj, int32_t v)  // v 0..1000
{
    const int d = 230 + (390 - 230) * v / 1000;
    lv_obj_set_size(obj, d, d);
    lv_obj_center(obj);
    lv_obj_set_style_border_opa(obj, (lv_opa_t)(230 * (1000 - v) / 1000), 0);
}

static lv_obj_t *cl_ring(lv_obj_t *s, int d, int width)
{
    lv_obj_t *o = circle(s, d, COL_BG, LV_OPA_TRANSP);
    lv_obj_center(o);
    lv_obj_set_style_border_width(o, width, 0);
    lv_obj_set_style_border_opa(o, LV_OPA_TRANSP, 0);
    lv_obj_clear_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

static void cl_halo_set(bool on, uint32_t col)
{
    if (!U.hs_halo) return;
    if (on && (!U.hs_halo_on || col != U.hs_halo_col)) {
        lv_obj_set_style_border_color(U.hs_halo, hex(col), 0);
        lv_obj_set_style_border_opa(U.hs_halo, LV_OPA_COVER, 0);
        if (!U.hs_halo_on) lv_obj_fade_in(U.hs_halo, 250, 0);
    } else if (!on && U.hs_halo_on) {
        lv_obj_fade_out(U.hs_halo, 600, 0);
    }
    U.hs_halo_on = on;
    U.hs_halo_col = col;
}

static void cl_build(lv_obj_t *s)
{
    for (int i = 0; i < 2; i++) U.hs_ripple[i] = cl_ring(s, 230, 4);  // under the centre and the dots
    U.hs_halo = cl_ring(s, 248, 7);
    lv_obj_set_style_opa(U.hs_halo, LV_OPA_TRANSP, 0);
    U.hs_halo_on = false;
    lv_obj_t *center = circle(s, 230, COL_PANEL, LV_OPA_COVER);
    edge(center);
    lv_obj_center(center);
    home_clickable(center, home_open_cb, NULL);
    U.home_sym = label(center, "", &lv_font_montserrat_48, COL_TEXT);
    lv_obj_align(U.home_sym, LV_ALIGN_CENTER, 0, -40);
    U.home_img = lv_img_create(center);  // shown instead of home_sym for groups with an image icon
    lv_obj_align(U.home_img, LV_ALIGN_CENTER, 0, -40);
    lv_obj_add_flag(U.home_img, LV_OBJ_FLAG_HIDDEN);
    U.home_name = label(center, "", &lv_font_montserrat_28, COL_TEXT);
    lv_obj_align(U.home_name, LV_ALIGN_CENTER, 0, 20);
    U.home_sub = label(center, "", &lv_font_montserrat_14, COL_MUTED);
    lv_obj_align(U.home_sub, LV_ALIGN_CENTER, 0, 54);
    if (!U.ntests) {
        lv_label_set_text(U.home_sym, LV_SYMBOL_REFRESH);
        lv_label_set_text(U.home_name, "Watcher Lab");
        lv_label_set_text(U.home_sub, "waiting for tests...");
    }
    for (int i = 0; i < U.n_home; i++) {
        int key = U.home_items[i];
        lv_obj_t *d = circle(s, 40, COL_PANEL, LV_OPA_COVER);
        tap_item(d, i, 8);
        lv_obj_t *l;
        if (key >= 0 && k_groups[key].img20) {
            l = lv_img_create(d);
            lv_img_set_src(l, k_groups[key].img20);
        } else {
            l = label(d, home_sym(i), &lv_font_montserrat_20, COL_TEXT);
        }
        lv_obj_center(l);
        U.home_dot[i] = d;
    }
    if (U.ntests) cl_refresh();
}

static void cl_select(int dir)
{
    (void)dir;
    cl_refresh();
}

static void cl_leave(void)
{
    for (int i = 0; i < 2; i++) {
        if (U.hs_ripple[i]) lv_anim_del(U.hs_ripple[i], NULL);
        U.hs_ripple[i] = NULL;
    }
    if (U.hs_halo) lv_anim_del(U.hs_halo, NULL);
    U.hs_halo = NULL;
    U.home_sym = U.home_img = U.home_name = U.home_sub = NULL;
}

static void cl_sense(ui_sense_t kind, int value, const char *name)
{
    if (kind == UI_SENSE_FACE) {
        cl_halo_set((value & 0xff) > 0, name && name[0] ? COL_PASS : COL_ACCENT2);
    } else if (kind == UI_SENSE_WAKE) {
        for (int i = 0; i < 2; i++) {
            lv_obj_t *r = U.hs_ripple[i];
            if (!r) continue;
            lv_obj_set_style_border_color(r, hex(COL_WARN), 0);
            lv_anim_t a;
            lv_anim_init(&a);
            lv_anim_set_var(&a, r);
            lv_anim_set_exec_cb(&a, cl_ripple_exec);
            lv_anim_set_values(&a, 0, 1000);
            lv_anim_set_time(&a, CL_RIPPLE_MS);
            lv_anim_set_delay(&a, i * 260);
            lv_anim_set_path_cb(&a, lv_anim_path_ease_out);
            lv_anim_start(&a);
        }
    }
}

static const face_t k_face_classic = {
    .key = "classic", .build = cl_build, .select = cl_select, .leave = cl_leave, .sense = cl_sense,
    .icons_y = -88, .chip_y = 84,
};
