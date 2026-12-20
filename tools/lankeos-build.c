/* LankeOS Logo 构建工具（C + glib + librsvg/cairo + chafa）
 *
 * 输入：src/icon-color.svg、src/icon-mono.svg、src/wordmark.json
 * 输出：dist/svg/{light,dark}/、dist/png/{light,dark}/、dist/ascii/
 *
 * - 穷举 36 个组合并写出 SVG、用 librsvg/cairo 导出透明 PNG
 * - 按 SHA-256 去重：重复项改为指向字母顺序第一个的相对软链接，打印 dedup: 行
 * - ASCII 由彩色线稿 SVG 经 librsvg 栅格化后交给 chafa.a 渲染：
 *   chafa 选字符与真彩色，前景色再量化到 6 色品牌调色板；输出 ANSI 真彩色 txt，
 *   以及供 fastfetch 内置 logo 使用的 $1..$6 调色板格式 txt
 */
#include <chafa.h>
#include <glib.h>
#include <cairo.h>
#include <librsvg/rsvg.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    char *defs;
    char *body;
} Tpl;

typedef struct {
    double x;
    char *d;
} Glyph;

typedef struct {
    int w, h;
    int split;
    char *badge_transform;
    char *wm_transform;
} Layout;

typedef struct {
    Glyph glyphs[16];
    int nglyphs;
    Layout layout[3]; /* 0 icon, 1 horizontal, 2 vertical */
} Wordmark;

static const char *LAYOUTS[3] = {"icon", "horizontal", "vertical"};
static const char *THEMES[2] = {"light", "dark"};
static const char *CIRCLES[2] = {"azure", "deep"};
static const char *ACCENTS[2] = {"accent", "plain"};

typedef struct {
    int layout; /* 0..2 */
    int color;  /* 1 color, 0 mono */
    int theme;  /* 0 light, 1 dark */
    int circle; /* 0 azure, 1 deep (color only) */
    int accent; /* 0 accent, 1 plain */
} Variant;

typedef struct {
    Tpl color_tpl;
    Tpl mono_tpl;
    Wordmark wm;
    int svg_only;
    int font_px;
    GMutex lock;
    char *error;
} Ctx;

/* ---------- small helpers ---------- */

static char *read_file(const char *path, GError **err) {
    char *data = NULL;
    gsize len = 0;
    if (!g_file_get_contents(path, &data, &len, err))
        return NULL;
    return data;
}

static void rm_rf(const char *path) {
    if (g_file_test(path, G_FILE_TEST_IS_DIR)) {
        GDir *dir = g_dir_open(path, 0, NULL);
        if (dir) {
            const char *name;
            while ((name = g_dir_read_name(dir))) {
                char *child = g_build_filename(path, name, NULL);
                if (g_file_test(child, G_FILE_TEST_IS_DIR) &&
                    !g_file_test(child, G_FILE_TEST_IS_SYMLINK))
                    rm_rf(child);
                else
                    unlink(child);
                g_free(child);
            }
            g_dir_close(dir);
        }
        rmdir(path);
    }
}

static char *token_subst(const char *in, const char *names[], const char *vals[], int n) {
    GString *out = g_string_new(NULL);
    const char *p = in;
    while (*p) {
        if (p[0] == '{' && p[1] == '{') {
            const char *end = strstr(p + 2, "}}");
            if (end) {
                char *key = g_strndup(p + 2, end - (p + 2));
                int found = 0;
                for (int i = 0; i < n; i++) {
                    if (strcmp(key, names[i]) == 0) {
                        g_string_append(out, vals[i]);
                        found = 1;
                        break;
                    }
                }
                if (!found) {
                    g_string_append(out, "{{");
                    g_string_append(out, key);
                    g_string_append(out, "}}");
                }
                g_free(key);
                p = end + 2;
                continue;
            }
        }
        g_string_append_c(out, *p++);
    }
    return g_string_free(out, FALSE);
}

static char *replace_all(const char *in, const char *from, const char *to) {
    GString *out = g_string_new(NULL);
    const char *p = in;
    gsize fl = strlen(from);
    while ((p = strstr(p, from))) {
        if (p > in)
            g_string_append_len(out, in, p - in);
        g_string_append(out, to);
        p += fl;
        in = p;
    }
    g_string_append(out, in);
    return g_string_free(out, FALSE);
}

/* ---------- input loading ---------- */

static void load_tpl(const char *path, Tpl *t, GError **err) {
    char *raw = read_file(path, err);
    if (!raw)
        return;
    char *start = strchr(raw, '>');
    char *end = strstr(raw, "</svg>");
    if (!start || !end) {
        g_set_error(err, G_FILE_ERROR, G_FILE_ERROR_INVAL, "bad svg template: %s", path);
        g_free(raw);
        return;
    }
    char *inner = g_strndup(start + 1, end - (start + 1));
    char *defs_s = strstr(inner, "<defs>");
    char *defs_e = defs_s ? strstr(defs_s, "</defs>") : NULL;
    if (defs_s && defs_e) {
        t->defs = g_strndup(defs_s, (defs_e + 7) - defs_s);
        char *before = g_strndup(inner, defs_s - inner);
        t->body = g_strconcat(before, defs_e + 7, NULL);
        g_free(before);
    } else {
        t->defs = NULL;
        t->body = g_strdup(inner);
    }
    g_free(inner);
    g_free(raw);
}

static char *json_field_string(const char *start, const char *end, const char *key) {
    char *k = g_strdup_printf("\"%s\"", key);
    const char *p = strstr(start, k);
    g_free(k);
    if (!p || (end && p >= end))
        return NULL;
    p = strchr(p, ':');
    if (!p)
        return NULL;
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n')
        p++;
    if (*p != '"')
        return NULL;
    p++;
    const char *e = strchr(p, '"');
    if (!e || (end && e >= end))
        return NULL;
    return g_strndup(p, e - p);
}

static int json_field_numbers(const char *start, const char *end, const char *key, double *out, int max) {
    char *k = g_strdup_printf("\"%s\"", key);
    const char *p = strstr(start, k);
    g_free(k);
    if (!p || (end && p >= end))
        return 0;
    p = strchr(p, ':');
    if (!p)
        return 0;
    p++;
    int n = 0;
    while (n < max && *p && (!end || p < end)) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '[' || *p == ',' || *p == ']')
            p++;
        if (*p == '}' || *p == '{' || !(*p == '-' || (*p >= '0' && *p <= '9')))
            break;
        char *ep = NULL;
        out[n++] = strtod(p, &ep);
        if (ep == p)
            break;
        p = ep;
        if (*p != ',' && *p != ']' && *p != ' ' && *p != '\n')
            break;
        if (n >= max)
            break;
    }
    return n;
}

static void parse_wordmark(const char *path, Wordmark *wm, GError **err) {
    char *s = read_file(path, err);
    if (!s)
        return;
    memset(wm, 0, sizeof(*wm));
    const char *gstart = strstr(s, "\"glyphs\"");
    const char *lstart = strstr(s, "\"layouts\"");
    if (!gstart || !lstart) {
        g_set_error(err, G_FILE_ERROR, G_FILE_ERROR_INVAL, "bad wordmark.json");
        g_free(s);
        return;
    }
    const char *p = gstart;
    while (p < lstart && wm->nglyphs < 16) {
        const char *px = strstr(p, "\"x\"");
        if (!px || px >= lstart)
            break;
        px = strchr(px, ':');
        if (!px)
            break;
        double x = strtod(px + 1, NULL);
        const char *pd = strstr(px, "\"d\"");
        if (!pd || pd >= lstart)
            break;
        pd = strchr(pd, ':');
        if (!pd)
            break;
        pd = strchr(pd, '"');
        if (!pd)
            break;
        pd++;
        const char *de = strchr(pd, '"');
        if (!de)
            break;
        Glyph *g = &wm->glyphs[wm->nglyphs++];
        g->x = x;
        g->d = g_strndup(pd, de - pd);
        p = de + 1;
    }

    /* layouts */
    const char *ic_start = strstr(lstart, "\"icon\"");
    const char *h_start = strstr(lstart, "\"horizontal\"");
    const char *v_start = strstr(lstart, "\"vertical\"");
    double nums[4];
    if (ic_start && h_start) {
        int n = json_field_numbers(ic_start, h_start, "canvas", nums, 2);
        if (n == 2) {
            wm->layout[0].w = (int)nums[0];
            wm->layout[0].h = (int)nums[1];
        }
    }
    if (h_start && v_start) {
        Layout *L = &wm->layout[1];
        int n = json_field_numbers(h_start, v_start, "canvas", nums, 2);
        if (n == 2) {
            L->w = (int)nums[0];
            L->h = (int)nums[1];
        }
        L->badge_transform = json_field_string(h_start, v_start, "badge_transform");
        L->wm_transform = json_field_string(h_start, v_start, "wordmark_transform");
        n = json_field_numbers(h_start, v_start, "wordmark_split", nums, 1);
        L->split = n == 1 ? (int)nums[0] : 5;
    }
    if (v_start) {
        Layout *L = &wm->layout[2];
        int n = json_field_numbers(v_start, NULL, "canvas", nums, 2);
        if (n == 2) {
            L->w = (int)nums[0];
            L->h = (int)nums[1];
        }
        L->wm_transform = json_field_string(v_start, NULL, "wordmark_transform");
        n = json_field_numbers(v_start, NULL, "wordmark_split", nums, 1);
        L->split = n == 1 ? (int)nums[0] : 5;
    }
    g_free(s);
}

/* ---------- palette / svg ---------- */

typedef struct {
    const char *circle, *stroke, *blue, *blue_core, *orange, *orange_core, *ink;
    const char *wm_main, *wm_accent;
} Pal;

static Pal make_pal(int color, int theme, int circle, int accent) {
    Pal p;
    const char *base = theme == 0 ? "#1557A0" : "#EAF4FF";
    int accent_on = (accent == 0);
    const char *wm_accent = accent_on ? "#2D8CF0" : base;
    if (color) {
        p.stroke = "#FFFFFF";
        if (circle == 0) {
            p.circle = "#2D8CF0";
            p.blue = "#1557A0";
            p.blue_core = "#BFE2FF";
            p.orange = "#FF7A1A";
            p.orange_core = "#FFE2C6";
        } else {
            p.circle = "#1557A0";
            p.blue = "#7CC4FA";
            p.blue_core = "#EAF4FF";
            p.orange = "#FF8A2B";
            p.orange_core = "#FFE2C6";
        }
        p.ink = base;
        p.wm_main = base;
        p.wm_accent = wm_accent;
    } else {
        const char *ink = accent_on ? "#2D8CF0" : base;
        p.circle = ink;
        p.stroke = ink;
        p.blue = ink;
        p.blue_core = ink;
        p.orange = ink;
        p.orange_core = ink;
        p.ink = ink;
        p.wm_main = ink;
        p.wm_accent = ink;
    }
    return p;
}

static const char *TOKEN_NAMES[7] = {"circle", "stroke", "blue", "blue_core", "orange", "orange_core", "ink"};

static char *apply_pal(const char *in, const Pal *p) {
    const char *vals[7] = {p->circle, p->stroke, p->blue, p->blue_core, p->orange, p->orange_core, p->ink};
    return token_subst(in, TOKEN_NAMES, vals, 7);
}

static void append_wordmark(GString *out, const Wordmark *wm, int li, const char *main_col, const char *accent_col) {
    const Layout *L = &wm->layout[li];
    g_string_append_printf(out, "  <g transform=\"%s\">\n", L->wm_transform);
    for (int i = 0; i < wm->nglyphs; i++) {
        const char *col = i >= L->split ? accent_col : main_col;
        g_string_append_printf(out, "    <path transform=\"translate(%.1f 0)\" fill=\"%s\" d=\"%s\"/>\n",
                               wm->glyphs[i].x, col, wm->glyphs[i].d);
    }
    g_string_append(out, "  </g>\n");
}

static char *build_svg(const Variant *v, const Ctx *ctx) {
    Pal p = make_pal(v->color, v->theme, v->circle, v->accent);
    const Tpl *tpl = v->color ? &ctx->color_tpl : &ctx->mono_tpl;
    char *defs = tpl->defs ? apply_pal(tpl->defs, &p) : NULL;
    char *body = apply_pal(tpl->body, &p);
    const Layout *L = &ctx->wm.layout[v->layout];
    GString *out = g_string_new(NULL);
    g_string_append_printf(
        out,
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%d\" height=\"%d\" viewBox=\"0 0 %d %d\" role=\"img\" aria-label=\"LankeOS\">\n",
        L->w, L->h, L->w, L->h);
    g_string_append(out, "  <title>LankeOS</title>\n");
    if (defs)
        g_string_append(out, defs);
    if (v->layout == 0) {
        g_string_append(out, body);
    } else if (v->layout == 1) {
        g_string_append_printf(out, "  <g transform=\"%s\">\n", L->badge_transform);
        g_string_append(out, body);
        g_string_append(out, "  </g>\n");
        append_wordmark(out, &ctx->wm, 1, p.wm_main, p.wm_accent);
    } else {
        g_string_append(out, body);
        append_wordmark(out, &ctx->wm, 2, p.wm_main, p.wm_accent);
    }
    g_string_append(out, "</svg>\n");
    g_free(defs);
    g_free(body);
    return g_string_free(out, FALSE);
}

/* ASCII 用的 6 色品牌调色板（深色终端）：顺序即 fastfetch 的 $1..$6 */
enum { ASCII_COLORS = 6 };
static const char *ASCII_HEX[ASCII_COLORS] = {
    "#2D8CF0", /* 0 圆环 / OS */
    "#FFFFFF", /* 1 走线 */
    "#7CC4FA", /* 2 蓝门 */
    "#EAF4FF", /* 3 蓝门芯 / Lanke */
    "#FF8A2B", /* 4 橙门 */
    "#FFE2C6", /* 5 橙门芯 */
};

static void parse_hex_rgb(const char *hex, int rgb[3]) {
    unsigned int r = 0, g = 0, b = 0;
    sscanf(hex, "#%02x%02x%02x", &r, &g, &b);
    rgb[0] = (int)r;
    rgb[1] = (int)g;
    rgb[2] = (int)b;
}

static int nearest_palette_rgb(int r, int g, int b) {
    int best = 0, best_d = 0x7fffffff;
    for (int i = 0; i < ASCII_COLORS; i++) {
        int pr[3];
        parse_hex_rgb(ASCII_HEX[i], pr);
        int dr = r - pr[0], dg = g - pr[1], db = b - pr[2];
        int d = dr * dr + dg * dg + db * db;
        if (d < best_d) {
            best_d = d;
            best = i;
        }
    }
    return best;
}

static int nearest_ascii_color(int packed) {
    return nearest_palette_rgb((packed >> 16) & 0xff, (packed >> 8) & 0xff, packed & 0xff);
}

static char *ascii_svg(int li, const Ctx *ctx) {
    char *stroke_circle = g_strdup_printf("fill=\"none\" stroke=\"%s\" stroke-width=\"16\"", ASCII_HEX[0]);
    char *with_outline = replace_all(ctx->color_tpl.body, "fill=\"{{circle}}\"", stroke_circle);
    g_free(stroke_circle);
    Pal p = {0};
    p.circle = ASCII_HEX[0];
    p.stroke = ASCII_HEX[1];
    p.blue = ASCII_HEX[2];
    p.blue_core = ASCII_HEX[3];
    p.orange = ASCII_HEX[4];
    p.orange_core = ASCII_HEX[5];
    p.ink = ASCII_HEX[3];
    p.wm_main = ASCII_HEX[3];
    p.wm_accent = ASCII_HEX[0];
    char *body = apply_pal(with_outline, &p);
    g_free(with_outline);
    const Layout *L = &ctx->wm.layout[li];
    GString *out = g_string_new(NULL);
    g_string_append_printf(
        out,
        "<svg xmlns=\"http://www.w3.org/2000/svg\" width=\"%d\" height=\"%d\" viewBox=\"0 0 %d %d\">\n",
        L->w, L->h, L->w, L->h);
    if (li == 0) {
        g_string_append(out, body);
    } else if (li == 1) {
        g_string_append_printf(out, "  <g transform=\"%s\">\n", L->badge_transform);
        g_string_append(out, body);
        g_string_append(out, "  </g>\n");
        append_wordmark(out, &ctx->wm, 1, ASCII_HEX[3], ASCII_HEX[0]);
    } else {
        g_string_append(out, body);
        append_wordmark(out, &ctx->wm, 2, ASCII_HEX[3], ASCII_HEX[0]);
    }
    g_string_append(out, "</svg>\n");
    g_free(body);
    return g_string_free(out, FALSE);
}

/* ---------- rasterization ---------- */

static cairo_surface_t *render_svg_surface(const char *svg, int w, int h, gboolean white_bg, GError **err) {
    RsvgHandle *handle = rsvg_handle_new_from_data((const guint8 *)svg, strlen(svg), err);
    if (!handle)
        return NULL;
    cairo_surface_t *surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    cairo_t *cr = cairo_create(surface);
    if (white_bg) {
        cairo_set_source_rgb(cr, 1, 1, 1);
        cairo_paint(cr);
    }
    RsvgRectangle vp = {0, 0, w, h};
    gboolean ok = rsvg_handle_render_document(handle, cr, &vp, err);
    cairo_destroy(cr);
    g_object_unref(handle);
    if (!ok) {
        cairo_surface_destroy(surface);
        return NULL;
    }
    return surface;
}

static gboolean render_png_file(const char *svg, int w, int h, const char *out_path, GError **err) {
    cairo_surface_t *s = render_svg_surface(svg, w, h, FALSE, err);
    if (!s)
        return FALSE;
    cairo_status_t st = cairo_surface_write_to_png(s, out_path);
    cairo_surface_destroy(s);
    if (st != CAIRO_STATUS_SUCCESS) {
        g_set_error(err, G_FILE_ERROR, G_FILE_ERROR_IO, "cairo write png: %s", cairo_status_to_string(st));
        return FALSE;
    }
    return TRUE;
}

static gboolean write_ascii(int li, const Ctx *ctx, GError **err) {
    /* fastfetch 正常 logo 尺寸：icon 36×18、horizontal 74×12、vertical 37×24 字符格 */
    static const int sizes[3][2] = {{36, 18}, {74, 12}, {37, 24}};
    int cols = sizes[li][0], rows = sizes[li][1];
    char *svg = ascii_svg(li, ctx);
    const Layout *L = &ctx->wm.layout[li];
    int w = L->w * 2, h = L->h * 2;
    cairo_surface_t *s = render_svg_surface(svg, w, h, FALSE, err);
    g_free(svg);
    if (!s)
        return FALSE;
    cairo_surface_flush(s);
    const guint8 *pixels = cairo_image_surface_get_data(s);
    int stride = cairo_image_surface_get_stride(s);

    ChafaSymbolMap *sm = chafa_symbol_map_new();
    chafa_symbol_map_add_by_range(sm, 0x20, 0x7e); /* 纯 ASCII 可打印字符 */
    ChafaCanvasConfig *cfg = chafa_canvas_config_new();
    chafa_canvas_config_set_geometry(cfg, cols, rows);
    chafa_canvas_config_set_cell_geometry(cfg, 8, 16);
    chafa_canvas_config_set_canvas_mode(cfg, CHAFA_CANVAS_MODE_TRUECOLOR);
    chafa_canvas_config_set_fg_only_enabled(cfg, TRUE);
    chafa_canvas_config_set_symbol_map(cfg, sm);
    chafa_canvas_config_set_pixel_mode(cfg, CHAFA_PIXEL_MODE_SYMBOLS);
    ChafaCanvas *canvas = chafa_canvas_new(cfg);
    chafa_canvas_draw_all_pixels(canvas, CHAFA_PIXEL_BGRA8_PREMULTIPLIED, pixels, w, h, stride);

    /* 取每个字符格：字符来自 chafa，颜色按格子内各品牌色的像素覆盖量判定
     * （线稿像素是纯色+alpha，反预乘后即原色；抗锯齿混色不会干扰判定） */
    char *cells = g_new0(char, cols * rows);
    int *colors = g_new0(int, cols * rows);
    for (int y = 0; y < rows; y++) {
        int y0 = y * h / rows, y1 = (y + 1) * h / rows;
        for (int x = 0; x < cols; x++) {
            int x0 = x * w / cols, x1 = (x + 1) * w / cols;
            int cov[ASCII_COLORS] = {0};
            for (int py = y0; py < y1; py++) {
                const guint8 *row = pixels + (gsize)py * stride;
                for (int px = x0; px < x1; px++) {
                    const guint8 *p = row + px * 4; /* cairo ARGB32 小端 = BGRA */
                    int a = p[3];
                    if (a == 0)
                        continue;
                    int b = p[0] * 255 / a, g = p[1] * 255 / a, r = p[2] * 255 / a;
                    if (r > 255)
                        r = 255;
                    if (g > 255)
                        g = 255;
                    if (b > 255)
                        b = 255;
                    cov[nearest_palette_rgb(r, g, b)] += a;
                }
            }
            int best = -1, best_v = 0;
            for (int i = 0; i < ASCII_COLORS; i++) {
                if (cov[i] > best_v) {
                    best_v = cov[i];
                    best = i;
                }
            }
            gunichar c = chafa_canvas_get_char_at(canvas, x, y);
            int fg = -1, bg = -1;
            chafa_canvas_get_colors_at(canvas, x, y, &fg, &bg);
            int idx = y * cols + x;
            if (c < 0x20 || c > 0x7e || c == ' ') {
                cells[idx] = ' ';
                colors[idx] = -1;
            } else {
                cells[idx] = (char)c;
                colors[idx] = best >= 0 ? best : (fg >= 0 ? nearest_ascii_color(fg) : 0);
            }
        }
    }

    /* 去掉首尾空行 */
    int first = 0, last = rows - 1;
    while (first <= last) {
        gboolean blank = TRUE;
        for (int x = 0; x < cols && blank; x++)
            if (cells[first * cols + x] != ' ')
                blank = FALSE;
        if (!blank)
            break;
        first++;
    }
    while (last >= first) {
        gboolean blank = TRUE;
        for (int x = 0; x < cols && blank; x++)
            if (cells[last * cols + x] != ' ')
                blank = FALSE;
        if (!blank)
            break;
        last--;
    }
    if (first > last) {
        g_free(cells);
        g_free(colors);
        chafa_canvas_unref(canvas);
        chafa_canvas_config_unref(cfg);
        chafa_symbol_map_unref(sm);
        cairo_surface_destroy(s);
        g_set_error(err, G_FILE_ERROR, G_FILE_ERROR_INVAL, "chafa 输出为空");
        return FALSE;
    }

    /* ANSI 真彩色（直接 cat 可看）与 fastfetch $N 调色板格式 */
    GString *ansi = g_string_new(NULL);
    GString *ff = g_string_new(NULL);
    int ff_cur = 0; /* fastfetch 初始颜色 = colors[0]，跨行沿用 */
    for (int y = first; y <= last; y++) {
        int last_col = cols - 1;
        while (last_col >= 0 && cells[y * cols + last_col] == ' ')
            last_col--;
        if (last_col < 0) {
            g_string_append_c(ansi, '\n');
            g_string_append_c(ff, '\n');
            continue;
        }
        int ansi_cur = -1;
        for (int x = 0; x <= last_col; x++) {
            char ch = cells[y * cols + x];
            int ci = colors[y * cols + x];
            if (ch == ' ') {
                g_string_append_c(ansi, ' ');
                g_string_append_c(ff, ' ');
                continue;
            }
            if (ci < 0)
                ci = 0;
            if (ci != ansi_cur) {
                int rgb[3];
                parse_hex_rgb(ASCII_HEX[ci], rgb);
                g_string_append_printf(ansi, "\x1b[38;2;%d;%d;%dm", rgb[0], rgb[1], rgb[2]);
                ansi_cur = ci;
            }
            g_string_append_c(ansi, ch);
            if (ci != ff_cur) {
                g_string_append_printf(ff, "$%d", ci + 1);
                ff_cur = ci;
            }
            if (ch == '$')
                g_string_append(ff, "$$");
            else
                g_string_append_c(ff, ch);
        }
        if (ansi_cur != -1)
            g_string_append(ansi, "\x1b[0m");
        g_string_append_c(ansi, '\n');
        g_string_append_c(ff, '\n');
    }

    char *path = g_strdup_printf("dist/ascii/lankeos-%s.txt", LAYOUTS[li]);
    gboolean ok = g_file_set_contents(path, ansi->str, (gssize)ansi->len, err);
    g_free(path);
    if (ok) {
        path = g_strdup_printf("dist/ascii/fastfetch/lankeos-%s.txt", LAYOUTS[li]);
        ok = g_file_set_contents(path, ff->str, (gssize)ff->len, err);
        g_free(path);
    }
    g_string_free(ansi, TRUE);
    g_string_free(ff, TRUE);
    g_free(cells);
    g_free(colors);
    chafa_canvas_unref(canvas);
    chafa_canvas_config_unref(cfg);
    chafa_symbol_map_unref(sm);
    cairo_surface_destroy(s);
    return ok;
}

/* ---------- tasks ---------- */

typedef struct {
    int kind; /* 0 variant, 1 ascii */
    Variant v;
    int li;
} Task;

static char *make_variant_name(const Variant *v);

static void worker(gpointer data, gpointer user_data) {
    Task *task = data;
    Ctx *ctx = user_data;
    GError *err = NULL;
    gboolean ok = TRUE;
    if (task->kind == 0) {
        char *svg = build_svg(&task->v, ctx);
        char *base = make_variant_name(&task->v);
        const char *theme = THEMES[task->v.theme];
        char *svg_path = g_strdup_printf("dist/svg/%s/%s.svg", theme, base);
        ok = g_file_set_contents(svg_path, svg, -1, &err);
        if (ok && !ctx->svg_only) {
            const Layout *L = &ctx->wm.layout[task->v.layout];
            char *png_path = g_strdup_printf("dist/png/%s/%s.png", theme, base);
            ok = render_png_file(svg, L->w * 2, L->h * 2, png_path, &err);
            g_free(png_path);
        }
        g_free(svg_path);
        g_free(base);
        g_free(svg);
    } else {
        ok = write_ascii(task->li, ctx, &err);
    }
    if (!ok && err) {
        g_mutex_lock(&ctx->lock);
        if (!ctx->error)
            ctx->error = g_strdup(err->message);
        g_mutex_unlock(&ctx->lock);
        g_error_free(err);
    }
}

static char *make_variant_name(const Variant *v) {
    if (v->color)
        return g_strdup_printf("lankeos-%s-color-%s-%s-%s", LAYOUTS[v->layout], THEMES[v->theme],
                               CIRCLES[v->circle], ACCENTS[v->accent]);
    return g_strdup_printf("lankeos-%s-mono-%s-%s", LAYOUTS[v->layout], THEMES[v->theme], ACCENTS[v->accent]);
}

/* ---------- dedupe ---------- */

typedef struct {
    char *path;
    char *rel;
    char *base;
    char *hash;
} Ent;

static int cmp_ent(const void *a, const void *b) {
    const Ent *x = a, *y = b;
    int c = strcmp(x->hash, y->hash);
    if (c)
        return c;
    c = strcmp(x->base, y->base);
    if (c)
        return c;
    return strcmp(x->rel, y->rel);
}

static void collect_files(const char *root, const char *rel_prefix, GPtrArray *arr) {
    char *dirpath = rel_prefix && *rel_prefix ? g_build_filename(root, rel_prefix, NULL) : g_strdup(root);
    GDir *dir = g_dir_open(dirpath, 0, NULL);
    if (!dir) {
        g_free(dirpath);
        return;
    }
    const char *name;
    while ((name = g_dir_read_name(dir))) {
        char *rel = rel_prefix && *rel_prefix ? g_build_filename(rel_prefix, name, NULL) : g_strdup(name);
        char *full = g_build_filename(root, rel, NULL);
        if (g_file_test(full, G_FILE_TEST_IS_DIR) && !g_file_test(full, G_FILE_TEST_IS_SYMLINK)) {
            collect_files(root, rel, arr);
        } else if (g_file_test(full, G_FILE_TEST_IS_REGULAR)) {
            Ent *e = g_new0(Ent, 1);
            e->path = g_strdup(full);
            e->rel = g_strdup(rel);
            e->base = g_strdup(name);
            g_ptr_array_add(arr, e);
        }
        g_free(full);
        g_free(rel);
    }
    g_dir_close(dir);
    g_free(dirpath);
}

static char *file_sha256(const char *path) {
    char *data = NULL;
    gsize len = 0;
    if (!g_file_get_contents(path, &data, &len, NULL))
        return NULL;
    GChecksum *ck = g_checksum_new(G_CHECKSUM_SHA256);
    g_checksum_update(ck, (const guchar *)data, (gssize)len);
    char *h = g_strdup(g_checksum_get_string(ck));
    g_checksum_free(ck);
    g_free(data);
    return h;
}

static int cmp_str(gconstpointer a, gconstpointer b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static int dedupe_tree(const char *kind, int *out_files, int *out_links) {
    char *root = g_build_filename("dist", kind, NULL);
    GPtrArray *arr = g_ptr_array_new();
    collect_files(root, "", arr);
    int n = (int)arr->len;
    Ent *ents = g_new0(Ent, n);
    for (int i = 0; i < n; i++) {
        Ent *src = arr->pdata[i];
        ents[i] = *src;
        g_free(src);
        ents[i].hash = file_sha256(ents[i].path);
    }
    g_ptr_array_free(arr, TRUE);
    qsort(ents, n, sizeof(Ent), cmp_ent);

    GPtrArray *logs = g_ptr_array_new_with_free_func(g_free);
    int links = 0;
    int i = 0;
    while (i < n) {
        int j = i + 1;
        while (j < n && strcmp(ents[j].hash, ents[i].hash) == 0)
            j++;
        if (j - i > 1) {
            Ent *keep = &ents[i];
            const char *kslash = strchr(keep->rel, '/');
            char *kt = g_strndup(keep->rel, kslash ? (gsize)(kslash - keep->rel) : strlen(keep->rel));
            for (int k = i + 1; k < j; k++) {
                Ent *dup = &ents[k];
                const char *dslash = strchr(dup->rel, '/');
                char *dt = g_strndup(dup->rel, dslash ? (gsize)(dslash - dup->rel) : strlen(dup->rel));
                char *target;
                if (strcmp(dt, kt) == 0)
                    target = g_strdup(keep->base);
                else
                    target = g_strdup_printf("../%s/%s", kt, keep->base);
                unlink(dup->path);
                if (symlink(target, dup->path) != 0) {
                    fprintf(stderr, "symlink failed: %s: %s\n", dup->path, strerror(errno));
                }
                char *line = g_strdup_printf("%s/%s -> %s/%s", kind, dup->rel, kind, keep->rel);
                g_ptr_array_add(logs, line);
                g_free(target);
                g_free(dt);
                links++;
            }
            g_free(kt);
        }
        i = j;
    }
    g_ptr_array_sort(logs, cmp_str);
    for (guint k = 0; k < logs->len; k++)
        printf("dedup: %s\n", (char *)logs->pdata[k]);
    *out_files = n - links;
    *out_links = links;
    g_ptr_array_free(logs, TRUE);
    for (int k = 0; k < n; k++) {
        g_free(ents[k].path);
        g_free(ents[k].rel);
        g_free(ents[k].base);
        g_free(ents[k].hash);
    }
    g_free(ents);
    g_free(root);
    return links;
}

static int count_dir_entries(const char *path, int *entries, int *files, int *links) {
    GDir *d = g_dir_open(path, 0, NULL);
    if (!d)
        return -1;
    const char *name;
    *entries = *files = *links = 0;
    while ((name = g_dir_read_name(d))) {
        char *p = g_build_filename(path, name, NULL);
        gboolean is_link = g_file_test(p, G_FILE_TEST_IS_SYMLINK);
        (*entries)++;
        if (is_link)
            (*links)++;
        else
            (*files)++;
        g_free(p);
    }
    g_dir_close(d);
    return 0;
}

static gboolean ascii_valid(const char *path) {
    char *data = NULL;
    gsize len = 0;
    if (!g_file_get_contents(path, &data, &len, NULL))
        return FALSE;
    gboolean has_content = FALSE;
    for (gsize i = 0; i < len; i++) {
        unsigned char c = (unsigned char)data[i];
        if (c == 0x1b) { /* 仅允许 SGR 转义：ESC [ 数字/; m */
            if (i + 1 >= len || data[i + 1] != '[') {
                g_free(data);
                return FALSE;
            }
            i += 2;
            while (i < len && ((data[i] >= '0' && data[i] <= '9') || data[i] == ';'))
                i++;
            if (i >= len || data[i] != 'm') {
                g_free(data);
                return FALSE;
            }
            continue;
        }
        if (c >= 0x80 || (c < 0x20 && c != '\n' && c != '\t')) {
            g_free(data);
            return FALSE;
        }
        if (c != ' ' && c != '\n' && c != '\t')
            has_content = TRUE;
    }
    g_free(data);
    return has_content;
}

/* ---------- main ---------- */

static void usage(void) {
    printf("用法: ./lankeos-build [-j N|--jobs N] [--svg-only]\n");
}

int main(int argc, char **argv) {
    int jobs = 0;
    int svg_only = 0;
    for (int i = 1; i < argc; i++) {
        if ((strcmp(argv[i], "-j") == 0 || strcmp(argv[i], "--jobs") == 0) && i + 1 < argc) {
            jobs = atoi(argv[++i]);
        } else if (strncmp(argv[i], "--jobs=", 7) == 0) {
            jobs = atoi(argv[i] + 7);
        } else if (strcmp(argv[i], "--svg-only") == 0) {
            svg_only = 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
            return 0;
        } else {
            fprintf(stderr, "未知参数: %s\n", argv[i]);
            usage();
            return 2;
        }
    }
    if (jobs <= 0) {
        const char *env = g_getenv("JOBS");
        jobs = env ? atoi(env) : 0;
    }
    if (jobs <= 0)
        jobs = g_get_num_processors();
    if (jobs <= 0)
        jobs = 1;

    gint64 t0 = g_get_monotonic_time();
    Ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.svg_only = svg_only;
    g_mutex_init(&ctx.lock);

    GError *err = NULL;
    load_tpl("src/icon-color.svg", &ctx.color_tpl, &err);
    load_tpl("src/icon-mono.svg", &ctx.mono_tpl, &err);
    parse_wordmark("src/wordmark.json", &ctx.wm, &err);
    if (err) {
        fprintf(stderr, "加载源文件失败: %s\n", err->message);
        return 1;
    }
    if (ctx.wm.nglyphs < 7 || ctx.wm.layout[1].w == 0 || ctx.wm.layout[2].h == 0) {
        fprintf(stderr, "wordmark.json 解析不完整 (glyphs=%d)\n", ctx.wm.nglyphs);
        return 1;
    }

    rm_rf("dist");
    g_mkdir_with_parents("dist/svg/light", 0755);
    g_mkdir_with_parents("dist/svg/dark", 0755);
    if (!svg_only) {
        g_mkdir_with_parents("dist/png/light", 0755);
        g_mkdir_with_parents("dist/png/dark", 0755);
        g_mkdir_with_parents("dist/ascii/fastfetch", 0755);
    }

    /* 穷举 36 个组合 */
    GArray *variants = g_array_new(FALSE, FALSE, sizeof(Variant));
    for (int li = 0; li < 3; li++) {
        for (int th = 0; th < 2; th++) {
            for (int ci = 0; ci < 2; ci++)
                for (int ac = 0; ac < 2; ac++) {
                    Variant v = {li, 1, th, ci, ac};
                    g_array_append_val(variants, v);
                }
            for (int ac = 0; ac < 2; ac++) {
                Variant v = {li, 0, th, 1, ac};
                g_array_append_val(variants, v);
            }
        }
    }
    if (variants->len != 36) {
        fprintf(stderr, "变体数量错误: %u\n", variants->len);
        return 1;
    }

    int n_tasks = (int)variants->len + (svg_only ? 0 : 3);
    Task *tasks = g_new0(Task, n_tasks);
    for (guint i = 0; i < variants->len; i++) {
        tasks[i].kind = 0;
        tasks[i].v = g_array_index(variants, Variant, i);
    }
    if (!svg_only) {
        for (int li = 0; li < 3; li++) {
            tasks[variants->len + li].kind = 1;
            tasks[variants->len + li].li = li;
        }
    }

    GThreadPool *pool = g_thread_pool_new(worker, &ctx, jobs, FALSE, NULL);
    for (int i = 0; i < n_tasks; i++)
        g_thread_pool_push(pool, &tasks[i], NULL);
    g_thread_pool_free(pool, FALSE, TRUE);
    if (ctx.error) {
        fprintf(stderr, "构建失败: %s\n", ctx.error);
        return 1;
    }

    int svg_files = 0, svg_links = 0;
    dedupe_tree("svg", &svg_files, &svg_links);
    int png_files = 0, png_links = 0;
    if (!svg_only)
        dedupe_tree("png", &png_files, &png_links);

    /* 校验 */
    for (int k = 0; k < 2; k++) {
        if (k == 1 && svg_only)
            continue;
        const char *kind = k == 0 ? "svg" : "png";
        int total_entries = 0, total_files = 0, total_links = 0;
        for (int th = 0; th < 2; th++) {
            char *d = g_strdup_printf("dist/%s/%s", kind, THEMES[th]);
            int e, f, l;
            if (count_dir_entries(d, &e, &f, &l) != 0 || e != 18) {
                fprintf(stderr, "目录条目数错误: %s\n", d);
                return 1;
            }
            /* 检查无断链 */
            GDir *gd = g_dir_open(d, 0, NULL);
            const char *nm;
            while ((nm = g_dir_read_name(gd))) {
                char *p = g_build_filename(d, nm, NULL);
                if (!g_file_test(p, G_FILE_TEST_EXISTS)) {
                    fprintf(stderr, "断链: %s\n", p);
                    return 1;
                }
                g_free(p);
            }
            g_dir_close(gd);
            total_entries += e;
            total_files += f;
            total_links += l;
            g_free(d);
        }
        int expect_links = 9;
        if (total_entries != 36 || total_files != 27 || total_links != expect_links) {
            fprintf(stderr, "%s 数量错误: entries=%d files=%d links=%d\n", kind, total_entries,
                    total_files, total_links);
            return 1;
        }
    }
    if (svg_files != 27 || svg_links != 9 || (!svg_only && (png_files != 27 || png_links != 9))) {
        fprintf(stderr, "去重计数错误\n");
        return 1;
    }
    if (!svg_only) {
        const char *afiles[3] = {"dist/ascii/lankeos-icon.txt", "dist/ascii/lankeos-horizontal.txt",
                                 "dist/ascii/lankeos-vertical.txt"};
        const char *ff_files[3] = {"dist/ascii/fastfetch/lankeos-icon.txt",
                                   "dist/ascii/fastfetch/lankeos-horizontal.txt",
                                   "dist/ascii/fastfetch/lankeos-vertical.txt"};
        for (int i = 0; i < 3; i++) {
            if (!ascii_valid(afiles[i])) {
                fprintf(stderr, "ASCII 输出无效: %s\n", afiles[i]);
                return 1;
            }
            if (!ascii_valid(ff_files[i])) {
                fprintf(stderr, "fastfetch logo 输出无效: %s\n", ff_files[i]);
                return 1;
            }
        }
    }

    double dt = (g_get_monotonic_time() - t0) / 1e6;
    if (svg_only) {
        printf("built 36 svg entries (%d unique, %d dedup links, svg-only) -> dist/svg/{light,dark}/ in %.2fs (jobs=%d)\n",
               svg_files, svg_links, dt, jobs);
    } else {
        printf("built 36 svg + 36 png entries + 3 ascii (+ 3 fastfetch) (27 unique svg / 27 unique png; "
               "%d svg + %d png dedup links) -> dist/{svg,png}/{light,dark}/ + dist/ascii/ in %.2fs (jobs=%d)\n",
               svg_links, png_links, dt, jobs);
    }
    g_array_free(variants, TRUE);
    g_free(tasks);
    g_mutex_clear(&ctx.lock);
    return 0;
}
