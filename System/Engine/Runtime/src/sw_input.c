/* sw_input.c - host game controller -> Switch HID state.
 *
 * The standalone runtime owns input: game code reads the Switch HID shared
 * memory through the compatibility HID service, and this module fills it from
 * a real PC controller.  Two Windows back ends, both part of Windows (nothing
 * to install or bundle):
 *   - XInput: Xbox and Xbox-compatible pads, slots 0..3 (wired or wireless).
 *   - winmm joystick API: every other HID game controller - PlayStation 4/5,
 *     Switch Pro, 8BitDo, generic pads - over USB *or Bluetooth*, ids 0..15.
 * Other platforms report "no controller" until a back end is added.
 *
 * Mapping follows the Switch physical layout:
 *   A/B/X/Y, L/R, ZL/ZR, +/-, Home, Capture, L3/R3, d-pad, both sticks.
 */
#include "sw_rt.h"

void sw_input_init(void)
{
}

#if defined(_WIN32)
#include <windows.h>
#include <mmsystem.h>
#include "sw_menu.h"
#include "pad_db.h"
#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "advapi32.lib")

typedef struct SwXinputGamepad {
    WORD wButtons;
    BYTE bLeftTrigger;
    BYTE bRightTrigger;
    SHORT sThumbLX;
    SHORT sThumbLY;
    SHORT sThumbRX;
    SHORT sThumbRY;
} SwXinputGamepad;

typedef struct SwXinputState {
    DWORD dwPacketNumber;
    SwXinputGamepad Gamepad;
} SwXinputState;

typedef DWORD(WINAPI *SwXInputGetStateFn)(DWORD, SwXinputState *);

static SwXInputGetStateFn g_xinput_get_state;
typedef struct { WORD left, right; } SwXinputVibration;
typedef DWORD(WINAPI *SwXInputSetStateFn)(DWORD, SwXinputVibration *);
static SwXInputSetStateFn g_xinput_set_state;
int sw_ingame_get(const char *key);          /* sw_romfs.c: ingame_settings.json */
void sw_ingame_set(const char *key, int value);
static int g_xinput_tried;

/* SW_PAD_SIM=x0:0-10,x1:5-60 (tests): fake Xbox pads, slot:seconds present (from the first poll), no input */
static struct { int slot, from, to; } g_sim[8];
static int g_sim_n;
static ULONGLONG g_sim_t0;
static DWORD WINAPI sim_get_state(DWORD slot, SwXinputState *st)
{
    int t = (int)((GetTickCount64() - g_sim_t0) / 1000);
    memset(st, 0, sizeof *st);
    for (int i = 0; i < g_sim_n; i++)
        if (g_sim[i].slot == (int)slot && t >= g_sim[i].from && t < g_sim[i].to) return 0;
    return 1167;   /* ERROR_DEVICE_NOT_CONNECTED */
}
static DWORD WINAPI sim_set_state(DWORD slot, SwXinputVibration *v)
{
    static WORD last[2];
    if (v->left != last[0] || v->right != last[1])
        fprintf(stderr, "[input] rumble x%lu: %u %u\n", (unsigned long)slot, v->left, v->right);
    last[0] = v->left, last[1] = v->right;
    return 0;
}
static void rumble_off(void)
{
    SwXinputVibration z = {0, 0};
    for (DWORD i = 0; i < 4; i++) g_xinput_set_state(i, &z);
}
static void load_xinput(void)
{
    static const char *dlls[] = {"xinput1_4.dll", "xinput1_3.dll", "xinput9_1_0.dll"};
    unsigned i;
    HMODULE mod;
    if (g_xinput_tried) return;
    g_xinput_tried = 1;
    const char *sim = getenv("SW_PAD_SIM");
    if (sim && *sim) {
        for (const char *q = sim; *q && g_sim_n < 8;) {
            int sl, a, z;
            if (sscanf(q, "x%d:%d-%d", &sl, &a, &z) == 3) { g_sim[g_sim_n].slot = sl; g_sim[g_sim_n].from = a; g_sim[g_sim_n].to = z; g_sim_n++; }
            q = strchr(q, ',');
            if (!q) break;
            q++;
        }
        g_sim_t0 = GetTickCount64();
        g_xinput_get_state = sim_get_state;
        g_xinput_set_state = sim_set_state;
        fprintf(stderr, "[input] SW_PAD_SIM: %d simulated Xbox controller(s)\n", g_sim_n);
        return;
    }
    for (i = 0; i < sizeof(dlls) / sizeof(dlls[0]); i++) {
        mod = LoadLibraryA(dlls[i]);
        if (!mod) continue;
        g_xinput_get_state = (SwXInputGetStateFn)(void *)GetProcAddress(mod, "XInputGetState");
        g_xinput_set_state = (SwXInputSetStateFn)(void *)GetProcAddress(mod, "XInputSetState");
        if (g_xinput_set_state) atexit(rumble_off);   /* no motor left running when the game closes */
        if (g_xinput_get_state) return;
        FreeLibrary(mod);
    }
}

/* XInput button bits. */
#define SW_XB_DPAD_UP 0x0001
#define SW_XB_DPAD_DOWN 0x0002
#define SW_XB_DPAD_LEFT 0x0004
#define SW_XB_DPAD_RIGHT 0x0008
#define SW_XB_START 0x0010
#define SW_XB_BACK 0x0020
#define SW_XB_L3 0x0040
#define SW_XB_R3 0x0080
#define SW_XB_LB 0x0100
#define SW_XB_RB 0x0200
#define SW_XB_A 0x1000
#define SW_XB_B 0x2000
#define SW_XB_X 0x4000
#define SW_XB_Y 0x8000

/* Controller mapping (SW_PADMAP=<file>, written by the launcher's Controls >
 * Controller tab; names must match launcher/controls.py PAD_INPUTS/GEN_INPUTS/PAD_ACTIONS):
 *   DEVICE=any | x0..x3 (XInput slot; plain 0..3 too) | j:VVVV:PPPP[:n] (HID pad by
 *          USB vendor/product id, n-th of that kind) | j0..j15 (winmm id)
 *   A=B,RT          Xbox layout: Switch button = XInput inputs (up to 4)
 *   GA=B3,POV_RIGHT HID layout (G prefix): Switch button = HID inputs (up to 4)
 *   G_LX=X G_LY=Y G_RX=Z G_RY=R   HID axes used as the sticks (X Y Z R U V, - = none)
 *   SWAP_STICKS=0|1  INVERT_LY=0|1  INVERT_RY=0|1  DEADZONE=0..50 (percent)
 * XInput inputs: A B X Y LB RB LT RT START BACK LS RS DUP DDOWN DLEFT DRIGHT.
 * HID inputs: B1..B32, POV_UP/DOWN/LEFT/RIGHT, axis halves X+ X- Y+ ... V+ V-.
 * Default = Switch layout by position (Xbox B / PlayStation Circle -> Switch A). */
enum { PI_A, PI_B, PI_X, PI_Y, PI_LB, PI_RB, PI_LT, PI_RT, PI_START, PI_BACK, PI_LS, PI_RS,
       PI_DUP, PI_DDOWN, PI_DLEFT, PI_DRIGHT, PI_COUNT };
static const char *const pi_names[PI_COUNT] = {
    "A", "B", "X", "Y", "LB", "RB", "LT", "RT", "START", "BACK", "LS", "RS", "DUP", "DDOWN", "DLEFT", "DRIGHT"};
static const WORD pi_bits[PI_COUNT] = {
    SW_XB_A, SW_XB_B, SW_XB_X, SW_XB_Y, SW_XB_LB, SW_XB_RB, 0, 0, SW_XB_START, SW_XB_BACK, SW_XB_L3, SW_XB_R3,
    SW_XB_DPAD_UP, SW_XB_DPAD_DOWN, SW_XB_DPAD_LEFT, SW_XB_DPAD_RIGHT};
/* HID inputs: 0..31 = B1..B32, 32..35 = POV up/down/left/right, 36.. = axis halves */
#define GI_POV 32
#define GI_AXIS 36
#define GI_COUNT (GI_AXIS + 12)
static const char ax_names[6] = {'X', 'Y', 'Z', 'R', 'U', 'V'};
static const char *const pov_names[4] = {"POV_UP", "POV_DOWN", "POV_LEFT", "POV_RIGHT"};

static int gi_parse(const char *s)
{
    if (s[0] == 'B' && s[1] >= '0' && s[1] <= '9') {
        int n = atoi(s + 1);
        return n >= 1 && n <= 32 ? n - 1 : -1;
    }
    for (int i = 0; i < 4; i++)
        if (!strcmp(s, pov_names[i])) return GI_POV + i;
    for (int i = 0; i < 6; i++)
        if (s[0] == ax_names[i] && (s[1] == '+' || s[1] == '-') && !s[2]) return GI_AXIS + i * 2 + (s[1] == '-');
    return -1;
}

/* Switch buttons in SW_BTN bit order 0..17 (Home/Capture unmapped by default on Xbox) */
static const char *const sb_names[18] = {
    "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "PLUS", "MINUS", "HOME", "CAPTURE", "LSTICK", "RSTICK",
    "DPAD_UP", "DPAD_DOWN", "DPAD_LEFT", "DPAD_RIGHT"};
static signed char g_pm[18][4] = {
    {PI_B, -1, -1, -1}, {PI_A, -1, -1, -1}, {PI_Y, -1, -1, -1}, {PI_X, -1, -1, -1},
    {PI_LB, -1, -1, -1}, {PI_RB, -1, -1, -1}, {PI_LT, -1, -1, -1}, {PI_RT, -1, -1, -1},
    {PI_START, -1, -1, -1}, {PI_BACK, -1, -1, -1}, {-1, -1, -1, -1}, {-1, -1, -1, -1},
    {PI_LS, -1, -1, -1}, {PI_RS, -1, -1, -1},
    {PI_DUP, -1, -1, -1}, {PI_DDOWN, -1, -1, -1}, {PI_DLEFT, -1, -1, -1}, {PI_DRIGHT, -1, -1, -1}};
/* HID default: the PlayStation (DirectInput) numbering most HID pads use -
 * 1 Square 2 Cross 3 Circle 4 Triangle 5 L1 6 R1 7 L2 8 R2 9 Share 10 Options
 * 11 L3 12 R3 13 PS 14 Touchpad, d-pad = POV */
static signed char g_gm[18][4] = {
    {2, -1, -1, -1}, {1, -1, -1, -1}, {3, -1, -1, -1}, {0, -1, -1, -1},
    {4, -1, -1, -1}, {5, -1, -1, -1}, {6, -1, -1, -1}, {7, -1, -1, -1},
    {9, -1, -1, -1}, {8, -1, -1, -1}, {12, -1, -1, -1}, {13, -1, -1, -1},
    {10, -1, -1, -1}, {11, -1, -1, -1},
    {GI_POV + 0, -1, -1, -1}, {GI_POV + 1, -1, -1, -1}, {GI_POV + 2, -1, -1, -1}, {GI_POV + 3, -1, -1, -1}};
static signed char g_gax[4] = {0, 1, 2, 3}; /* HID axis index for LX LY RX RY (-1 none) */
static signed char g_pm_default[18][4], g_gm_default[18][4], g_gax_default[4];   /* copied at the first load */
static char g_dev_str[32] = "any";          /* DEVICE as the file says it (written back unchanged) */
/* the pads' own inputs at the last poll (bit per PI_* / GI_* input), for "press a button" in the game menu */
static volatile uint64_t g_raw_x, g_raw_g;
static volatile ULONGLONG g_raw_x_at, g_raw_g_at;
static volatile int g_raw_vid;

enum { DEV_ANY, DEV_XINPUT, DEV_JOY_ID, DEV_JOY_VIDPID };
static int g_dev_kind = DEV_ANY, g_dev_slot, g_dev_vid, g_dev_pid, g_dev_nth;   /* the controller read now */
static int g_cfg_kind = DEV_ANY, g_cfg_slot, g_cfg_vid, g_cfg_pid, g_cfg_nth;   /* the one the file chose */
static volatile LONG g_pick_gen;            /* bumped when the controller to read changes */
static char g_use[32], g_use_label[64];     /* the controller read at the last poll: x0, j:054C:0CE6[:n]; its name */
static int g_cfg_last_id = -1;              /* the HID id the chosen controller had (for "nearest") */
static void auto_reset(void);
/* Generic controllers number their buttons differently: the PlayStation order above is only a guess.  For one SDL's
 * controller database knows (pad_db.h, by VID:PID) its own order replaces the guess - while the layout in use is
 * still exactly the guess (nothing changed by hand), and for "Reset to the default layout". */
static int g_db_i = -1;                     /* kPadDb entry of the HID controller in use, -1 none */
static int padb_find(int vid, int pid)
{
    for (int i = 0; i < (int)(sizeof kPadDb / sizeof *kPadDb); i++)
        if (kPadDb[i].vid == vid && kPadDb[i].pid == pid) return i;
    return -1;
}
static void padb_layout(int i, signed char m[18][4])
{
    memset(m, -1, 18 * 4);
    for (int b = 0; b < 18; b++) m[b][0] = kPadDb[i].in[b];
}
static int g_pm_swap, g_pm_inv_ly, g_pm_inv_ry, g_pm_dead;

static void parse_list(char *val, signed char out[4], int generic)
{
    int n = 0;
    memset(out, -1, 4);
    for (char *tok = strtok(val, ","); tok && n < 4; tok = strtok(NULL, ",")) {
        while (*tok == ' ') tok++;
        if (generic) {
            int g = gi_parse(tok);
            if (g >= 0) out[n++] = (signed char)g;
            continue;
        }
        for (int i = 0; i < PI_COUNT; i++)
            if (!strcmp(tok, pi_names[i])) { out[n++] = (signed char)i; break; }
    }
}

static void parse_device(const char *v)
{
    unsigned vid, pid; int nth = 0;
    g_dev_kind = DEV_ANY;
    snprintf(g_dev_str, sizeof g_dev_str, "%s", *v ? v : "any");
    if (!*v || !strcmp(v, "any")) return;
    if (v[0] >= '0' && v[0] <= '3' && !v[1]) { g_dev_kind = DEV_XINPUT; g_dev_slot = v[0] - '0'; return; }
    if (v[0] == 'x' && v[1] >= '0' && v[1] <= '3') { g_dev_kind = DEV_XINPUT; g_dev_slot = v[1] - '0'; return; }
    if (v[0] == 'j' && v[1] == ':' && sscanf(v + 2, "%x:%x:%d", &vid, &pid, &nth) >= 2) {
        g_dev_kind = DEV_JOY_VIDPID; g_dev_vid = (int)vid; g_dev_pid = (int)pid; g_dev_nth = nth < 0 ? 0 : nth;
        return;
    }
    if (v[0] == 'j' && v[1] >= '0' && v[1] <= '9') { g_dev_kind = DEV_JOY_ID; g_dev_slot = atoi(v + 1) & 15; return; }
}

/* Read at start and again whenever the file changes (checked twice a second): the game menu's Controls page
 * (ui/sw_overlay.cpp) rewrites it while the game runs.  Each read starts from the defaults. */
static void padmap_load(void)
{
    static ULONGLONG next_check;
    static FILETIME seen;
    static int have_seen;
    static int defaults_kept;
    if (!defaults_kept) {
        memcpy(g_pm_default, g_pm, sizeof g_pm); memcpy(g_gm_default, g_gm, sizeof g_gm);
        memcpy(g_gax_default, g_gax, sizeof g_gax);
        defaults_kept = 1;
    }
    ULONGLONG t = GetTickCount64();
    if (t < next_check) return;
    next_check = t + 500;
    const char *path = getenv("SW_PADMAP");
    if (!path || !*path) { next_check = ~0ull; return; }
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExA(path, GetFileExInfoStandard, &fa)) {
        if (!have_seen) { fprintf(stderr, "[input] SW_PADMAP: cannot open %s, default mapping\n", path); have_seen = 1; }
        return;
    }
    if (have_seen && !CompareFileTime(&fa.ftLastWriteTime, &seen)) return;
    FILE *f = fopen(path, "r");
    if (!f) return;                       /* being written: next check */
    int reload = have_seen;
    seen = fa.ftLastWriteTime;
    have_seen = 1;
    memcpy(g_pm, g_pm_default, sizeof g_pm); memcpy(g_gm, g_gm_default, sizeof g_gm); memcpy(g_gax, g_gax_default, sizeof g_gax);
    g_dev_kind = DEV_ANY; g_pm_swap = g_pm_inv_ly = g_pm_inv_ry = g_pm_dead = 0;
    snprintf(g_dev_str, sizeof g_dev_str, "any");
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        char *val = eq + 1;
        val[strcspn(val, "\r\n")] = 0;
        if (!strcmp(line, "DEVICE")) { parse_device(val); continue; }
        if (!strcmp(line, "SWAP_STICKS")) { g_pm_swap = atoi(val) != 0; continue; }
        if (!strcmp(line, "INVERT_LY")) { g_pm_inv_ly = atoi(val) != 0; continue; }
        if (!strcmp(line, "INVERT_RY")) { g_pm_inv_ry = atoi(val) != 0; continue; }
        if (!strcmp(line, "DEADZONE")) { g_pm_dead = atoi(val); if (g_pm_dead < 0) g_pm_dead = 0; if (g_pm_dead > 50) g_pm_dead = 50; continue; }
        if (!strncmp(line, "G_", 2)) {
            static const char *const st[4] = {"G_LX", "G_LY", "G_RX", "G_RY"};
            for (int i = 0; i < 4; i++) {
                if (strcmp(line, st[i])) continue;
                g_gax[i] = -1;
                for (int a = 0; a < 6; a++)
                    if (val[0] == ax_names[a]) g_gax[i] = (signed char)a;
            }
            continue;
        }
        int generic = line[0] == 'G';
        const char *name = generic ? line + 1 : line;
        for (int b = 0; b < 18; b++)
            if (!strcmp(name, sb_names[b])) { parse_list(val, generic ? g_gm[b] : g_pm[b], generic); break; }
    }
    fclose(f);
    g_cfg_kind = g_dev_kind; g_cfg_slot = g_dev_slot; g_cfg_vid = g_dev_vid; g_cfg_pid = g_dev_pid; g_cfg_nth = g_dev_nth;
    auto_reset();
    fprintf(stderr, "[input] controller mapping %sfrom %s (device kind %d)\n", reload ? "reloaded " : "", path,
            g_dev_kind);
}

/* ---- winmm HID joysticks ------------------------------------------------ */
typedef struct JoyInfo {
    int present;
    int vid, pid;
    int xinput;               /* an Xbox pad (read through XInput instead) */
    DWORD mn[6], mx[6];       /* axis ranges X Y Z R U V */
    int has[6];
    char name[64];
} JoyInfo;
static JoyInfo g_joy[16];
static int g_joy_scanned;

static void joy_name(int vid, int pid, const char *fallback, char *out, size_t size)
{
    char key[160];
    HKEY h;
    snprintf(key, sizeof key,
             "System\\CurrentControlSet\\Control\\MediaProperties\\PrivateProperties\\Joystick\\OEM\\VID_%04X&PID_%04X",
             vid, pid);
    for (int root = 0; root < 2; root++) {
        if (RegOpenKeyExA(root ? HKEY_LOCAL_MACHINE : HKEY_CURRENT_USER, key, 0, KEY_READ, &h) != ERROR_SUCCESS) continue;
        DWORD type = 0, len = (DWORD)size - 1;
        LONG rc = RegQueryValueExA(h, "OEMName", NULL, &type, (BYTE *)out, &len);
        RegCloseKey(h);
        if (rc == ERROR_SUCCESS && type == REG_SZ && len > 1) { out[len < size ? len : size - 1] = 0; return; }
    }
    snprintf(out, size, "%s", fallback && *fallback ? fallback : "Game controller");
}

/* Scanning (joyConfigChanged + joyGetDevCaps on 16 ids) can take many
 * milliseconds, so it runs on its own thread every 2 s and publishes the table
 * under a lock; the game thread only reads it (and marks a pad that stopped
 * answering as lost until the next scan). */
static SRWLOCK g_joy_lock = SRWLOCK_INIT;
static volatile LONG g_joy_lost[16];
static volatile LONG g_joy_gen;

static void joy_scan_into(JoyInfo out[16])
{
    UINT n = joyGetNumDevs();
    if (n > 16) n = 16;
    for (UINT id = 0; id < 16; id++) {
        JoyInfo *j = &out[id];
        JOYINFOEX ji;
        JOYCAPSA caps;
        memset(j, 0, sizeof *j);
        if (id >= n) continue;
        memset(&ji, 0, sizeof ji);
        ji.dwSize = sizeof ji;
        ji.dwFlags = JOY_RETURNALL;
        if (joyGetPosEx(id, &ji) != JOYERR_NOERROR) continue;
        if (joyGetDevCapsA(id, &caps, sizeof caps) != JOYERR_NOERROR) continue;
        j->present = 1;
        j->vid = caps.wMid;
        j->pid = caps.wPid;
        j->mn[0] = caps.wXmin; j->mx[0] = caps.wXmax; j->has[0] = 1;
        j->mn[1] = caps.wYmin; j->mx[1] = caps.wYmax; j->has[1] = 1;
        j->mn[2] = caps.wZmin; j->mx[2] = caps.wZmax; j->has[2] = (caps.wCaps & JOYCAPS_HASZ) != 0;
        j->mn[3] = caps.wRmin; j->mx[3] = caps.wRmax; j->has[3] = (caps.wCaps & JOYCAPS_HASR) != 0;
        j->mn[4] = caps.wUmin; j->mx[4] = caps.wUmax; j->has[4] = (caps.wCaps & JOYCAPS_HASU) != 0;
        j->mn[5] = caps.wVmin; j->mx[5] = caps.wVmax; j->has[5] = (caps.wCaps & JOYCAPS_HASV) != 0;
        joy_name(j->vid, j->pid, caps.szPname, j->name, sizeof j->name);
        for (size_t k = strlen(j->name); k > 0 && (j->name[k - 1] == ' ' || j->name[k - 1] == '\t'); k--)
            j->name[k - 1] = 0;
        j->xinput = j->vid == 0x045E || strstr(j->name, "XBOX") || strstr(j->name, "Xbox") ||
                    strstr(j->name, "XInput") || strstr(j->name, "XINPUT");
    }
}

static void joy_publish(const JoyInfo t[16])
{
    AcquireSRWLockExclusive(&g_joy_lock);
    for (int id = 0; id < 16; id++) {
        if (t[id].present && (!g_joy[id].present || g_joy[id].vid != t[id].vid || g_joy[id].pid != t[id].pid))
            fprintf(stderr, "[input] HID controller %d: %s (%04X:%04X)%s\n", id, t[id].name, t[id].vid, t[id].pid,
                    t[id].xinput ? " - Xbox pad, read through XInput" : "");
        g_joy[id] = t[id];
        g_joy_lost[id] = 0;
    }
    g_joy_scanned = 1;
    InterlockedIncrement(&g_joy_gen);
    ReleaseSRWLockExclusive(&g_joy_lock);
}

static DWORD WINAPI joy_thread(LPVOID arg)
{
    static JoyInfo t[16];
    (void)arg;
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (unsigned tick = 0;; tick++) {
        if (tick) joyConfigChanged(0);   /* lets winmm see pads connected / paired after start-up */
        joy_scan_into(t);
        joy_publish(t);
        Sleep(2000);
    }
}

static void joy_start(void)
{
    static volatile LONG started;
    if (started || InterlockedExchange(&started, 1)) return;
    HANDLE h = CreateThread(NULL, 64 * 1024, joy_thread, NULL, 0, NULL);
    if (h) CloseHandle(h);
}

/* the winmm id of that controller, or -1 (g_joy_lock held) */
static int joy_find(int kind, int slot, int vid, int pid, int nth_want)
{
    if (kind == DEV_JOY_ID) return g_joy[slot & 15].present && !g_joy_lost[slot & 15] ? slot & 15 : -1;
    int nth = 0;
    for (int id = 0; id < 16; id++) {
        const JoyInfo *j = &g_joy[id];
        if (!j->present || g_joy_lost[id]) continue;
        if (kind == DEV_JOY_VIDPID) {
            if (j->vid == vid && j->pid == pid && nth++ == nth_want) return id;
        } else if (!j->xinput) return id;   /* any: the first non-Xbox HID pad */
    }
    return -1;
}
static int joy_pick(void) { return joy_find(g_dev_kind, g_dev_slot, g_dev_vid, g_dev_pid, g_dev_nth); }

static SHORT joy_axis(const JoyInfo *j, int a, DWORD raw)
{
    double lo = (double)j->mn[a], hi = (double)j->mx[a];
    if (hi <= lo) return 0;
    double v = ((double)raw - lo) / (hi - lo) * 2.0 - 1.0;   /* -1..1 */
    if (v < -1) v = -1;
    if (v > 1) v = 1;
    return (SHORT)(v * 32767.0);
}

/* read winmm joystick id: 1 = ok (pressed[] over GI_COUNT, sticks raw) */
static int joy_read(int id, int pressed[GI_COUNT], SHORT ax[6])
{
    JOYINFOEX ji;
    memset(&ji, 0, sizeof ji);
    ji.dwSize = sizeof ji;
    ji.dwFlags = JOY_RETURNALL | JOY_RETURNPOVCTS;
    if (joyGetPosEx((UINT)id, &ji) != JOYERR_NOERROR) return 0;
    const JoyInfo *j = &g_joy[id];
    DWORD raw[6] = {ji.dwXpos, ji.dwYpos, ji.dwZpos, ji.dwRpos, ji.dwUpos, ji.dwVpos};
    for (int i = 0; i < 32; i++) pressed[i] = (ji.dwButtons >> i) & 1;
    DWORD pov = ji.dwPOV;
    int c = pov == JOY_POVCENTERED || pov > 36000;
    pressed[GI_POV + 0] = !c && (pov > 27000 || pov < 9000);
    pressed[GI_POV + 1] = !c && pov > 9000 && pov < 27000;
    pressed[GI_POV + 2] = !c && pov > 18000;
    pressed[GI_POV + 3] = !c && pov > 0 && pov < 18000;
    for (int a = 0; a < 6; a++) {
        ax[a] = j->has[a] ? joy_axis(j, a, raw[a]) : 0;
        pressed[GI_AXIS + a * 2] = ax[a] > 16384;
        pressed[GI_AXIS + a * 2 + 1] = ax[a] < -16384;
    }
    return 1;
}

static SHORT dead(SHORT v)
{
    int lim = g_pm_dead * 32767 / 100;
    if (v > -lim && v < lim) return 0;
    return v;
}
static SHORT inv(SHORT v) { return v == -32768 ? 32767 : (SHORT)-v; }

/* swap: Xbox pads only (a HID pad's G_* axis lines already say which stick is which) */
static void finish_sticks(SwPadState *out, SHORT lx, SHORT ly, SHORT rx, SHORT ry, int swap)
{
    if (swap) { SHORT t = lx; lx = rx; rx = t; t = ly; ly = ry; ry = t; }
    if (g_pm_inv_ly) ly = inv(ly);
    if (g_pm_inv_ry) ry = inv(ry);
    out->lx = dead(lx); out->ly = dead(ly); out->rx = dead(rx); out->ry = dead(ry);
}

static int poll_xinput(SwPadState *out, int any)
{
    SwXinputState state;
    DWORD rc = 1;
    if (!g_xinput_get_state) return 0;
    memset(&state, 0, sizeof(state));
    static DWORD slot;
    DWORD used = any ? slot : (DWORD)g_dev_slot;
    if (!any) rc = g_xinput_get_state((DWORD)g_dev_slot, &state);
    else {
        /* any: the first connected slot; re-probe the others only now and then
         * (XInputGetState on an empty slot is slow) */
        static unsigned miss;
        rc = g_xinput_get_state(slot, &state);
        if (rc != 0 && (++miss & 63) == 1)
            for (DWORD i = 0; i < 4; i++)
                if (i != slot && g_xinput_get_state(i, &state) == 0) { slot = i; rc = 0; break; }
        used = slot;
    }
    if (rc != 0) return 0; /* ERROR_SUCCESS == 0; not connected otherwise */
    out->connected = 1;
    snprintf(g_use, sizeof g_use, "x%lu", (unsigned long)used);
    snprintf(g_use_label, sizeof g_use_label, "Xbox controller %lu", (unsigned long)used + 1);
    WORD w = state.Gamepad.wButtons;
    int pressed[PI_COUNT];
    for (int i = 0; i < PI_COUNT; i++) pressed[i] = (w & pi_bits[i]) != 0;
    pressed[PI_LT] = state.Gamepad.bLeftTrigger > 64;
    pressed[PI_RT] = state.Gamepad.bRightTrigger > 64;
    {
        uint64_t r = 0;
        for (int i = 0; i < PI_COUNT; i++) if (pressed[i]) r |= 1ull << i;
        g_raw_x = r;
        g_raw_x_at = GetTickCount64();
    }
    for (int b = 0; b < 18; b++)
        for (int k = 0; k < 4; k++)
            if (g_pm[b][k] >= 0 && pressed[(int)g_pm[b][k]]) { out->buttons |= 1u << b; break; }
    finish_sticks(out, state.Gamepad.sThumbLX, state.Gamepad.sThumbLY, state.Gamepad.sThumbRX, state.Gamepad.sThumbRY,
                  g_pm_swap);
    return 1;
}

static int poll_joy(SwPadState *out)
{
    static int cur = -1;
    static LONG gen = -1;
    int pressed[GI_COUNT];
    SHORT ax[6];
    int ok = 0;
    joy_start();
    AcquireSRWLockShared(&g_joy_lock);     /* held by a publish only for a 16-entry copy */
    if (!g_joy_scanned) { ReleaseSRWLockShared(&g_joy_lock); return 0; }
    static LONG pick_gen = -1;
    if (gen != g_joy_gen) { gen = g_joy_gen; cur = -1; }   /* new table: pick again */
    if (pick_gen != g_pick_gen) { pick_gen = g_pick_gen; cur = -1; }   /* another controller chosen */
    if (cur >= 0) {
        ok = joy_read(cur, pressed, ax);
        if (!ok) { g_joy_lost[cur] = 1; cur = -1; }
    }
    if (!ok && (cur = joy_pick()) >= 0) {
        ok = joy_read(cur, pressed, ax);
        if (!ok) { g_joy_lost[cur] = 1; cur = -1; }
    }
    if (ok) {
        out->connected = 1;
        uint64_t r = 0;
        for (int i = 0; i < GI_COUNT; i++) if (pressed[i]) r |= 1ull << i;
        g_raw_g = r;
        g_raw_vid = g_joy[cur].vid;
        {
            int nth = 0;                                   /* its DEVICE name, as the launcher writes it */
            for (int id = 0; id < cur; id++)
                nth += g_joy[id].present && g_joy[id].vid == g_joy[cur].vid && g_joy[id].pid == g_joy[cur].pid;
            if (nth) snprintf(g_use, sizeof g_use, "j:%04X:%04X:%d", g_joy[cur].vid, g_joy[cur].pid, nth);
            else snprintf(g_use, sizeof g_use, "j:%04X:%04X", g_joy[cur].vid, g_joy[cur].pid);
            snprintf(g_use_label, sizeof g_use_label, "%s", g_joy[cur].name);
            if (g_cfg_kind == DEV_JOY_ID || g_cfg_kind == DEV_JOY_VIDPID)
                if (joy_find(g_cfg_kind, g_cfg_slot, g_cfg_vid, g_cfg_pid, g_cfg_nth) == cur) g_cfg_last_id = cur;
        }
        g_raw_g_at = GetTickCount64();
        {
            static int db_vid = -1, db_pid = -1;
            if (g_joy[cur].vid != db_vid || g_joy[cur].pid != db_pid) {
                db_vid = g_joy[cur].vid;
                db_pid = g_joy[cur].pid;
                g_db_i = padb_find(db_vid, db_pid);
            }
            if (g_db_i >= 0 && !memcmp(g_gm, g_gm_default, sizeof g_gm)) {   /* the untouched guess: its own order */
                signed char m[18][4];
                padb_layout(g_db_i, m);
                memcpy(g_gm, m, sizeof m);
                static int logged = -1;
                if (logged != g_db_i) {
                    logged = g_db_i;
                    fprintf(stderr, "[input] %s (%04X:%04X): its own button order (SDL controller database)\n",
                            g_joy[cur].name, db_vid, db_pid);
                }
            }
        }
        for (int b = 0; b < 18; b++)
            for (int k = 0; k < 4; k++)
                if (g_gm[b][k] >= 0 && pressed[(int)g_gm[b][k]]) { out->buttons |= 1u << b; break; }
        SHORT s[4];
        for (int i = 0; i < 4; i++) s[i] = g_gax[i] >= 0 ? ax[(int)g_gax[i]] : 0;
        /* HID Y axes grow downwards; the Switch's (and XInput's) grow upwards */
        finish_sticks(out, s[0], inv(s[1]), s[2], inv(s[3]), 0);
    }
    ReleaseSRWLockShared(&g_joy_lock);
    return ok;
}

/* ---- the game menu's Controller page (sw_menu.h, ui/sw_overlay.cpp) */
void sw_settings_path(const char *name, char *p, size_t n)
{
    const char *mc = getenv("SW_MODS_CONFIG");                  /* <Settings>/mods.json from the launcher */
    if (mc && *mc) {
        snprintf(p, n, "%s", mc);
        char *s1 = strrchr(p, '\\'), *s2 = strrchr(p, '/'), *sl = s1 > s2 ? s1 : s2;
        if (sl) { snprintf(sl + 1, n - (size_t)(sl + 1 - p), "%s", name); return; }
    }
    snprintf(p, n, "../../../Settings/%s", name);              /* cwd = System/build_work/out */
}

int sw_pad_layout_now(void)
{
    if (g_dev_kind == DEV_XINPUT) return 0;
    if (g_dev_kind != DEV_ANY) return 1;
    ULONGLONG now = GetTickCount64();
    int x = now - g_raw_x_at < 1000, j = now - g_raw_g_at < 1000;
    if (x != j) return j;
    return g_raw_g_at > g_raw_x_at;
}

static const char *const pad_labels[18] = {"A", "B", "X", "Y", "L", "R", "ZL", "ZR", "Plus (+)", "Minus (-)", "Home",
                                           "Capture", "L stick press", "R stick press", "D-pad up", "D-pad down",
                                           "D-pad left", "D-pad right"};
const char *sw_pad_action_label(int b) { return b >= 0 && b < 18 ? pad_labels[b] : "?"; }

static const char *const pi_labels[PI_COUNT] = {"Xbox A", "Xbox B", "Xbox X", "Xbox Y", "LB", "RB", "LT", "RT",
                                                "Start / Menu", "Back / View", "Left stick press", "Right stick press",
                                                "D-pad up", "D-pad down", "D-pad left", "D-pad right"};
static void gi_name(int g, char *o, size_t n)   /* the file's name: B3, POV_UP, X+ */
{
    if (g < GI_POV) snprintf(o, n, "B%d", g + 1);
    else if (g < GI_AXIS) snprintf(o, n, "%s", pov_names[g - GI_POV]);
    else snprintf(o, n, "%c%c", ax_names[(g - GI_AXIS) / 2], (g - GI_AXIS) & 1 ? '-' : '+');
}
static void gi_label(int g, char *o, size_t n)  /* launcher/controls.py gen_input_label */
{
    static const char *const sony[14] = {"Square", "Cross", "Circle", "Triangle", "L1", "R1", "L2", "R2", "Share",
                                         "Options", "L3", "R3", "PS", "Touchpad"};
    static const char *const pov[4] = {"up", "down", "left", "right"};
    if (g < GI_POV) {
        if (g_raw_vid == 0x054C && g < 14) snprintf(o, n, "%s", sony[g]);
        else snprintf(o, n, "Button %d", g + 1);
    } else if (g < GI_AXIS) snprintf(o, n, "D-pad %s", pov[g - GI_POV]);
    else snprintf(o, n, "Axis %c%c", ax_names[(g - GI_AXIS) / 2], (g - GI_AXIS) & 1 ? '-' : '+');
}
void sw_pad_describe(int layout, int b, char *out, size_t n)
{
    size_t u = 0;
    out[0] = 0;
    if (b < 0 || b >= 18) return;
    for (int k = 0; k < 4; k++) {
        int v = layout ? g_gm[b][k] : g_pm[b][k];
        if (v < 0) continue;
        char l[32];
        if (layout) gi_label(v, l, sizeof l);
        else snprintf(l, sizeof l, "%s", pi_labels[v]);
        int w = snprintf(out + u, n - u, "%s%s", u ? " / " : "", l);
        if (w < 0 || (size_t)w >= n - u) break;
        u += (size_t)w;
    }
    if (!u) snprintf(out, n, "(none)");
}
int sw_pad_raw(int layout, uint64_t *bits)
{
    ULONGLONG now = GetTickCount64();
    *bits = layout ? (uint64_t)g_raw_g : (uint64_t)g_raw_x;
    return now - (layout ? g_raw_g_at : g_raw_x_at) < 500;
}
uint64_t sw_pad_capturable(int layout)
{
    if (!layout) return (1ull << PI_COUNT) - 1;
    uint64_t m = (1ull << GI_COUNT) - 1;
    for (int i = 0; i < 4; i++)               /* the stick axes move when the stick does: not buttons */
        if (g_gax[i] >= 0) m &= ~(3ull << (GI_AXIS + g_gax[i] * 2));
    return m;
}
void sw_pad_assign(int layout, int b, int input)
{
    signed char (*m)[4] = layout ? g_gm : g_pm;
    if (b < 0 || b >= 18 || input < 0 || input >= (layout ? GI_COUNT : PI_COUNT)) return;
    for (int o = 0; o < 18; o++) {            /* one press = one button (controls.py assign_input) */
        signed char row[4];
        int n = 0;
        memset(row, -1, 4);
        for (int k = 0; k < 4; k++) if (m[o][k] >= 0 && m[o][k] != input) row[n++] = m[o][k];
        memcpy(m[o], row, 4);
    }
    memset(m[b], -1, 4);
    m[b][0] = (signed char)input;
}
void sw_pad_clear(int layout, int b) { if (b >= 0 && b < 18) memset((layout ? g_gm : g_pm)[b], -1, 4); }
void sw_pad_reset(int layout)
{
    if (layout) {
        if (g_db_i >= 0) padb_layout(g_db_i, g_gm);         /* this controller's own order */
        else memcpy(g_gm, g_gm_default, sizeof g_gm);
        memcpy(g_gax, g_gax_default, sizeof g_gax);
    }
    else memcpy(g_pm, g_pm_default, sizeof g_pm);
}
/* The game's button icons (sw_btnicons.c): the Switch button whose default input is the one bound first to Switch
 * button b now, on the controller in use - its position, which names it (Xbox B / PlayStation Circle for A).
 * -1 when nothing is bound to b or no button has that input by default (an axis). */
int sw_pad_btn_owner(int b)
{
    if (b < 0 || b >= 18) return -1;
    int layout = sw_pad_layout_now();
    signed char def[18][4];
    if (!layout) memcpy(def, g_pm_default, sizeof def);
    else if (g_db_i >= 0) padb_layout(g_db_i, def);
    else memcpy(def, g_gm_default, sizeof def);
    int in = (layout ? g_gm : g_pm)[b][0];
    if (in < 0) return -1;
    for (int d = 0; d < 18; d++)
        for (int k = 0; k < 4; k++)
            if (def[d][k] == in) return d;
    return -1;
}
void sw_pad_options(int *dz, int *swap, int *ily, int *iry)
{
    *dz = g_pm_dead; *swap = g_pm_swap; *ily = g_pm_inv_ly; *iry = g_pm_inv_ry;
}
void sw_pad_set_options(int dz, int swap, int ily, int iry)
{
    g_pm_dead = dz < 0 ? 0 : dz > 50 ? 50 : dz;
    g_pm_swap = swap != 0; g_pm_inv_ly = ily != 0; g_pm_inv_ry = iry != 0;
}

static int pad_write_atomic(const char *path, const char *text)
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
static char g_pad_txt[8192], g_pad_js[16384];
static void pad_texts(void)   /* the map file and the JSON (controller.json, a profile) of the layout now */
{
    char *txt = g_pad_txt, *js = g_pad_js;
    size_t t = 0, j = 0;
#define TX(...) (t += (size_t)snprintf(txt + t, sizeof g_pad_txt - t, __VA_ARGS__))
#define JS(...) (j += (size_t)snprintf(js + j, sizeof g_pad_js - j, __VA_ARGS__))
    TX("# written by the launcher (Controls > Controller)\nDEVICE=%s\nSWAP_STICKS=%d\nINVERT_LY=%d\nINVERT_RY=%d\n"
       "DEADZONE=%d\n", g_dev_str, g_pm_swap, g_pm_inv_ly, g_pm_inv_ry, g_pm_dead);
    JS("{");
    for (int layout = 0; layout < 2; layout++) {
        signed char (*m)[4] = layout ? g_gm : g_pm;
        JS("%s\n \"%s\": {", layout ? "," : "", layout ? "gmap" : "map");
        for (int b = 0; b < 18; b++) {
            TX("%s%s=", layout ? "G" : "", sb_names[b]);
            JS("%s\n  \"%s\": [", b ? "," : "", sb_names[b]);
            int n = 0;
            for (int k = 0; k < 4; k++) {
                if (m[b][k] < 0) continue;
                char nm[16];
                if (layout) gi_name(m[b][k], nm, sizeof nm);
                else snprintf(nm, sizeof nm, "%s", pi_names[(int)m[b][k]]);
                TX("%s%s", n ? "," : "", nm);
                JS("%s\n   \"%s\"", n ? "," : "", nm);
                n++;
            }
            TX("\n");
            JS(n ? "\n  ]" : "]");
        }
        JS("\n }");
    }
    static const char *const st[4] = {"lx", "ly", "rx", "ry"};
    JS(",\n \"gaxes\": {");
    for (int i = 0; i < 4; i++) {
        char a[2] = {g_gax[i] >= 0 ? ax_names[(int)g_gax[i]] : '-', 0};
        TX("G_%c%c=%s\n", st[i][0] - 32, st[i][1] - 32, a);
        JS("%s\n  \"%s\": \"%s\"", i ? "," : "", st[i], a);
    }
    JS("\n },\n \"device\": \"%s\",\n \"swap_sticks\": %s,\n \"invert_ly\": %s,\n \"invert_ry\": %s,\n \"deadzone\": %d\n}",
       g_dev_str, g_pm_swap ? "true" : "false", g_pm_inv_ly ? "true" : "false", g_pm_inv_ry ? "true" : "false",
       g_pm_dead);
#undef TX
#undef JS
}
void sw_pad_save(void)
{
    pad_texts();
    const char *pm = getenv("SW_PADMAP");
    if (pm && *pm && !pad_write_atomic(pm, g_pad_txt)) fprintf(stderr, "[input] cannot write %s\n", pm);
    char p[1024];
    sw_settings_path("controller.json", p, sizeof p);
    if (!pad_write_atomic(p, g_pad_js)) fprintf(stderr, "[input] cannot write %s\n", p);
    fprintf(stderr, "[input] controller mapping saved (game menu)\n");
}

/* ---- controller profiles, as the launcher's Controls window keeps them: <Settings>/controller_profiles/<name>.json,
 * the same format as controller.json.  Loading one takes its layout and options; the device stays as chosen. */
static int prof_path(const char *name, wchar_t *out, size_t n)
{
    char dir[1024];
    wchar_t wd[1024], wn[128];
    sw_settings_path("controller_profiles", dir, sizeof dir);
    if (!MultiByteToWideChar(CP_UTF8, 0, dir, -1, wd, 1024)) return 0;
    if (name && !MultiByteToWideChar(CP_UTF8, 0, name, -1, wn, 128)) return 0;
    if (name) swprintf(out, n, L"%ls\\%ls.json", wd, wn);
    else swprintf(out, n, L"%ls", wd);
    return 1;
}
static int prof_cmp(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }
int sw_pad_profiles(char names[][64], int most)
{
    wchar_t dir[1100], pat[1200];
    if (!prof_path(NULL, dir, 1100)) return 0;
    swprintf(pat, 1200, L"%ls\\*.json", dir);
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return 0;
    int n = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        size_t len = wcslen(fd.cFileName);
        if (len < 6 || _wcsicmp(fd.cFileName + len - 5, L".json")) continue;
        fd.cFileName[len - 5] = 0;
        if (WideCharToMultiByte(CP_UTF8, 0, fd.cFileName, -1, names[n], 64, NULL, NULL)) n++;
    } while (n < most && FindNextFileW(h, &fd));
    FindClose(h);
    qsort(names, (size_t)n, 64, prof_cmp);
    return n;
}

/* a small reader for that one JSON shape: "map" / "gmap" {NAME: [inputs]}, "gaxes" {lx: "X"}, options */
static const char *js_ws(const char *p) { while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t' || *p == ',' || *p == ':') p++; return p; }
static const char *js_str(const char *p, char *out, size_t n)   /* p at '"': the string (no escapes needed here) */
{
    size_t k = 0;
    p++;
    while (*p && *p != '"') {
        if (*p == '\\' && p[1]) p++;
        if (k + 1 < n) out[k++] = *p;
        p++;
    }
    out[k] = 0;
    return *p ? p + 1 : p;
}
static int profile_apply(const char *name, int save);
static void assoc_set(const char *dev, const char *name);
int sw_pad_profile_load(const char *name)
{
    if (!profile_apply(name, 1)) return 0;
    if (g_use[0]) assoc_set(g_use, name);                   /* this controller's profile from now on */
    return 1;
}
static int profile_apply(const char *name, int save)
{
    wchar_t path[1300];
    if (!prof_path(name, path, 1300)) return 0;
    FILE *f = _wfopen(path, L"rb");
    if (!f) return 0;
    static char buf[32768];
    size_t len = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[len] = 0;
    signed char pm[18][4], gm[18][4], gax[4];
    memcpy(pm, g_pm_default, sizeof pm); memcpy(gm, g_gm_default, sizeof gm); memcpy(gax, g_gax_default, sizeof gax);
    int dz = 8, swap = 0, ily = 0, iry = 0;
    char sect[16] = "", key[32] = "", val[32];
    int depth = 0;
    const char *p = buf;
    while (*(p = js_ws(p))) {
        if (*p == '{') { depth++; p++; continue; }
        if (*p == '}') { if (--depth == 1) sect[0] = 0; p++; continue; }
        if (*p != '"') {                                       /* a number / true / false */
            if (depth == 1) {
                int v = !strncmp(p, "true", 4) ? 1 : !strncmp(p, "false", 5) ? 0 : atoi(p);
                if (!strcmp(key, "deadzone")) dz = v < 0 ? 0 : v > 50 ? 50 : v;
                else if (!strcmp(key, "swap_sticks")) swap = v != 0;
                else if (!strcmp(key, "invert_ly")) ily = v != 0;
                else if (!strcmp(key, "invert_ry")) iry = v != 0;
            }
            while (*p && *p != ',' && *p != '}' && *p != '\n') p++;
            continue;
        }
        p = js_str(p, key, sizeof key);
        p = js_ws(p);
        if (*p == '{') { if (depth == 1) snprintf(sect, sizeof sect, "%s", key); continue; }
        if (*p == '"') {                                       /* "gaxes": {"lx": "X"}, "device": "...": skipped */
            p = js_str(p, val, sizeof val);
            static const char *const st[4] = {"lx", "ly", "rx", "ry"};
            if (!strcmp(sect, "gaxes"))
                for (int i = 0; i < 4; i++) {
                    if (strcmp(key, st[i])) continue;
                    gax[i] = -1;
                    for (int a = 0; a < 6; a++) if (val[0] == ax_names[a] && !val[1]) gax[i] = (signed char)a;
                }
            continue;
        }
        if (*p == '[') {                                       /* a Switch button's inputs */
            int b = -1, generic = !strcmp(sect, "gmap");
            if (generic || !strcmp(sect, "map"))
                for (int i = 0; i < 18; i++) if (!strcmp(key, sb_names[i])) b = i;
            signed char row[4];
            int n = 0;
            memset(row, -1, 4);
            p++;
            while (*(p = js_ws(p)) && *p != ']') {
                if (*p != '"') { p++; continue; }
                p = js_str(p, val, sizeof val);
                int v = -1;
                if (generic) v = gi_parse(val);
                else for (int i = 0; i < PI_COUNT; i++) if (!strcmp(val, pi_names[i])) v = i;
                int dup = 0;
                for (int k = 0; k < n; k++) dup |= row[k] == v;
                if (v >= 0 && !dup && n < 4) row[n++] = (signed char)v;
            }
            if (*p) p++;
            if (b >= 0) memcpy(generic ? gm[b] : pm[b], row, 4);
        }
    }
    memcpy(g_pm, pm, sizeof pm); memcpy(g_gm, gm, sizeof gm); memcpy(g_gax, gax, sizeof gax);
    g_pm_dead = dz; g_pm_swap = swap; g_pm_inv_ly = ily; g_pm_inv_ry = iry;
    if (save) sw_pad_save();                                   /* the active layout now (controller.json) */
    fprintf(stderr, "[input] controller profile '%s' %s\n", name, save ? "loaded (game menu)" : "applied for the controller in use");
    return 1;
}
int sw_pad_profile_save(const char *name)
{
    wchar_t path[1300], dir[1100];
    if (!prof_path(name, path, 1300) || !prof_path(NULL, dir, 1100)) return 0;
    CreateDirectoryW(dir, NULL);
    pad_texts();
    wchar_t tmp[1310];
    swprintf(tmp, 1310, L"%ls.tmp", path);
    FILE *f = _wfopen(tmp, L"wb");
    if (!f) return 0;
    size_t n = strlen(g_pad_js);
    int ok = fwrite(g_pad_js, 1, n, f) == n;
    ok &= fclose(f) == 0;
    if (!ok || !MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING)) { DeleteFileW(tmp); return 0; }
    fprintf(stderr, "[input] controller profile '%s' saved (game menu)\n", name);
    if (g_use[0]) assoc_set(g_use, name);
    return 1;
}
int sw_pad_profile_delete(const char *name)
{
    wchar_t path[1300];
    return prof_path(name, path, 1300) && DeleteFileW(path);
}
#endif

static int poll_kind(SwPadState *out);

/* ---- rumble: the game's vibration (sw_hid.c, per motor: left / right of a Pro Controller, low and high band) to an
 * Xbox controller's motors: the heavy left motor gets the low band, the light right one the high band.  Other
 * controllers are read through winmm, which has no rumble.  A value the game has not repeated for half a second, or
 * the menu open, stops it (no motor left running when the game stops sending).  Strength: game menu > Controls
 * (ingame_settings.json "rumble", 0 - 100 %, 100 when not set). */
static volatile LONG g_rum_amp[2][2];         /* [motor][band] amplitude x 1000 */
static volatile LONG g_rum_peak[2];           /* [band]: the strongest since the last output (the game's samples are
                                                 5 ms apart, the output once a frame: a short knock is not lost) */
static volatile ULONGLONG g_rum_at;
static int g_rum_strength = -1;
static WORD g_rum_sent[2];
static int g_rum_slot = -1;
int sw_input_pad_style(void)
{
    static int forced = -2;                                        /* SW_PAD_STYLE=switch|xbox|ps (tests) */
    if (forced == -2) {
        const char *e = getenv("SW_PAD_STYLE");
        forced = !e ? -1 : !strcmp(e, "ps") ? SW_PAD_STYLE_PS : !strcmp(e, "xbox") ? SW_PAD_STYLE_XBOX : SW_PAD_STYLE_SWITCH;
    }
    if (forced >= 0) return forced;
    if (sw_menu_pad_age_ms() > 5000) return SW_PAD_STYLE_SWITCH;   /* no controller answering */
    if (g_use[0] == 'x') return SW_PAD_STYLE_XBOX;
    if (g_use[0] == 'j' && !strncmp(g_use + 2, "054C", 4)) return SW_PAD_STYLE_PS;   /* Sony */
    return SW_PAD_STYLE_SWITCH;
}
void sw_input_rumble(int motor, float amp_low, float amp_high)
{
    if (motor < 0 || motor > 1) return;
    if (amp_low < 0) amp_low = 0;
    if (amp_low > 1) amp_low = 1;
    if (amp_high < 0) amp_high = 0;
    if (amp_high > 1) amp_high = 1;
    InterlockedExchange(&g_rum_amp[motor][0], (LONG)(amp_low * 1000));
    InterlockedExchange(&g_rum_amp[motor][1], (LONG)(amp_high * 1000));
    for (int band = 0; band < 2; band++) {
        LONG v = (LONG)((band ? amp_high : amp_low) * 1000), old;
        while ((old = g_rum_peak[band]) < v && InterlockedCompareExchange(&g_rum_peak[band], v, old) != old) {}
    }
    g_rum_at = GetTickCount64();
}
int sw_rumble_strength(void)
{
    if (g_rum_strength < 0) {
        const char *e = getenv("SW_RUMBLE");
        int v = e && *e ? atoi(e) : sw_ingame_get("rumble");
        g_rum_strength = v < 0 ? 100 : v > 100 ? 100 : v;
    }
    return g_rum_strength;
}
void sw_rumble_set_strength(int pct)
{
    g_rum_strength = pct < 0 ? 0 : pct > 100 ? 100 : pct;
    sw_ingame_set("rumble", g_rum_strength);
}
static void rumble_out(void)
{
    if (!g_xinput_set_state) return;
    int slot = g_use[0] == 'x' ? g_use[1] - '0' : -1;
    int ps = g_use[0] == 'j' && !strncmp(g_use + 2, "054C", 4);
    int st = sw_rumble_strength();
    double lo = 0, hi = 0;
    LONG pk_lo = InterlockedExchange(&g_rum_peak[0], 0), pk_hi = InterlockedExchange(&g_rum_peak[1], 0);
    if ((slot >= 0 || ps) && st > 0 && GetTickCount64() - g_rum_at < 500 && !sw_menu_is_open() && !sw_menu_overlay_open()) {
        for (int m = 0; m < 2; m++) {
            if (g_rum_amp[m][0] / 1000.0 > lo) lo = g_rum_amp[m][0] / 1000.0;
            if (g_rum_amp[m][1] / 1000.0 > hi) hi = g_rum_amp[m][1] / 1000.0;
        }
        if (pk_lo / 1000.0 > lo) lo = pk_lo / 1000.0;
        if (pk_hi / 1000.0 > hi) hi = pk_hi / 1000.0;
    }
    WORD l = (WORD)(lo * st / 100 * 65535), r = (WORD)(hi * st / 100 * 65535);
    if (slot != g_rum_slot && g_rum_slot >= 0 && (g_rum_sent[0] || g_rum_sent[1])) {   /* the pad changed: stop the old */
        SwXinputVibration z = {0, 0};
        g_xinput_set_state((DWORD)g_rum_slot, &z);
        g_rum_sent[0] = g_rum_sent[1] = 0;
    }
    g_rum_slot = slot;
    if (slot < 0 && g_use[0] == 'j' && !strncmp(g_use + 2, "054C", 4)) {   /* PlayStation: sw_motion.c */
        extern void sw_motion_rumble(unsigned left, unsigned right);
        sw_motion_rumble(l, r);
        return;
    }
    if (slot < 0 || (l == g_rum_sent[0] && r == g_rum_sent[1])) return;
    SwXinputVibration v = {l, r};
    if (g_xinput_set_state((DWORD)slot, &v) == 0) { g_rum_sent[0] = l; g_rum_sent[1] = r; }
}
/* ---- the controller in use goes away: the nearest other one takes over, with the profile last used on it ----
 * Settings/controller_auto.json {"x0": "Profile 1", "j:054C:0CE6": "PS5"}: the profile last loaded or saved (game
 * menu) while each controller was in use.  When the controller the file chose (DEVICE) stops answering for a second,
 * the nearest connected one is read instead (same kind first - Xbox / other - then the closest slot); when it comes
 * back it is read again.  Whenever the controller in use changes (also with DEVICE=any), its profile is applied
 * (not saved: the files keep your choice), or, back on the first controller, the layout it had; a message shows it. */
static struct { char dev[32], name[64]; } g_assoc[24];
static int g_assoc_n;
static void assoc_load(void)   /* read each time: the launcher may change it while the game runs (it is small) */
{
    g_assoc_n = 0;
    char path[1024];
    sw_settings_path("controller_auto.json", path, sizeof path);
    FILE *f = fopen(path, "rb");
    if (!f) return;
    char buf[8192];
    size_t len = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[len] = 0;
    const char *q = buf;
    while ((q = strchr(q, '"')) && g_assoc_n < 24) {
        char k[32], v[64];
        q = js_str(q, k, sizeof k);
        q = js_ws(q);
        if (*q != '"') continue;
        q = js_str(q, v, sizeof v);
        snprintf(g_assoc[g_assoc_n].dev, sizeof g_assoc[0].dev, "%s", k);
        snprintf(g_assoc[g_assoc_n].name, sizeof g_assoc[0].name, "%s", v);
        g_assoc_n++;
    }
}
static void assoc_set(const char *dev, const char *name)
{
    assoc_load();
    int i = 0;
    while (i < g_assoc_n && strcmp(g_assoc[i].dev, dev)) i++;
    if (i == g_assoc_n) { if (g_assoc_n == 24) i = 23; else g_assoc_n++; }
    snprintf(g_assoc[i].dev, sizeof g_assoc[0].dev, "%s", dev);
    snprintf(g_assoc[i].name, sizeof g_assoc[0].name, "%s", name);
    char js[4096];
    size_t u = (size_t)snprintf(js, sizeof js, "{");
    for (int k = 0; k < g_assoc_n && u < sizeof js; k++)
        u += (size_t)snprintf(js + u, sizeof js - u, "%s\n \"%s\": \"%s\"", k ? "," : "", g_assoc[k].dev, g_assoc[k].name);
    if (u < sizeof js) snprintf(js + u, sizeof js - u, "\n}\n");
    char path[1024];
    sw_settings_path("controller_auto.json", path, sizeof path);
    pad_write_atomic(path, js);
}
static int assoc_get(const char *dev, char *name, size_t n)   /* the controller's, else its model's (any slot) */
{
    assoc_load();
    char model[32];
    snprintf(model, sizeof model, "%s", dev);
    if (model[0] == 'j' && strlen(model) > 11) model[11] = 0;     /* j:VVVV:PPPP */
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < g_assoc_n; i++) {
            const char *d = g_assoc[i].dev;
            int hit = pass == 0 ? !strcmp(d, dev) : (dev[0] == 'j' && !strncmp(d, model, 11));
            if (hit) { snprintf(name, n, "%s", g_assoc[i].name); return 1; }
        }
    return 0;
}

static int g_fallback;                       /* reading another controller than the file's */
static ULONGLONG g_lost_at, g_next_scan, g_next_back;
static char g_applied[32], g_base_dev[32];   /* the controller whose layout is in use; the first one */
static struct { signed char pm[18][4], gm[18][4], gax[4]; int dz, swap, ily, iry, ok; } g_base;
static void auto_reset(void)                 /* the file was (re)read: its choice and layout from now */
{
    g_fallback = 0;
    g_lost_at = 0;
    g_applied[0] = 0;
    g_base.ok = 0;
    InterlockedIncrement(&g_pick_gen);
}
static void dev_read(int kind, int slot, int vid, int pid, int nth)
{
    g_dev_kind = kind; g_dev_slot = slot; g_dev_vid = vid; g_dev_pid = pid; g_dev_nth = nth;
    InterlockedIncrement(&g_pick_gen);
}
static int xinput_there(int slot)
{
    SwXinputState st;
    return g_xinput_get_state && g_xinput_get_state((DWORD)slot, &st) == 0;
}
static int cfg_there(void)
{
    if (g_cfg_kind == DEV_XINPUT) return xinput_there(g_cfg_slot);
    if (!g_joy_scanned) return 0;
    AcquireSRWLockShared(&g_joy_lock);
    int id = joy_find(g_cfg_kind, g_cfg_slot, g_cfg_vid, g_cfg_pid, g_cfg_nth);
    ReleaseSRWLockShared(&g_joy_lock);
    return id >= 0;
}
static int nearest(int *kind, int *slot)     /* same kind first, then the closest slot / id */
{
    int cfg_x = g_cfg_kind == DEV_XINPUT, ref = cfg_x ? g_cfg_slot : g_cfg_kind == DEV_JOY_ID ? g_cfg_slot : g_cfg_last_id;
    if (ref < 0) ref = 0;
    int bd = 1 << 30;
    *kind = -1;
    for (int i = 0; i < 4; i++) {
        if (cfg_x && i == g_cfg_slot) continue;
        if (!xinput_there(i)) continue;
        int d = (cfg_x ? 0 : 100) + abs(i - ref);
        if (d < bd) { bd = d; *kind = DEV_XINPUT; *slot = i; }
    }
    if (g_joy_scanned) {
        AcquireSRWLockShared(&g_joy_lock);
        int cfg_id = cfg_x ? -1 : joy_find(g_cfg_kind, g_cfg_slot, g_cfg_vid, g_cfg_pid, g_cfg_nth);
        for (int id = 0; id < 16; id++) {
            if (!g_joy[id].present || g_joy[id].xinput || g_joy_lost[id] || id == cfg_id) continue;
            int d = (cfg_x ? 100 : 0) + abs(id - ref);
            if (d < bd) { bd = d; *kind = DEV_JOY_ID; *slot = id; }
        }
        ReleaseSRWLockShared(&g_joy_lock);
    }
    return *kind >= 0;
}
static void auto_switch(int connected)
{
    if (g_cfg_kind == DEV_ANY) return;       /* any: already the first connected one */
    ULONGLONG now = GetTickCount64();
    int k, sl;
    if (g_fallback && now >= g_next_back) {  /* the chosen controller is back: read it again */
        g_next_back = now + 1000;
        if (cfg_there()) {
            dev_read(g_cfg_kind, g_cfg_slot, g_cfg_vid, g_cfg_pid, g_cfg_nth);
            g_fallback = 0;
            g_lost_at = 0;
            fprintf(stderr, "[input] the chosen controller is back\n");
            return;
        }
    }
    if (connected) { g_lost_at = 0; return; }
    if (!g_lost_at) { g_lost_at = now; return; }
    if (now - g_lost_at < 1000 || now < g_next_scan) return;
    g_next_scan = now + 1000;
    if (!nearest(&k, &sl)) return;
    dev_read(k, sl, 0, 0, 0);
    g_fallback = 1;
    g_lost_at = 0;
    g_next_back = now + 1000;
    fprintf(stderr, "[input] controller gone: reading the nearest one (%s %d)\n", k == DEV_XINPUT ? "XInput slot" : "HID id", sl);
}
static void base_keep(void)
{
    memcpy(g_base.pm, g_pm, sizeof g_pm); memcpy(g_base.gm, g_gm, sizeof g_gm); memcpy(g_base.gax, g_gax, sizeof g_gax);
    g_base.dz = g_pm_dead; g_base.swap = g_pm_swap; g_base.ily = g_pm_inv_ly; g_base.iry = g_pm_inv_ry; g_base.ok = 1;
}
static void base_restore(void)
{
    memcpy(g_pm, g_base.pm, sizeof g_pm); memcpy(g_gm, g_base.gm, sizeof g_gm); memcpy(g_gax, g_base.gax, sizeof g_gax);
    g_pm_dead = g_base.dz; g_pm_swap = g_base.swap; g_pm_inv_ly = g_base.ily; g_pm_inv_ry = g_base.iry;
}
static void auto_profile(int connected)       /* the controller in use changed: its layout */
{
    if (!connected || !g_use[0]) return;
    if (!g_applied[0]) {                      /* the first one: the files' layout is its own */
        snprintf(g_applied, sizeof g_applied, "%s", g_use);
        snprintf(g_base_dev, sizeof g_base_dev, "%s", g_use);
        return;
    }
    if (!strcmp(g_use, g_applied)) return;
    if (!strcmp(g_applied, g_base_dev)) base_keep();   /* leaving the first controller: its layout kept */
    snprintf(g_applied, sizeof g_applied, "%s", g_use);
    char name[64], msg[160];
    if (assoc_get(g_use, name, sizeof name) && profile_apply(name, 0))
        snprintf(msg, sizeof msg, "%s - profile \"%s\"", g_use_label, name);
    else if (!strcmp(g_use, g_base_dev) && g_base.ok) {
        base_restore();
        snprintf(msg, sizeof msg, "%s - your layout", g_use_label);
    } else
        snprintf(msg, sizeof msg, "%s - controller in use", g_use_label);
    fprintf(stderr, "[input] %s\n", msg);
    sw_menu_toast(msg);
}

int sw_input_poll(SwPadState *out)
{
    memset(out, 0, sizeof(*out));
#if defined(_WIN32)
    load_xinput();
    padmap_load();
    int r = poll_kind(out);
    auto_switch(r);
    auto_profile(r);
    rumble_out();
    return r;
#else
    (void)out;
    return 0;
#endif
}

#if defined(_WIN32)
static int poll_kind(SwPadState *out)
{
    switch (g_dev_kind) {
    case DEV_XINPUT: return poll_xinput(out, 0);
    case DEV_JOY_ID:
    case DEV_JOY_VIDPID: return poll_joy(out);
    default: {
        /* any: whichever kind answered last, so a HID pad is not probed
         * against empty XInput slots every frame (and the reverse) */
        static int prefer_joy;
        if (prefer_joy) {
            if (poll_joy(out)) return 1;
            memset(out, 0, sizeof *out);
            if (poll_xinput(out, 1)) { prefer_joy = 0; return 1; }
        } else {
            if (poll_xinput(out, 1)) return 1;
            memset(out, 0, sizeof *out);
            if (poll_joy(out)) { prefer_joy = 1; return 1; }
        }
        memset(out, 0, sizeof *out);
        return 0;
    }
    }
#else
    (void)out;
    return 0;
#endif
}

const char *sw_input_button_name(unsigned bit)
{
    switch (bit) {
    case 0: return "A"; case 1: return "B"; case 2: return "X"; case 3: return "Y";
    case 4: return "L"; case 5: return "R"; case 6: return "ZL"; case 7: return "ZR";
    case 8: return "Plus"; case 9: return "Minus"; case 10: return "Home";
    case 11: return "Capture"; case 12: return "L3"; case 13: return "R3";
    case 14: return "Up"; case 15: return "Down"; case 16: return "Left"; case 17: return "Right";
    default: return "?";
    }
}

void sw_input_describe(SwPadState *pad, char *buf, size_t size)
{
    size_t used = 0;
    unsigned i;
    if (!pad->connected) {
        snprintf(buf, size, "no controller");
        return;
    }
    buf[0] = 0;
    for (i = 0; i < 18; i++) {
        if (pad->buttons & (1u << i)) {
            int n = snprintf(buf + used, size - used, "%s%s",
                             used ? "+" : "", sw_input_button_name(i));
            if (n <= 0) break;
            used += (size_t)n;
            if (used >= size) break;
        }
    }
    if (!buf[0]) snprintf(buf, size, "(no buttons)");
}
