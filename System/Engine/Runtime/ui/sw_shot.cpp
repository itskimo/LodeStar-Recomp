/* sw_shot.cpp - the game menu's "Take screenshot" as a PNG in Pictures\LodeStar (Windows Imaging Component).
 * gfx/vk/gfx_present.c hands over the captured frame (RGBA); the pixels are copied and encoded on a thread of their
 * own, so the game does not stop for it.  A message at the top of the screen says where it went. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <wincodec.h>
#include <shlobj.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sw_menu.h"
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

struct Shot { uint8_t *px; uint32_t w, h; };

static int folder(wchar_t *out, size_t n)   /* Pictures\LodeStar, made if needed */
{
    PWSTR pics = NULL;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, NULL, &pics)) || !pics) {
        if (pics) CoTaskMemFree(pics);
        return 0;
    }
    swprintf(out, n, L"%ls\\LodeStar", pics);
    CoTaskMemFree(pics);
    CreateDirectoryW(out, NULL);
    return 1;
}

static int encode(const wchar_t *path, const uint8_t *bgra, uint32_t w, uint32_t h)
{
    IWICImagingFactory *f = NULL;
    IWICStream *st = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *fr = NULL;
    int ok = 0;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
        SUCCEEDED(f->CreateStream(&st)) && SUCCEEDED(st->InitializeFromFilename(path, GENERIC_WRITE)) &&
        SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc)) &&
        SUCCEEDED(enc->Initialize(st, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, NULL)) &&
        SUCCEEDED(fr->Initialize(NULL)) && SUCCEEDED(fr->SetSize(w, h))) {
        WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;   /* no alpha: the frame is opaque */
        if (SUCCEEDED(fr->SetPixelFormat(&fmt)) && IsEqualGUID(fmt, GUID_WICPixelFormat24bppBGR)) {
            uint32_t stride = (w * 3 + 3) & ~3u;
            uint8_t *rows = (uint8_t *)malloc((size_t)stride * h);
            if (rows) {
                for (uint32_t y = 0; y < h; y++) {
                    const uint8_t *s = bgra + (size_t)y * w * 4;
                    uint8_t *d = rows + (size_t)y * stride;
                    for (uint32_t x = 0; x < w; x++) d[x * 3] = s[x * 4 + 2], d[x * 3 + 1] = s[x * 4 + 1], d[x * 3 + 2] = s[x * 4];
                }
                ok = SUCCEEDED(fr->WritePixels(h, stride, stride * h, rows)) && SUCCEEDED(fr->Commit()) &&
                     SUCCEEDED(enc->Commit());
                free(rows);
            }
        }
    }
    if (fr) fr->Release();
    if (enc) enc->Release();
    if (st) st->Release();
    if (f) f->Release();
    if (!ok) DeleteFileW(path);
    return ok;
}

static DWORD WINAPI shot_thread(LPVOID arg)
{
    Shot *s = (Shot *)arg;
    HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    wchar_t dir[MAX_PATH], path[MAX_PATH + 64];
    SYSTEMTIME t;
    GetLocalTime(&t);
    int ok = 0;
    if (folder(dir, MAX_PATH)) {
        swprintf(path, MAX_PATH + 64, L"%ls\\LodeStar %04u-%02u-%02u %02u-%02u-%02u.png", dir, t.wYear, t.wMonth, t.wDay,
                 t.wHour, t.wMinute, t.wSecond);
        for (int k = 2; GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES && k < 100; k++)   /* two in one second */
            swprintf(path, MAX_PATH + 64, L"%ls\\LodeStar %04u-%02u-%02u %02u-%02u-%02u (%d).png", dir, t.wYear,
                     t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, k);
        ok = encode(path, s->px, s->w, s->h);
    }
    char u8[MAX_PATH * 3] = "";
    if (ok) WideCharToMultiByte(CP_UTF8, 0, path, -1, u8, sizeof u8, NULL, NULL);
    fprintf(stderr, "[menu] screenshot %s%s\n", ok ? "saved: " : "could not be saved", u8);
    sw_menu_toast(ok ? "Screenshot saved to Pictures\\LodeStar" : "The screenshot could not be saved");
    if (SUCCEEDED(co)) CoUninitialize();
    free(s->px);
    free(s);
    return 0;
}

/* rgba: w*h*4 bytes, R G B A; copied, so the caller's buffer can be reused at once */
extern "C" void sw_shot_save(const uint8_t *rgba, uint32_t w, uint32_t h)
{
    Shot *s = (Shot *)malloc(sizeof *s);
    if (!s) return;
    s->w = w, s->h = h;
    s->px = (uint8_t *)malloc((size_t)w * h * 4);
    if (!s->px) { free(s); return; }
    memcpy(s->px, rgba, (size_t)w * h * 4);
    HANDLE th = CreateThread(NULL, 0, shot_thread, s, 0, NULL);
    if (th) CloseHandle(th);
    else { free(s->px); free(s); }
}
