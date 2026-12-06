/* sw_motion.c - PlayStation controllers read as raw HID: motion (gyro aiming) and rumble.
 *
 * winmm (sw_input.c) reads a DualShock 4 / DualSense's buttons and sticks but not its motion sensors, and cannot
 * rumble it.  This thread opens the same controller through the HID API, reads its input reports for the gyro and
 * accelerometer, and sends its output report for rumble.  Formats as SDL reads them (SDL_hidapi_ps4.c / _ps5.c):
 *   DualShock 4 (054C:05C4, 09CC, 0BA0): USB report 0x01, BT report 0x11 (+2 bytes); gyro at packet 12, accel 18.
 *   DualSense (054C:0CE6, 0DF2): USB report 0x01, BT report 0x31 (+1 byte); gyro at packet 15, accel 21.
 *   Over Bluetooth both send short reports without motion until a feature report is read (DS4 0x02, DualSense 0x05).
 *   Nominal scale: 16 per degree per second, 8192 per g (no factory calibration; the gyro's rest bias is learnt
 *   while the controller lies still).
 * Axes: the controller's (x right, y out of its face, z towards the player) to the Switch's six-axis sensor (x right,
 * y away from the player, z out of the face): (x, -z, y).  The Switch reports gravity (flat: z = -1), the controller
 * the opposite.  Angular velocity and angle in turns (1.0 = 360 degrees), as nn::hid gives them.
 *
 * sw_hid.c's GetSixAxisSensorState(s) answer with sw_motion_state; sw_input.c sends rumble with sw_motion_rumble.
 * SW_MOTION_SIM=<yaw deg/s>: a fake controller turning (tests).  SW_MOTION_LOG=1: a line a second. */
#include "sw_rt.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "hid.lib")
#include "sw_menu.h"

typedef struct { int64_t delta_ns, sampling; float acc[3], gyro[3], angle[3], dir[9]; u32 attributes, reserved; } MotionOut;

static SRWLOCK g_lock = SRWLOCK_INIT;
static float g_acc[3] = {0, 0, -1}, g_gyro[3], g_angle[3], g_dir[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
static int64_t g_samples;
static volatile LONG g_live;                  /* a motion controller answers */
static volatile ULONGLONG g_live_at;
static int g_on = -1;                         /* game menu > Controls > Motion aiming (ingame_settings "motion") */
static float g_sens = 1.0f;

int  sw_ingame_get(const char *key);          /* sw_romfs.c */
void sw_ingame_set(const char *key, int value);
int sw_motion_enabled(void)
{
    if (g_on < 0) { int v = sw_ingame_get("motion"); g_on = v < 0 ? 1 : v != 0; }
    return g_on;
}
void sw_motion_set_enabled(int on) { g_on = on != 0; sw_ingame_set("motion", g_on); }
int sw_motion_live(void) { return g_live && GetTickCount64() - g_live_at < 1000; }

/* one sample: gyro in degrees per second, accel in g, both in the controller's axes; dt in seconds */
static void feed(const float gyro_dps[3], const float acc_g[3], double dt)
{
    static float bias[3];
    static int still;
    float m = fabsf(gyro_dps[0] - bias[0]) + fabsf(gyro_dps[1] - bias[1]) + fabsf(gyro_dps[2] - bias[2]);
    if (m < 3.0f) {                           /* lying still: learn the rest bias slowly */
        if (++still > 200) for (int i = 0; i < 3; i++) bias[i] += (gyro_dps[i] - bias[i]) * 0.01f;
    } else still = 0;
    float g[3] = {gyro_dps[0] - bias[0], gyro_dps[1] - bias[1], gyro_dps[2] - bias[2]};
    /* to the Switch's axes, in turns per second */
    float w[3] = {g[0] / 360.0f * g_sens, -g[2] / 360.0f * g_sens, g[1] / 360.0f * g_sens};
    float a[3] = {-acc_g[0], acc_g[2], -acc_g[1]};
    AcquireSRWLockExclusive(&g_lock);
    memcpy(g_gyro, w, sizeof w);
    memcpy(g_acc, a, sizeof a);
    for (int i = 0; i < 3; i++) g_angle[i] += w[i] * (float)dt;
    /* the direction: the rotation of this sample applied to the basis (rows x, y, z) */
    float rx = w[0] * 6.2831853f * (float)dt, ry = w[1] * 6.2831853f * (float)dt, rz = w[2] * 6.2831853f * (float)dt;
    float th = sqrtf(rx * rx + ry * ry + rz * rz);
    if (th > 1e-7f) {
        float kx = rx / th, ky = ry / th, kz = rz / th, c = cosf(th), s = sinf(th), t = 1 - c;
        float R[9] = {t * kx * kx + c, t * kx * ky - s * kz, t * kx * kz + s * ky,
                      t * kx * ky + s * kz, t * ky * ky + c, t * ky * kz - s * kx,
                      t * kx * kz - s * ky, t * ky * kz + s * kx, t * kz * kz + c};
        float d[9];
        for (int r = 0; r < 3; r++)
            for (int k = 0; k < 3; k++)
                d[r * 3 + k] = g_dir[r * 3] * R[k] + g_dir[r * 3 + 1] * R[3 + k] + g_dir[r * 3 + 2] * R[6 + k];
        memcpy(g_dir, d, sizeof d);
    }
    g_samples++;
    ReleaseSRWLockExclusive(&g_lock);
    g_live_at = GetTickCount64();
    InterlockedExchange(&g_live, 1);
}

/* the newest state for the game (sw_hid.c); 0 when no motion controller answers or motion aiming is off */
int sw_motion_state(void *out_state)
{
    if (!sw_motion_enabled() || !sw_motion_live()) return 0;
    static int64_t last_sampling;
    static ULONGLONG last_t;
    MotionOut *o = (MotionOut *)out_state;
    ULONGLONG now = GetTickCount64();
    memset(o, 0, sizeof *o);
    AcquireSRWLockShared(&g_lock);
    memcpy(o->acc, g_acc, sizeof o->acc);
    memcpy(o->gyro, g_gyro, sizeof o->gyro);
    memcpy(o->angle, g_angle, sizeof o->angle);
    memcpy(o->dir, g_dir, sizeof o->dir);
    o->sampling = g_samples;
    ReleaseSRWLockShared(&g_lock);
    o->delta_ns = (int64_t)(last_t ? (now - last_t) : 5) * 1000000;
    if (o->sampling == last_sampling) o->delta_ns = 0;
    last_sampling = o->sampling;
    last_t = now;
    o->attributes = 1;                        /* IsConnected */
    return 1;
}

/* ---- the controller ---- */
enum { K_NONE, K_DS4, K_DS5 };
static HANDLE g_dev = INVALID_HANDLE_VALUE;
static int g_kind, g_bt, g_out_len;
static volatile LONG g_rum_lo, g_rum_hi, g_rum_dirty;

static int kind_of(USHORT vid, USHORT pid)
{
    if (vid != 0x054C) return K_NONE;
    if (pid == 0x05C4 || pid == 0x09CC || pid == 0x0BA0) return K_DS4;
    if (pid == 0x0CE6 || pid == 0x0DF2) return K_DS5;
    return K_NONE;
}

static uint32_t crc32_bt(uint8_t seed, const uint8_t *p, size_t n)   /* Bluetooth output reports end in a CRC-32 */
{
    uint32_t c = 0xFFFFFFFFu;
    const uint8_t *q = &seed;
    for (int pass = 0; pass < 2; pass++) {
        size_t m = pass ? n : 1;
        for (size_t i = 0; i < m; i++) {
            c ^= q[i];
            for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1)));
        }
        q = p;
    }
    return ~c;
}

static void send_rumble(void)
{
    uint8_t r[80];
    int lo = (int)g_rum_lo, hi = (int)g_rum_hi;
    memset(r, 0, sizeof r);
    int n = 0;
    if (g_kind == K_DS5 && !g_bt) { r[0] = 0x02; r[1] = 0x03; r[3] = (uint8_t)hi; r[4] = (uint8_t)lo; n = 48; }
    else if (g_kind == K_DS5) {
        r[0] = 0x31; r[1] = 0x02; r[2] = 0x03; r[4] = (uint8_t)hi; r[5] = (uint8_t)lo; n = 78;
        uint32_t c = crc32_bt(0xA2, r, 74); memcpy(r + 74, &c, 4);
    } else if (g_kind == K_DS4 && !g_bt) { r[0] = 0x05; r[1] = 0x01; r[4] = (uint8_t)hi; r[5] = (uint8_t)lo; n = 32; }
    else if (g_kind == K_DS4) {
        r[0] = 0x11; r[1] = 0xC0; r[3] = 0x01; r[6] = (uint8_t)hi; r[7] = (uint8_t)lo; n = 78;
        uint32_t c = crc32_bt(0xA2, r, 74); memcpy(r + 74, &c, 4);
    }
    if (!n) return;
    if (g_out_len > n) n = g_out_len < (int)sizeof r ? g_out_len : (int)sizeof r;
    DWORD wr = 0;
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!WriteFile(g_dev, r, (DWORD)n, &wr, &ov) && GetLastError() == ERROR_IO_PENDING)
        if (WaitForSingleObject(ov.hEvent, 50) != WAIT_OBJECT_0) CancelIo(g_dev);
    CloseHandle(ov.hEvent);
}

/* rumble for a PlayStation controller in use (sw_input.c), 0..65535 per motor */
void sw_motion_rumble(unsigned left, unsigned right)
{
    LONG lo = (LONG)(left >> 8), hi = (LONG)(right >> 8);
    if (lo != g_rum_lo || hi != g_rum_hi) {
        InterlockedExchange(&g_rum_lo, lo);
        InterlockedExchange(&g_rum_hi, hi);
        InterlockedExchange(&g_rum_dirty, 1);
    }
}

static int open_pad(void)
{
    GUID hid;
    HidD_GetHidGuid(&hid);
    HDEVINFO set = SetupDiGetClassDevsW(&hid, NULL, NULL, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return 0;
    SP_DEVICE_INTERFACE_DATA ifd;
    ifd.cbSize = sizeof ifd;
    int found = 0;
    for (DWORD i = 0; !found && SetupDiEnumDeviceInterfaces(set, NULL, &hid, i, &ifd); i++) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &ifd, NULL, 0, &need, NULL);
        SP_DEVICE_INTERFACE_DETAIL_DATA_W *d = (SP_DEVICE_INTERFACE_DETAIL_DATA_W *)malloc(need);
        if (!d) continue;
        d->cbSize = sizeof *d;
        if (SetupDiGetDeviceInterfaceDetailW(set, &ifd, d, need, NULL, NULL)) {
            HANDLE h = CreateFileW(d->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                                   OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
            if (h != INVALID_HANDLE_VALUE) {
                HIDD_ATTRIBUTES at;
                at.Size = sizeof at;
                int k = HidD_GetAttributes(h, &at) ? kind_of(at.VendorID, at.ProductID) : K_NONE;
                PHIDP_PREPARSED_DATA pp;
                HIDP_CAPS caps;
                memset(&caps, 0, sizeof caps);
                if (k && HidD_GetPreparsedData(h, &pp)) { HidP_GetCaps(pp, &caps); HidD_FreePreparsedData(pp); }
                if (k && caps.UsagePage == 0x01 && caps.InputReportByteLength >= 64) {
                    g_dev = h;
                    g_kind = k;
                    g_bt = caps.InputReportByteLength > 64;
                    g_out_len = caps.OutputReportByteLength;
                    if (g_bt) {                      /* full reports with motion over Bluetooth */
                        uint8_t f[80];
                        memset(f, 0, sizeof f);
                        f[0] = k == K_DS4 ? 0x02 : 0x05;
                        HidD_GetFeature(h, f, sizeof f > caps.FeatureReportByteLength && caps.FeatureReportByteLength ?
                                                   caps.FeatureReportByteLength : sizeof f);
                    }
                    fprintf(stderr, "[motion] %s over %s: gyro aiming and rumble (%04X:%04X)\n",
                            k == K_DS4 ? "DualShock 4" : "DualSense", g_bt ? "Bluetooth" : "USB", at.VendorID, at.ProductID);
                    found = 1;
                } else CloseHandle(h);
            }
        }
        free(d);
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

static int16_t le16(const uint8_t *p) { return (int16_t)(p[0] | (p[1] << 8)); }

static void parse(const uint8_t *r, DWORD n, double dt)
{
    const uint8_t *pk = NULL;
    int gyro_at = 0, acc_at = 0;
    if (g_kind == K_DS5) {
        if (r[0] == 0x01 && n >= 33 && !g_bt) pk = r + 1;
        else if (r[0] == 0x31 && n >= 34) pk = r + 2;
        gyro_at = 15; acc_at = 21;
    } else {
        if (r[0] == 0x01 && n >= 30 && !g_bt) pk = r + 1;
        else if (r[0] == 0x11 && n >= 32) pk = r + 3;
        gyro_at = 12; acc_at = 18;
    }
    if (!pk) return;
    float gy[3], ac[3];
    for (int i = 0; i < 3; i++) {
        gy[i] = le16(pk + gyro_at + 2 * i) / 16.0f;
        ac[i] = le16(pk + acc_at + 2 * i) / 8192.0f;
    }
    feed(gy, ac, dt);
}

static DWORD WINAPI motion_thread(LPVOID arg)
{
    (void)arg;
    SetThreadDescription(GetCurrentThread(), L"motion");
    const char *sim = getenv("SW_MOTION_SIM");
    if (sim && *sim) {                                   /* a fake controller turning about its up axis */
        float rate = (float)atof(sim);
        fprintf(stderr, "[motion] SW_MOTION_SIM: a controller turning %.0f degrees per second\n", rate);
        for (;;) {
            float g[3] = {0, rate, 0}, a[3] = {0, 1, 0};
            feed(g, a, 0.004);
            Sleep(4);
        }
    }
    uint8_t buf[600];
    LARGE_INTEGER fq, t0, t1;
    QueryPerformanceFrequency(&fq);
    for (;;) {
        if (g_dev == INVALID_HANDLE_VALUE) {
            if (!open_pad()) { Sleep(2000); continue; }
            QueryPerformanceCounter(&t0);
        }
        if (g_rum_dirty && InterlockedExchange(&g_rum_dirty, 0)) send_rumble();
        OVERLAPPED ov;
        memset(&ov, 0, sizeof ov);
        ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
        DWORD got = 0;
        BOOL ok = ReadFile(g_dev, buf, sizeof buf, &got, &ov);
        if (!ok && GetLastError() == ERROR_IO_PENDING) {
            if (WaitForSingleObject(ov.hEvent, 100) == WAIT_OBJECT_0) ok = GetOverlappedResult(g_dev, &ov, &got, FALSE);
            else { CancelIo(g_dev); GetOverlappedResult(g_dev, &ov, &got, TRUE); ok = FALSE; got = 0; SetLastError(WAIT_TIMEOUT); }
        }
        DWORD err = ok ? 0 : GetLastError();
        CloseHandle(ov.hEvent);
        if (!ok && err != WAIT_TIMEOUT) {                /* unplugged */
            fprintf(stderr, "[motion] controller gone\n");
            CloseHandle(g_dev);
            g_dev = INVALID_HANDLE_VALUE;
            InterlockedExchange(&g_live, 0);
            continue;
        }
        if (!got) continue;
        QueryPerformanceCounter(&t1);
        double dt = (double)(t1.QuadPart - t0.QuadPart) / (double)fq.QuadPart;
        t0 = t1;
        parse(buf, got, dt > 0.05 ? 0.05 : dt);
        static ULONGLONG next_log;
        static int log_on = -1;
        if (log_on < 0) { const char *e = getenv("SW_MOTION_LOG"); log_on = e && *e == '1'; }
        if (log_on && GetTickCount64() > next_log) {
            next_log = GetTickCount64() + 1000;
            fprintf(stderr, "[motion] gyro %.3f %.3f %.3f turns/s, acc %.2f %.2f %.2f g\n", g_gyro[0], g_gyro[1], g_gyro[2],
                    g_acc[0], g_acc[1], g_acc[2]);
        }
    }
}

void sw_motion_start(void)
{
    static volatile LONG started;
    if (started || InterlockedExchange(&started, 1)) return;
    HANDLE h = CreateThread(NULL, 64 * 1024, motion_thread, NULL, 0, NULL);
    if (h) CloseHandle(h);
}
#else
int  sw_motion_state(void *out) { (void)out; return 0; }
void sw_motion_rumble(unsigned l, unsigned r) { (void)l; (void)r; }
void sw_motion_start(void) {}
int  sw_motion_enabled(void) { return 0; }
void sw_motion_set_enabled(int on) { (void)on; }
int  sw_motion_live(void) { return 0; }
#endif
