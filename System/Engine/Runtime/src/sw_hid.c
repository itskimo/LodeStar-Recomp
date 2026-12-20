/* sw_hid.c - nn::hid controller functions answered on the host.
 *
 * The game's imports of nn::hid::GetNpadState / GetNpadStyleSet / ... are
 * bound to these functions at relocation (sw_hid_override), the way
 * totk-pc-recomp's runtime/ov_input.c (MIT) does it, instead of emulating the
 * HID shared memory.  One controller is connected: a full-key controller as
 * player 1 (id 0), fed by an XInput gamepad (sw_input.c) merged with the
 * keyboard while the game window has the focus.  State layout follows libnx
 * (HidNpadCommonState, 40 bytes).
 *
 * Keyboard (Switch buttons), one hand on W A S D and the other on the mouse:
 *   A = E / Enter (talk)   B = C / Left Ctrl / Backspace (crouch, back)   X = F (item / Pokemon)   Y = Space (dodge)
 *   L = Q    R = R    ZL = right mouse (focus)   ZR = left mouse (throw)   + = G (ride)   - = Tab (map)
 *   L3 = Left Shift   R3 = middle mouse   d-pad = 1 2 3 4 / arrow keys (menu = d-pad up, also Esc)   move = W A S D   camera = mouse / numpad
 * SW_INPUT=none reports nothing pressed.
 */
#include "sw_rt.h"
#include "sw_menu.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
#if defined(_WIN32)
#include <windows.h>
#endif


/* libnx HidNpadButton bits */
enum {
    NB_A = 1u << 0, NB_B = 1u << 1, NB_X = 1u << 2, NB_Y = 1u << 3,
    NB_STICKL = 1u << 4, NB_STICKR = 1u << 5, NB_L = 1u << 6, NB_R = 1u << 7,
    NB_ZL = 1u << 8, NB_ZR = 1u << 9, NB_PLUS = 1u << 10, NB_MINUS = 1u << 11,
    NB_LEFT = 1u << 12, NB_UP = 1u << 13, NB_RIGHT = 1u << 14, NB_DOWN = 1u << 15,
    NB_SL_LEFT = 1u << 16, NB_SL_UP = 1u << 17, NB_SL_RIGHT = 1u << 18, NB_SL_DOWN = 1u << 19,
    NB_SR_LEFT = 1u << 20, NB_SR_UP = 1u << 21, NB_SR_RIGHT = 1u << 22, NB_SR_DOWN = 1u << 23,
};
enum { STYLE_FULL_KEY = 1, ATTR_CONNECTED = 1, STICK_MAX = 32767, STICK_DIR = 16384 };
volatile float sw_force_rx;   /* debug: right stick x forced by SW_FIND_RATE (sw_hooks.c), 0 = off */

typedef struct { int64_t sampling; u64 buttons; int32_t lx, ly, rx, ry; u32 attributes, pad; } NpadState;

static int64_t g_sample;
static int g_disabled = -1;

#if defined(_WIN32)
static int window_focused(void)
{
    HWND fg = GetForegroundWindow();
    DWORD pid = 0;
    /* the game's console window counts as this process too (Windows names the attached program as its owner): a
     * terminal in front is not the game, or the mouse camera locks the cursor inside it */
    if (!fg || fg == GetConsoleWindow()) return 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId();
}
static int key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

/* Keyboard bindings: action -> up to 4 Windows virtual-key codes.  Defaults
 * below; SW_KEYMAP=<file> overrides them with lines `NAME=vk,vk,...`
 * (decimal codes, `NAME=` alone unbinds).  The launcher's Controls window
 * writes that file.  Names must match launcher/controls.py. */
enum { K_A, K_B, K_X, K_Y, K_L, K_R, K_ZL, K_ZR, K_PLUS, K_MINUS, K_L3, K_R3,
       K_UP, K_DOWN, K_LEFT, K_RIGHT, K_LS_LEFT, K_LS_RIGHT, K_LS_UP, K_LS_DOWN,
       K_RS_LEFT, K_RS_RIGHT, K_RS_UP, K_RS_DOWN, K_COUNT };
static const char *const k_names[K_COUNT] = {
    "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "PLUS", "MINUS", "LSTICK", "RSTICK",
    "DPAD_UP", "DPAD_DOWN", "DPAD_LEFT", "DPAD_RIGHT", "LS_LEFT", "LS_RIGHT", "LS_UP", "LS_DOWN",
    "RS_LEFT", "RS_RIGHT", "RS_UP", "RS_DOWN"};
/* the default keys (launcher/controls.py DEFAULTS); the keymap loader and the menu's reset use them too */
/* one hand on W A S D, the other on the mouse; the actions are what the game's own tips say each button does:
 * A talk = E, B crouch / back = C / Left Ctrl, X item / Pokemon = F, Y dodge = Space, L / R = Q / R,
 * ZL focus = right mouse, ZR throw = left mouse, + ride = G, - map = Tab, L3 = Left Shift, R3 = middle mouse,
 * d-pad (up menu, down Pokedex) = 1 2 3 4, menu also Esc */
#define K_DEFAULT_MAP { \
    {'E', VK_RETURN}, {'C', VK_LCONTROL, VK_BACK}, {'F'}, {VK_SPACE}, {'Q'}, {'R'}, {VK_RBUTTON}, {VK_LBUTTON}, \
    {'G'}, {VK_TAB}, {VK_LSHIFT}, {VK_MBUTTON}, \
    {'1', VK_UP, VK_ESCAPE}, {'2', VK_DOWN}, {'3', VK_LEFT}, {'4', VK_RIGHT}, {'A'}, {'D'}, {'W'}, {'S'}, \
    {VK_NUMPAD4}, {VK_NUMPAD6}, {VK_NUMPAD8}, {VK_NUMPAD5, VK_NUMPAD2}}
static int k_map[K_COUNT][4] = K_DEFAULT_MAP;

/* Mouse settings in the same file (MOUSE_CAMERA=0|1, MOUSE_SENS=0.1..10, MOUSE_INVERT_Y=0|1) override the
 * SW_MOUSE_* variables, so a change made in the game menu applies at once. */
static int g_mouse_on = -1, g_mouse_inv;
static double g_mouse_sens = 1.0;
static int g_mouse_file_on = -1, g_mouse_file_inv = -1;
static double g_mouse_file_sens;

/* The file is read at start and again whenever it changes (checked twice a second): the game menu's Controls page
 * (ui/sw_overlay.cpp) rewrites it. */
static void keymap_load(void)
{
    static ULONGLONG next_check;
    static FILETIME seen;
    static int have_seen;
    static const int k_default[K_COUNT][4] = K_DEFAULT_MAP;
    ULONGLONG t = GetTickCount64();
    if (t < next_check) return;
    next_check = t + 500;
    const char *path = getenv("SW_KEYMAP");
    if (!path || !*path) { next_check = ~0ull; return; }
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fa)) {
        if (!have_seen) { fprintf(stderr, "[hid] SW_KEYMAP: cannot open %s, default keys\n", path); have_seen = 1; }
        return;
    }
    if (have_seen && !CompareFileTime(&fa.ftLastWriteTime, &seen)) return;
    int reload = have_seen;
    FILE *f = fopen(path, "r");
    if (!f) return;                       /* being written: next check */
    seen = fa.ftLastWriteTime;
    have_seen = 1;
    int map[K_COUNT][4];
    memcpy(map, k_default, sizeof map);
    int m_on = -1, m_inv = -1;
    double m_sens = 0;
    char line[256];
    int n = 0;
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        if (!strcmp(line, "MOUSE_CAMERA")) { m_on = atoi(eq + 1) != 0; continue; }
        if (!strcmp(line, "MOUSE_INVERT_Y")) { m_inv = atoi(eq + 1) != 0; continue; }
        if (!strcmp(line, "MOUSE_SENS")) { m_sens = atof(eq + 1); continue; }
        for (int a = 0; a < K_COUNT; a++) {
            if (strcmp(line, k_names[a])) continue;
            memset(map[a], 0, sizeof map[a]);
            char *p = eq + 1;
            for (int i = 0; i < 4 && *p;) {
                char *end;
                long v = strtol(p, &end, 10);
                if (end == p) break;
                if (v > 0 && v < 256) map[a][i++] = (int)v;
                p = *end == ',' ? end + 1 : end;
            }
            n++;
        }
    }
    fclose(f);
    memcpy(k_map, map, sizeof k_map);     /* read on this (the polling) thread only */
    g_mouse_file_on = m_on;
    g_mouse_file_inv = m_inv;
    g_mouse_file_sens = m_sens >= 0.1 && m_sens <= 10 ? m_sens : 0;
    fprintf(stderr, "[hid] key bindings %sfrom %s (%d actions)\n", reload ? "reloaded " : "", path, n);
}

static int down(int action)
{
    for (int i = 0; i < 4; i++)
        if (k_map[action][i] && key(k_map[action][i])) return 1;
    return 0;
}

/* Mouse camera (SW_MOUSE_CAMERA=1, set by the launcher's Keyboard / Mouse tab):
 * while the game window has the focus the cursor is hidden and held in the
 * middle of the window.  The mouse turns the field camera directly
 * (sw_mouse_take, called by the camera update in sw_hooks.c): an angle per
 * mouse count, read as raw input (WM_INPUT, gfx_window_win.c), so there is no
 * top speed and no Windows pointer acceleration - twice the movement is twice
 * the turn.  Where the field camera does not run (battles, menus) the
 * movement drives the right stick as before.  SW_MOUSE_SENS (0.1..10,
 * default 1) scales it, SW_MOUSE_INVERT_Y=1 flips up/down.  F2 frees /
 * captures the cursor again.  Mouse buttons are bound like keys
 * (VK_LBUTTON=1, VK_RBUTTON=2, VK_MBUTTON=4, X1=5, X2=6) in SW_KEYMAP. */
static int g_mouse_captured = 1, g_mouse_active;
static double g_mouse_vx, g_mouse_vy;
static HCURSOR g_mouse_blank, g_mouse_old;
static HWND g_mouse_wnd;
static LARGE_INTEGER g_mouse_t, g_mouse_fq;
/* mouse counts not yet used: raw input adds (window thread), the camera / the stick take (exchange to 0) */
static volatile LONG g_mraw_x, g_mraw_y;
static volatile LONG g_mraw_seen;            /* raw input works on this PC: the cursor delta is not used */
static volatile LONG g_mouse_live;           /* captured: the camera may take movement */
static volatile long long g_cam_took;        /* QPC time the field camera last asked for movement */
static void mouse_env_init(void);

/* gfx_window_win.c: raw mouse motion of the game window (a pointer, so the window code links without this file) */
extern void (*gfx_raw_mouse_cb)(long dx, long dy);
/* where the last input came from: 1 keyboard / mouse, 0 a controller, -1 nothing yet (the game's button icons,
 * sw_btnicons.c) */
static volatile LONG g_kb_last = -1;
int sw_hid_keyboard_last(void) { return g_kb_last != 0; }
static void raw_mouse(long dx, long dy)
{
    InterlockedExchange(&g_mraw_seen, 1);
    if (!g_mouse_live) return;
    if (labs(dx) + labs(dy) > 8) g_kb_last = 1;                  /* a real move, not a nudged desk */
    InterlockedExchangeAdd(&g_mraw_x, dx);
    InterlockedExchangeAdd(&g_mraw_y, dy);
}

static int field_camera_live(void)
{
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (!g_mouse_fq.QuadPart) QueryPerformanceFrequency(&g_mouse_fq);
    return g_cam_took && now.QuadPart - g_cam_took < g_mouse_fq.QuadPart / 8;   /* asked within 125 ms */
}

/* The field camera's mouse turn of this frame in radians (yaw right +, pitch up +), sensitivity applied; 0 when the
 * mouse camera is off or the cursor is free.  Called once a frame by the camera update (sw_hooks.c). */
int sw_mouse_take(double *yaw, double *pitch)
{
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    g_cam_took = now.QuadPart;
    LONG dx = InterlockedExchange(&g_mraw_x, 0), dy = InterlockedExchange(&g_mraw_y, 0);
    *yaw = *pitch = 0;
    {   /* SW_AUTO_MOUSE=start,stop,x,y (test runs): x / y mouse counts per second between the times, in seconds
         * after the field camera first asked (in the world) */
        static int init; static double am[4] = {-1, -1, 0, 0}, carry_x, carry_y;
        static LARGE_INTEGER f0, last;
        if (!init) {
            init = 1;
            const char *e = getenv("SW_AUTO_MOUSE");
            if (e) sscanf(e, "%lf,%lf,%lf,%lf", &am[0], &am[1], &am[2], &am[3]);
            if (!g_mouse_fq.QuadPart) QueryPerformanceFrequency(&g_mouse_fq);
            f0 = last = now;
        }
        if (am[0] >= 0) {
            double t = (double)(now.QuadPart - f0.QuadPart) / g_mouse_fq.QuadPart;
            double step = (double)(now.QuadPart - last.QuadPart) / g_mouse_fq.QuadPart;
            if (t >= am[0] && t <= am[1]) {
                carry_x += am[2] * step; carry_y += am[3] * step;
                dx += (LONG)carry_x; dy += (LONG)carry_y;
                carry_x -= (LONG)carry_x; carry_y -= (LONG)carry_y;
                mouse_env_init();
                if (g_mouse_file_sens > 0) g_mouse_sens = g_mouse_file_sens;
                g_mouse_live = 1;
            }
        }
        last = now;
    }
    if (!g_mouse_live || (!dx && !dy)) return 0;
    const double rad_per_count = 0.0022;     /* sens 1: 800 dpi = 100 degrees per inch, 1600 dpi = 200 */
    *yaw = dx * rad_per_count * g_mouse_sens;
    *pitch = -dy * rad_per_count * g_mouse_sens;
    if (g_mouse_inv) *pitch = -*pitch;
    return 1;
}

static void mouse_release(void)
{
    g_mouse_live = 0;
    InterlockedExchange(&g_mraw_x, 0);
    InterlockedExchange(&g_mraw_y, 0);
    if (!g_mouse_active) return;
    g_mouse_active = 0;
    ClipCursor(NULL);
    if (g_mouse_wnd && g_mouse_old) SetClassLongPtrA(g_mouse_wnd, GCLP_HCURSOR, (LONG_PTR)g_mouse_old);
    g_mouse_vx = g_mouse_vy = 0;
}

static void mouse_env_init(void);

static void mouse_look(NpadState *s, int focused)
{
    mouse_env_init();
    if (!gfx_raw_mouse_cb) gfx_raw_mouse_cb = raw_mouse;
    if (!g_mouse_fq.QuadPart) QueryPerformanceFrequency(&g_mouse_fq);
    /* the key map file's MOUSE_* lines (the Controls window) win over the start-up variables */
    if (g_mouse_file_on >= 0) g_mouse_on = g_mouse_file_on;
    if (g_mouse_file_inv >= 0) g_mouse_inv = g_mouse_file_inv;
    if (g_mouse_file_sens > 0) g_mouse_sens = g_mouse_file_sens;
    if (!g_mouse_on) { mouse_release(); return; }
    if (!g_mouse_blank) {
        BYTE andm[128], xorm[128];
        memset(andm, 0xFF, sizeof andm); memset(xorm, 0, sizeof xorm);
        g_mouse_blank = CreateCursor(GetModuleHandleA(NULL), 0, 0, 32, 32, andm, xorm);
    }
    if (!focused) { mouse_release(); return; }
    {   /* F2: free / capture the cursor */
        static int prev;
        int f2 = key(VK_F2);
        if (f2 && !prev) { g_mouse_captured = !g_mouse_captured; if (!g_mouse_captured) mouse_release(); }
        prev = f2;
    }
    if (!g_mouse_captured) return;
    if (!window_focused()) { mouse_release(); return; }   /* the window in front now, not the one polled earlier */
    HWND w = GetForegroundWindow();
    RECT rc;
    if (!w || !GetClientRect(w, &rc) || rc.right <= 0 || rc.bottom <= 0) return;
    POINT ctr = {rc.right / 2, rc.bottom / 2}, tl = {0, 0}, br = {rc.right, rc.bottom};
    ClientToScreen(w, &ctr); ClientToScreen(w, &tl); ClientToScreen(w, &br);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    if (!g_mouse_active || w != g_mouse_wnd) {
        /* (re)capture: hide the cursor, keep it inside the window, no jump */
        if (g_mouse_active) mouse_release();
        g_mouse_wnd = w;
        g_mouse_old = (HCURSOR)GetClassLongPtrA(w, GCLP_HCURSOR);
        if (g_mouse_blank) { SetClassLongPtrA(w, GCLP_HCURSOR, (LONG_PTR)g_mouse_blank); SetCursor(g_mouse_blank); }
        RECT clip = {tl.x, tl.y, br.x, br.y};
        ClipCursor(&clip);
        SetCursorPos(ctr.x, ctr.y);
        g_mouse_active = 1;
        g_mouse_t = now;
        return;
    }
    POINT p;
    if (!GetCursorPos(&p)) return;
    double dt = (double)(now.QuadPart - g_mouse_t.QuadPart) / (double)g_mouse_fq.QuadPart;
    g_mouse_t = now;
    int dx = p.x - ctr.x, dy = p.y - ctr.y;
    if (dx || dy) SetCursorPos(ctr.x, ctr.y);
    if (!g_mouse_live) {                       /* first poll after a capture: start from nothing */
        InterlockedExchange(&g_mraw_x, 0);
        InterlockedExchange(&g_mraw_y, 0);
        g_mouse_live = 1;
        return;
    }
    if (!g_mraw_seen && (dx || dy)) {          /* no raw input on this PC: the cursor's movement instead */
        InterlockedExchangeAdd(&g_mraw_x, dx);
        InterlockedExchangeAdd(&g_mraw_y, dy);
    }
    if (field_camera_live()) { g_mouse_vx = g_mouse_vy = 0; return; }   /* the camera takes the movement itself */
    /* no field camera (battle, menus): the movement drives the right stick, as before.
     * counts per second -> stick: 1200 per second is a full deflection at sens 1; light smoothing so polls
     * between mouse reports do not flicker to 0 */
    LONG mx_c = InterlockedExchange(&g_mraw_x, 0), my_c = InterlockedExchange(&g_mraw_y, 0);
    if (dt < 0.002) dt = 0.002;
    if (dt > 0.1) dt = 0.1;
    double tx = mx_c / dt / 1200.0 * g_mouse_sens, ty = -my_c / dt / 1200.0 * g_mouse_sens;
    if (g_mouse_inv) ty = -ty;
    g_mouse_vx = g_mouse_vx * 0.35 + tx * 0.65;
    g_mouse_vy = g_mouse_vy * 0.35 + ty * 0.65;
    double vx = g_mouse_vx > 1 ? 1 : g_mouse_vx < -1 ? -1 : g_mouse_vx;
    double vy = g_mouse_vy > 1 ? 1 : g_mouse_vy < -1 ? -1 : g_mouse_vy;
    int32_t mx = (int32_t)(vx * STICK_MAX), my = (int32_t)(vy * STICK_MAX);
    if (abs(mx) > abs(s->rx)) s->rx = mx;
    if (abs(my) > abs(s->ry)) s->ry = my;
}

/* ---- the game menu's Keyboard and mouse page (sw_menu.h, ui/sw_overlay.cpp) */
static const char *const k_labels[K_COUNT] = {   /* launcher/controls.py ACTIONS (in k_names order) */
    "A  (talk / interact / confirm)", "B  (crouch / back)", "X  (item / Pok\xc3\xa9mon)", "Y  (dodge)", "L", "R",
    "ZL  (focus / aim)", "ZR  (throw)", "+  (ride)", "-  (map)", "Left stick click", "Right stick click",
    "D-pad up  (menu)", "D-pad down  (Pok\xc3\xa9" "dex)", "D-pad left", "D-pad right", "Move left", "Move right", "Move up", "Move down",
    "Camera left", "Camera right", "Camera up", "Camera down"};
/* the order the launcher lists them in (Move / Camera up, down, left, right) */
static const int k_order[K_COUNT] = {K_A, K_B, K_X, K_Y, K_L, K_R, K_ZL, K_ZR, K_PLUS, K_MINUS, K_L3, K_R3,
                                     K_UP, K_DOWN, K_LEFT, K_RIGHT, K_LS_UP, K_LS_DOWN, K_LS_LEFT, K_LS_RIGHT,
                                     K_RS_UP, K_RS_DOWN, K_RS_LEFT, K_RS_RIGHT};
static const int k_defaults[K_COUNT][4] = K_DEFAULT_MAP;

int sw_keys_count(void) { return K_COUNT; }
const char *sw_keys_label(int i) { return i >= 0 && i < K_COUNT ? k_labels[k_order[i]] : "?"; }
int sw_keys_get(int i, int out[4])
{
    int n = 0;
    if (i < 0 || i >= K_COUNT) return 0;
    for (int k = 0; k < 4; k++) if (k_map[k_order[i]][k]) out[n++] = k_map[k_order[i]][k];
    return n;
}
void sw_keys_set(int i, const int keys[4])
{
    if (i < 0 || i >= K_COUNT) return;
    int row[4] = {0}, n = 0;
    for (int k = 0; k < 4; k++)
        if (keys[k] > 0 && keys[k] < 256) {
            int dup = 0;
            for (int j = 0; j < n; j++) dup |= row[j] == keys[k];
            if (!dup) row[n++] = keys[k];
        }
    memcpy(k_map[k_order[i]], row, sizeof row);
}
void sw_keys_reset_all(void) { memcpy(k_map, k_defaults, sizeof k_map); }

const char *sw_key_name(int vk)   /* launcher/controls.py key_name */
{
    static char b[8][24];
    static int slot;
    static const struct { int vk; const char *n; } names[] = {
        {VK_RETURN, "Enter"}, {VK_SPACE, "Space"}, {VK_BACK, "Backspace"}, {VK_TAB, "Tab"}, {VK_SHIFT, "Shift"},
        {VK_LSHIFT, "Left Shift"}, {0xA1, "Right Shift"}, {17, "Ctrl"}, {0xA2, "Left Ctrl"}, {0xA3, "Right Ctrl"},
        {18, "Alt"}, {0xA4, "Left Alt"}, {0xA5, "Right Alt"}, {20, "Caps Lock"}, {27, "Esc"}, {VK_LEFT, "Left"},
        {VK_UP, "Up"}, {VK_RIGHT, "Right"}, {VK_DOWN, "Down"}, {33, "Page Up"}, {34, "Page Down"}, {35, "End"},
        {36, "Home"}, {45, "Insert"}, {46, "Delete"}, {0xBA, ";"}, {0xBB, "="}, {0xBC, ","}, {0xBD, "-"},
        {0xBE, "."}, {0xBF, "/"}, {0xC0, "`"}, {0xDB, "["}, {0xDC, "\\"}, {0xDD, "]"}, {0xDE, "'"},
        {0x6A, "Num *"}, {0x6B, "Num +"}, {0x6D, "Num -"}, {0x6E, "Num ."}, {0x6F, "Num /"},
        {VK_LBUTTON, "Left mouse"}, {VK_RBUTTON, "Right mouse"}, {VK_MBUTTON, "Middle mouse"},
        {VK_XBUTTON1, "Mouse 4"}, {VK_XBUTTON2, "Mouse 5"}};
    for (size_t i = 0; i < sizeof names / sizeof *names; i++) if (names[i].vk == vk) return names[i].n;
    char *o = b[slot++ & 7];
    if ((vk >= '0' && vk <= '9') || (vk >= 'A' && vk <= 'Z')) snprintf(o, 24, "%c", vk);
    else if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) snprintf(o, 24, "Num %d", vk - VK_NUMPAD0);
    else if (vk >= VK_F1 && vk <= VK_F24) snprintf(o, 24, "F%d", vk - VK_F1 + 1);
    else snprintf(o, 24, "Key %d", vk);
    return o;
}

static void mouse_env_init(void)
{
    if (g_mouse_on >= 0) return;
    const char *e = getenv("SW_MOUSE_CAMERA");
    g_mouse_on = e && *e == '1';
    e = getenv("SW_MOUSE_SENS");
    if (e && atof(e) > 0) g_mouse_sens = atof(e);
    e = getenv("SW_MOUSE_INVERT_Y");
    g_mouse_inv = e && *e == '1';
}
void sw_mouse_get(int *camera, double *sens, int *invert_y)
{
    mouse_env_init();
    *camera = g_mouse_file_on >= 0 ? g_mouse_file_on : g_mouse_on;
    *sens = g_mouse_file_sens > 0 ? g_mouse_file_sens : g_mouse_sens;
    *invert_y = g_mouse_file_inv >= 0 ? g_mouse_file_inv : g_mouse_inv;
}
void sw_mouse_set(int camera, double sens, int invert_y)
{
    mouse_env_init();
    g_mouse_file_on = camera != 0;
    g_mouse_file_sens = sens < 0.1 ? 0.1 : sens > 10 ? 10 : sens;
    g_mouse_file_inv = invert_y != 0;
}

/* writes a file whole or not at all (a reader never sees half of it) */
static int write_atomic(const char *path, const char *text)
{
    char tmp[1100];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return 0;
    size_t n = strlen(text);
    int ok = fwrite(text, 1, n, f) == n;
    ok &= fclose(f) == 0;
    if (!ok || !MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) { DeleteFileA(tmp); return 0; }
    return 1;
}
void sw_keys_save(void)
{
    static char txt[8192], js[8192];
    int cam, inv;
    double sens;
    sw_mouse_get(&cam, &sens, &inv);
    size_t t = 0, j = 0;
    t += (size_t)snprintf(txt + t, sizeof txt - t, "# written by the launcher (Controls); NAME=Windows virtual-key codes\n");
    j += (size_t)snprintf(js + j, sizeof js - j, "{");
    for (int i = 0; i < K_COUNT; i++) {
        int a = k_order[i];
        t += (size_t)snprintf(txt + t, sizeof txt - t, "%s=", k_names[a]);
        j += (size_t)snprintf(js + j, sizeof js - j, "%s\n \"%s\": [", i ? "," : "", k_names[a]);
        int n = 0;
        for (int k = 0; k < 4; k++) {
            if (!k_map[a][k]) continue;
            t += (size_t)snprintf(txt + t, sizeof txt - t, "%s%d", n ? "," : "", k_map[a][k]);
            j += (size_t)snprintf(js + j, sizeof js - j, "%s\n  %d", n ? "," : "", k_map[a][k]);
            n++;
        }
        t += (size_t)snprintf(txt + t, sizeof txt - t, "\n");
        j += (size_t)snprintf(js + j, sizeof js - j, n ? "\n ]" : "]");
    }
    snprintf(js + j, sizeof js - j, "\n}");
    snprintf(txt + t, sizeof txt - t, "MOUSE_CAMERA=%d\nMOUSE_SENS=%.2f\nMOUSE_INVERT_Y=%d\n", cam, sens, inv);
    char p[1024];
    const char *km = getenv("SW_KEYMAP");
    if (km && *km && !write_atomic(km, txt)) fprintf(stderr, "[hid] cannot write %s\n", km);
    sw_settings_path("controls.json", p, sizeof p);
    if (!write_atomic(p, js)) fprintf(stderr, "[hid] cannot write %s\n", p);
    char m[256];
    snprintf(m, sizeof m, "{\n \"camera\": %s,\n \"sens\": %.2f,\n \"invert_y\": %s\n}", cam ? "true" : "false", sens,
             inv ? "true" : "false");
    sw_settings_path("mouse.json", p, sizeof p);
    if (!write_atomic(p, m)) fprintf(stderr, "[hid] cannot write %s\n", p);
    fprintf(stderr, "[hid] key bindings saved (game menu)\n");
}
#endif

static void stick_dirs(u64 *b, int32_t x, int32_t y, u64 left, u64 up, u64 right, u64 down)
{
    if (x < -STICK_DIR) *b |= left;
    if (x > STICK_DIR) *b |= right;
    if (y > STICK_DIR) *b |= up;
    if (y < -STICK_DIR) *b |= down;
}

volatile uint64_t sw_hid_buttons_held;
static void announce(void);
/* ---- benchmark routes: record real play once, replay it in every test (2026-11-16) -----------------------------
 * F9 in the game window starts a recording: build_work/out/routes/route_<date>_<time>/ gets a copy of the save files
 * (save in the game first: that is the route's start) and input.txt, one line per input change "t_ms buttons lx ly rx
 * ry" (the merged controller + keyboard + mouse state, before the stick-direction bits).  F9 again stops it.
 * SW_INPUT_REPLAY=<route folder or input.txt> replays it: from SW_INPUT_REPLAY_AT seconds after start-up (default 60:
 * the bench gets into the world with A presses first) the input is the recording's, by time; afterwards neutral. */
typedef struct { u32 t; u64 b; int32_t lx, ly, rx, ry; } RouteEv;
static FILE *g_rec;
static LARGE_INTEGER g_rec_t0, g_route_fq;
static RouteEv g_rec_last;
static RouteEv *g_rep;
static size_t g_nrep, g_rep_i;
static int g_rep_state = -1;                  /* -1 not loaded, 0 off, 1 waiting, 2 playing, 3 done */
static double g_rep_at = 1.5;               /* seconds after the first field-camera frame */
static LARGE_INTEGER g_rep_t0;

static void route_copy(const char *from_dir, const char *to_dir, const char *name)
{
    char a[MAX_PATH], b[MAX_PATH];
    snprintf(a, sizeof a, "%s\\%s", from_dir, name);
    snprintf(b, sizeof b, "%s\\%s", to_dir, name);
    CopyFileA(a, b, FALSE);
}

static void route_load(void)
{
    const char *e = getenv("SW_INPUT_REPLAY");
    g_rep_state = 0;
    if (!e || !*e) return;
    const char *at = getenv("SW_INPUT_REPLAY_AT");
    if (at && atof(at) >= 0) g_rep_at = atof(at);
    char path[MAX_PATH];
    DWORD attr = GetFileAttributesA(e);
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) snprintf(path, sizeof path, "%s\\input.txt", e);
    else snprintf(path, sizeof path, "%s", e);
    FILE *f = fopen(path, "r");
    if (!f) { sw_report("[route] SW_INPUT_REPLAY: cannot open %s\n", path); return; }
    size_t cap = 0;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        RouteEv ev; unsigned long long bb;
        if (line[0] == '#' || sscanf(line, "%u %llx %d %d %d %d", &ev.t, &bb, &ev.lx, &ev.ly, &ev.rx, &ev.ry) != 6) continue;
        ev.b = bb;
        if (g_nrep == cap) { cap = cap ? cap * 2 : 4096; g_rep = (RouteEv *)realloc(g_rep, cap * sizeof *g_rep); }
        g_rep[g_nrep++] = ev;
    }
    fclose(f);
    QueryPerformanceFrequency(&g_route_fq);
    QueryPerformanceCounter(&g_rep_t0);
    g_rep_state = g_nrep ? 1 : 0;
    sw_report("[route] replaying %s: %zu input changes, %.1f s, from %.0f s after start-up\n", path, g_nrep,
              g_nrep ? g_rep[g_nrep - 1].t / 1000.0 : 0.0, g_rep_at);
}

void sw_route_io(NpadState *s, u64 *b, int focused, int scripted)
{
    if (g_rep_state < 0) route_load();
    if (!g_route_fq.QuadPart) QueryPerformanceFrequency(&g_route_fq);
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    {   /* SW_INPUT_LIVE=<file> (test tools that watch the screen, e.g. press A once a battle starts): the file holds
         * "buttons(hex) lx ly rx ry ms"; that input replaces every other one (a route too) for ms milliseconds from
         * when it is read, and the file is removed.  Read every 4th poll. */
        static const char *live = (const char *)1;
        static LARGE_INTEGER until;
        static u64 lb;
        static int llx, lly, lrx, lry;
        static unsigned polls;
        if (live == (const char *)1) live = getenv("SW_INPUT_LIVE");
        if (live && *live) {
            if ((++polls & 3) == 0) {
                FILE *f = fopen(live, "rb");
                if (f) {
                    unsigned long long bb;
                    int x, y, z, w;
                    unsigned ms;
                    if (fscanf(f, "%llx %d %d %d %d %u", &bb, &x, &y, &z, &w, &ms) == 6) {
                        lb = bb, llx = x, lly = y, lrx = z, lry = w;
                        until.QuadPart = now.QuadPart + (LONGLONG)ms * g_route_fq.QuadPart / 1000;
                    }
                    fclose(f);
                    remove(live);
                }
            }
            if (now.QuadPart < until.QuadPart) {
                *b = lb; s->lx = llx; s->ly = lly; s->rx = lrx; s->ry = lry;
                return;
            }
        }
    }
    if (g_rep_state == 1 || g_rep_state == 2) {   /* replay: the recording replaces every other input */
        /* start: SW_INPUT_REPLAY_AT seconds (default 1.5) after the first field-camera frame (sw_hooks.c: the save is
         * loaded and the player stands in the world), so every run starts at the same moment however long the load
         * took; without that signal 150 s after start-up */
        extern volatile long long sw_field_since;
        if (g_rep_state == 1) {
            double up = (double)(now.QuadPart - g_rep_t0.QuadPart) / (double)g_route_fq.QuadPart;
            double since = sw_field_since ? (double)(now.QuadPart - sw_field_since) / (double)g_route_fq.QuadPart : -1;
            if (!(since >= g_rep_at || up >= 150)) return;
            g_rep_t0 = now;
            g_rep_state = 2;
            sw_report("[route] replay started (%s)\n", since >= 0 ? "in the world" : "no field signal: 150 s");
            {   /* SW_PROFILE_ROUTE=<s> (with SW_PROFILE=all): profile only the first s seconds of the replay */
                const char *pr = getenv("SW_PROFILE_ROUTE");
                if (pr && atof(pr) > 0) { extern void sw_prof_window_now(double); sw_prof_window_now(atof(pr)); }
            }
        }
        double t = (double)(now.QuadPart - g_rep_t0.QuadPart) / (double)g_route_fq.QuadPart;
        u32 ms = (u32)(t * 1000.0);
        while (g_rep_i + 1 < g_nrep && g_rep[g_rep_i + 1].t <= ms) g_rep_i++;
        if (g_rep_i + 1 >= g_nrep && ms > g_rep[g_nrep - 1].t + 500) {
            g_rep_state = 3;
            sw_report("[route] replay finished\n");
            { extern void sw_pgo_write(void); sw_pgo_write(); }   /* PGO-instrumented build: write the profile now */
            {   /* SW_INPUT_REPLAY_EXIT=1 (bench.py ROUTE=): the test ends with the route - close the game cleanly */
                const char *x = getenv("SW_INPUT_REPLAY_EXIT");
                if (x && *x == '1') { extern void gfx_window_request_close(void); gfx_window_request_close(); }
            }
            *b = 0; s->lx = s->ly = s->rx = s->ry = 0;
            return;
        }
        const RouteEv *ev = &g_rep[g_rep_i];
        *b = ev->b; s->lx = ev->lx; s->ly = ev->ly; s->rx = ev->rx; s->ry = ev->ry;
        return;
    }
    if (g_rep_state == 3) { *b = 0; s->lx = s->ly = s->rx = s->ry = 0; return; }
    if (scripted) return;
    {   /* F9 (game window focused): start / stop a recording */
        static int prev;
        int f9 = focused && (GetAsyncKeyState(VK_F9) & 0x8001) != 0;   /* 0x0001: a tap between two polls counts too */
        if (f9 && !prev) {
            if (g_rec) {
                double dur = (double)(now.QuadPart - g_rec_t0.QuadPart) / (double)g_route_fq.QuadPart;
                fprintf(g_rec, "%u %llx 0 0 0 0\n", (u32)(dur * 1000.0), 0ull);
                fclose(g_rec);
                g_rec = NULL;
                sw_report("[route] recording stopped after %.1f s\n", dur);
            } else {
                SYSTEMTIME st;
                GetLocalTime(&st);
                char dir[MAX_PATH];
                CreateDirectoryA("routes", NULL);
                snprintf(dir, sizeof dir, "routes\\route_%04u%02u%02u_%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour,
                         st.wMinute, st.wSecond);
                CreateDirectoryA(dir, NULL);
                char sdir[MAX_PATH];
                snprintf(sdir, sizeof sdir, "%s\\save", dir);
                CreateDirectoryA(sdir, NULL);
                const char *sd = getenv("SW_SAVE_DIR");
                const char *from = sd && *sd ? sd : "save";
                route_copy(from, sdir, "main"); route_copy(from, sdir, "main2"); route_copy(from, sdir, "backup");
                char path[MAX_PATH];
                snprintf(path, sizeof path, "%s\\input.txt", dir);
                g_rec = fopen(path, "w");
                if (g_rec) {
                    fprintf(g_rec, "# benchmark route recorded %04u-%02u-%02u %02u:%02u:%02u; t_ms buttons(hex) lx ly rx ry; "
                            "the save it starts from is in save\\\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute,
                            st.wSecond);
                    g_rec_t0 = now;
                    memset(&g_rec_last, 0xff, sizeof g_rec_last);
                    sw_report("[route] recording to %s (F9 stops)\n", dir);
                }
            }
        }
        prev = f9;
    }
    if (g_rec) {
        RouteEv ev = {(u32)((double)(now.QuadPart - g_rec_t0.QuadPart) * 1000.0 / (double)g_route_fq.QuadPart), *b & ~0ull,
                      s->lx, s->ly, s->rx, s->ry};
        if (ev.b != g_rec_last.b || ev.lx != g_rec_last.lx || ev.ly != g_rec_last.ly || ev.rx != g_rec_last.rx ||
            ev.ry != g_rec_last.ry) {
            fprintf(g_rec, "%u %llx %d %d %d %d\n", ev.t, (unsigned long long)ev.b, ev.lx, ev.ly, ev.rx, ev.ry);
            fflush(g_rec);   /* the game may exit without the stop F9: every line is on disk at once */
            g_rec_last = ev;
        }
    }
}

/* Keyboard movement (W A S D): a smooth stick instead of on / off.  The keys give a direction (the last pressed of
 * two opposite keys wins; diagonals as long as straight lines); the keyboard's stick moves toward it - up to full in
 * about 0.15 s, back to rest a little faster, and around through a turn instead of snapping.  A controller's left
 * stick is kept while no movement key is held.  s = NULL: let go at once (focus lost). */
#if defined(_WIN32)
static void kb_move(NpadState *s)
{
    static double vx, vy;
    static LARGE_INTEGER last, fq;
    static int last_x, last_y;               /* the axis key pressed last: -1 / +1 */
    static int was_l, was_r, was_u, was_d;
    if (!s) { vx = vy = 0; last.QuadPart = 0; was_l = was_r = was_u = was_d = 0; return; }
    if (!fq.QuadPart) QueryPerformanceFrequency(&fq);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    double dt = last.QuadPart ? (double)(now.QuadPart - last.QuadPart) / (double)fq.QuadPart : 0;
    last = now;
    if (dt > 0.1) dt = 0.1;
    int l = down(K_LS_LEFT), r = down(K_LS_RIGHT), u = down(K_LS_UP), d = down(K_LS_DOWN);
    if (l && !was_l) last_x = -1;
    if (r && !was_r) last_x = 1;
    if (u && !was_u) last_y = 1;
    if (d && !was_d) last_y = -1;
    was_l = l, was_r = r, was_u = u, was_d = d;
    double tx = l && r ? last_x : r ? 1 : l ? -1 : 0;
    double ty = u && d ? last_y : u ? 1 : d ? -1 : 0;
    if (tx && ty) { tx *= 0.70710678; ty *= 0.70710678; }
    int held = tx != 0 || ty != 0;
    if (!held && vx == 0 && vy == 0) return;  /* idle keyboard: the controller's stick stays */
    /* exponential approach: 0.05 s time constant while a key is held (95 % in 0.15 s), 0.035 s to rest */
    double tau = held ? 0.05 : 0.035;
    double k = dt > 0 ? 1.0 - exp(-dt / tau) : 0;
    vx += (tx - vx) * k;
    vy += (ty - vy) * k;
    if (!held && vx * vx + vy * vy < 0.0004) vx = vy = 0;
    double m = sqrt(vx * vx + vy * vy);
    if (m > 1) { vx /= m; vy /= m; }
    s->lx = (int32_t)(vx * STICK_MAX);
    s->ly = (int32_t)(vy * STICK_MAX);
}
#endif

static void poll(NpadState *s);
/* the software keyboard waits on a guest thread and the game may read no input meanwhile: its wait loop polls, so the
 * overlay keeps getting the controller (sw_menu_filter) */
void sw_hid_menu_poll(void) { NpadState s; poll(&s); }

static void poll(NpadState *s)
{
    announce();
    memset(s, 0, sizeof *s);
    s->sampling = ++g_sample;
    s->attributes = ATTR_CONNECTED;
    if (g_disabled < 0) {
        const char *e = getenv("SW_INPUT");
        g_disabled = e && !strcmp(e, "none");
    }
    if (g_disabled) return;
    u64 b = 0;
    SwPadState p;
    static int scripted = -1;   /* SW_INPUT=script: only SW_AUTO_* input (repeatable test runs) */
    if (scripted < 0) { const char *e = getenv("SW_INPUT"); scripted = e && !strcmp(e, "script"); }
    if (!scripted && sw_input_poll(&p) && p.connected) {
        static const struct { u32 from; u64 to; } map[] = {
            {SW_BTN_A, NB_A}, {SW_BTN_B, NB_B}, {SW_BTN_X, NB_X}, {SW_BTN_Y, NB_Y},
            {SW_BTN_L, NB_L}, {SW_BTN_R, NB_R}, {SW_BTN_ZL, NB_ZL}, {SW_BTN_ZR, NB_ZR},
            {SW_BTN_PLUS, NB_PLUS}, {SW_BTN_MINUS, NB_MINUS}, {SW_BTN_L3, NB_STICKL}, {SW_BTN_R3, NB_STICKR},
            {SW_BTN_UP, NB_UP}, {SW_BTN_DOWN, NB_DOWN}, {SW_BTN_LEFT, NB_LEFT}, {SW_BTN_RIGHT, NB_RIGHT},
        };
        for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
            if (p.buttons & map[i].from) b |= map[i].to;
        s->lx = p.lx; s->ly = p.ly; s->rx = p.rx; s->ry = p.ry;
        if (b || abs(p.lx) > STICK_DIR || abs(p.ly) > STICK_DIR || abs(p.rx) > STICK_DIR || abs(p.ry) > STICK_DIR ||
            g_kb_last < 0)
            g_kb_last = 0;
        static int cap_was;                     /* the pad's Capture button: a screenshot, as on the Switch */
        int cap = (p.buttons & SW_BTN_CAPTURE) != 0;
        if (cap && !cap_was && !sw_menu_overlay_open() && !sw_menu_is_open()) sw_menu_request(SW_MENU_ACT_SCREENSHOT);
        cap_was = cap;
    }
#if defined(_WIN32)
    keymap_load();
    /* the overlay (mods menu / browser) needs the mouse: the mouse camera lets the cursor go while it is open */
    int focused = !scripted && window_focused() && !sw_menu_overlay_open();
    if (focused) {
        static const u64 btn[K_UP + 4] = {NB_A, NB_B, NB_X, NB_Y, NB_L, NB_R, NB_ZL, NB_ZR, NB_PLUS, NB_MINUS,
                                          NB_STICKL, NB_STICKR, NB_UP, NB_DOWN, NB_LEFT, NB_RIGHT};
        int kb = 0;
        for (int a = 0; a < K_COUNT; a++)
            if (down(a)) {
                kb = 1;
                if (a <= K_RIGHT) b |= btn[a];
            }
        if (kb) g_kb_last = 1;
        kb_move(s);
        if (down(K_RS_LEFT)) s->rx = -STICK_MAX;
        if (down(K_RS_RIGHT)) s->rx = STICK_MAX;
        if (down(K_RS_UP)) s->ry = STICK_MAX;
        if (down(K_RS_DOWN)) s->ry = -STICK_MAX;
    } else {
        kb_move(NULL);                           /* no focus: the keyboard's stick lets go at once */
    }
    mouse_look(s, focused && !sw_menu_is_open());   /* the game menu: the camera does not turn behind it */
    {   void sw_route_io(NpadState *s, u64 *b, int focused, int scripted); sw_route_io(s, &b, focused, scripted); }
    {   void sw_btn_icons_tick(void); sw_btn_icons_tick(); }
#endif
#if defined(_WIN32)
    {   /* SW_AUTO_A=start,period[,stop] (seconds since start-up): press A for
         * 150 ms once per period - scripted test runs through dialogue */
        static int init; static double t0, start, period, stop, hold = 0.15;   /* 4th value: hold seconds */
        static LARGE_INTEGER f0, fq;
        if (!init) {
            init = 1;
            const char *e = getenv("SW_AUTO_A");
            QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&f0);
            start = -1; stop = 1e30;
            if (e) { start = 0; period = 2; sscanf(e, "%lf,%lf,%lf,%lf", &start, &period, &stop, &hold); }
            (void)t0;
        }
        extern volatile long long sw_field_since;
        if (start >= 0 && period > 0 && !(g_rep_state > 0 && sw_field_since)) {   /* a route replay: no A once in the world */
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            double t = (double)(now.QuadPart - f0.QuadPart) / (double)fq.QuadPart;
            if (t >= start && t <= stop && (t - start) - period * (double)(long long)((t - start) / period) < hold) b |= NB_A;
        }
    }
    {   /* SW_AUTO_BTN=<button>:start,period,stop,hold (A B X Y L R ZL ZR PLUS MINUS UP DOWN LEFT RIGHT): press that
         * button for hold seconds once per period - scripted tests of other buttons than A */
        static int init, bit; static u64 btn; static double a[4] = {-1, 2, 1e30, 0.15};
        static LARGE_INTEGER f0, fq;
        if (!init) {
            init = 1;
            QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&f0);
            const char *e = getenv("SW_AUTO_BTN");
            static const struct { const char *n; u64 b; } names[] = {{"A", NB_A}, {"B", NB_B}, {"X", NB_X}, {"Y", NB_Y},
                {"L", NB_L}, {"R", NB_R}, {"ZL", NB_ZL}, {"ZR", NB_ZR}, {"PLUS", NB_PLUS}, {"MINUS", NB_MINUS},
                {"UP", NB_UP}, {"DOWN", NB_DOWN}, {"LEFT", NB_LEFT}, {"RIGHT", NB_RIGHT}};
            const char *colon = e ? strchr(e, ':') : NULL;
            if (colon) {
                for (size_t i = 0; i < sizeof names / sizeof names[0]; i++)
                    if ((size_t)(colon - e) == strlen(names[i].n) && !strncmp(e, names[i].n, (size_t)(colon - e))) bit = (int)i + 1;
                sscanf(colon + 1, "%lf,%lf,%lf,%lf", &a[0], &a[1], &a[2], &a[3]);
            }
            btn = bit ? names[bit - 1].b : 0;
        }
        if (btn && a[0] >= 0 && a[1] > 0) {
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            double t = (double)(now.QuadPart - f0.QuadPart) / (double)fq.QuadPart;
            if (t >= a[0] && t <= a[2] && (t - a[0]) - a[1] * (double)(long long)((t - a[0]) / a[1]) < a[3]) b |= btn;
        }
    }
    {   /* SW_AUTO_RS=start,stop[,x,y] / SW_AUTO_LS=...: hold a stick (-1..1, default right) between the times -
         * scripted camera turns / walking for test runs */
        static int init; static double rs[4] = {-1, -1, 1, 0}, ls[4] = {-1, -1, 0, 1};
        static LARGE_INTEGER f0, fq;
        if (!init) {
            init = 1;
            QueryPerformanceFrequency(&fq); QueryPerformanceCounter(&f0);
            const char *e = getenv("SW_AUTO_RS");
            if (e) sscanf(e, "%lf,%lf,%lf,%lf", &rs[0], &rs[1], &rs[2], &rs[3]);
            e = getenv("SW_AUTO_LS");
            if (e) sscanf(e, "%lf,%lf,%lf,%lf", &ls[0], &ls[1], &ls[2], &ls[3]);
        }
        LARGE_INTEGER now; QueryPerformanceCounter(&now);
        double t = (double)(now.QuadPart - f0.QuadPart) / (double)fq.QuadPart;
        if (rs[0] >= 0 && t >= rs[0] && t <= rs[1]) { s->rx = (int32_t)(rs[2] * STICK_MAX); s->ry = (int32_t)(rs[3] * STICK_MAX); }
        if (ls[0] >= 0 && t >= ls[0] && t <= ls[1]) { s->lx = (int32_t)(ls[2] * STICK_MAX); s->ly = (int32_t)(ls[3] * STICK_MAX); }
    }
#endif
    if (sw_force_rx != 0.0f) { s->rx = (int32_t)(sw_force_rx * STICK_MAX); s->ry = 0; }   /* SW_FIND_RATE (sw_hooks.c) */
    stick_dirs(&b, s->lx, s->ly, NB_SL_LEFT, NB_SL_UP, NB_SL_RIGHT, NB_SL_DOWN);
    stick_dirs(&b, s->rx, s->ry, NB_SR_LEFT, NB_SR_UP, NB_SR_RIGHT, NB_SR_DOWN);
    {   /* in-game menu (sw_menu.c): Minus+Plus toggles it; while open the game gets no input */
        int neutral = 0;
        b = sw_menu_filter(b, &neutral);
        if (neutral) s->lx = s->ly = s->rx = s->ry = 0;
    }
    {   /* movement cheats (sw_cheats.c): they read the left stick and the up / down buttons, which the game then
         * does not get (L3 / R3 while flying) */
        u64 sw_cheats_input(u64 b, int *lx, int *ly);
        int lx = s->lx, ly = s->ly;
        b = sw_cheats_input(b, &lx, &ly);
        s->lx = lx; s->ly = ly;
    }
    s->buttons = b;
    sw_hid_buttons_held = b;                     /* cheat VM key conditions (sw_mods.c) */
    {
        static u64 last;
        if (b != last && getenv("SW_INPUT_LOG")) sw_report("[hid] buttons 0x%llx\n", (unsigned long long)b);
        extern int sw_newfn_mode; extern void sw_newfn_apress(void);
        if (sw_newfn_mode && (b & NB_A) && !(last & NB_A)) sw_newfn_apress();   /* SW_NEWFN=1: [afn] lines */
        last = b;
    }
}

static u32 read_id(SwCpu *c, u64 p)
{
    u32 *id = p ? (u32 *)sw_mem_ptr(c, p, 4, 0) : NULL;
    return id ? *id : 0xFFFFFFFFu;
}

/* The sdk keeps its own InitializeNpad / SetSupported... / vibration set-up
 * (they run over the stubbed hid service); only the state readers are ours. */
static void announce(void)
{
    static int done;
    if (done) return;
    done = 1;
    sw_report("[hid] controllers initialised: one full-key controller as player 1 "
              "(gamepad + keyboard: Enter/Space=A Backspace=B WASD=stick arrows=d-pad Tab=+)\n");
}

/* NpadStyleSet GetNpadStyleSet(const NpadIdType &id) */
static void hid_style_set(SwCpu *c)
{
    c->x[0] = read_id(c, c->x[0]) == 0 ? STYLE_FULL_KEY : 0;
}

/* void GetNpadState(NpadXxxState *out, const NpadIdType &id) */
static void hid_get_state(SwCpu *c)
{
    NpadState *out = (NpadState *)sw_mem_ptr(c, c->x[0], sizeof(NpadState), 1);
    u32 id = read_id(c, c->x[1]);
    if (!out) return;
    if (id == 0) {
        poll(out);
    } else {
        memset(out, 0, sizeof *out);
        out->sampling = g_sample;
    }
}

/* FullKey is the only connected style; the other style readers see nothing. */
static void hid_get_state_other(SwCpu *c)
{
    NpadState *out = (NpadState *)sw_mem_ptr(c, c->x[0], sizeof(NpadState), 1);
    if (!out) return;
    memset(out, 0, sizeof *out);
    out->sampling = g_sample;
}

/* int GetNpadStates(NpadXxxState *out, int count, const NpadIdType &id) */
static void hid_get_states(SwCpu *c)
{
    int n = (int)c->x[1];
    u32 id = read_id(c, c->x[2]);
    if (n < 1) { c->x[0] = 0; return; }
    NpadState *out = (NpadState *)sw_mem_ptr(c, c->x[0], sizeof(NpadState), 1);
    if (!out) { c->x[0] = 0; return; }
    if (id == 0) poll(out);
    else { memset(out, 0, sizeof *out); out->sampling = g_sample; }
    c->x[0] = 1;
}

static const struct { const char *name; void (*fn)(SwCpu *); } g_hid[] = {
    {"_ZN2nn3hid15GetNpadStyleSetERKj", hid_style_set},
    {"_ZN2nn3hid12GetNpadStateEPNS0_16NpadFullKeyStateERKj", hid_get_state},
    {"_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyDualStateERKj", hid_get_state_other},
    {"_ZN2nn3hid12GetNpadStateEPNS0_16NpadJoyLeftStateERKj", hid_get_state_other},
    {"_ZN2nn3hid12GetNpadStateEPNS0_17NpadJoyRightStateERKj", hid_get_state_other},
    {"_ZN2nn3hid12GetNpadStateEPNS0_17NpadHandheldStateERKj", hid_get_state_other},
    {"_ZN2nn3hid13GetNpadStatesEPNS0_16NpadFullKeyStateEiRKj", hid_get_states},
};

/* ---- sdk-internal nn::hid::detail functions, replaced by address ----
 * With a controller reported connected the game sets up rumble and motion
 * for it; the sdk's detail layer talks to hid service objects our stubbed
 * service never created (null calls).  These answer instead: vibration goes
 * to the controller (sw_input_rumble), the six-axis sensor reads a controller lying still. */
typedef struct { int64_t delta_ns, sampling; float acc[3], gyro[3], angle[3], dir[9]; u32 attributes, reserved; } MotionState;
typedef struct { float amp_low, freq_low, amp_high, freq_high; } VibrationValue;

static void ok0(SwCpu *c) { c->x[0] = 0; }
static void vib_trace(u32 h, const VibrationValue *v)   /* SW_RUMBLE_TRACE=1: the game's rumble, when it changes */
{
    static int on = -1; static float last[2][2];
    if (on < 0) { const char *e = getenv("SW_RUMBLE_TRACE"); on = e && *e == '1'; }
    int m = (int)((h >> 16) & 1);
    if (!on || (last[m][0] == v->amp_low && last[m][1] == v->amp_high)) return;
    last[m][0] = v->amp_low, last[m][1] = v->amp_high;
    fprintf(stderr, "[rumble] handle %08x: low %.2f @ %.0f Hz, high %.2f @ %.0f Hz\n", h, v->amp_low, v->freq_low,
            v->amp_high, v->freq_high);
}

/* Result SendVibrationValue(const VibrationDeviceHandle &, const VibrationValue &) */
static void vib_send(SwCpu *c)
{
    const VibrationValue *v = (const VibrationValue *)sw_mem_ptr(c, c->x[1], sizeof *v, 0);
    u32 h = read_id(c, c->x[0]);
    if (v) { vib_trace(h, v); sw_input_rumble((int)((h >> 16) & 1), v->amp_low, v->amp_high); }
    c->x[0] = 0;
}
/* Result SendVibrationValues(const VibrationDeviceHandle *, const VibrationValue *, int count) */
static void vib_send_n(SwCpu *c)
{
    int n = (int)c->x[2];
    if (n > 0 && n <= 16) {
        const VibrationValue *v = (const VibrationValue *)sw_mem_ptr(c, c->x[1], (u64)n * sizeof *v, 0);
        for (int i = 0; v && i < n; i++) {
            u32 h = read_id(c, c->x[0] + (u64)i * 4);
            vib_trace(h, &v[i]);
            sw_input_rumble((int)((h >> 16) & 1), v[i].amp_low, v[i].amp_high);
        }
    }
    c->x[0] = 0;
}

/* Result GetActualVibrationValue(VibrationValue *out, const VibrationDeviceHandle &) */
static void vib_actual(SwCpu *c)
{
    VibrationValue *v = (VibrationValue *)sw_mem_ptr(c, c->x[0], sizeof *v, 1);
    if (v) { v->amp_low = 0; v->freq_low = 160; v->amp_high = 0; v->freq_high = 320; }
    c->x[0] = 0;
}

/* Result GetVibrationDeviceInfo(VibrationDeviceInfo *out, const VibrationDeviceHandle &h) */
static void vib_info(SwCpu *c)
{
    u32 *out = (u32 *)sw_mem_ptr(c, c->x[0], 8, 1);
    u32 h = read_id(c, c->x[1]);
    if (out) { out[0] = 1; out[1] = ((h >> 16) & 1) + 1; }
    c->x[0] = 0;
}

/* Result IsVibrationDeviceMounted(bool *out, const VibrationDeviceHandle &) / IsVibrationPermitted(bool *out) */
static void bool_true(SwCpu *c)
{
    u8 *out = sw_mem_ptr(c, c->x[0], 1, 1);
    if (out) *out = 1;
    c->x[0] = 0;
}

int  sw_motion_state(void *out);   /* sw_motion.c: a PlayStation controller's motion */
void sw_motion_start(void);
static void six_rest(MotionState *s, int n)
{
    sw_motion_start();
    if (n > 0 && sw_motion_state(&s[0])) { for (int i = 1; i < n; i++) s[i] = s[0]; return; }
    for (int i = 0; i < n; i++) {
        memset(&s[i], 0, sizeof s[i]);
        s[i].sampling = g_sample;
        s[i].acc[2] = -1.0f;
        s[i].dir[0] = s[i].dir[4] = s[i].dir[8] = 1.0f;
    }
}

/* Result GetSixAxisSensorStates(int *count, SixAxisSensorState *out, int max, const SixAxisSensorHandle &) */
static void six_states(SwCpu *c)
{
    int max = (int)c->x[2];
    int32_t *count = (int32_t *)sw_mem_ptr(c, c->x[0], 4, 1);
    MotionState *s = max > 0 ? (MotionState *)sw_mem_ptr(c, c->x[1], (u64)max * sizeof(MotionState), 1) : NULL;
    if (s) six_rest(s, max);
    if (count) *count = s ? max : 0;
    c->x[0] = 0;
}

/* Result GetSixAxisSensorState(SixAxisSensorState *out, const SixAxisSensorHandle &) */
static void six_state(SwCpu *c)
{
    MotionState *s = (MotionState *)sw_mem_ptr(c, c->x[0], sizeof(MotionState), 1);
    if (s) six_rest(s, 1);
    c->x[0] = 0;
}

void sw_hle_show_keyboard(SwCpu *c);   /* sw_swkbd.c */

static const struct { const char *name; void (*fn)(SwCpu *); } g_hid_detail[] = {
    {"_ZN2nn5swkbd12ShowKeyboardEPNS0_6StringERKNS0_15ShowKeyboardArgE", sw_hle_show_keyboard},
    {"_ZN2nn3hid6detail25InitializeVibrationDeviceERKNS0_21VibrationDeviceHandleE", ok0},
    {"_ZN2nn3hid6detail18SendVibrationValueERKNS0_21VibrationDeviceHandleERKNS0_14VibrationValueE", vib_send},
    {"_ZN2nn3hid6detail19SendVibrationValuesEPKNS0_21VibrationDeviceHandleEPKNS0_14VibrationValueEi", vib_send_n},
    {"_ZN2nn3hid6detail23GetActualVibrationValueEPNS0_14VibrationValueERKNS0_21VibrationDeviceHandleE", vib_actual},
    {"_ZN2nn3hid6detail22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE", vib_info},
    {"_ZN2nn3hid6detail24IsVibrationDeviceMountedEPbRKNS0_21VibrationDeviceHandleE", bool_true},
    {"_ZN2nn3hid6detail20IsVibrationPermittedEPb", bool_true},
    {"_ZN2nn3hid6detail15PermitVibrationEb", ok0},
    {"_ZN2nn3hid6detail18StartSixAxisSensorERKNS0_19SixAxisSensorHandleE", ok0},
    {"_ZN2nn3hid6detail17StopSixAxisSensorERKNS0_19SixAxisSensorHandleE", ok0},
    {"_ZN2nn3hid6detail22GetSixAxisSensorStatesEPiPNS0_18SixAxisSensorStateEiRKNS0_19SixAxisSensorHandleE", six_states},
    {"_ZN2nn3hid6detail21GetSixAxisSensorStateEPNS0_18SixAxisSensorStateERKNS0_19SixAxisSensorHandleE", six_state},
};

int sw_hid_detail_count(void)
{
    const char *e = getenv("SW_HID_HLE");
    if (e && !strcmp(e, "0")) return 0;
    return (int)(sizeof g_hid_detail / sizeof g_hid_detail[0]);
}
const char *sw_hid_detail_name(int i) { return g_hid_detail[i].name; }
void (*sw_hid_detail_fn(int i))(SwCpu *) { return g_hid_detail[i].fn; }

/* Called by the relocator for every imported symbol: returns the host
 * function that replaces it, or NULL. */
void (*sw_hid_override(const char *name))(SwCpu *)
{
    if (strncmp(name, "_ZN2nn3hid", 10) != 0) return NULL;
    {
        const char *e = getenv("SW_HID_HLE");
        if (e && !strcmp(e, "0")) return NULL;
    }
    for (size_t i = 0; i < sizeof g_hid / sizeof g_hid[0]; i++)
        if (!strcmp(g_hid[i].name, name)) return g_hid[i].fn;
    return NULL;
}
