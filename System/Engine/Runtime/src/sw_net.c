/* sw_net.c - online / LAN play, step 1: presence (direct connect, two games, UDP).
 *
 * The host listens on a UDP port; the guest sends to host:port.  Both send their player's position, rotation, area
 * and name 20 times a second.  The partner shows as a marker with name and distance (ui/sw_overlay.cpp), and the
 * in-game menu's Online tab can warp you to them when you are in the same area (sw_cheats.c does the warp: it owns
 * the player's character controller).
 *
 *   SW_MP=host[:port]            host (default port 27630; over the internet the host forwards that UDP port)
 *   SW_MP=join:<address>[:port]  join a host (IPv4 address or name)
 *   SW_MP_NAME=<name>            the name the partner sees (default "Player")
 *   SW_MP_PROBE=1                research: camera and player numbers every 2 s (sw_cheats.c)
 *   SW_MP_WARP_AT=<s>            test: "Go to partner" once, s seconds after the partner is first heard
 * The Online tab can also start hosting without the launcher.
 *
 * The area: the game streams field/model/pack/ha_areaNN*.gfpak for the region it is in (00 Jubilife Village,
 * 01 Obsidian Fieldlands, 02 Crimson Mirelands, 03 Cobalt Coastlands, 04 Coronet Highlands, 05 Alabaster Icelands);
 * sw_romfs.c passes every read file's path to sw_net_file_read.
 * shortcut: one partner, IPv4 only, no NAT punch-through; a lobby / relay server comes with more players. */
#include "sw_rt.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#pragma comment(lib, "ws2_32.lib")   /* Windows only, like the rest of the runtime */

#define MP_MAGIC 0x504D534Cu   /* "LSMP" */
#define MP_VER 1
#define MP_PORT 27630
#define MP_TIMEOUT_MS 5000
enum { P_STATE = 1, P_BYE = 2 };
enum { F_INFIELD = 1 };

#pragma pack(push, 1)
typedef struct {
    u32 magic;
    u8 ver, type, flags, pad;
    u32 seq, t_ms, echo_ms, echo_hold;   /* ping: the sender's clock, the partner's last t_ms and how long it was held */
    float pos[3], rot[4];
    char area[12], name[20];
} Pkt;
#pragma pack(pop)

static CRITICAL_SECTION g_lock;
static volatile LONG g_inited, g_mode;            /* 0 off, 1 host, 2 join */
static SOCKET g_sock = INVALID_SOCKET;
static HANDLE g_thread;
static volatile LONG g_stop;
static struct sockaddr_in g_peer;                 /* the partner (join: the host) */
static int g_have_peer;                           /* host: a partner has been heard */
static ULONGLONG g_heard;                         /* when the partner was last heard */
static char g_status[128] = "Off";
static char g_name[20] = "Player";
static volatile char g_area[12];                  /* ours, from the file reads */
static struct { float pos[4], rot[4]; int ok; } g_local;
/* the partner: the last two states and when they came, for a smooth marker */
static struct { float pos[3], rot[4], prev[3]; ULONGLONG t, tprev; int ok, infield, ver_bad; char area[12], name[20]; u32 seq; } g_rem;
static u32 g_echo_t; static ULONGLONG g_echo_at;   /* the partner's last t_ms, when it came */
static int g_rtt = -1;
static volatile LONG g_warp_req;

void sw_net_warp_request(void);
static void lock(void) { EnterCriticalSection(&g_lock); }
static void unlock(void) { LeaveCriticalSection(&g_lock); }
static void set_status(const char *s) { lock(); snprintf(g_status, sizeof g_status, "%s", s); unlock(); }
static void clean_str(char *s, size_t n)       /* from the network: ends in a NUL, printable ASCII only */
{
    s[n - 1] = 0;
    for (char *p = s; *p; p++) if ((unsigned char)*p < 32 || (unsigned char)*p > 126) *p = '?';
}
static int finite3(const float *v, int n) { for (int i = 0; i < n; i++) if (!isfinite(v[i]) || fabsf(v[i]) > 1e6f) return 0; return 1; }

void sw_net_file_read(const char *path)
{
    const char *p = strstr(path, "ha_area");
    if (!p || !strstr(p, ".gfpak") || p[7] < '0' || p[7] > '9' || p[8] < '0' || p[8] > '9') return;
    if (p > path && p[-1] != '/' && p[-1] != '\\') return;
    if (g_area[7] == p[7] && g_area[8] == p[8]) return;
    char a[12] = {0};
    memcpy(a, p, 9);
    memcpy((char *)g_area, a, sizeof a);
    fprintf(stderr, "[mp] area %s\n", a);
}

void sw_net_local(const float pos[4], const float rot[4])   /* the game thread, once a frame; NULL: not in the field */
{
    if (!g_mode) return;
    lock();
    g_local.ok = pos != NULL;
    if (pos) memcpy(g_local.pos, pos, sizeof g_local.pos), memcpy(g_local.rot, rot, sizeof g_local.rot);
    unlock();
}

static void send_pkt(int type)
{
    Pkt k;
    static u32 seq;
    memset(&k, 0, sizeof k);
    k.magic = MP_MAGIC; k.ver = MP_VER; k.type = (u8)type; k.seq = ++seq;
    ULONGLONG now = GetTickCount64();
    k.t_ms = (u32)now;
    lock();
    k.echo_ms = g_echo_t; k.echo_hold = g_echo_at ? (u32)(now - g_echo_at) : 0;
    if (g_local.ok) { k.flags |= F_INFIELD; memcpy(k.pos, g_local.pos, sizeof k.pos); memcpy(k.rot, g_local.rot, sizeof k.rot); }
    memcpy(k.name, g_name, sizeof k.name);
    struct sockaddr_in to = g_peer;
    int have = g_mode == 2 || g_have_peer;
    unlock();
    memcpy(k.area, (const char *)g_area, sizeof k.area);
    if (have) sendto(g_sock, (const char *)&k, sizeof k, 0, (struct sockaddr *)&to, sizeof to);
}

static void on_packet(const Pkt *k, const struct sockaddr_in *from)
{
    ULONGLONG now = GetTickCount64();
    lock();
    if (g_mode == 1 && g_have_peer && (from->sin_addr.s_addr != g_peer.sin_addr.s_addr || from->sin_port != g_peer.sin_port)) {
        unlock();                                  /* host: one partner; others are ignored */
        return;
    }
    if (g_mode == 2 && (from->sin_addr.s_addr != g_peer.sin_addr.s_addr || from->sin_port != g_peer.sin_port)) { unlock(); return; }
    if (k->ver != MP_VER) { g_rem.ver_bad = 1; unlock(); return; }
    if (k->type == P_BYE) { g_have_peer = g_mode == 1 ? 0 : g_have_peer; g_rem.ok = 0; g_heard = 0; unlock(); return; }
    if (g_mode == 1 && !g_have_peer) { g_peer = *from; g_have_peer = 1; }
    if (g_rem.ok && (int)(k->seq - g_rem.seq) <= 0) { unlock(); return; }   /* old or repeated */
    g_heard = now;
    g_rem.ver_bad = 0;
    g_echo_t = k->t_ms; g_echo_at = now;
    if (k->echo_ms) {
        int rtt = (int)((u32)now - k->echo_ms - k->echo_hold);
        if (rtt >= 0 && rtt < 10000) g_rtt = g_rtt < 0 ? rtt : (g_rtt * 3 + rtt) / 4;
    }
    int inf = (k->flags & F_INFIELD) && finite3(k->pos, 3) && finite3(k->rot, 4);
    if (inf) {
        if (g_rem.ok && g_rem.infield) { memcpy(g_rem.prev, g_rem.pos, sizeof g_rem.prev); g_rem.tprev = g_rem.t; }
        else { memcpy(g_rem.prev, k->pos, sizeof g_rem.prev); g_rem.tprev = now; }
        memcpy(g_rem.pos, k->pos, sizeof g_rem.pos); memcpy(g_rem.rot, k->rot, sizeof g_rem.rot);
    }
    g_rem.t = now;
    g_rem.infield = inf;
    g_rem.seq = k->seq;
    memcpy(g_rem.area, k->area, sizeof g_rem.area); clean_str(g_rem.area, sizeof g_rem.area);
    memcpy(g_rem.name, k->name, sizeof g_rem.name); clean_str(g_rem.name, sizeof g_rem.name);
    g_rem.ok = 1;
    unlock();
}

static DWORD WINAPI net_thread(LPVOID arg)
{
    (void)arg;
    ULONGLONG next_send = 0, warp_at = 0;
    const char *wa = getenv("SW_MP_WARP_AT");
    while (!g_stop) {
        fd_set rd; FD_ZERO(&rd); FD_SET(g_sock, &rd);
        struct timeval tv = {0, 10000};
        if (select(0, &rd, NULL, NULL, &tv) > 0) {
            Pkt k; struct sockaddr_in from; int fl = sizeof from;
            int n = recvfrom(g_sock, (char *)&k, sizeof k, 0, (struct sockaddr *)&from, &fl);
            if (n == (int)sizeof k && k.magic == MP_MAGIC) on_packet(&k, &from);
        }
        ULONGLONG now = GetTickCount64();
        if (now >= next_send) { next_send = now + 50; send_pkt(P_STATE); }
        if (wa && !warp_at && g_rem.ok) warp_at = now + (ULONGLONG)(atof(wa) * 1000);
        if (wa && warp_at && now >= warp_at) { wa = NULL; fprintf(stderr, "[mp] test: go to partner\n"); sw_net_warp_request(); }
        lock();
        if (g_rem.ok && now - g_heard > MP_TIMEOUT_MS) { g_rem.ok = 0; if (g_mode == 1) g_have_peer = 0; g_rtt = -1; }
        unlock();
    }
    return 0;
}

static int start(int mode, const char *addr, int port)
{
    if (!InterlockedCompareExchange(&g_inited, 1, 0)) InitializeCriticalSection(&g_lock);
    if (g_mode) return 1;
    WSADATA w;
    if (WSAStartup(MAKEWORD(2, 2), &w)) { set_status("Network not available"); return 0; }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) { set_status("Network not available"); return 0; }
    struct sockaddr_in me; memset(&me, 0, sizeof me);
    me.sin_family = AF_INET; me.sin_addr.s_addr = htonl(INADDR_ANY); me.sin_port = htons((u16)(mode == 1 ? port : 0));
    char msg[128];
    if (bind(s, (struct sockaddr *)&me, sizeof me)) {
        snprintf(msg, sizeof msg, "Port %d is in use (another game hosting?)", port);
        closesocket(s); set_status(msg); return 0;
    }
    { BOOL f = FALSE; DWORD r; WSAIoctl(s, _WSAIOW(IOC_VENDOR, 12), &f, sizeof f, NULL, 0, &r, NULL, NULL); }   /* SIO_UDP_CONNRESET off: an unreachable partner does not break recvfrom */
    memset(&g_peer, 0, sizeof g_peer);
    if (mode == 2) {
        struct addrinfo hint, *res = NULL; char ps[8];
        memset(&hint, 0, sizeof hint); hint.ai_family = AF_INET; hint.ai_socktype = SOCK_DGRAM;
        snprintf(ps, sizeof ps, "%d", port);
        if (getaddrinfo(addr, ps, &hint, &res) || !res) {
            snprintf(msg, sizeof msg, "Address not found: %.80s", addr);
            closesocket(s); set_status(msg); return 0;
        }
        memcpy(&g_peer, res->ai_addr, sizeof g_peer);
        freeaddrinfo(res);
    }
    lock();
    memset(&g_rem, 0, sizeof g_rem); g_have_peer = 0; g_rtt = -1; g_echo_t = 0; g_echo_at = 0;
    unlock();
    g_sock = s; g_stop = 0;
    InterlockedExchange(&g_mode, mode);
    g_thread = CreateThread(NULL, 0, net_thread, NULL, 0, NULL);
    if (mode == 1) snprintf(msg, sizeof msg, "Hosting on UDP port %d", port);
    else snprintf(msg, sizeof msg, "Joining %.80s:%d", addr, port);
    set_status(msg);
    fprintf(stderr, "[mp] %s as \"%s\"\n", msg, g_name);
    return 1;
}

int sw_net_host(int port) { return start(1, NULL, port > 0 && port < 65536 ? port : MP_PORT); }
void sw_net_stop(void)
{
    if (!g_mode) return;
    send_pkt(P_BYE);
    g_stop = 1;
    if (g_thread) { WaitForSingleObject(g_thread, 2000); CloseHandle(g_thread); g_thread = NULL; }
    closesocket(g_sock); g_sock = INVALID_SOCKET;
    WSACleanup();
    lock();
    g_rem.ok = 0; g_have_peer = 0;
    unlock();
    InterlockedExchange(&g_mode, 0);
    set_status("Off");
    fprintf(stderr, "[mp] stopped\n");
}

void sw_net_init(void)   /* at start: SW_MP from the launcher */
{
    if (!InterlockedCompareExchange(&g_inited, 1, 0)) InitializeCriticalSection(&g_lock);
    const char *n = getenv("SW_MP_NAME");
    if (n && *n) { snprintf(g_name, sizeof g_name, "%s", n); clean_str(g_name, sizeof g_name); }
    const char *e = getenv("SW_MP");
    if (!e || !*e) return;
    if (!strncmp(e, "host", 4)) { sw_net_host(e[4] == ':' ? atoi(e + 5) : MP_PORT); return; }
    if (!strncmp(e, "join:", 5)) {
        char a[128]; int port = MP_PORT;
        snprintf(a, sizeof a, "%s", e + 5);
        char *c = strrchr(a, ':');
        if (c) { port = atoi(c + 1); *c = 0; }
        start(2, a, port > 0 && port < 65536 ? port : MP_PORT);
    }
}

int sw_net_mode(void) { return g_mode; }
int sw_net_connected(void) { int r; if (!g_inited) return 0; lock(); r = g_rem.ok; unlock(); return r; }

/* the status line for the menu */
void sw_net_status(char *out, int n)
{
    if (!g_inited) { snprintf(out, n, "Off"); return; }
    lock();
    if (g_mode && g_rem.ver_bad) snprintf(out, n, "The partner has another LodeStar version");
    else if (g_mode && g_rem.ok && g_rtt >= 0) snprintf(out, n, "Connected to %s  (%d ms)", g_rem.name, g_rtt);
    else if (g_mode && g_rem.ok) snprintf(out, n, "Connected to %s", g_rem.name);
    else if (g_mode == 1) snprintf(out, n, "%s - waiting for a partner", g_status);
    else if (g_mode == 2) snprintf(out, n, "%s - no answer yet", g_status);
    else snprintf(out, n, "%s", g_status);
    unlock();
}

/* the partner's place for the marker: smoothed between the last two states; 1 when in the field in our area */
int sw_net_partner(float pos[3], char *name, int nn, char *area, int na, int *same_area)
{
    if (!g_inited) return 0;
    lock();
    int ok = g_rem.ok;
    if (ok) {
        if (name) snprintf(name, nn, "%s", g_rem.name);
        if (area) snprintf(area, na, "%s", g_rem.area);
        int same = g_rem.area[0] && !strcmp(g_rem.area, (const char *)g_area);
        if (same_area) *same_area = same;
        ULONGLONG dt = g_rem.t - g_rem.tprev, since = GetTickCount64() - g_rem.t;
        float a = dt ? (float)since / (float)dt : 1.0f;
        a = a > 1.0f ? 1.0f : a;
        for (int i = 0; i < 3; i++) pos[i] = g_rem.prev[i] + (g_rem.pos[i] - g_rem.prev[i]) * a;
        ok = g_rem.infield && same && g_local.ok ? 1 : 2;   /* 2: connected, but not where we can see them */
    }
    unlock();
    return ok;
}
const char *sw_net_area(void) { return (const char *)g_area; }
/* the partner's heading (radians about the up axis) from their rotation quaternion (x, y, z, w) */
int sw_net_partner_yaw(float *yaw)
{
    if (!g_inited) return 0;
    lock();
    const float *q = g_rem.rot;
    int ok = g_rem.ok && g_rem.infield;
    if (ok) *yaw = atan2f(2.0f * (q[3] * q[1] + q[0] * q[2]), 1.0f - 2.0f * (q[0] * q[0] + q[1] * q[1]));
    unlock();
    return ok;
}

void sw_net_warp_request(void) { InterlockedExchange(&g_warp_req, 1); }
/* the game thread: a pending "go to partner" -> where (a metre beside them); 0 nothing, -1 refused (message in why) */
int sw_net_warp_take(float pos[4], float rot[4], char *why, int n)
{
    if (!InterlockedExchange(&g_warp_req, 0)) return 0;
    int r = -1;
    lock();
    if (!g_rem.ok) snprintf(why, n, "No partner connected");
    else if (!g_rem.infield) snprintf(why, n, "%s is not out in the world right now", g_rem.name);
    else if (!g_rem.area[0] || strcmp(g_rem.area, (const char *)g_area)) snprintf(why, n, "%s is in another area", g_rem.name);
    else {
        pos[0] = g_rem.pos[0] + 1.0f; pos[1] = g_rem.pos[1] + 0.3f; pos[2] = g_rem.pos[2]; pos[3] = 0;
        memcpy(rot, g_rem.rot, sizeof g_rem.rot);
        snprintf(why, n, "Warped to %s", g_rem.name);
        r = 1;
    }
    unlock();
    return r;
}
