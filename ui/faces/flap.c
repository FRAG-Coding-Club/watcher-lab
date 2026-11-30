// Flap: a split-flap departure board. Three rows of flaps show the selected item's name, its test count and
// its status (from the results on the device: ALL PASS, 2 FAIL, READY...). On a turn every flap steps through
// the alphabet to its new letter, each starting a moment apart, like a station board. Each letter is its own
// small box, so a flip only redraws small areas. Knob / swipe: next item. Tap the board: open.
// Included by ui_home.c.
#include <ctype.h>
#define FL_STEP_MS 34   // one flap
#define FL_SPREAD_MS 160  // flaps of one change start up to this far apart
#define FL_MAXC 12

static const char k_fl_chars[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789&-:";

typedef struct {
    int n, w, h, gap, y;
    const lv_font_t *font;
    const char *tag;
} fl_row_t;

static const fl_row_t k_fl_rows[3] = {
    {12, 27, 44, 3, SCR / 2 - 42, &lv_font_montserrat_28, "GROUP"},
    {8, 25, 36, 3, SCR / 2 + 32, &lv_font_montserrat_20, "TESTS"},
    {8, 25, 36, 3, SCR / 2 + 94, &lv_font_montserrat_20, "STATUS"},
};

static struct {
    lv_timer_t *tm;
    lv_obj_t *scr, *lbl[3][FL_MAXC], *icon;
    char cur[3][FL_MAXC + 1], want[3][FL_MAXC + 1];
    uint32_t next[3][FL_MAXC];  // when the cell flips next (0 = idle)
    int icon_for;
} FL;

static int fl_index(char c)
{
    const char *p = c ? strchr(k_fl_chars, c) : NULL;
    return p ? (int)(p - k_fl_chars) : 0;
}

// Centre s (upper-cased, unknown characters as spaces) in n cells.
static void fl_pad(char *out, int n, const char *s)
{
    char up[48];
    int len = 0;
    for (; s[len] && len < n; len++) {
        char c = (char)toupper((unsigned char)s[len]);
        up[len] = strchr(k_fl_chars, c) && c ? c : ' ';
    }
    const int l = (n - len) / 2;
    memset(out, ' ', n);
    memcpy(out + l, up, len);
    out[n] = 0;
}

// The three rows for item i.
static void fl_rows_for(int i, char rows[3][FL_MAXC + 1])
{
    const int key = U.home_items[i];
    char count[16], status[16];
    if (key == HOME_RESULTS) {
        snprintf(count, sizeof(count), "%d RUNS", U.nhist);
        snprintf(status, sizeof(status), "TODAY");
    } else if (key == HOME_ABOUT) {
        snprintf(count, sizeof(count), "%s", U.have_hello ? U.platform : "--");
        snprintf(status, sizeof(status), "SETTINGS");
    } else {
        int n = 0, pass = 0, fail = 0;
        for (int t = 0; t < U.ntests; t++) {
            if (strcmp(U.tests[t].group, k_groups[key].key)) continue;
            n++;
            pass += !strcmp(U.tests[t].rstatus, "pass");
            fail += !strcmp(U.tests[t].rstatus, "fail") || !strcmp(U.tests[t].rstatus, "error");
        }
        snprintf(count, sizeof(count), "%02d TESTS", n);
        if (fail) snprintf(status, sizeof(status), "%d FAIL", fail);
        else if (pass && pass == n) snprintf(status, sizeof(status), "ALL PASS");
        else if (pass) snprintf(status, sizeof(status), "%d PASS", pass);
        else snprintf(status, sizeof(status), "READY");
    }
    fl_pad(rows[0], k_fl_rows[0].n, home_name(i));
    fl_pad(rows[1], k_fl_rows[1].n, count);
    fl_pad(rows[2], k_fl_rows[2].n, status);
}

static void fl_set_cell(int r, int c, char ch)
{
    FL.cur[r][c] = ch;
    char t[2] = {ch, 0};
    lv_label_set_text(FL.lbl[r][c], t);
}

static void fl_icon(void)
{
    if (FL.icon_for == U.home_sel) return;
    if (FL.icon) lv_obj_del(FL.icon);
    FL.icon = home_icon(FL.scr, U.home_sel, &lv_font_montserrat_28, home_col(U.home_sel));
    place(FL.icon, SCR / 2, SCR / 2 + 150);
    lv_obj_move_background(FL.icon);  // under the greeting chip, which shares its spot
    FL.icon_for = U.home_sel;
}

static void fl_tick(lv_timer_t *t)
{
    (void)t;
    const uint32_t now = lv_tick_get();
    bool busy = false;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < k_fl_rows[r].n; c++) {
            if (FL.cur[r][c] == FL.want[r][c]) {
                FL.next[r][c] = 0;
                continue;
            }
            busy = true;
            if (!FL.next[r][c]) {
                FL.next[r][c] = now + (uint32_t)(rand() % FL_SPREAD_MS);
            } else if ((int32_t)(now - FL.next[r][c]) >= 0) {
                // Every step that is due (more than one when frames come slowly), then one label update.
                int k = fl_index(FL.cur[r][c]);
                while ((int32_t)(now - FL.next[r][c]) >= 0 && k_fl_chars[k] != FL.want[r][c]) {
                    k = (k + 1) % (int)(sizeof(k_fl_chars) - 1);
                    FL.next[r][c] += FL_STEP_MS;
                }
                fl_set_cell(r, c, k_fl_chars[k]);
            }
        }
    }
    if (!busy) face_timer_stop(&FL.tm);
}

static void fl_build(lv_obj_t *s)
{
    memset(&FL, 0, sizeof(FL));
    FL.icon_for = -1;
    FL.scr = s;
    if (!U.ntests) {
        home_waiting(s, COL_TEXT, COL_MUTED);
        return;
    }
    lv_obj_t *title = label(s, "WATCHER LAB", &lv_font_montserrat_14, COL_ACCENT);
    lv_obj_set_style_text_letter_space(title, 4, 0);
    place(title, SCR / 2, 70);
    // The board: one clickable area holding every cell.
    lv_obj_t *board = fbox(s, SCR, 250, COL_BG, 0);
    lv_obj_set_style_bg_opa(board, LV_OPA_TRANSP, 0);
    place(board, SCR / 2, SCR / 2 + 20);
    home_clickable(board, home_open_cb, NULL);
    const int by = SCR / 2 + 20 - 125;  // board top, screen y
    fl_rows_for(U.home_sel, FL.want);
    const uint32_t top = mix_col(COL_TEXT, COL_PANEL, 14);  // the upper flap is a shade lighter
    for (int r = 0; r < 3; r++) {
        const fl_row_t *R = &k_fl_rows[r];
        const int x0 = SCR / 2 - (R->n * (R->w + R->gap) - R->gap) / 2;
        lv_obj_t *tag = label(board, R->tag, &lv_font_montserrat_14, COL_ACCENT);
        lv_obj_set_style_text_letter_space(tag, 2, 0);
        lv_obj_set_pos(tag, x0, R->y - R->h / 2 - 20 - by);
        for (int c = 0; c < R->n; c++) {
            lv_obj_t *cell = fbox(board, R->w, R->h, COL_PANEL, 3);
            lv_obj_set_style_clip_corner(cell, true, 0);
            lv_obj_set_pos(cell, x0 + c * (R->w + R->gap), R->y - R->h / 2 - by);
            lv_obj_t *up = fbox(cell, R->w, R->h / 2, top, 0);
            lv_obj_set_pos(up, 0, 0);
            char t[2] = {FL.want[r][c], 0};
            FL.lbl[r][c] = label(cell, t, R->font, COL_TEXT);
            lv_obj_center(FL.lbl[r][c]);
            FL.cur[r][c] = FL.want[r][c];
            lv_obj_t *hinge = fbox(cell, R->w, 2, COL_BG, 0);
            lv_obj_set_pos(hinge, 0, R->h / 2 - 1);
        }
    }
    FL.icon = NULL;
    fl_icon();
}

static void fl_select(int dir)
{
    (void)dir;
    if (!U.ntests) return;
    fl_rows_for(U.home_sel, FL.want);
    fl_icon();
    face_timer_start(&FL.tm, fl_tick, 17);
}

static void fl_leave(void) { face_timer_stop(&FL.tm); }

// Group page: each test is a board tile with near-square corners whose title row is a split flap; the
// selected tile gets an amber outline. The title is upper case and letter-spaced, with a GROUP tag over it.
static void fl_card(lv_obj_t *c, bool sel, uint32_t gcol)
{
    (void)gcol;
    lv_obj_set_style_radius(c, 4, 0);
    lv_obj_set_style_bg_color(c, hex(COL_PANEL), 0);
    lv_obj_set_style_border_width(c, sel ? 2 : 0, 0);
    lv_obj_set_style_border_color(c, hex(COL_ACCENT), 0);
    // The title row is a flap: a lighter upper half with a hard edge at the middle (a gradient with both stops
    // at the centre), like the letters on home. No extra objects: ui.c finds the card's labels by position.
    lv_obj_t *head = lv_obj_get_child(c, 0);
    lv_obj_set_style_bg_opa(head, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(head, hex(mix_col(COL_TEXT, COL_PANEL, 14)), 0);
    lv_obj_set_style_bg_grad_color(head, hex(COL_PANEL), 0);
    lv_obj_set_style_bg_grad_dir(head, LV_GRAD_DIR_VER, 0);
    lv_obj_set_style_bg_main_stop(head, 127, 0);
    lv_obj_set_style_bg_grad_stop(head, 128, 0);
    lv_obj_set_style_radius(head, 2, 0);
    lv_obj_set_style_pad_hor(head, 4, 0);
}

static void fl_header(lv_obj_t *hdr, lv_obj_t *title, int grp)
{
    char up[24];
    fl_pad(up, (int)strlen(k_groups[grp].name), k_groups[grp].name);
    lv_label_set_text(title, up);
    lv_obj_set_style_text_letter_space(title, 3, 0);
    lv_obj_set_style_text_color(title, hex(COL_TEXT), 0);
    lv_obj_t *tag = label(hdr, "GROUP", &lv_font_montserrat_14, COL_ACCENT);
    lv_obj_set_style_text_letter_space(tag, 3, 0);
    lv_obj_move_to_index(tag, 0);
}

static const face_t k_face_flap = {
    .key = "flap", .build = fl_build, .select = fl_select, .leave = fl_leave, .icons_y = -170, .chip_y = 150,
    .card = fl_card, .header = fl_header,
};
