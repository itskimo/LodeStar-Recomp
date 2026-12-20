/* sw_menu.h - the in-game menu: state and input (sw_menu.c), drawn by the
 * Vulkan present overlay (gfx/vk/sw_menu_vk.c).
 *
 * Open / close: Minus and Plus held together (pad, or their keyboard keys -
 * default Tab/P + M), F1 on the keyboard.  B or "Continue" closes it.
 * While it is open the game gets no input (it keeps running).
 *
 * Kept out of Engine/Runtime/include on purpose: the object cache key of the
 * generated chunks hashes every header there, so a new header would recompile
 * all ~3,300 chunks. */
#ifndef SW_MENU_H
#define SW_MENU_H

#include <stddef.h>
#include <wchar.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    SW_MENU_CONTINUE, SW_MENU_FPS, SW_MENU_COUNTER, SW_MENU_FULLSCREEN, SW_MENU_MODS, SW_MENU_SHOT, SW_MENU_QUIT,
    SW_MENU_ITEMS
};
enum { SW_MENU_ACT_NONE, SW_MENU_ACT_FULLSCREEN, SW_MENU_ACT_SCREENSHOT, SW_MENU_ACT_QUIT };

/* HID poll (sw_hid.c), any game thread: takes the merged npad buttons
 * (libnx HidNpadButton bits incl. stick directions 16-23) and returns what the
 * game should see.  *neutral_sticks = 1: report centred sticks. */
uint64_t sw_menu_filter(uint64_t buttons, int *neutral_sticks);

int  sw_menu_is_open(void);
void sw_menu_toggle(void);                 /* F1 (present thread) */
int  sw_menu_selected(void);
int  sw_menu_quit_armed(void);             /* "Quit game" pressed once: the next A quits */
int  sw_menu_take_action(void);            /* present thread: next SW_MENU_ACT_*, then cleared */

/* performance overlay: 0 off, 1 the frame rate, 2 compact (fps, ms, worst), 3 detailed panel (ui/sw_perfhud.cpp).  SW_FPS_OVERLAY=0/1/2 at start,
 * else the saved choice; F3 off <-> FPS, F10 cycles all three.  Set saves it (Config/ingame_settings.json). */
int  sw_menu_fps_counter(void);
void sw_menu_set_fps_counter(int mode);
void sw_menu_set_fullscreen_state(int on); /* present thread reports the window state */
int  sw_menu_fullscreen_state(void);

/* The ImGui overlay (ui/sw_overlay.cpp: mods menu, mod browser).  "Mods" in this menu or F4 opens it; while it is open
 * the game gets no input (as with this menu), Minus+Plus closes it.  sw_menu_pad_raw: the buttons of the last poll
 * before filtering (the overlay's pad navigation). */
int  sw_menu_overlay_open(void);
void sw_menu_overlay_set(int open);
uint64_t sw_menu_pad_raw(void);
uint64_t sw_menu_pad_age_ms(void);         /* since the last poll */
/* A short message at the top of the screen for 3 s (the controller in use changed); the overlay draws it, menu
 * open or not.  sw_menu_toast_get: its text and how long it has shown (ms), 0 when there is none. */
void sw_menu_toast(const char *msg);
/* Rumble (src/sw_input.c): the game's vibration for motor 0 / 1 (left / right), and its strength 0 - 100 %. */
void sw_input_rumble(int motor, float amp_low, float amp_high);
/* the kind of controller in use, for button names: 0 Switch style (none, Nintendo, other), 1 Xbox, 2 PlayStation */
enum { SW_PAD_STYLE_SWITCH, SW_PAD_STYLE_XBOX, SW_PAD_STYLE_PS };
int  sw_input_pad_style(void);
/* motion aiming with a PlayStation controller's gyro (src/sw_motion.c): on / off, and whether one answers */
int  sw_motion_enabled(void);
void sw_motion_set_enabled(int on);
int  sw_motion_live(void);
int  sw_rumble_strength(void);
void sw_rumble_set_strength(int pct);
int  sw_menu_toast_get(char *out, int n, int *age_ms);

/* The overlay's pages: the game menu (Minus+Plus / F1: Graphics, Audio, Controls, Game tabs) and the mods menu
 * (F4, or Game > Mods).  The old bitmap menu above is no longer opened. */
enum { SW_OVL_MODS = 0, SW_OVL_MENU = 1, SW_OVL_KBD = 2 };   /* SW_OVL_KBD: the software keyboard (src/sw_swkbd.c) */
int  sw_menu_overlay_page(void);
void sw_menu_overlay_open_page(int page);  /* opens the overlay on that page (or switches page if open) */
void sw_menu_request(int act);             /* an SW_MENU_ACT_* from the overlay (run by the present path) */

/* The Controls pages of the game menu (ui/sw_overlay.cpp): key / controller bindings changed in the game, saved to
 * the launcher's Settings files (controls.json, mouse.json, controller.json) and the map files the game reads
 * (SW_KEYMAP, SW_PADMAP), working at once.  While a page waits for the key or button to bind, the menu cannot close. */
void sw_menu_set_capture(int on);
int  sw_menu_capturing(void);

/* keyboard (src/sw_hid.c): actions as in launcher/controls.py ACTIONS, up to 4 Windows virtual-key codes each */
int  sw_keys_count(void);
const char *sw_keys_label(int action);
int  sw_keys_get(int action, int out[4]);            /* how many */
void sw_keys_set(int action, const int keys[4]);
void sw_keys_reset_all(void);
const char *sw_key_name(int vk);
void sw_mouse_get(int *camera, double *sens, int *invert_y);
void sw_mouse_set(int camera, double sens, int invert_y);
void sw_keys_save(void);                             /* map file + Settings/controls.json, mouse.json */

/* controller (src/sw_input.c): the 18 Switch buttons; layout 0 = Xbox / XInput pads, 1 = other (HID) pads */
int  sw_pad_layout_now(void);                        /* the kind of pad connected now (else the chosen device's) */
const char *sw_pad_action_label(int b);
void sw_pad_describe(int layout, int b, char *out, size_t n);
int  sw_pad_raw(int layout, uint64_t *bits);         /* that kind's pad: 1 + its pressed inputs (bit per input) */
uint64_t sw_pad_capturable(int layout);              /* inputs that can be bound (not the HID axes used as sticks) */
void sw_pad_assign(int layout, int b, int input);    /* the input alone on b, taken off every other button */
void sw_pad_clear(int layout, int b);
void sw_pad_reset(int layout);
void sw_pad_options(int *deadzone, int *swap, int *inv_ly, int *inv_ry);
void sw_pad_set_options(int deadzone, int swap, int inv_ly, int inv_ry);
void sw_pad_save(void);                              /* map file + Settings/controller.json */
/* profiles as the launcher keeps them (<Settings>/controller_profiles/<name>.json, UTF-8 names): loading one makes it
 * the active layout (the device stays as chosen) */
int  sw_pad_profiles(char names[][64], int most);    /* sorted; how many */
int  sw_pad_profile_load(const char *name);
int  sw_pad_profile_save(const char *name);          /* the layout now, under that name (replaces it) */
int  sw_pad_profile_delete(const char *name);
void sw_settings_path(const char *name, char *out, size_t n);   /* <Settings>/name (src/sw_input.c) */

/* The software keyboard (src/sw_swkbd.c): the game asks for a name; the overlay's keyboard page shows the request,
 * then sw_kbd_finish answers it (the waiting guest thread goes on).  The page cannot be closed or replaced meanwhile. */
int  sw_kbd_active(void);
const wchar_t *sw_kbd_prompt(void);
const wchar_t *sw_kbd_initial(void);
int  sw_kbd_max(void);
int  sw_kbd_min(void);
void sw_kbd_drawn(void);                   /* the page was laid out this frame */
void sw_kbd_finish(int ok, const wchar_t *text);

/* movement cheats (src/sw_cheats.c, game 1.0.0): nothing works until SW_CHEAT_ENABLED is on.  Speed and gravity are
 * x10 (10 = normal). */
enum { SW_CHEAT_ENABLED, SW_CHEAT_FLY, SW_CHEAT_NOCLIP, SW_CHEAT_NOFALL, SW_CHEAT_MOONJUMP, SW_CHEAT_SPEED, SW_CHEAT_GRAVITY,
       SW_CHEAT_GOD };
int  sw_cheat_available(void);
int  sw_cheat_get(int k);
void sw_cheat_set(int k, int v);
/* one-off cheats, done at the next game frame (a message says how it went): save the place you stand in spot 0..2,
 * go back to it, or get unstuck (back to where you last stood on solid ground, a few seconds ago).  Spots are kept
 * until the game closes. */
enum { SW_CHEAT_SAVE_SPOT, SW_CHEAT_GO_SPOT, SW_CHEAT_UNSTUCK };
void sw_cheat_do(int act, int slot);
int  sw_cheat_spot_saved(int slot);

/* online play (src/sw_net.c): mode 0 off, 1 host, 2 join.  sw_net_partner: 0 nobody, 1 in the field in our area (pos
 * valid), 2 connected but elsewhere.  The warp is done at the next game frame (sw_cheats.c; a message says how). */
int  sw_net_mode(void);
int  sw_net_host(int port);
void sw_net_stop(void);
void sw_net_status(char *out, int n);
int  sw_net_partner(float pos[3], char *name, int nn, char *area, int na, int *same_area);
const char *sw_net_area(void);
void sw_net_warp_request(void);
unsigned long long sw_camera_obj(void);   /* src/sw_hooks.c: the field camera (position +0x40), 0 before the field */

/* live sound volume (src/sw_ipc.c, waveOut): 0..100 */
int  sw_audio_volume(void);
void sw_audio_set_volume(int percent);

#ifdef __cplusplus
}
#endif

#endif /* SW_MENU_H */
