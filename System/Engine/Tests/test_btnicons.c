/* Unit test for Engine/Runtime/src/sw_btnicons.c (the game's button icons follow the input in use).
 * Builds a BNTX in memory with one BC5 "button_icon_A_00^t" (a light disc with a dark A), lets the module find it,
 * relabel it for the keyboard, put it back, and forget it once its memory holds something else.  With file offsets
 * and with relocated pointers, as the game leaves them.  SW_BTN_TEST_PGM=<dir> writes the badges as PGM images.
 * Build: test_btnicons.bat */
#include "../Runtime/src/sw_btnicons.c"

static int g_kb = 1, g_key = 'E', g_owner = 0, g_style = SW_PAD_STYLE_SWITCH;
int sw_keys_get(int i, int out[4]) { (void)i; out[0] = g_key; return g_key ? 1 : 0; }
const char *sw_key_name(int vk) { static char b[8]; snprintf(b, sizeof b, "%c", vk); return vk == VK_SPACE ? "Space" : b; }
int sw_hid_keyboard_last(void) { return g_kb; }
int sw_pad_btn_owner(int b) { (void)b; return g_owner; }
int sw_input_pad_style(void) { return g_style; }

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

enum { IW = 42, IH = 42, BW = 11, BH = 11, BHL = 1, DATA = 0x1000, ISIZE = 3072 };

/* the badge's shade (red) and alpha (green) per texel */
static void decode(const u8 *img, u8 *lum, u8 *al)
{
    for (int by = 0; by < BH; by++)
        for (int bx = 0; bx < BW; bx++) {
            const u8 *b = img + swz((u32)bx * 16, (u32)by, BW * 16, 1u << BHL);
            u8 l[16], a[16];
            dec_alpha(b, l), dec_alpha(b + 8, a);
            for (int i = 0; i < 16; i++) lum[(by * 4 + i / 4) * BW * 4 + bx * 4 + i % 4] = l[i], al[(by * 4 + i / 4) * BW * 4 + bx * 4 + i % 4] = a[i];
        }
}
static void pgm(const char *name, const u8 *img)
{
    const char *dir = getenv("SW_BTN_TEST_PGM");
    if (!dir) return;
    u8 lum[BW * 4 * BH * 4], al[sizeof lum];
    decode(img, lum, al);
    char p[512];
    snprintf(p, sizeof p, "%s/%s.pgm", dir, name);
    FILE *f = fopen(p, "wb");
    if (!f) return;
    fprintf(f, "P5 %d %d 255\n", BW * 4, BH * 4);
    for (int i = 0; i < BW * 4 * BH * 4; i++) fputc(al[i] < 128 ? 128 : lum[i], f);   /* grey outside the badge */
    fclose(f);
}

/* a disc of shade 240 and alpha 255 with "A" in shade 20, BC5, block linear */
static void make_icon(u8 *img)
{
    float cov[BW * 4 * BH * 4];
    CHECK(raster("A", 21, 21, 20, 30, BW * 4, BH * 4, cov));
    memset(img, 0, ISIZE);
    for (int by = 0; by < BH; by++)
        for (int bx = 0; bx < BW; bx++) {
            u8 l[16], a[16];
            for (int i = 0; i < 16; i++) {
                int x = bx * 4 + i % 4, y = by * 4 + i / 4;
                float dx = x + 0.5f - 21, dy = y + 0.5f - 21;
                int in = dx * dx + dy * dy < 20 * 20;
                a[i] = in ? 255 : 0;
                l[i] = (u8)(240 - 220 * cov[y * BW * 4 + x]);
            }
            u8 *b = img + swz((u32)bx * 16, (u32)by, BW * 16, 1u << BHL);
            enc_alpha(l, b), enc_alpha(a, b + 8);
        }
}

/* a BNTX at B: header, NX, info array at 0x100, BRTI at 0x200, name at 0x300, mip array at 0x380, BRTD at 0xFF0 */
static void make_bntx(u8 *B, const u8 *img, int relocated)
{
    u64 base = relocated ? (u64)(uintptr_t)B : 0;
    u32 fsz = DATA + ISIZE;
    memset(B, 0, fsz);
    memcpy(B, "BNTX\0\0\0\0", 8);
    memcpy(B + 0x1C, &fsz, 4);
    memcpy(B + 0x20, "NX  ", 4);
    u32 one = 1;
    memcpy(B + 0x24, &one, 4);
    u64 v = base + 0x100; memcpy(B + 0x28, &v, 8);
    v = base + 0xFF0; memcpy(B + 0x30, &v, 8);
    v = base + 0x200; memcpy(B + 0x100, &v, 8);
    u8 *t = B + 0x200;
    memcpy(t, "BRTI", 4);
    u32 w = IW, h = IH, bhl = BHL;
    memcpy(t + 0x24, &w, 4), memcpy(t + 0x28, &h, 4), memcpy(t + 0x34, &bhl, 4);
    v = base + 0x300; memcpy(t + 0x60, &v, 8);
    v = base + 0x380; memcpy(t + 0x70, &v, 8);
    const char *name = "button_icon_A_00^t";
    unsigned short len = (unsigned short)strlen(name);
    memcpy(B + 0x300, &len, 2), memcpy(B + 0x302, name, len);
    v = base + DATA; memcpy(B + 0x380, &v, 8);
    memcpy(B + 0xFF0, "BRTD", 4);
    memcpy(B + DATA, img, ISIZE);
}

static void tick(void) { Sleep(120); sw_btn_icons_tick(); }

static void run(int relocated)
{
    u8 *B = VirtualAlloc(NULL, 0x10000, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE), orig[ISIZE];
    make_icon(orig);
    make_bntx(B + 0x4000, orig, relocated);
    u8 *tex = B + 0x4000 + DATA;
    g_kb = 0, g_owner = 0, g_style = SW_PAD_STYLE_SWITCH;
    tick();
    sw_btn_icon_seen((u64)(uintptr_t)tex, FMT_RGTC2, IW, IH, 1, ISIZE);
    CHECK(g_nicons == 1);
    CHECK(g_nicons == 1 && g_icons[0].btn == 0);
    CHECK(!memcmp(tex, orig, ISIZE));                              /* a Switch controller: the game's own A */
    pgm(relocated ? "a_orig_rel" : "a_orig", tex);

    g_kb = 1, g_key = 'E';                                         /* the keyboard: E */
    tick();
    CHECK(memcmp(tex, orig, ISIZE) != 0);
    pgm("a_key_E", tex);
    u8 l0[BW * 4 * BH * 4], a0[sizeof l0], l1[sizeof l0], a1[sizeof l0];
    decode(orig, l0, a0), decode(tex, l1, a1);
    CHECK(!memcmp(a0, a1, sizeof a0));                             /* the badge's shape is the game's */
    int changed = 0, dark = 0;
    for (int i = 0; i < (int)sizeof l0; i++) {
        changed += abs(l0[i] - l1[i]) > 100;
        dark += a1[i] && l1[i] < 120;
        if (!a1[i]) CHECK(l0[i] == l1[i]);                         /* nothing changes outside the badge */
    }
    CHECK(changed > 20);                                           /* the A became an E */
    CHECK(dark > 40);                                              /* and the E is there, dark */

    g_key = VK_SPACE;
    tick();
    pgm("a_key_space", tex);
    g_kb = 0, g_style = SW_PAD_STYLE_PS;                           /* PlayStation: the circle */
    tick();
    pgm("a_ps_circle", tex);
    g_style = SW_PAD_STYLE_XBOX;
    tick();
    pgm("a_xbox_b", tex);
    CHECK(!strcmp(g_icons[0].label, "B"));

    g_style = SW_PAD_STYLE_SWITCH;                                 /* back to the game's own bytes */
    tick();
    CHECK(!memcmp(tex, orig, ISIZE));
    CHECK(g_icons[0].label[0] == 0);

    g_owner = 1;                                                   /* A bound to the Switch's B: a B */
    tick();
    CHECK(!strcmp(g_icons[0].label, "B"));
    sw_btn_icon_seen((u64)(uintptr_t)tex, FMT_RGTC2, IW, IH, 1, ISIZE);   /* re-upload of what was written */
    CHECK(g_nicons == 1);

    memset(tex, 0x5A, ISIZE);                                      /* the memory holds something else now */
    g_owner = 0;
    tick();
    CHECK(g_nicons == 0);
    for (int i = 0; i < ISIZE; i++) if (tex[i] != 0x5A) { CHECK(!"memory of a dropped icon written"); break; }

    make_bntx(B + 0x4000, orig, relocated);                        /* loaded again, seen again */
    g_kb = 1;
    tick();                                                        /* the keyboard's E, wanted before it is seen */
    sw_btn_icon_seen((u64)(uintptr_t)tex, FMT_RGTC2, IW, IH, 1, ISIZE);
    CHECK(g_nicons == 1 && memcmp(tex, orig, ISIZE) != 0);

    sw_btn_icon_seen((u64)(uintptr_t)(B + 0x100), FMT_RGTC2, IW, IH, 1, ISIZE);   /* no texture of the BNTX */
    sw_btn_icon_seen((u64)(uintptr_t)tex, FMT_RGTC2, IW, IH, 3, ISIZE);           /* mipmaps: not an icon */
    CHECK(g_nicons == 1);
    while (g_nicons) drop(0);
    memset(g_want, 0, sizeof g_want);
    VirtualFree(B, 0, MEM_RELEASE);
}

/* the HUD's kind: a BC4 mask of the letter alone (the badge is another texture) */
static void run_mask(void)
{
    enum { MW = 38, MB = 10, MSIZE = 2048 };
    u8 orig[MSIZE] = {0}, cur[MSIZE];
    float cov[MB * 4 * MB * 4];
    CHECK(raster("A", 19, 19, 18, 28, MB * 4, MB * 4, cov));
    for (int by = 0; by < MB; by++)
        for (int bx = 0; bx < MB; bx++) {
            u8 v[16];
            for (int i = 0; i < 16; i++) v[i] = (u8)(255 * cov[(by * 4 + i / 4) * MB * 4 + bx * 4 + i % 4]);
            enc_alpha(v, orig + swz((u32)bx * 8, (u32)by, MB * 8, 2));
        }
    Icon ic = {orig, MSIZE, FMT_RGTC1, MW, MW, 1, 0, orig, cur, ""};
    CHECK(relabel(&ic, "E", cur));
    int lit = 0, edge = 0;
    for (int by = 0; by < MB; by++)
        for (int bx = 0; bx < MB; bx++) {
            u8 v[16];
            dec_alpha(cur + swz((u32)bx * 8, (u32)by, MB * 8, 2), v);
            for (int i = 0; i < 16; i++) {
                lit += v[i] > 128;
                int x = bx * 4 + i % 4, y = by * 4 + i / 4;
                edge += (x < 3 || y < 3 || x > 36 || y > 36) && v[i];   /* room left for the badge's rim */
            }
        }
    CHECK(lit > 40 && edge == 0);
    CHECK(memcmp(cur, orig, MSIZE) != 0);
}

int main(void)
{
    run(0);
    run(1);
    run_mask();
    CHECK(btn_of("button_icon_zl_00^t") == 6 && btn_of("button_icon_ZL_round_00^t") == 6 && btn_of("button_icon_plus_00^t") == 8);
    CHECK(btn_of("button_icon_LR_ZLZR_round_ds_00^t") < 0 && btn_of("button_icon_ds_l_ABXY_00^s") < 0);
    CHECK(btn_of("button_icon_stick_l_00^t") < 0 && btn_of("cursor_msg_window_00^t") < 0);
    printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails != 0;
}
