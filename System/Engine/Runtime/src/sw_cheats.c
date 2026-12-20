/* sw_cheats.c - movement cheats for the in-game menu's Cheats tab (ui/sw_overlay.cpp): fly, no clipping, speed, moon
 * jump, no fall damage, low gravity.  Game 1.0.0 (build 7FCAD279) only.
 *
 * How (found 2026-12-06 from the Lua bindings; SW_LUA_TRACE=1 SW_LUA_NAMES=1 lists them):
 *  - Every CharacterControllerComponent.* Lua binding gets its object with main 0x20b1498 (L, 1, &tmp) -> the
 *    component, and its C++ method from one shared table (a sol2 usertype userdata, upvalue 1 of the binding:
 *    0x1511d0(L, LUA_REGISTRYINDEX - 1)) as a member pointer {fn, adj} at a fixed offset per method.  Hooking the
 *    object getter gives both: every controller the scripts touch, and the table.
 *  - Methods (offset in the table): GetWorldTranslation 0x620 (this) -> q0; GetLinearVelocity 0x560 -> q0;
 *    SetVelocity 0x110 (this, const vec4 *); Warp 0x470 (this, const vec4 *pos, const quat *rot);
 *    SetGravityRate 0xb70 (this, float); SetMaxFallSpeed 0x590 (this, float); ResetFallingDistance 0xa68 (this);
 *    SetMoveRootMotionAmplifier 0x948 (this, float).
 *  - Fly / no clipping: gravity rate 0 and a Warp to the kept height each frame (no clipping also moves the player
 *    along the stick, the camera behind; an idle stick holds the place).  Speed: the game's own move of the frame is
 *    lengthened with a Warp (the root motion amplifier does not change the player's walk).  No fall damage:
 *    ResetFallingDistance each frame (also for 6 s after flying or a moon jump).
 *  - They are called from the field camera update (sw_hooks.c camauto_wrap, the game's main thread, once a frame)
 *    with the caller's registers saved: the same thread the scripts call them from.
 * The player's controller: the one nearest the camera's target among those used in the last second.
 *  - Invincible: PlayerStatusComponent keeps its invincible flags in bits 0-2 at +0x3b0 (SetInvincible 0x25c3630 sets
 *    bit n, IsInvincible tests the three); the object comes from its bool getters (main 0x23531b4, IsThrowStartable
 *    runs every frame in the field), and bit 2 is set each frame while the cheat is on.
 *  - Saved spots, get unstuck: Warp to a kept position and rotation; while cheats are on, where the player stands
 *    still on the ground is kept every 0.5 s (12 s), and unstuck goes to the newest one at least 3 s old.
 *
 * SW_CHEAT_PROBE=1: logs the table, the controllers seen and their positions every 5 s (research). */
#include "sw_rt.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#endif
#include "sw_menu.h"

int sw_hooks_install(u64 addr, void (*wrapper)(SwCpu *), void (**orig)(SwCpu *));   /* sw_hooks.c */
int sw_hooks_game_build(void);
int sw_camera_pos(float out[3]);
u64 sw_camera_obj(void);
int sw_net_mode(void);                    /* sw_net.c: online play */
void sw_net_local(const float pos[4], const float rot[4]);
int sw_net_warp_take(float pos[4], float rot[4], char *why, int n);

#define CC_SELF 0x20b1498ull      /* sol2 stack get of CharacterControllerComponent* (L, index, tracking *) */
#define LUA_UPVAL 0x1511d0ull      /* index2addr-like: (L, idx) -> the value's pointer */
enum { M_POS = 0x620, M_VEL_GET = 0x560, M_VEL_SET = 0x110, M_WARP = 0x470, M_GRAV = 0xb70, M_FALLMAX = 0x590,
       M_FALLRESET = 0xa68, M_AMP = 0x948 };

static void (*g_self_orig)(SwCpu *c);
static volatile u64 g_table;                 /* the usertype storage with the member pointers */
#define NCC 64
static struct { volatile u64 obj; volatile ULONGLONG seen; volatile LONG hits; } g_cc[NCC];
static int g_probe, g_ok;

/* ---- settings (the menu sets them; any thread) ---- */
static volatile LONG g_enabled, g_fly, g_noclip, g_nofall, g_moon, g_speed = 10, g_grav = 10;   /* speed, gravity: x10 */
static volatile LONG g_god;
static volatile LONG g_act = -1;                     /* a one-off cheat waiting for the next frame: act * 4 + slot */
static struct { float pos[4], rot[4]; int ok; } g_spot[3];
int  sw_cheat_spot_saved(int slot) { return slot >= 0 && slot < 3 && g_spot[slot].ok; }
void sw_cheat_do(int act, int slot) { InterlockedExchange(&g_act, act * 4 + (slot & 3)); }
int  sw_cheat_available(void) { return g_ok; }
int  sw_cheat_get(int k)
{
    switch (k) {
    case SW_CHEAT_ENABLED: return g_enabled;
    case SW_CHEAT_FLY: return g_fly;
    case SW_CHEAT_NOCLIP: return g_noclip;
    case SW_CHEAT_NOFALL: return g_nofall;
    case SW_CHEAT_MOONJUMP: return g_moon;
    case SW_CHEAT_SPEED: return g_speed;
    case SW_CHEAT_GRAVITY: return g_grav;
    case SW_CHEAT_GOD: return g_god;
    }
    return 0;
}
void sw_cheat_set(int k, int v)
{
    switch (k) {
    case SW_CHEAT_ENABLED: InterlockedExchange(&g_enabled, v != 0); break;
    case SW_CHEAT_FLY: InterlockedExchange(&g_fly, v != 0); break;
    case SW_CHEAT_NOCLIP: InterlockedExchange(&g_noclip, v != 0); break;
    case SW_CHEAT_NOFALL: InterlockedExchange(&g_nofall, v != 0); break;
    case SW_CHEAT_MOONJUMP: InterlockedExchange(&g_moon, v != 0); break;
    case SW_CHEAT_SPEED: InterlockedExchange(&g_speed, v < 5 ? 5 : v > 100 ? 100 : v); break;
    case SW_CHEAT_GRAVITY: InterlockedExchange(&g_grav, v < 0 ? 0 : v > 30 ? 30 : v); break;
    case SW_CHEAT_GOD: InterlockedExchange(&g_god, v != 0); break;
    }
}

/* ---- calling the game's methods from a hook ---- */
typedef struct { u64 x[31], sp; u8 nf, zf, cf, vf; sw_v128 v[32]; } Saved;
static void save(const SwCpu *c, Saved *s)
{
    memcpy(s->x, c->x, sizeof s->x); s->sp = c->sp;
    s->nf = c->nf; s->zf = c->zf; s->cf = c->cf; s->vf = c->vf;
    memcpy(s->v, c->v, sizeof s->v);
}
static void restore(SwCpu *c, const Saved *s)
{
    memcpy(c->x, s->x, sizeof s->x); c->sp = s->sp;
    c->nf = s->nf; c->zf = s->zf; c->cf = s->cf; c->vf = s->vf;
    memcpy(c->v, s->v, sizeof c->v);
}
/* the member pointer at the table + off, for obj: the function and the adjusted this (0: none) */
static u64 method(u64 obj, int off, u64 *self)
{
    u64 t = g_table;
    if (!t || !obj) return 0;
    u64 fn = *(const u64 *)(uintptr_t)(t + off), adj = *(const u64 *)(uintptr_t)(t + off + 8);
    u64 me = obj + (u64)((s64)adj >> 1);
    if (adj & 1) fn = *(const u64 *)(uintptr_t)(*(const u64 *)(uintptr_t)me + fn);
    *self = me;
    return fn;
}
static int call_vec(SwCpu *c, u64 obj, int off, float out[4])        /* (this) -> q0 */
{
    u64 me, fn = method(obj, off, &me);
    if (!fn) return 0;
    c->x[0] = me;
    sw_call(c, fn);
    memcpy(out, c->v[0].f, 16);
    return 1;
}
static void call_f(SwCpu *c, u64 obj, int off, float v)              /* (this, float) */
{
    u64 me, fn = method(obj, off, &me);
    if (!fn) return;
    c->x[0] = me;
    memset(&c->v[0], 0, sizeof c->v[0]);
    c->v[0].f[0] = v;
    sw_call(c, fn);
}
static void call_0(SwCpu *c, u64 obj, int off)                       /* (this) */
{
    u64 me, fn = method(obj, off, &me);
    if (!fn) return;
    c->x[0] = me;
    sw_call(c, fn);
}
static void call_p(SwCpu *c, u64 obj, int off, const float a[4], const float b[4])   /* (this, vec4 *, quat *) */
{
    u64 me, fn = method(obj, off, &me);
    if (!fn) return;
    c->sp -= 0x40;                                        /* the vectors on the guest stack */
    float *pa = (float *)(uintptr_t)(c->sp), *pb = (float *)(uintptr_t)(c->sp + 0x10);
    memcpy(pa, a, 16);
    if (b) memcpy(pb, b, 16);
    c->x[0] = me;
    c->x[1] = c->sp;
    c->x[2] = b ? c->sp + 0x10 : 0;
    sw_call(c, fn);
}

/* ---- the object getter: every controller the scripts use, and the method table ---- */
static void self_wrap(SwCpu *c)
{
    if (!g_table) {                                       /* upvalue 1 of the binding running now */
        Saved s;
        save(c, &s);
        c->x[1] = (u64)(u32)0xfff0b9d6u;
        sw_call(c, LUA_UPVAL);
        u64 t = c->x[0];
        restore(c, &s);
        u64 fn = t ? *(const u64 *)(uintptr_t)(t + M_POS) : 0;
        if (fn >= 0x100000 && fn < 0x4400000) {           /* a member pointer into main: the table */
            g_table = t;
            fprintf(stderr, "[cheats] method table 0x%llx (GetWorldTranslation 0x%llx)\n", (unsigned long long)t,
                    (unsigned long long)fn);
        }
    }
    g_self_orig(c);
    u64 obj = c->x[0];
    if (!obj) return;
    ULONGLONG now = GetTickCount64();
    int free_i = -1, old_i = 0;
    for (int i = 0; i < NCC; i++) {
        if (g_cc[i].obj == obj) { g_cc[i].seen = now; InterlockedIncrement(&g_cc[i].hits); return; }
        if (!g_cc[i].obj && free_i < 0) free_i = i;
        if (g_cc[i].seen < g_cc[old_i].seen) old_i = i;
    }
    int i = free_i >= 0 ? free_i : old_i;
    g_cc[i].hits = 1;
    g_cc[i].seen = now;
    g_cc[i].obj = obj;
}

/* ---- the player's status (PlayerStatusComponent): its bool getters (main 0x23531b4: L, member pointer; the object is
 * argument 1, a userdata holding the pointer at its 8-aligned start) run about every frame (IsThrowStartable): the
 * object, and the usertype's table (upvalue 1, as above) ---- */
#define PS_CALL 0x23531b4ull
enum { PS_THROWOK = 0xb0, PS_SETINV = 0xf8, PS_RESETINV = 0x110, PS_ISINV = 0x128 };
static void (*g_ps_orig)(SwCpu *c);
static volatile u64 g_ps_table, g_ps_obj;
static volatile ULONGLONG g_ps_seen;
static void ps_wrap(SwCpu *c)
{
    u64 obj = 0, mp = c->x[1];
    {
        Saved s;
        save(c, &s);
        c->x[1] = 1;
        sw_call(c, LUA_UPVAL);
        u64 ud = c->x[0];
        restore(c, &s);
        if (ud) obj = *(const u64 *)(uintptr_t)(ud + ((0 - ud) & 7));
    }
    if (!g_ps_table) {
        Saved s;
        save(c, &s);
        c->x[1] = (u64)(u32)0xfff0b9d6u;
        sw_call(c, LUA_UPVAL);
        u64 t = c->x[0];
        restore(c, &s);
        if (t && mp == t + PS_THROWOK) {
            g_ps_table = t;
            fprintf(stderr, "[cheats] status table 0x%llx: SetInvincible 0x%llx/%llx ResetInvincible 0x%llx/%llx "
                    "IsInvincible 0x%llx/%llx\n", (unsigned long long)t,
                    (unsigned long long)*(u64 *)(uintptr_t)(t + PS_SETINV), (unsigned long long)*(u64 *)(uintptr_t)(t + PS_SETINV + 8),
                    (unsigned long long)*(u64 *)(uintptr_t)(t + PS_RESETINV), (unsigned long long)*(u64 *)(uintptr_t)(t + PS_RESETINV + 8),
                    (unsigned long long)*(u64 *)(uintptr_t)(t + PS_ISINV), (unsigned long long)*(u64 *)(uintptr_t)(t + PS_ISINV + 8));
        }
    }
    if (g_ps_table && mp == g_ps_table + PS_THROWOK && obj) {
        if (obj != g_ps_obj) fprintf(stderr, "[cheats] player status 0x%llx\n", (unsigned long long)obj);
        g_ps_obj = obj;
        g_ps_seen = GetTickCount64();
    }
    g_ps_orig(c);
}

void sw_cheats_init(void)
{
    g_probe = getenv("SW_CHEAT_PROBE") != NULL;
    if (sw_hooks_game_build() != 100) {
        fprintf(stderr, "[cheats] movement cheats: game 1.0.0 only\n");
        return;
    }
    if (!sw_hooks_install(CC_SELF, self_wrap, &g_self_orig)) { fprintf(stderr, "[cheats] no hook: off\n"); return; }
    g_ok = 1;
    if (!sw_hooks_install(PS_CALL, ps_wrap, &g_ps_orig)) fprintf(stderr, "[cheats] no status hook: no invincibility\n");
    fprintf(stderr, "[cheats] movement cheats ready (Cheats tab of the game menu)\n");
}

/* ---- input (sw_hid.c, every pad poll): the left stick, and L3 / R3 as up / down ---- */
#define B_UP (1ull << 4)                                   /* left stick click */
#define B_DOWN (1ull << 5)                                 /* right stick click */
static volatile LONG64 g_btn;
static volatile LONG g_lx, g_ly;
static double g_test_t0 = -1, g_test_up0, g_test_up1, g_test_lx, g_test_ly, g_test_st0, g_test_st1, g_test_w0 = -1, g_test_w1;
static int g_test;
static double g_test_spot0 = -1, g_test_spot1 = -1, g_test_unstuck = -1;   /* SW_CHEATS spot=<save s>,<go s> unstuck=<s> */
u64 sw_cheats_input(u64 b, int *plx, int *ply)
{
    if (g_test && g_test_w0 >= 0 && g_test_t0 >= 0) {     /* test walk=: the game's own stick forward */
        LARGE_INTEGER t, f;
        QueryPerformanceCounter(&t); QueryPerformanceFrequency(&f);
        double tt = (double)t.QuadPart / (double)f.QuadPart - g_test_t0;
        if (tt >= g_test_w0 && tt < g_test_w1) *ply = 32767;
    }
    int lx = *plx, ly = *ply;
    InterlockedExchange64(&g_btn, (LONG64)b);
    InterlockedExchange(&g_lx, lx);
    InterlockedExchange(&g_ly, ly);
    if (g_ok && g_enabled && (g_fly || g_noclip || g_moon)) b &= ~(B_UP | B_DOWN);   /* not crouch / camera reset */
    return b;
}

/* SW_CHEATS=fly,noclip,nofall,moon,speed=20,gravity=5,up=<s>-<s>,stick=<x>,<y>,<s>-<s> (tests: on at the first field
 * frame; up / stick: held between those seconds after it) */
static void test_init(void)
{
    const char *e = getenv("SW_CHEATS");
    if (!e) return;
    const char *q;
    g_test = 1;
    g_enabled = 1;
    if (strstr(e, "fly")) g_fly = 1;
    if (strstr(e, "noclip")) g_noclip = 1;
    if (strstr(e, "nofall")) g_nofall = 1;
    if (strstr(e, "moon")) g_moon = 1;
    if (strstr(e, "god")) g_god = 1;
    if ((q = strstr(e, "spot="))) sscanf(q + 5, "%lf,%lf", &g_test_spot0, &g_test_spot1);
    if ((q = strstr(e, "unstuck="))) g_test_unstuck = atof(q + 8);
    if ((q = strstr(e, "speed="))) g_speed = atoi(q + 6);
    if ((q = strstr(e, "gravity="))) g_grav = atoi(q + 8);
    if ((q = strstr(e, "walk="))) sscanf(q + 5, "%lf-%lf", &g_test_w0, &g_test_w1);
    if ((q = strstr(e, "up="))) sscanf(q + 3, "%lf-%lf", &g_test_up0, &g_test_up1);
    if ((q = strstr(e, "stick="))) sscanf(q + 6, "%lf,%lf,%lf-%lf", &g_test_lx, &g_test_ly, &g_test_st0, &g_test_st1);
    fprintf(stderr, "[cheats] test: %s\n", e);
}

/* ---- once a frame, the field camera update (main thread) ---- */
static u64 g_player;
static float g_fly_y, g_hold_x, g_hold_z;                 /* fly / noclip: the height kept; where it hovers */
static int g_holding;
static int g_was_free, g_was_amp, g_was_grav;              /* what to put back when switched off */
static ULONGLONG g_safe_until;                             /* falling distance reset until then (after flying) */
static LARGE_INTEGER g_last_t, g_qpf;
static float g_prev[4];                                    /* speed: where the player was last frame */
static int g_have_prev;
static int g_god_set;                                      /* invincible: our bit is set */
#define GOD_BIT 4ull                                       /* PlayerStatusComponent +0x3b0: invincible bits 0-2 */
#define NSAFE 24
static struct { float pos[4], rot[4]; ULONGLONG at; } g_safe[NSAFE];   /* where the player stood, every 0.5 s */
static int g_safe_n;
static ULONGLONG g_safe_next;
static float g_safe_last_y;

/* invincible: the player status object (ps_wrap) is used every frame in the field; only then is it written */
static void god_tick(int on)
{
    u64 o = g_ps_obj;
    if (!o || GetTickCount64() - g_ps_seen > 1000) { if (!on) g_god_set = 0; return; }
    volatile u64 *f = (volatile u64 *)(uintptr_t)(o + 0x3b0);
    if (on) {
        if (!g_god_set) fprintf(stderr, "[cheats] invincible on (status 0x%llx flags 0x%llx)\n", (unsigned long long)o,
                                (unsigned long long)(*f | GOD_BIT));
        *f |= GOD_BIT; g_god_set = 1;
    }
    else if (g_god_set) { *f &= ~GOD_BIT; g_god_set = 0; }
}
static void warp_to(SwCpu *c, u64 pl, const float p[4], const float r[4])
{
    float zero[4] = {0, 0, 0, 0};
    call_p(c, pl, M_VEL_SET, zero, NULL);
    call_p(c, pl, M_WARP, p, r);
    call_0(c, pl, M_FALLRESET);
    if (g_fly || g_noclip) { g_fly_y = p[1]; g_holding = 0; }
}

static u64 find_player(SwCpu *c, float cam[3])
{
    ULONGLONG now = GetTickCount64();
    u64 best = 0;
    float bd = 1e30f;
    for (int i = 0; i < NCC; i++) {
        u64 o = g_cc[i].obj;
        if (!o || now - g_cc[i].seen > 1500) continue;
        float p[4];
        if (!call_vec(c, o, M_POS, p)) continue;
        float dx = p[0] - cam[0], dy = p[1] - cam[1], dz = p[2] - cam[2], d = dx * dx + dy * dy + dz * dz;
        if (g_probe)
            fprintf(stderr, "[cheats] controller 0x%llx hits %ld pos %.2f %.2f %.2f (%.2f m from the camera)\n",
                    (unsigned long long)o, (long)g_cc[i].hits, p[0], p[1], p[2], sqrtf(d));
        if (d < bd) { bd = d; best = o; }
    }
    return bd < 30.0f * 30.0f ? best : 0;
}
static int seen_recently(u64 o)
{
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < NCC; i++) if (g_cc[i].obj == o) return now - g_cc[i].seen < 400;
    return 0;
}

void sw_cheats_tick(SwCpu *c)
{
    if (!g_ok || !g_table) return;
    static int tested;
    if (!tested) { tested = 1; test_init(); QueryPerformanceFrequency(&g_qpf); }
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    double dt = g_last_t.QuadPart ? (double)(t.QuadPart - g_last_t.QuadPart) / (double)g_qpf.QuadPart : 1.0 / 30;
    g_last_t = t;
    dt = dt > 0.1 ? 0.1 : dt < 0.001 ? 0.001 : dt;
    if (g_test && g_test_t0 < 0) g_test_t0 = (double)t.QuadPart / (double)g_qpf.QuadPart;
    double tt = g_test ? (double)t.QuadPart / (double)g_qpf.QuadPart - g_test_t0 : 0;

    int en = g_enabled != 0;
    int fly = en && (g_fly || g_noclip), noclip = en && g_noclip, moon = en && g_moon && !fly;
    int amp = en && g_speed != 10, grav = en && g_grav != 10;
    ULONGLONG now = GetTickCount64();
    if (g_god_set && !(en && g_god)) god_tick(0);
    if (en && g_god) god_tick(1);
    int act = g_act;
    if (act >= 0 && !en) { InterlockedExchange(&g_act, -1); act = -1; }
    if (g_test && en) {                                    /* SW_CHEATS spot= / unstuck=: the menu's buttons */
        static int sdone, gdone, udone;
        if (!sdone && g_test_spot0 >= 0 && tt >= g_test_spot0) { sdone = 1; act = SW_CHEAT_SAVE_SPOT * 4; }
        else if (!gdone && g_test_spot1 >= 0 && tt >= g_test_spot1) { gdone = 1; act = SW_CHEAT_GO_SPOT * 4; }
        else if (!udone && g_test_unstuck >= 0 && tt >= g_test_unstuck) { udone = 1; act = SW_CHEAT_UNSTUCK * 4; }
        if (act >= 0) InterlockedExchange(&g_act, act);
    }
    int busy = fly || moon || amp || grav || (en && g_nofall) || g_was_free || g_was_amp || g_was_grav ||
               now < g_safe_until || en || act >= 0 || sw_net_mode();
    static ULONGLONG next_find, next_probe;
    int probe_now = g_probe && now >= next_probe;
    if (!busy && !probe_now) { g_player = 0; return; }
    static int mp_probe = -1;
    if (mp_probe < 0) mp_probe = getenv("SW_MP_PROBE") != NULL;
    Saved s;
    save(c, &s);
    if (now >= next_find || !g_player || probe_now) {
        float cam[3];
        next_find = now + 1000;
        if (probe_now) next_probe = now + (g_test ? 500 : 2000);
        g_player = sw_camera_pos(cam) ? find_player(c, cam) : 0;
    }
    u64 pl = g_player;
    if (!pl || !seen_recently(pl)) { sw_net_local(NULL, NULL); restore(c, &s); return; }   /* loading, a cut scene: the player is not in use */

    u64 btn = (u64)g_btn;
    float lx = g_lx / 32767.0f, ly = g_ly / 32767.0f;
    if (g_test) {
        if (tt >= g_test_up0 && tt < g_test_up1) btn |= B_UP;
        if (tt >= g_test_st0 && tt < g_test_st1) { lx = (float)g_test_lx; ly = (float)g_test_ly; }
    }
    float speed = g_speed / 10.0f;
    float pos[4], rot[4];
    call_vec(c, pl, M_POS, pos);
    if (sw_net_mode()) {                                   /* online play: our place for the partner; "go to partner" */
        float r[4], wp[4], wr[4];
        char why[96];
        call_vec(c, pl, 0x650, r);
        sw_net_local(pos, r);
        int w = sw_net_warp_take(wp, wr, why, sizeof why);
        if (w > 0) { warp_to(c, pl, wp, wr); memcpy(pos, wp, sizeof pos); g_safe_until = now + 6000; g_safe_n = 0; }
        if (w) { sw_menu_toast(why); fprintf(stderr, "[mp] %s\n", why); }
    }
    if (mp_probe) {                                        /* SW_MP_PROBE=1: camera numbers next to the player's place */
        static ULONGLONG next;
        u64 cam = sw_camera_obj();
        if (cam && now >= next) {
            next = now + 2000;
            const float *f = (const float *)(uintptr_t)cam;
            fprintf(stderr, "[mp-probe] player %.2f %.2f %.2f cam", pos[0], pos[1], pos[2]);
            for (int i = 4; i < 64; i++) fprintf(stderr, "%s%g", i % 4 ? " " : " | ", (double)f[i]);
            fprintf(stderr, "\n");
        }
    }

    if (act >= 0 && InterlockedCompareExchange(&g_act, -1, act) == act) {   /* a one-off cheat from the menu */
        int a = act / 4, slot = act & 3;
        char msg[96];
        msg[0] = 0;
        if (a == SW_CHEAT_SAVE_SPOT && slot < 3) {
            memcpy(g_spot[slot].pos, pos, sizeof pos);
            call_vec(c, pl, 0x650, g_spot[slot].rot);
            g_spot[slot].ok = 1;
            snprintf(msg, sizeof msg, "Spot %d saved", slot + 1);
        } else if (a == SW_CHEAT_GO_SPOT && slot < 3) {
            if (g_spot[slot].ok) {
                warp_to(c, pl, g_spot[slot].pos, g_spot[slot].rot);
                memcpy(pos, g_spot[slot].pos, sizeof pos);
                g_safe_until = now + 6000;
                g_safe_n = 0;
                snprintf(msg, sizeof msg, "Back at spot %d", slot + 1);
            } else snprintf(msg, sizeof msg, "Spot %d is empty: save it first", slot + 1);
        } else if (a == SW_CHEAT_UNSTUCK) {
            int k = -1;                                    /* the newest place at least 3 s old */
            for (int i = g_safe_n - 1; i >= 0; i--) if (now - g_safe[i].at >= 3000) { k = i; break; }
            if (k < 0 && g_safe_n) k = 0;
            if (k >= 0) {
                warp_to(c, pl, g_safe[k].pos, g_safe[k].rot);
                memcpy(pos, g_safe[k].pos, sizeof pos);
                g_safe_until = now + 6000;
                g_safe_n = k;                              /* the places after it led here: forgotten */
                snprintf(msg, sizeof msg, "Back where you last stood");
            } else snprintf(msg, sizeof msg, "No safe place known yet: walk a few steps first");
        }
        if (msg[0]) { sw_menu_toast(msg); fprintf(stderr, "[cheats] %s (%.2f %.2f %.2f)\n", msg, pos[0], pos[1], pos[2]); }
    }
    if (en && !fly && !(moon && (btn & B_UP)) && now >= g_safe_next) {   /* get unstuck: where the player stands still on the ground */
        float vel[4];
        g_safe_next = now + 500;
        call_vec(c, pl, M_VEL_GET, vel);
        if (fabsf(vel[1]) < 0.5f && fabsf(pos[1] - g_safe_last_y) < 0.25f) {
            if (g_safe_n == NSAFE) { memmove(g_safe, g_safe + 1, sizeof g_safe[0] * (NSAFE - 1)); g_safe_n--; }
            memcpy(g_safe[g_safe_n].pos, pos, sizeof pos);
            call_vec(c, pl, 0x650, g_safe[g_safe_n].rot);
            g_safe[g_safe_n].at = now;
            g_safe_n++;
        }
        g_safe_last_y = pos[1];
    }

    if (fly) {
        if (!g_was_free) { g_fly_y = pos[1]; g_was_free = 1; g_holding = 0; }
        call_f(c, pl, M_GRAV, 0.0f);
        float v = 8.0f * speed * (float)dt;               /* up / down: 8 m/s */
        if (btn & B_UP) g_fly_y += v;
        if (btn & B_DOWN) g_fly_y -= v;
        float np[4] = {pos[0], g_fly_y, pos[2], pos[3]};
        float m0 = sqrtf(lx * lx + ly * ly);
        if (m0 > 0.2f) g_holding = 0;                      /* stick idle: hover in place (the air keeps no drift) */
        else {
            if (!g_holding) { g_hold_x = pos[0]; g_hold_z = pos[2]; g_holding = 1; }
            np[0] = g_hold_x; np[2] = g_hold_z;
        }
        if (noclip) {                                      /* through everything: moved by the stick, the camera behind */
            float cam[3];
            float m = sqrtf(lx * lx + ly * ly);
            if (m > 0.2f && sw_camera_pos(cam)) {
                float fx = pos[0] - cam[0], fz = pos[2] - cam[2], fl = sqrtf(fx * fx + fz * fz);
                if (fl > 0.01f) {
                    fx /= fl; fz /= fl;
                    float rx = -fz, rz = fx;               /* the camera's right */
                    float step = 10.0f * speed * (float)dt * (m > 1 ? 1 : m) / m;
                    np[0] += (fx * ly + rx * lx) * step;
                    np[2] += (fz * ly + rz * lx) * step;
                }
            }
        }
        float zero[4] = {0, 0, 0, 0};
        call_p(c, pl, M_VEL_SET, zero, NULL);
        call_vec(c, pl, 0x650, rot);                       /* GetWorldRotation: kept */
        call_p(c, pl, M_WARP, np, rot);
        call_0(c, pl, M_FALLRESET);
    } else if (g_was_free) {
        g_was_free = 0;
        call_f(c, pl, M_GRAV, 1.0f);
        g_safe_until = now + 6000;                         /* the landing does not hurt */
    }
    if (moon && (btn & B_UP)) {                            /* moon jump: up while it is held */
        float np[4] = {pos[0], pos[1] + 10.0f * (float)dt, pos[2], pos[3]};
        float zero[4] = {0, 0, 0, 0};
        call_p(c, pl, M_VEL_SET, zero, NULL);
        call_vec(c, pl, 0x650, rot);
        call_p(c, pl, M_WARP, np, rot);
        g_safe_until = now + 6000;
    }
    if ((en && g_nofall) || now < g_safe_until) call_0(c, pl, M_FALLRESET);
    /* speed: the game's own move this frame (its direction, its collision), made speed times as long */
    if (amp && !fly && g_have_prev) {
        float dx = pos[0] - g_prev[0], dz = pos[2] - g_prev[2], d2 = dx * dx + dz * dz;
        if (d2 > 1e-6f && d2 < 4.0f) {                     /* moving, and not a warp of the game's */
            float np[4] = {pos[0] + dx * (speed - 1), pos[1], pos[2] + dz * (speed - 1), pos[3]};
            call_vec(c, pl, 0x650, rot);
            call_p(c, pl, M_WARP, np, rot);
            memcpy(pos, np, sizeof np);
        }
    }
    memcpy(g_prev, pos, sizeof g_prev);
    g_have_prev = amp && !fly;
    g_was_amp = 0;
    if (!fly) {
        if (grav) { call_f(c, pl, M_GRAV, g_grav / 10.0f); g_was_grav = 1; }
        else if (g_was_grav) { call_f(c, pl, M_GRAV, 1.0f); g_was_grav = 0; }
    }
    if (g_probe && probe_now) {
        float p2[4];
        call_vec(c, pl, M_POS, p2);
        fprintf(stderr, "[cheats] t=%.1f player %.2f %.2f %.2f%s%s\n", tt, p2[0], p2[1], p2[2], fly ? " fly" : "",
                (btn & B_UP) ? " up" : "");
    }
    restore(c, &s);
}
