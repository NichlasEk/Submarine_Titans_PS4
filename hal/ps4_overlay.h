#ifndef RECOMP_PS4_OVERLAY_H
#define RECOMP_PS4_OVERLAY_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int      g_ovl_open = 0;
static int      g_ovl_kbd_open = 0;
static int      g_ovl_cursor = 0;
static int      g_ovl_aspect_43 = 1;    /* 1 = 4:3 Pillarbox (native SC), 0 = 16:9 Wide */
static int      g_ovl_cursor_speed = 1; /* 0 = Slow, 1 = Normal, 2 = Fast */

/* On-screen keyboard state */
static const char *g_kbd_rows[4] = {
    "1234567890",
    "QWERTYUIOP",
    "ASDFGHJKL ",
    "ZXCVBNM.-_"
};
static int      g_kbd_row = 1;
static int      g_kbd_col = 0;
static char     g_kbd_preview[32];
static int      g_kbd_preview_len = 0;

/* Queued text/cheat injection buffer ('\n' = VK_RETURN, '\b' = VK_BACK) */
static char     g_ovl_type_buf[128];
static size_t   g_ovl_type_pos = 0;
static size_t   g_ovl_type_len = 0;
static int      g_ovl_type_delay = 0;

static void ovl_queue_text(const char *s) {
    if (!s) return;
    size_t n = strlen(s);
    if (n >= sizeof(g_ovl_type_buf)) n = sizeof(g_ovl_type_buf) - 1;
    memcpy(g_ovl_type_buf, s, n);
    g_ovl_type_buf[n] = '\0';
    g_ovl_type_pos = 0;
    g_ovl_type_len = n;
    g_ovl_type_delay = 2;
}

static void ovl_queue_char(char c) {
    if (g_ovl_type_pos >= g_ovl_type_len) {
        g_ovl_type_pos = 0;
        g_ovl_type_len = 0;
    }
    if (g_ovl_type_len + 1 < sizeof(g_ovl_type_buf)) {
        g_ovl_type_buf[g_ovl_type_len++] = c;
        g_ovl_type_buf[g_ovl_type_len] = '\0';
    }
}

/* Minimal 5x7 bitmap font (rows 0..6, bit 4 = left .. bit 0 = right) */
static void ovl_glyph(char ch, uint8_t rows[7]) {
    memset(rows, 0, 7);
    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
    static const struct { char c; uint8_t r[7]; } tbl[] = {
        {'A',{0x0E,0x11,0x11,0x1F,0x11,0x11,0x11}}, {'B',{0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E}},
        {'C',{0x0E,0x11,0x10,0x10,0x10,0x11,0x0E}}, {'D',{0x1E,0x11,0x11,0x11,0x11,0x11,0x1E}},
        {'E',{0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F}}, {'F',{0x1F,0x10,0x10,0x1E,0x10,0x10,0x10}},
        {'G',{0x0E,0x11,0x10,0x17,0x11,0x11,0x0E}}, {'H',{0x11,0x11,0x11,0x1F,0x11,0x11,0x11}},
        {'I',{0x0E,0x04,0x04,0x04,0x04,0x04,0x0E}}, {'J',{0x07,0x02,0x02,0x02,0x12,0x12,0x0C}},
        {'K',{0x11,0x12,0x14,0x18,0x14,0x12,0x11}}, {'L',{0x10,0x10,0x10,0x10,0x10,0x10,0x1F}},
        {'M',{0x11,0x1B,0x15,0x15,0x11,0x11,0x11}}, {'N',{0x11,0x19,0x15,0x13,0x11,0x11,0x11}},
        {'O',{0x0E,0x11,0x11,0x11,0x11,0x11,0x0E}}, {'P',{0x1E,0x11,0x11,0x1E,0x10,0x10,0x10}},
        {'Q',{0x0E,0x11,0x11,0x11,0x15,0x12,0x0D}}, {'R',{0x1E,0x11,0x11,0x1E,0x14,0x12,0x11}},
        {'S',{0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E}}, {'T',{0x1F,0x04,0x04,0x04,0x04,0x04,0x04}},
        {'U',{0x11,0x11,0x11,0x11,0x11,0x11,0x0E}}, {'V',{0x11,0x11,0x11,0x11,0x11,0x0A,0x04}},
        {'W',{0x11,0x11,0x11,0x15,0x15,0x1B,0x11}}, {'X',{0x11,0x11,0x0A,0x04,0x0A,0x11,0x11}},
        {'Y',{0x11,0x11,0x0A,0x04,0x04,0x04,0x04}}, {'Z',{0x1F,0x01,0x02,0x04,0x08,0x10,0x1F}},
        {'0',{0x0E,0x11,0x13,0x15,0x19,0x11,0x0E}}, {'1',{0x04,0x0C,0x04,0x04,0x04,0x04,0x0E}},
        {'2',{0x0E,0x11,0x01,0x06,0x08,0x10,0x1F}}, {'3',{0x1E,0x01,0x01,0x0E,0x01,0x01,0x1E}},
        {'4',{0x02,0x06,0x0A,0x12,0x1F,0x02,0x02}}, {'5',{0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E}},
        {'6',{0x0E,0x10,0x10,0x1E,0x11,0x11,0x0E}}, {'7',{0x1F,0x01,0x02,0x04,0x08,0x08,0x08}},
        {'8',{0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E}}, {'9',{0x0E,0x11,0x11,0x0F,0x01,0x01,0x0E}},
        {':',{0x00,0x04,0x04,0x00,0x04,0x04,0x00}}, {'-',{0x00,0x00,0x00,0x1F,0x00,0x00,0x00}},
        {'/',{0x01,0x02,0x02,0x04,0x08,0x08,0x10}}, {'+',{0x00,0x04,0x04,0x1F,0x04,0x04,0x00}},
        {'(',{0x02,0x04,0x08,0x08,0x08,0x04,0x02}}, {')',{0x08,0x04,0x02,0x02,0x02,0x04,0x08}},
        {'>',{0x10,0x08,0x04,0x02,0x04,0x08,0x10}}, {'.',{0x00,0x00,0x00,0x00,0x00,0x0C,0x0C}},
        {'_',{0x00,0x00,0x00,0x00,0x00,0x00,0x1F}},
    };
    for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); ++i) {
        if (tbl[i].c == ch) { memcpy(rows, tbl[i].r, 7); return; }
    }
}

#define OVL_ITEM_COUNT 10

static void ovl_handle_input(uint32_t prev, uint32_t curr,
                             uint32_t btn_l3, uint32_t btn_r3,
                             uint32_t btn_up, uint32_t btn_down,
                             uint32_t btn_left, uint32_t btn_right,
                             uint32_t btn_cross, uint32_t btn_circle,
                             uint32_t btn_square, uint32_t btn_triangle,
                             uint32_t btn_options) {
    int prev_combo = ((prev & btn_l3) && (prev & btn_r3));
    int curr_combo = ((curr & btn_l3) && (curr & btn_r3));
    uint32_t pressed = curr & ~prev;

    /* L3+R3 toggles full StarCraft PS4 Menu */
    if (curr_combo && !prev_combo) {
        if (g_ovl_kbd_open) {
            g_ovl_kbd_open = 0;
            g_ovl_open = 0;
        } else {
            g_ovl_open = !g_ovl_open;
        }
        return;
    }

    /* Single-click L3 (without R3) directly toggles the Virtual Keyboard! */
    if ((pressed & btn_l3) && !(curr & btn_r3) && !g_ovl_open) {
        g_ovl_kbd_open = !g_ovl_kbd_open;
        if (g_ovl_kbd_open) {
            g_kbd_preview_len = 0;
            g_kbd_preview[0] = '\0';
        }
        return;
    }

    if (g_ovl_kbd_open) {
        if (pressed & btn_up)    g_kbd_row = (g_kbd_row + 3) % 4;
        if (pressed & btn_down)  g_kbd_row = (g_kbd_row + 1) % 4;
        if (pressed & btn_left)  g_kbd_col = (g_kbd_col + 9) % 10;
        if (pressed & btn_right) g_kbd_col = (g_kbd_col + 1) % 10;
        if (pressed & btn_cross) {
            char ch = g_kbd_rows[g_kbd_row][g_kbd_col];
            /* First letter uppercase, subsequent letters lowercase for clean names */
            if (g_kbd_preview_len > 0 && ch >= 'A' && ch <= 'Z') {
                ch = (char)(ch - 'A' + 'a');
            }
            if (g_kbd_preview_len < 30) {
                g_kbd_preview[g_kbd_preview_len++] = ch;
                g_kbd_preview[g_kbd_preview_len] = '\0';
            }
            ovl_queue_char(ch);
        }
        if (pressed & btn_square) {
            if (g_kbd_preview_len > 0) {
                g_kbd_preview[--g_kbd_preview_len] = '\0';
            }
            ovl_queue_char('\b');
        }
        if (pressed & btn_triangle) {
            if (g_kbd_preview_len < 30) {
                g_kbd_preview[g_kbd_preview_len++] = ' ';
                g_kbd_preview[g_kbd_preview_len] = '\0';
            }
            ovl_queue_char(' ');
        }
        if (pressed & btn_options) {
            ovl_queue_char('\n');
            g_ovl_kbd_open = 0;
            g_ovl_open = 0;
        }
        if (pressed & btn_circle) {
            g_ovl_kbd_open = 0;
            g_ovl_open = 0;
        }
        return;
    }

    if (!g_ovl_open) return;

    if (pressed & btn_up) {
        g_ovl_cursor = (g_ovl_cursor + OVL_ITEM_COUNT - 1) % OVL_ITEM_COUNT;
    }
    if (pressed & btn_down) {
        g_ovl_cursor = (g_ovl_cursor + 1) % OVL_ITEM_COUNT;
    }
    if (pressed & btn_circle) {
        g_ovl_open = 0;
        return;
    }
    if (pressed & btn_cross) {
        switch (g_ovl_cursor) {
            case 0:
                g_ovl_open = 0;
                g_ovl_kbd_open = 1;
                g_kbd_preview_len = 0;
                g_kbd_preview[0] = '\0';
                break;
            case 1: ovl_queue_text("Commander\n"); g_ovl_open = 0; break;
            case 2: g_ovl_aspect_43 = !g_ovl_aspect_43; break;
            case 3: g_ovl_cursor_speed = (g_ovl_cursor_speed + 1) % 3; break;
            case 4: ovl_queue_text("\npower overwhelming\n"); g_ovl_open = 0; break;
            case 5: ovl_queue_text("\nshow me the money\n"); g_ovl_open = 0; break;
            case 6: ovl_queue_text("\nblack sheep wall\n"); g_ovl_open = 0; break;
            case 7: ovl_queue_text("\noperation cwal\n"); g_ovl_open = 0; break;
            case 8: ovl_queue_text("\nthere is no cow level\n"); g_ovl_open = 0; break;
            case 9: g_ovl_open = 0; break;
        }
    }
}

typedef void (*OvlRectFn)(float x0, float y0, float x1, float y1, float r, float g, float b, float a);

static void ovl_draw_text(OvlRectFn rect, float x, float y, float px, float py,
                          const char *s, float r, float g, float b, float a) {
    for (; *s; ++s, x += px * 6.0f) {
        if (*s == ' ') continue;
        uint8_t rows[7];
        ovl_glyph(*s, rows);
        for (int ry = 0; ry < 7; ++ry) {
            for (int rx = 0; rx < 5; ++rx) {
                if (rows[ry] & (1u << (4 - rx))) {
                    float gx = x + rx * px;
                    float gy = y + ry * py;
                    rect(gx, gy, gx + px, gy + py, r, g, b, a);
                }
            }
        }
    }
}

static void ovl_render_menu(OvlRectFn rect) {
    if (g_ovl_kbd_open) {
        rect(-0.62f, -0.42f, 0.62f, 0.56f, 0.00f, 0.72f, 1.00f, 0.92f);
        rect(-0.60f, -0.40f, 0.60f, 0.54f, 0.03f, 0.05f, 0.10f, 0.95f);
        ovl_draw_text(rect, -0.52f, -0.34f, 0.0052f, 0.0090f, "PS4 VIRTUAL KEYBOARD", 0.25f, 0.88f, 1.00f, 1.0f);
        rect(-0.54f, -0.22f, 0.54f, -0.10f, 0.08f, 0.14f, 0.24f, 0.95f);
        ovl_draw_text(rect, -0.50f, -0.19f, 0.0052f, 0.0090f, g_kbd_preview[0] ? g_kbd_preview : "(TYPE WITH X)", 1.0f, 0.95f, 0.70f, 1.0f);

        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < 10; ++c) {
                float x0 = -0.52f + c * 0.105f;
                float y0 = -0.04f + r * 0.125f;
                int sel = (r == g_kbd_row && c == g_kbd_col);
                rect(x0, y0, x0 + 0.092f, y0 + 0.105f,
                     sel ? 0.12f : 0.07f, sel ? 0.48f : 0.12f, sel ? 0.75f : 0.20f, 0.95f);
                char s[2] = { g_kbd_rows[r][c], '\0' };
                ovl_draw_text(rect, x0 + 0.028f, y0 + 0.020f, 0.0055f, 0.0095f, s,
                              sel ? 1.0f : 0.85f, sel ? 1.0f : 0.90f, sel ? 0.85f : 0.95f, 1.0f);
            }
        }
        ovl_draw_text(rect, -0.52f, 0.47f, 0.0038f, 0.0068f, "X:TYPE  SQ:BKSP  TR:SPACE  OPT:ENTER  O:DONE", 0.60f, 0.78f, 0.90f, 1.0f);
        return;
    }

    if (!g_ovl_open) return;
    /* Coordinates in NDC [-1..+1] */
    rect(-0.62f, -0.74f, 0.62f, 0.74f, 0.00f, 0.72f, 1.00f, 0.92f); /* Cyan border */
    rect(-0.60f, -0.72f, 0.60f, 0.72f, 0.03f, 0.05f, 0.10f, 0.95f); /* Dark panel */

    ovl_draw_text(rect, -0.52f, -0.64f, 0.0055f, 0.0095f, "STARCRAFT PS4 MENU (L3+R3)", 0.25f, 0.88f, 1.00f, 1.0f);
    rect(-0.54f, -0.53f, 0.54f, -0.52f, 0.15f, 0.55f, 0.75f, 0.8f);

    const char *speeds[3] = { "SLOW", "NORMAL", "FAST" };
    const char *labels[OVL_ITEM_COUNT];
    char b2[48], b3[48];
    snprintf(b2, sizeof(b2), "ASPECT RATIO: %s", g_ovl_aspect_43 ? "4:3 PILLAR" : "16:9 WIDE");
    snprintf(b3, sizeof(b3), "CURSOR SPEED: %s", speeds[g_ovl_cursor_speed % 3]);
    labels[0] = "VIRTUAL KEYBOARD (A-Z / 0-9)";
    labels[1] = "QUICK-TYPE NAME: COMMANDER";
    labels[2] = b2;
    labels[3] = b3;
    labels[4] = "CHEAT: POWER OVERWHELMING";
    labels[5] = "CHEAT: SHOW ME THE MONEY";
    labels[6] = "CHEAT: BLACK SHEEP WALL";
    labels[7] = "CHEAT: OPERATION CWAL";
    labels[8] = "CHEAT: THERE IS NO COW LEVEL";
    labels[9] = "CLOSE MENU";

    for (int i = 0; i < OVL_ITEM_COUNT; ++i) {
        float y = -0.46f + i * 0.102f;
        int sel = (i == g_ovl_cursor);
        if (sel) {
            rect(-0.55f, y - 0.015f, 0.55f, y + 0.072f, 0.08f, 0.35f, 0.55f, 0.88f);
            ovl_draw_text(rect, -0.52f, y, 0.0048f, 0.0085f, ">", 1.0f, 0.85f, 0.2f, 1.0f);
        }
        ovl_draw_text(rect, -0.47f, y, 0.0048f, 0.0085f, labels[i],
                      sel ? 1.0f : 0.82f, sel ? 0.98f : 0.86f, sel ? 0.80f : 0.92f, 1.0f);
    }

    ovl_draw_text(rect, -0.52f, 0.62f, 0.0040f, 0.0070f, "X: SELECT  O: CLOSE  L2: PRECISION", 0.55f, 0.70f, 0.82f, 1.0f);
}

#endif /* RECOMP_PS4_OVERLAY_H */
