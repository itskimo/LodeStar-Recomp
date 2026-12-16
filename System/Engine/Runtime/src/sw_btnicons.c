/* sw_btnicons.c - the game's button icons name the input in use.
 *
 * The game draws its button prompts from small textures named button_icon_<button>_...: in menus a light badge with
 * the Switch's letter in dark (BC5 / BC3), in the HUD (talk, Arc Phone, +) the letter alone as a BC4 mask over a badge
 * texture of its own.  The graphics layer calls sw_btn_icon_seen() before it uploads a texture; a small one without
 * mipmaps is looked up by name in the BNTX file around it in game memory (textures are used in place there), so every
 * screen's icons are found by their name, whichever file they came from - none is listed here.  The input
 * poll calls sw_btn_icons_tick(): when the label of a button changes, every icon of it is redrawn in game memory -
 * the badge stays, its letter becomes the input that presses that button now:
 *   - keyboard / mouse in use last: the first key bound to it (E, Space, LMB ...)
 *   - a controller: its own name for the button bound first, by position (Xbox B for the Switch's A, PlayStation
 *     circle), after the remapping of the game menu or the launcher.
 * The write marks the pages, so the graphics layer uploads the texture again.  The game's own bytes are kept and put
 * back for a Switch-named badge; an icon whose memory no longer holds what was written there is forgotten.
 * SW_BTN_ICONS=0 turns it off; =log names every icon found and why any other candidate is not one (no BNTX around it,
 * not a button name, no letter on it); =census also lists every named texture uploaded (any size, format, mipmaps). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sw_menu.h"

typedef uint8_t u8;
typedef uint32_t u32;
typedef uint64_t u64;

int sw_keys_get(int i, int out[4]);          /* sw_hid.c: keys bound to Switch button i (A B X Y L R ZL ZR + -) */
const char *sw_key_name(int vk);
int sw_hid_keyboard_last(void);
int sw_pad_btn_owner(int b);                 /* sw_input.c */

enum { FMT_DXT5 = 0x44, FMT_RGTC1 = 0x49, FMT_RGTC2 = 0x4B, NBTN = 10, MAX_ICONS = 192, LABEL_N = 16 };

typedef struct {
    u8 *p;                       /* the texture's storage in game memory */
    u32 size, fmt, w, h, bhl;    /* bytes, NVN format, size, block height (log2 GOBs) */
    int btn;                     /* 0..9: A B X Y L R ZL ZR + - */
    u8 *orig, *cur;              /* the game's bytes; the bytes written for label */
    char label[LABEL_N];         /* "" = the game's own (orig in memory) */
} Icon;

static SRWLOCK g_lock = SRWLOCK_INIT;
static Icon g_icons[MAX_ICONS];
static int g_nicons;
static char g_want[NBTN][LABEL_N];           /* the label each button should show ("" = the game's) */
static int g_mode = -1;                      /* 0 off, 1 on, 2 on + log */

static int mode(void)
{
    if (g_mode < 0) {
        const char *e = getenv("SW_BTN_ICONS");
        g_mode = e && !strcmp(e, "0") ? 0 : e && !strcmp(e, "log") ? 2 : e && !strcmp(e, "census") ? 3 : 1;
    }
    return g_mode;
}

/* ---- labels */
static const char *key_short(int vk)
{
    switch (vk) {
    case VK_LBUTTON: return "LMB";
    case VK_RBUTTON: return "RMB";
    case VK_MBUTTON: return "MMB";
    case VK_XBUTTON1: return "M4";
    case VK_XBUTTON2: return "M5";
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT: return "Shift";
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL: return "Ctrl";
    case VK_MENU: case VK_LMENU: case VK_RMENU: return "Alt";
    case VK_BACK: return "Bksp";
    case VK_CAPITAL: return "Caps";
    case VK_PRIOR: return "PgUp";
    case VK_NEXT: return "PgDn";
    case VK_INSERT: return "Ins";
    case VK_DELETE: return "Del";
    case VK_UP: return "\xe2\x86\x91";
    case VK_DOWN: return "\xe2\x86\x93";
    case VK_LEFT: return "\xe2\x86\x90";
    case VK_RIGHT: return "\xe2\x86\x92";
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) { static char n[8][4]; char *o = n[vk - VK_NUMPAD0]; snprintf(o, 4, "N%d", vk - VK_NUMPAD0); return o; }
    return sw_key_name(vk);
}

/* by position: the Switch button d (A B X Y L R ZL ZR + - Home Capture L3 R3 d-pad) as each controller names it;
 * "@o" etc. are PlayStation's shapes */
static const char *const k_pad_names[3][18] = {
    {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", "+", "\xe2\x88\x92", "", "", "LS", "RS",
     "\xe2\x86\x91", "\xe2\x86\x93", "\xe2\x86\x90", "\xe2\x86\x92"},
    {"B", "A", "Y", "X", "LB", "RB", "LT", "RT", "Menu", "View", "", "", "LS", "RS",
     "\xe2\x86\x91", "\xe2\x86\x93", "\xe2\x86\x90", "\xe2\x86\x92"},
    {"@o", "@x", "@t", "@s", "L1", "R1", "L2", "R2", "Options", "Create", "", "", "L3", "R3",
     "\xe2\x86\x91", "\xe2\x86\x93", "\xe2\x86\x90", "\xe2\x86\x92"}};

static void want_label(int b, char *out)
{
    out[0] = 0;
    if (sw_hid_keyboard_last()) {
        int k[4];
        if (sw_keys_get(b, k) > 0) snprintf(out, LABEL_N, "%s", key_short(k[0]));
        return;
    }
    int d = sw_pad_btn_owner(b), st = sw_input_pad_style();
    if (d < 0 || d >= 18 || st < 0 || st > 2) return;
    if (st == SW_PAD_STYLE_SWITCH && d == b) return;            /* the game's own icon */
    snprintf(out, LABEL_N, "%s", k_pad_names[st][d]);
}

/* ---- BC blocks */
static void dec_alpha(const u8 *b, u8 v[16])
{
    u8 p[8] = {b[0], b[1]};
    if (b[0] > b[1]) for (int i = 1; i < 7; i++) p[i + 1] = (u8)(((7 - i) * b[0] + i * b[1]) / 7);
    else { for (int i = 1; i < 5; i++) p[i + 1] = (u8)(((5 - i) * b[0] + i * b[1]) / 5); p[6] = 0; p[7] = 255; }
    u64 bits = 0;
    for (int i = 0; i < 6; i++) bits |= (u64)b[2 + i] << (8 * i);
    for (int i = 0; i < 16; i++) v[i] = p[(bits >> (3 * i)) & 7];
}
static void enc_alpha(const u8 v[16], u8 *b)
{
    u8 mn = 255, mx = 0;
    for (int i = 0; i < 16; i++) { if (v[i] < mn) mn = v[i]; if (v[i] > mx) mx = v[i]; }
    memset(b, 0, 8);
    b[0] = mx, b[1] = mn;
    if (mx == mn) return;
    u64 bits = 0;
    for (int i = 0; i < 16; i++) {
        int k = (int)(((mx - v[i]) * 7 + (mx - mn) / 2) / (mx - mn));     /* 0 = mx .. 7 = mn */
        u64 code = k == 0 ? 0 : k == 7 ? 1 : (u64)k + 1;
        bits |= code << (3 * i);
    }
    for (int i = 0; i < 6; i++) b[2 + i] = (u8)(bits >> (8 * i));
}
static void rgb565(unsigned c, int o[3]) { o[0] = (c >> 11 & 31) * 255 / 31; o[1] = (c >> 5 & 63) * 255 / 63; o[2] = (c & 31) * 255 / 31; }
static unsigned to565(const int c[3]) { return (unsigned)((c[0] * 31 + 127) / 255 << 11 | (c[1] * 63 + 127) / 255 << 5 | (c[2] * 31 + 127) / 255); }

/* byte offset of block (x in bytes, y in block rows) in a block-linear surface of row width wb bytes */
static u32 swz(u32 x, u32 y, u32 wb, u32 bh)
{
    u32 gw = (wb + 63) / 64;
    u32 a = y / (8 * bh) * 512 * bh * gw + x / 64 * 512 * bh + y % (8 * bh) / 8 * 512;
    x %= 64, y %= 8;
    return a + x / 32 * 256 + y / 2 * 64 + x % 32 / 16 * 32 + y % 2 * 16 + x % 16;
}

/* ---- the label, drawn large by GDI and sampled down: coverage 0..1 per texel */
enum { CW = 1400, CH = 320, FONT_PX = 160 };
static HDC g_dc;
static u32 *g_px;
static HFONT g_font;
static float g_caph;                          /* ink height of "H" on the canvas */

static int ink_box(int *x0, int *y0, int *x1, int *y1)
{
    *x0 = CW, *y0 = CH, *x1 = -1, *y1 = -1;
    for (int y = 0; y < CH; y++)
        for (int x = 0; x < CW; x++)
            if (g_px[y * CW + x] & 0x8000) {
                if (x < *x0) *x0 = x;
                if (x > *x1) *x1 = x;
                if (y < *y0) *y0 = y;
                if (y > *y1) *y1 = y;
            }
    return *x1 >= 0;
}
static void canvas_draw(const char *label)
{
    memset(g_px, 0, (size_t)CW * CH * 4);
    if (label[0] == '@') {                    /* PlayStation's shapes, the size of a capital */
        float c = g_caph, x = CW / 2.0f, y = CH / 2.0f, k = c * 0.5f;
        LOGBRUSH lb = {BS_SOLID, RGB(255, 255, 255), 0};
        HPEN pen = ExtCreatePen(PS_GEOMETRIC | PS_SOLID | PS_ENDCAP_SQUARE | PS_JOIN_MITER, (DWORD)(c * 0.17f), &lb, 0, NULL);
        HGDIOBJ op = SelectObject(g_dc, pen), ob = SelectObject(g_dc, GetStockObject(NULL_BRUSH));
        switch (label[1]) {
        case 'o': Ellipse(g_dc, (int)(x - k), (int)(y - k), (int)(x + k), (int)(y + k)); break;
        case 'x': MoveToEx(g_dc, (int)(x - k * 0.8f), (int)(y - k * 0.8f), NULL); LineTo(g_dc, (int)(x + k * 0.8f), (int)(y + k * 0.8f));
                  MoveToEx(g_dc, (int)(x - k * 0.8f), (int)(y + k * 0.8f), NULL); LineTo(g_dc, (int)(x + k * 0.8f), (int)(y - k * 0.8f)); break;
        case 's': Rectangle(g_dc, (int)(x - k * 0.85f), (int)(y - k * 0.85f), (int)(x + k * 0.85f), (int)(y + k * 0.85f)); break;
        case 't': { POINT t[3] = {{(LONG)x, (LONG)(y - k)}, {(LONG)(x + k * 1.1f), (LONG)(y + k * 0.8f)}, {(LONG)(x - k * 1.1f), (LONG)(y + k * 0.8f)}};
                    Polygon(g_dc, t, 3); break; }
        }
        SelectObject(g_dc, op), SelectObject(g_dc, ob);
        DeleteObject(pen);
    } else {
        wchar_t w[LABEL_N];
        int n = MultiByteToWideChar(CP_UTF8, 0, label, -1, w, LABEL_N);
        if (n > 1) TextOutW(g_dc, 16, (CH - FONT_PX) / 2, w, n - 1);
    }
    GdiFlush();
}
static int canvas_init(void)
{
    if (g_dc) return 1;
    BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), CW, -CH, 1, 32, BI_RGB}};
    HDC dc = CreateCompatibleDC(NULL);
    void *bits = NULL;
    HBITMAP bm = dc ? CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, NULL, 0) : NULL;
    if (!bm) { if (dc) DeleteDC(dc); return 0; }
    SelectObject(dc, bm);
    g_font = CreateFontW(-FONT_PX, 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                         NONANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    SelectObject(dc, g_font);
    SetTextColor(dc, RGB(255, 255, 255));
    SetBkMode(dc, TRANSPARENT);
    g_dc = dc, g_px = (u32 *)bits;
    int x0, y0, x1, y1;
    canvas_draw("H");
    g_caph = ink_box(&x0, &y0, &x1, &y1) ? (float)(y1 - y0 + 1) : FONT_PX * 0.7f;
    return 1;
}

/* coverage of label in a W x H texel grid: its capital height th, at most tw wide, centred on (cx, cy) */
static int raster(const char *label, float cx, float cy, float th, float tw, int W, int H, float *cov)
{
    if (!canvas_init()) return 0;
    canvas_draw(label);
    int x0, y0, x1, y1;
    if (!ink_box(&x0, &y0, &x1, &y1)) return 0;
    float s = th / g_caph, iw = (float)(x1 - x0 + 1);
    if (iw * s > tw) s = tw / iw;
    float icx = (x0 + x1 + 1) / 2.0f, icy = (y0 + y1 + 1) / 2.0f;
    enum { SS = 6 };
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int hit = 0;
            for (int j = 0; j < SS; j++)
                for (int i = 0; i < SS; i++) {
                    int px = (int)floorf(icx + (x + (i + 0.5f) / SS - cx) / s), py = (int)floorf(icy + (y + (j + 0.5f) / SS - cy) / s);
                    hit += px >= 0 && px < CW && py >= 0 && py < CH && (g_px[py * CW + px] & 0x8000);
                }
            cov[y * W + x] = hit / (float)(SS * SS);
        }
    return 1;
}

/* ---- redraw: out = the icon's bytes with label in place of its letter; 0 when the icon has no letter to replace */
static int relabel(const Icon *ic, const char *label, u8 *out)
{
    int bw = (int)(ic->w + 3) / 4, bh = (int)(ic->h + 3) / 4, W = bw * 4, H = bh * 4, bc3 = ic->fmt == FMT_DXT5;
    int bc4 = ic->fmt == FMT_RGTC1, bpb = bc4 ? 8 : 16;          /* BC4: the letter alone, a mask over a badge drawn apart */
    u32 gob = 1u << ic->bhl;
    u8 *lum = malloc((size_t)W * H), *al = malloc((size_t)W * H);
    int (*rgb)[3] = malloc(sizeof *rgb * (size_t)W * H);
    float *cov = calloc((size_t)W * H, sizeof *cov);
    int ok = 0;
    if (!lum || !al || !rgb || !cov) goto done;
    memcpy(out, ic->orig, ic->size);
    for (int by = 0; by < bh; by++)
        for (int bx = 0; bx < bw; bx++) {
            u32 o = swz((u32)bx * (u32)bpb, (u32)by, (u32)bw * (u32)bpb, gob);
            if (o + (u32)bpb > ic->size) goto done;
            u8 a[16], l[16];
            int c[4][3] = {{0}};
            const u8 *b = ic->orig + o;
            if (bc3) {
                dec_alpha(b, a);
                rgb565((unsigned)(b[8] | b[9] << 8), c[0]), rgb565((unsigned)(b[10] | b[11] << 8), c[1]);
                for (int k = 0; k < 3; k++) c[2][k] = (2 * c[0][k] + c[1][k]) / 3, c[3][k] = (c[0][k] + 2 * c[1][k]) / 3;
            } else if (bc4) dec_alpha(b, l), memset(a, 255, 16);
            else dec_alpha(b, l), dec_alpha(b + 8, a);
            for (int i = 0; i < 16; i++) {
                int p = (by * 4 + i / 4) * W + bx * 4 + i % 4;
                al[p] = a[i];
                if (bc3) {
                    const int *q = c[(b[12 + i / 4] >> (2 * (i % 4))) & 3];
                    memcpy(rgb[p], q, sizeof rgb[p]);
                    lum[p] = (u8)((q[0] * 77 + q[1] * 150 + q[2] * 29) >> 8);
                } else lum[p] = l[i], rgb[p][0] = rgb[p][1] = rgb[p][2] = l[i];
            }
        }
    /* the badge: its most common shade; the letter: the shade farthest from it */
    int hist[256] = {0}, bg = 0, fg = -1, bgp = -1, fgp = -1;
    for (int p = 0; p < W * H; p++) if (al[p] >= 250) hist[lum[p]]++;
    for (int v = 1; v < 256; v++) if (hist[v] > hist[bg]) bg = v;
    for (int p = 0; p < W * H; p++)
        if (al[p] >= 250) {
            if (lum[p] == bg && bgp < 0) bgp = p;
            if (fg < 0 || abs(lum[p] - bg) > abs(fg - bg)) fg = lum[p], fgp = p;
        }
    if (fg < 0 || abs(fg - bg) < 64) goto done;
    int x0 = W, y0 = H, x1 = -1, y1 = -1;
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++) {
            int p = y * W + x;
            if (al[p] >= 128 && abs(lum[p] - bg) * 2 > abs(fg - bg)) {
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
        }
    if (x1 < 0) goto done;
    float cx = (x0 + x1 + 1) / 2.0f, cy = (y0 + y1 + 1) / 2.0f;
    int row = (int)cy, sl = (int)cx, sr = (int)cx;                 /* the badge's width through the letter */
    while (sl > 0 && al[row * W + sl - 1] >= 128) sl--;
    while (sr < W - 1 && al[row * W + sr + 1] >= 128) sr++;
    float lh = (float)(y1 - y0 + 1), lw = (x1 - x0 + 1) * 0.8f;   /* a flat old sign (-) still gives a capital's size */
    float wf = sl == 0 && sr == W - 1 ? 0.72f : 0.8f;              /* no badge in the texture: leave room for it */
    if (!raster(label, cx, cy, lh > lw ? lh : lw, (sr - sl + 1) * wf, W, H, cov)) goto done;
    /* texels to redraw: the old letter and the new label, a texel around */
    for (int p = 0; p < W * H; p++)
        if (cov[p] > 0) {
            int x = p % W, y = p / W;
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        }
    x0 = x0 > 0 ? x0 - 1 : 0, y0 = y0 > 0 ? y0 - 1 : 0, x1 = x1 < W - 1 ? x1 + 1 : W - 1, y1 = y1 < H - 1 ? y1 + 1 : H - 1;
    for (int by = y0 / 4; by <= y1 / 4; by++)
        for (int bx = x0 / 4; bx <= x1 / 4; bx++) {
            u8 *b = out + swz((u32)bx * (u32)bpb, (u32)by, (u32)bw * (u32)bpb, gob);
            float t[16];                                           /* 0 badge .. 1 letter */
            for (int i = 0; i < 16; i++) {
                int x = bx * 4 + i % 4, y = by * 4 + i / 4, p = y * W + x;
                int in = x >= x0 && x <= x1 && y >= y0 && y <= y1 && al[p] > 0;
                float k = (float)(lum[p] - bg) / (float)(fg - bg);
                t[i] = in ? cov[p] : k < 0 ? 0 : k > 1 ? 1 : k;
            }
            if (bc3) {                                             /* BC3 colour: badge and letter as the endpoints */
                unsigned c0 = to565(rgb[bgp < 0 ? 0 : bgp]), c1 = to565(rgb[fgp]);
                u32 idx = 0;
                for (int i = 0; i < 16; i++) {
                    int k = (int)(t[i] * 3 + 0.5f);
                    idx |= (u32)(k == 0 ? 0 : k == 3 ? 1 : k + 1) << (2 * i);
                }
                b[8] = (u8)c0, b[9] = (u8)(c0 >> 8), b[10] = (u8)c1, b[11] = (u8)(c1 >> 8);
                memcpy(b + 12, &idx, 4);
            } else {                                               /* BC5 red (green: the alpha) / BC4: the shade */
                u8 v[16];
                for (int i = 0; i < 16; i++) v[i] = (u8)(bg + (fg - bg) * t[i] + (fg > bg ? 0.5f : -0.5f));
                enc_alpha(v, b);
            }
        }
    ok = 1;
done:
    free(lum), free(al), free(rgb), free(cov);
    return ok;
}

/* ---- finding the texture's name: the BNTX file it lies in */
static const u8 *res(const u8 *B, u32 fsz, u64 v)   /* a file offset, or a pointer the game relocated */
{
    if (v < fsz) return B + v;
    if (v >= (u64)(uintptr_t)B && v < (u64)(uintptr_t)B + fsz) return (const u8 *)(uintptr_t)v;
    return NULL;
}
static u64 rd64(const u8 *p) { u64 v; memcpy(&v, p, 8); return v; }
static u32 rd32(const u8 *p) { u32 v; memcpy(&v, p, 4); return v; }

/* the BRTI of the texture stored at addr in the BNTX at B, or NULL */
static const u8 *brti_of(const u8 *B, const u8 *addr, u32 w, u32 h)
{
    u32 fsz = rd32(B + 0x1C), n = rd32(B + 0x24);
    if (memcmp(B + 0x20, "NX  ", 4) || fsz < 0x100 || (u64)(addr - B) >= fsz || n > 4096) return NULL;
    const u8 *info = res(B, fsz, rd64(B + 0x28)), *brtd = res(B, fsz, rd64(B + 0x30));
    if (!info || (u64)(info - B) + 8ull * n > fsz) return NULL;
    for (u32 i = 0; i < n; i++) {
        const u8 *t = res(B, fsz, rd64(info + 8ull * i));
        if (!t || (u64)(t - B) + 0x78 > fsz || memcmp(t, "BRTI", 4) || rd32(t + 0x24) != w || rd32(t + 0x28) != h) continue;
        const u8 *mips = res(B, fsz, rd64(t + 0x70));
        if (!mips || (u64)(mips - B) + 8 > fsz) continue;
        u64 m0 = rd64(mips);
        if (res(B, fsz, m0) == addr || (brtd && brtd + 0x10 + m0 == addr)) return t;
    }
    return NULL;
}
static int find_name(const u8 *addr, u32 w, u32 h, char *name, size_t nn, u32 *bhl)
{
    MEMORY_BASIC_INFORMATION mi;
    if (!VirtualQuery(addr, &mi, sizeof mi) || mi.State != MEM_COMMIT) return 0;
    const u8 *lo = (const u8 *)mi.AllocationBase, *top = (const u8 *)((uintptr_t)addr & ~(uintptr_t)0xFFF);
    if (top - lo > (8 << 20)) lo = top - (8 << 20);
    for (const u8 *q = lo; q <= top;) {                            /* the readable pages right below the texture */
        if (!VirtualQuery(q, &mi, sizeof mi)) return 0;
        const u8 *end = (const u8 *)mi.BaseAddress + mi.RegionSize;
        if (mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) || !(mi.Protect & 0xEE)) lo = end;
        q = end;
    }
    for (const u8 *B = top; B >= lo; B -= 0x1000) {                /* a BNTX that uses its textures in place starts on a page */
        if (rd64(B) != 0x58544E42ull) continue;                    /* "BNTX\0\0\0\0" */
        const u8 *t = brti_of(B, addr, w, h);
        if (!t) continue;
        u32 fsz = rd32(B + 0x1C);
        const u8 *s = res(B, fsz, rd64(t + 0x60));
        if (!s) return 0;
        unsigned len = (unsigned)(s[0] | s[1] << 8);
        if (len >= nn) len = (unsigned)nn - 1;
        memcpy(name, s + 2, len), name[len] = 0;
        *bhl = rd32(t + 0x34);
        return 1;
    }
    return 0;
}
/* button_icon_<A|B|X|Y|L|R|ZL|ZR|plus|minus>_... -> 0..9 */
static int btn_of(const char *name)
{
    static const char *const tok[NBTN] = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", "plus", "minus"};
    if (_strnicmp(name, "button_icon_", 12)) return -1;
    name += 12;
    for (int i = 0; i < NBTN; i++) {
        size_t n = strlen(tok[i]);
        if (!_strnicmp(name, tok[i], n) && (name[n] == '_' || name[n] == '^')) return i;   /* zl_00 too */
    }
    return -1;
}

/* ---- icons */
static void drop(int i)
{
    free(g_icons[i].orig), free(g_icons[i].cur);
    g_icons[i] = g_icons[--g_nicons];
}
/* writes the wanted label into icon i; 0 when its memory holds something else now (the icon is dropped) */
static int apply(int i)
{
    Icon *ic = &g_icons[i];
    const char *want = g_want[ic->btn];
    if (!strcmp(want, ic->label)) return 1;
    if (memcmp(ic->p, ic->label[0] ? ic->cur : ic->orig, ic->size)) { drop(i); return 0; }
    if (want[0] && relabel(ic, want, ic->cur)) memcpy(ic->p, ic->cur, ic->size);
    else memcpy(ic->p, ic->orig, ic->size), want = "";
    snprintf(ic->label, LABEL_N, "%s", want);
    return 1;
}

/* the graphics layer (gfx/vk/vk_texture.c upload) before it reads a texture's storage */
static void census(u8 *p, u32 fmt, u32 w, u32 h, u32 levels)
{
    static u64 seen[4096];                                         /* addresses looked at once */
    u64 k = (u64)(uintptr_t)p;
    u32 i = (u32)(k >> 8) * 2654435761u % 4096, n = 0;
    while (seen[i] && seen[i] != k && n++ < 4096) i = (i + 1) % 4096;
    if (seen[i] == k || n >= 4096) return;
    seen[i] = k;
    char name[96];
    u32 bhl;
    if (find_name(p, w, h, name, sizeof name, &bhl))
        fprintf(stderr, "[btnicon] census %s fmt %#x %ux%u mips %u at %#llx\n", name, fmt, w, h, levels, (unsigned long long)k);
}

void sw_btn_icon_seen(uint64_t addr, uint32_t fmt, uint32_t w, uint32_t h, uint32_t levels, uint64_t size)
{
    if (mode() == 3 && addr && w <= 512 && h <= 512) {
        AcquireSRWLockExclusive(&g_lock);
        census((u8 *)(uintptr_t)addr, fmt, w, h, levels);
        ReleaseSRWLockExclusive(&g_lock);
    }
    if ((fmt != FMT_DXT5 && fmt != FMT_RGTC1 && fmt != FMT_RGTC2) || levels != 1 || w > 64 || h > 64 || !addr || size > 16384 || !mode()) return;
    u8 *p = (u8 *)(uintptr_t)addr;
    AcquireSRWLockExclusive(&g_lock);
    for (int i = 0; i < g_nicons; i++) {
        Icon *ic = &g_icons[i];
        if (ic->p != p) continue;
        if (!memcmp(p, ic->label[0] ? ic->cur : ic->orig, ic->size)) goto out;   /* as written */
        if (ic->label[0] && !memcmp(p, ic->orig, ic->size)) { ic->label[0] = 0; apply(i); goto out; }   /* loaded again */
        drop(i);                                                   /* something else lives here now */
        break;
    }
    char name[96];
    u32 bhl;
    int btn;
    if (!find_name(p, w, h, name, sizeof name, &bhl)) {
        if (mode() >= 2) fprintf(stderr, "[btnicon] %#llx fmt %#x %ux%u: no BNTX around it\n", (unsigned long long)addr, fmt, w, h);
        goto out;
    }
    if ((btn = btn_of(name)) < 0) {
        if (mode() >= 2) fprintf(stderr, "[btnicon] %s: not a button\n", name);
        goto out;
    }
    if (g_nicons == MAX_ICONS || bhl > 5) goto out;
    Icon *ic = &g_icons[g_nicons];
    *ic = (Icon){p, (u32)size, fmt, w, h, bhl, btn, malloc(size), malloc(size), ""};
    if (!ic->orig || !ic->cur) { free(ic->orig), free(ic->cur); goto out; }
    memcpy(ic->orig, p, size);
    if (!relabel(ic, "A", ic->cur)) {                              /* no letter on it (a shape, a shadow) */
        if (mode() >= 2) fprintf(stderr, "[btnicon] %s: no letter\n", name);
        free(ic->orig), free(ic->cur);
        goto out;
    }
    g_nicons++;
    static int logged;
    if (mode() >= 2 || logged++ < 8) fprintf(stderr, "[btnicon] %s at %#llx (%u icons)\n", name, (unsigned long long)addr, g_nicons);
    apply(g_nicons - 1);
out:
    ReleaseSRWLockExclusive(&g_lock);
}

/* the input poll (sw_hid.c), every frame: redraws the icons when what presses their buttons changed */
void sw_btn_icons_tick(void)
{
    static ULONGLONG next;
    ULONGLONG now = GetTickCount64();
    if (now < next || !mode()) return;
    next = now + 100;
    char want[NBTN][LABEL_N];
    for (int b = 0; b < NBTN; b++) want_label(b, want[b]);
    if (!memcmp(want, g_want, sizeof want)) return;
    AcquireSRWLockExclusive(&g_lock);
    memcpy(g_want, want, sizeof want);
    for (int i = 0; i < g_nicons;)
        if (apply(i)) i++;
    ReleaseSRWLockExclusive(&g_lock);
}
