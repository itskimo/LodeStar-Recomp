/* Unit test for Engine/Runtime/src/sw_menu.c (input filter + game menu open / close).
 * Build: cl /nologo /W3 test_sw_menu.c ../Runtime/src/sw_menu.c  (or run test_sw_menu.bat) */
#include <stdio.h>
#include <stdint.h>
#include <windows.h>
#include "../Runtime/src/sw_menu.h"

static int g_fps = 0;
void sw_fps_set(int f) { g_fps = f; }
int sw_fps_get(void) { return g_fps; }
/* the settings and graphics calls of sw_menu.c's other pages: not under test here */
int sw_ingame_get(const char *key) { (void)key; return -1; }
void sw_ingame_set(const char *key, int value) { (void)key; (void)value; }
void vk_sampler_aniso_set(float a) { (void)a; }
void cfg_set(const char *name, const char *value) { (void)name; (void)value; }
void vk_texture_res_set(int s) { (void)s; }
int vk_dlaa_available(void) { return 0; }
int sw_kbd_active(void) { return 0; }

enum { A = 1 << 0, B = 1 << 1, PLUS = 1 << 10, MINUS = 1 << 11, UP = 1 << 13, DOWN = 1 << 15, RIGHT = 1 << 14, LEFT = 1 << 12 };
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

static uint64_t poll(uint64_t b) { int n; return sw_menu_filter(b, &n); }

int main(void)
{
    /* plain buttons pass through */
    CHECK(poll(A) == A);
    CHECK(poll(0) == 0);

    /* lone Plus: held back first, then passed on after the hold time */
    CHECK(poll(PLUS) == 0);
    Sleep(250);
    CHECK(poll(PLUS) == PLUS);
    CHECK(poll(0) == 0);

    /* quick Plus tap: replayed as a short press */
    CHECK(poll(PLUS) == 0);
    Sleep(20);
    CHECK(poll(0) == PLUS);
    Sleep(150);
    CHECK(poll(0) == 0);

    /* Plus then Minus inside the hold: opens the game menu (the overlay), the game sees nothing */
    CHECK(!sw_menu_overlay_open());
    CHECK(poll(PLUS) == 0);
    CHECK(poll(PLUS | MINUS) == 0);
    CHECK(sw_menu_overlay_open());
    CHECK(sw_menu_overlay_page() == SW_OVL_MENU);

    /* while open: nothing reaches the game, the sticks are held centred, the menu reads the raw buttons */
    int neutral = 0;
    CHECK(sw_menu_filter(A | DOWN, &neutral) == 0 && neutral);
    CHECK(sw_menu_pad_raw() == (A | DOWN));
    CHECK(poll(0) == 0);

    /* binding a key in Controls: Minus+Plus does not close the menu */
    sw_menu_set_capture(1);
    CHECK(poll(PLUS | MINUS) == 0); CHECK(sw_menu_overlay_open());
    CHECK(poll(0) == 0);
    sw_menu_set_capture(0);

    /* Minus+Plus again closes it; the held buttons do not leak to the game until released */
    CHECK(poll(PLUS | MINUS) == 0); CHECK(!sw_menu_overlay_open());
    CHECK(poll(PLUS | MINUS) == 0);   /* still held: gate */
    CHECK(poll(B) == 0);
    CHECK(poll(0) == 0);
    CHECK(poll(B) == B);
    CHECK(poll(0) == 0);

    /* F1 (sw_menu_toggle) opens and closes it the same way */
    sw_menu_toggle(); CHECK(sw_menu_overlay_open());
    sw_menu_toggle(); CHECK(!sw_menu_overlay_open());
    CHECK(poll(0) == 0);
    CHECK(poll(A) == A);

    /* menu actions queue once */
    sw_menu_request(SW_MENU_ACT_QUIT);
    CHECK(sw_menu_take_action() == SW_MENU_ACT_QUIT);
    CHECK(sw_menu_take_action() == SW_MENU_ACT_NONE);

    printf(fails ? "%d FAILED\n" : "all menu tests passed\n", fails);
    return fails != 0;
}
