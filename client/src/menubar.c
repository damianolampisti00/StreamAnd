/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * The app menu bar (see menubar.h). Laid out for a 720 px wide screen and
 * scaled for others: a dark bar with a soft shadow, the items side by side,
 * each an icon over its label.
 */
#include "menubar.h"

#include <GLES2/gl2.h>
#include <screen/screen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <ft2build.h>
#include FT_FREETYPE_H

#define MAX_ITEMS 5
#define SLIDE_MS 160.0
#define FONT "/usr/fonts/font_repository/monotype/SlatePro.ttf"

static GLuint g_prog, g_white;
static GLint u_scr, u_col, u_tex;
static int g_sw, g_sh;
static float k; /* scale from the 720 px layout */

static struct {
    int icon;
    GLuint tex; /* the label as an alpha texture (0: no font) */
    int tw, th;
} g_item[MAX_ITEMS];
static int g_n;

static int g_open;             /* wanted state */
static double g_t0, g_p0;      /* when the slide began, and where from */
static int g_down = MB_NOTHING; /* where the finger went down while shown */
static int g_pressed = -1;     /* the item under the finger */

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* 0 = hidden, 1 = fully down */
static double position(void)
{
    double t = (now_ms() - g_t0) / SLIDE_MS, p;
    if (t > 1)
        t = 1;
    t = 1 - (1 - t) * (1 - t); /* ease out */
    p = g_p0 + ((g_open ? 1 : 0) - g_p0) * t;
    return p;
}

static float bar_h(void) { return 156 * k; }

static const char *VS =
    "attribute vec2 a_pos; attribute vec2 a_uv; varying vec2 v_uv; uniform vec2 u_scr;\n"
    "void main() { v_uv = a_uv;\n"
    "  gl_Position = vec4(a_pos.x / u_scr.x * 2.0 - 1.0, 1.0 - a_pos.y / u_scr.y * 2.0, 0.0, 1.0); }\n";
static const char *FS =
    "precision mediump float; varying vec2 v_uv; uniform vec4 u_col; uniform sampler2D u_tex;\n"
    "void main() { gl_FragColor = vec4(u_col.rgb, u_col.a * texture2D(u_tex, v_uv).a); }\n";

static GLuint shader(GLenum type, const char *src)
{
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, NULL);
    glCompileShader(s);
    return s;
}

static GLuint alpha_texture(const unsigned char *a, int w, int h)
{
    GLuint t;
    glGenTextures(1, &t);
    glActiveTexture(GL_TEXTURE3); /* 0-2 hold the picture's planes */
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_ALPHA, w, h, 0, GL_ALPHA, GL_UNSIGNED_BYTE, a);
    return t;
}

void menubar_init(int sw, int sh)
{
    unsigned char one = 255;
    g_sw = sw;
    g_sh = sh;
    k = (sw < sh ? sw : sh) / 720.0f;
    g_prog = glCreateProgram();
    glAttachShader(g_prog, shader(GL_VERTEX_SHADER, VS));
    glAttachShader(g_prog, shader(GL_FRAGMENT_SHADER, FS));
    glBindAttribLocation(g_prog, 0, "a_pos");
    glBindAttribLocation(g_prog, 1, "a_uv");
    glLinkProgram(g_prog);
    u_scr = glGetUniformLocation(g_prog, "u_scr");
    u_col = glGetUniformLocation(g_prog, "u_col");
    u_tex = glGetUniformLocation(g_prog, "u_tex");
    g_white = alpha_texture(&one, 1, 1); /* plain shapes sample this */
}

/* the label in the phone's font, as an alpha bitmap (ASCII and Latin-1) */
static GLuint render_label(FT_Face face, const char *s, int *tw, int *th)
{
    int asc = face->size->metrics.ascender >> 6, desc = -(face->size->metrics.descender >> 6);
    int w = 0, h = asc + desc, x = 0, pass;
    unsigned char *buf = NULL;
    GLuint t;
    if (h <= 0)
        return 0;
    for (pass = 0; pass < 2; pass++) { /* 0: measure, 1: draw */
        const unsigned char *p;
        x = 0;
        for (p = (const unsigned char *)s; *p; p++) {
            unsigned c = *p;
            FT_GlyphSlot g;
            int r, col;
            if (c >= 0xC0 && (p[1] & 0xC0) == 0x80) { /* two-byte UTF-8 */
                c = (c & 0x1F) << 6 | (p[1] & 0x3F);
                p++;
            }
            if (FT_Load_Char(face, c, FT_LOAD_RENDER))
                continue;
            g = face->glyph;
            if (pass == 1)
                for (r = 0; r < (int)g->bitmap.rows; r++)
                    for (col = 0; col < (int)g->bitmap.width; col++) {
                        int px = x + g->bitmap_left + col, py = asc - g->bitmap_top + r;
                        unsigned char v = g->bitmap.buffer[r * g->bitmap.pitch + col];
                        if (px >= 0 && px < w && py >= 0 && py < h && v > buf[py * w + px])
                            buf[py * w + px] = v;
                    }
            x += g->advance.x >> 6;
        }
        if (pass == 0) {
            w = x + 2;
            buf = calloc(w, h);
            if (!buf)
                return 0;
        }
    }
    t = alpha_texture(buf, w, h);
    free(buf);
    *tw = w;
    *th = h;
    return t;
}

void menubar_set_items(const char **labels, const int *icons, int n)
{
    FT_Library lib = NULL;
    FT_Face face = NULL;
    int i;
    for (i = 0; i < g_n; i++)
        if (g_item[i].tex)
            glDeleteTextures(1, &g_item[i].tex);
    if (n > MAX_ITEMS)
        n = MAX_ITEMS;
    if (FT_Init_FreeType(&lib) || FT_New_Face(lib, FONT, 0, &face))
        face = NULL; /* no font: icons only */
    else
        FT_Set_Pixel_Sizes(face, 0, (int)(25 * k));
    for (i = 0; i < n; i++) {
        g_item[i].icon = icons[i];
        g_item[i].tex = face ? render_label(face, labels[i], &g_item[i].tw, &g_item[i].th) : 0;
    }
    g_n = n;
    if (face)
        FT_Done_Face(face);
    if (lib)
        FT_Done_FreeType(lib);
}

static void start_slide(int open)
{
    g_p0 = position();
    g_open = open;
    g_t0 = now_ms();
    g_down = MB_NOTHING;
    g_pressed = -1;
}

void menubar_open(void)
{
    if (!g_open && g_n)
        start_slide(1);
}

void menubar_close(void)
{
    if (g_open)
        start_slide(0);
}

void menubar_hide(void)
{
    g_open = 0;
    g_p0 = 0;
    g_t0 = 0;
    g_down = MB_NOTHING;
    g_pressed = -1;
}

int menubar_shown(void) { return g_open || position() > 0; }

int menubar_moving(void) { return now_ms() - g_t0 < SLIDE_MS + 20; }

/* a rectangle in pixels (y down), coloured, with texture coordinates */
static void rect(float x, float y, float w, float h, float r, float g, float b, float a)
{
    GLfloat v[16] = { x, y, 0, 0, x + w, y, 1, 0, x, y + h, 0, 1, x + w, y + h, 1, 1 };
    glUniform4f(u_col, r, g, b, a);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, v);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, v + 2);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void icon(int kind, float x, float y, float s)
{
    const float c = 0.92f;
    float t = s * 0.14f;
    if (kind == MB_ICON_APPS) { /* a 3 x 3 grid */
        float q = s * 0.26f, gap = (s - 3 * q) / 2;
        int i, j;
        for (i = 0; i < 3; i++)
            for (j = 0; j < 3; j++)
                rect(x + i * (q + gap), y + j * (q + gap), q, q, c, c, c, 1);
    } else if (kind == MB_ICON_SEND) { /* an arrow up out of a tray */
        int k;
        rect(x, y + s - t, s, t, c, c, c, 1);                         /* tray */
        rect(x + (s - t) / 2, y + s * 0.2f, t, s * 0.58f, c, c, c, 1); /* shaft */
        for (k = 0; k < 4; k++) {                                      /* head, in steps */
            float w = t + k * s * 0.13f;
            rect(x + (s - w) / 2, y + k * t * 0.7f, w, t * 0.7f, c, c, c, 1);
        }
    } else { /* plus or minus */
        rect(x, y + (s - t) / 2, s, t, c, c, c, 1);
        if (kind == MB_ICON_ADD)
            rect(x + (s - t) / 2, y, t, s, c, c, c, 1);
    }
}

static int item_at(int x, int y, float top)
{
    if (!g_n || y < top || y >= top + bar_h())
        return -1;
    x = x * g_n / g_sw;
    return x < 0 ? 0 : x >= g_n ? g_n - 1 : x;
}

void menubar_draw(void)
{
    float p = (float)position(), h = bar_h(), top = -h * (1 - p), cw, s = 60 * k;
    int i;
    if (p <= 0)
        return;
    glViewport(0, 0, g_sw, g_sh);
    glUseProgram(g_prog);
    glUniform2f(u_scr, (float)g_sw, (float)g_sh);
    glUniform1i(u_tex, 3);
    glEnableVertexAttribArray(0);
    glEnableVertexAttribArray(1);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, g_white);

    rect(0, top + h, (float)g_sw, 4 * k, 0, 0, 0, 0.45f); /* shadow */
    rect(0, top + h + 4 * k, (float)g_sw, 4 * k, 0, 0, 0, 0.25f);
    rect(0, top + h + 8 * k, (float)g_sw, 4 * k, 0, 0, 0, 0.1f);
    rect(0, top, (float)g_sw, h, 0.15f, 0.15f, 0.15f, 0.98f);
    cw = (float)g_sw / g_n;
    if (g_pressed >= 0)
        rect(g_pressed * cw, top, cw, h, 0.0f, 0.55f, 0.88f, 0.35f);
    for (i = 0; i < g_n; i++) {
        float cx = (i + 0.5f) * cw;
        icon(g_item[i].icon, cx - s / 2, top + 30 * k, s);
    }
    for (i = 0; i < g_n; i++) {
        float cx = (i + 0.5f) * cw;
        if (!g_item[i].tex)
            continue;
        glBindTexture(GL_TEXTURE_2D, g_item[i].tex);
        rect((float)(int)(cx - g_item[i].tw / 2), (float)(int)(top + 104 * k), (float)g_item[i].tw,
             (float)g_item[i].th, 0.85f, 0.85f, 0.85f, 1);
    }
    glDisable(GL_BLEND);
}

int menubar_touch(int type, int x, int y)
{
    float top = -bar_h() * (1 - (float)position());
    int at = item_at(x, y, top);
    if (!g_open)
        return MB_NOTHING; /* sliding away: just swallow the touch */
    if (type == SCREEN_EVENT_MTOUCH_TOUCH) {
        g_down = at >= 0 ? at : MB_CLOSED;
        g_pressed = at;
    } else if (type == SCREEN_EVENT_MTOUCH_MOVE) {
        if (g_down >= 0)
            g_pressed = at == g_down ? at : -1;
    } else if (type == SCREEN_EVENT_MTOUCH_RELEASE) {
        /* only a finger that went down while the bar was open counts: the
         * swipe that opened it lifts over the bar */
        int down = g_down;
        g_down = MB_NOTHING;
        g_pressed = -1;
        if (down == MB_CLOSED && at < 0) {
            menubar_close();
            return MB_CLOSED;
        }
        if (down >= 0 && at == down) {
            menubar_close();
            return at;
        }
    }
    return MB_NOTHING;
}
