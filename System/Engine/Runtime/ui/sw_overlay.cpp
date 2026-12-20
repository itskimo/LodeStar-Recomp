// sw_overlay.cpp - the in-game Dear ImGui overlay: the mods menu now, the mod browser next (MODS.md).
//
// Seams (all called from C):
//   ovl_frame / ovl_draw / ovl_release - from the present path via gfx/vk/sw_menu_vk.c (menu_overlay_*), after the
//       bitmap menu; inside dynamic rendering on the swapchain image, present lock held.  ImGui runs on that thread only.
//   ovl_window_msg - from the window procedure (menu_window_msg): keyboard, mouse and typed text while it is open.
//   Open / close state lives in src/sw_menu.c (sw_menu_overlay_open / _set): "Mods" in the in-game menu or F4 opens it;
//   B, Esc, F4 or Minus+Plus close it.  While it is open the game gets no input and the mouse camera lets the cursor go.
//
// Cost: nothing is created before the first open (no ImGui context, no pipelines, no font); after that, a closed
// overlay costs one load per frame.  Fonts come from Windows (Segoe UI) at run time - nothing is bundled; without it
// ImGui's built-in font is used.
//
// Test hook: SW_OVL_TEST=<frame> opens the overlay at that presented frame (with SW_SHOT_FRAMES for a screenshot).
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <wctype.h>

#include "imgui.h"
#include "imgui_impl_vulkan.h"
#include "ui/menu.h"
#include "sw_menu.h"
#include "sw_mods.h"
#include "sw_browser_ui.h"
#include "pinyin_table.h"

extern "C" void perfhud_layout(float W, float H, float s, ImFont *body, ImFont *small, ImFont *hud_big, ImFont *hud);   // sw_perfhud.cpp
extern "C" void vk_queue_lock(void);
extern "C" void vk_queue_unlock(void);

// ---- events from the window thread, drained on the present thread
enum { EV_KEY, EV_CHAR, EV_POS, EV_BUTTON, EV_WHEEL };
struct Ev { int type, a, b; float x, y; };
static SRWLOCK g_ev_lock = SRWLOCK_INIT;
static Ev g_ev[256];
static int g_nev;

static void push(Ev e)
{
    AcquireSRWLockExclusive(&g_ev_lock);
    if (e.type == EV_POS && g_nev && g_ev[g_nev - 1].type == EV_POS) g_ev[g_nev - 1] = e;
    else if (g_nev < 256) g_ev[g_nev++] = e;
    ReleaseSRWLockExclusive(&g_ev_lock);
}

static ImGuiKey vk_to_key(WPARAM vk)
{
    if (vk >= 'A' && vk <= 'Z') return (ImGuiKey)(ImGuiKey_A + (int)(vk - 'A'));
    if (vk >= '0' && vk <= '9') return (ImGuiKey)(ImGuiKey_0 + (int)(vk - '0'));
    switch (vk) {
    case VK_TAB: return ImGuiKey_Tab;
    case VK_LEFT: return ImGuiKey_LeftArrow;
    case VK_RIGHT: return ImGuiKey_RightArrow;
    case VK_UP: return ImGuiKey_UpArrow;
    case VK_DOWN: return ImGuiKey_DownArrow;
    case VK_PRIOR: return ImGuiKey_PageUp;
    case VK_NEXT: return ImGuiKey_PageDown;
    case VK_HOME: return ImGuiKey_Home;
    case VK_END: return ImGuiKey_End;
    case VK_INSERT: return ImGuiKey_Insert;
    case VK_DELETE: return ImGuiKey_Delete;
    case VK_BACK: return ImGuiKey_Backspace;
    case VK_SPACE: return ImGuiKey_Space;
    case VK_RETURN: return ImGuiKey_Enter;
    case VK_ESCAPE: return ImGuiKey_Escape;
    case VK_SHIFT: case VK_LSHIFT: return ImGuiKey_LeftShift;
    case VK_RSHIFT: return ImGuiKey_RightShift;
    case VK_CONTROL: case VK_LCONTROL: return ImGuiKey_LeftCtrl;
    case VK_RCONTROL: return ImGuiKey_RightCtrl;
    case VK_MENU: case VK_LMENU: return ImGuiKey_LeftAlt;
    case VK_RMENU: return ImGuiKey_RightAlt;
    }
    return ImGuiKey_None;
}

extern "C" int ovl_window_msg(HWND h, UINT m, WPARAM w, LPARAM l, LRESULT *res)
{
    (void)h;
    // F10 (polled in sw_menu_vk.c: performance overlay) is a system key: Windows would enter the window's menu loop
    // and eat the next key press
    if ((m == WM_SYSKEYDOWN || m == WM_SYSKEYUP) && w == VK_F10) { *res = 0; return 1; }
    if (!sw_menu_overlay_open()) return 0;
    switch (m) {
    case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_KEYUP: case WM_SYSKEYUP: {
        int down = m == WM_KEYDOWN || m == WM_SYSKEYDOWN;
        if (w == VK_F4) { *res = 0; return 1; }         // F4 is polled (sw_menu_vk.c): open / close
        if (w == VK_F11) return 0;                       // the window's own fullscreen toggle
        ImGuiKey k = vk_to_key(w);
        if (k != ImGuiKey_None) push({EV_KEY, (int)k, down, 0, 0});
        *res = 0;
        return 1;
    }
    case WM_CHAR:
        push({EV_CHAR, (int)w, 0, 0, 0});
        *res = 0;
        return 1;
    case WM_MOUSEMOVE:
        push({EV_POS, 0, 0, (float)(short)LOWORD(l), (float)(short)HIWORD(l)});
        return 0;
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: push({EV_BUTTON, 0, m == WM_LBUTTONDOWN, 0, 0}); return 0;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: push({EV_BUTTON, 1, m == WM_RBUTTONDOWN, 0, 0}); return 0;
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: push({EV_BUTTON, 2, m == WM_MBUTTONDOWN, 0, 0}); return 0;
    case WM_MOUSEWHEEL: push({EV_WHEEL, 0, 0, 0, (float)GET_WHEEL_DELTA_WPARAM(w) / WHEEL_DELTA}); return 0;
    }
    return 0;
}

static void drain(ImGuiIO &io)
{
    Ev q[256];
    AcquireSRWLockExclusive(&g_ev_lock);
    int n = g_nev;
    memcpy(q, g_ev, sizeof(Ev) * (size_t)n);
    g_nev = 0;
    ReleaseSRWLockExclusive(&g_ev_lock);
    for (int i = 0; i < n; i++) {
        const Ev &e = q[i];
        switch (e.type) {
        case EV_KEY:
            io.AddKeyEvent((ImGuiKey)e.a, e.b != 0);
            if (e.a == ImGuiKey_LeftCtrl || e.a == ImGuiKey_RightCtrl) io.AddKeyEvent(ImGuiMod_Ctrl, e.b != 0);
            if (e.a == ImGuiKey_LeftShift || e.a == ImGuiKey_RightShift) io.AddKeyEvent(ImGuiMod_Shift, e.b != 0);
            if (e.a == ImGuiKey_LeftAlt || e.a == ImGuiKey_RightAlt) io.AddKeyEvent(ImGuiMod_Alt, e.b != 0);
            break;
        case EV_CHAR: io.AddInputCharacterUTF16((ImWchar16)e.a); break;
        case EV_POS: io.AddMousePosEvent(e.x, e.y); break;
        case EV_BUTTON: io.AddMouseButtonEvent(e.a, e.b != 0); break;
        case EV_WHEEL: io.AddMouseWheelEvent(e.x, e.y); break;
        }
    }
}

// ---- pad: Switch buttons (HidNpadButton bits, src/sw_menu.c sw_menu_pad_raw) to ImGui's gamepad keys.  Nintendo
// layout: A (right face button) activates, B cancels.  The left stick moves like the D-pad.
static const struct { int bit; ImGuiKey key; } kPad[] = {
    {0, ImGuiKey_GamepadFaceDown}, {1, ImGuiKey_GamepadFaceRight}, {2, ImGuiKey_GamepadFaceUp},
    {3, ImGuiKey_GamepadFaceLeft}, {6, ImGuiKey_GamepadL1}, {7, ImGuiKey_GamepadR1},
    {8, ImGuiKey_GamepadL2}, {9, ImGuiKey_GamepadR2}, {12, ImGuiKey_GamepadDpadLeft}, {13, ImGuiKey_GamepadDpadUp},
    {14, ImGuiKey_GamepadDpadRight}, {15, ImGuiKey_GamepadDpadDown},
};
static uint64_t g_pad_prev;

static void pad_events(ImGuiIO &io, int reset)
{
    uint64_t b = sw_menu_pad_raw();
    b |= ((b >> 16) & 0xFull) << 12;                    // stick L/U/R/D (bits 16-19) -> D-pad L/U/R/D (12-15)
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    if (reset) { g_pad_prev = b; return; }               // buttons held while opening count once released
    for (const auto &k : kPad) {
        uint64_t m = 1ull << k.bit;
        if ((b ^ g_pad_prev) & m) io.AddKeyEvent(k.key, (b & m) != 0);
    }
    g_pad_prev = b;
}

// ---- ImGui + Vulkan back end
static int g_ctx, g_vk, g_failed, g_was_open, g_have;   // g_have: ovl_frame laid out something to draw
extern "C" int ovl_failed(void) { return g_failed; }   // gfx/vk/sw_menu_vk.c: draw its pixel counter instead
static VkFormat g_fmt;
static float g_font_scale, g_style_scale;
static ImGuiStyle g_base;
static ImFont *g_font_title;
static ImFont *g_font_serif_big, *g_font_serif, *g_font_small;   // the game menu (Palatino / Segoe UI from Windows)
static ImFont *g_font_hud_big, *g_font_hud;   // the frame-rate counter (Bahnschrift from Windows, else Segoe UI)
static LARGE_INTEGER g_qpf, g_last;

// Dark fantasy: near-black panels, gold / amber accents, thin borders.
static const ImVec4 kGold(0.91f, 0.72f, 0.33f, 1), kGoldDim(0.62f, 0.49f, 0.23f, 1), kText(0.93f, 0.91f, 0.86f, 1),
    kMuted(0.60f, 0.58f, 0.54f, 1), kWarn(0.95f, 0.62f, 0.25f, 1), kBad(0.90f, 0.36f, 0.30f, 1), kGood(0.45f, 0.78f, 0.45f, 1);

static void style_init(ImGuiStyle &s)
{
    ImGui::StyleColorsDark(&s);
    s.WindowRounding = 10; s.FrameRounding = 6; s.GrabRounding = 6; s.TabRounding = 6; s.ChildRounding = 8;
    s.PopupRounding = 8; s.WindowPadding = ImVec2(26, 22); s.FramePadding = ImVec2(12, 7); s.ItemSpacing = ImVec2(12, 10);
    s.WindowBorderSize = 1; s.FrameBorderSize = 1; s.ScrollbarSize = 16;
    ImVec4 *c = s.Colors;
    c[ImGuiCol_WindowBg] = ImVec4(0.045f, 0.040f, 0.035f, 0.96f);
    c[ImGuiCol_ChildBg] = ImVec4(0.07f, 0.065f, 0.055f, 0.90f);
    c[ImGuiCol_PopupBg] = ImVec4(0.06f, 0.055f, 0.05f, 0.98f);
    c[ImGuiCol_Border] = ImVec4(0.42f, 0.33f, 0.16f, 0.55f);
    c[ImGuiCol_Text] = kText;
    c[ImGuiCol_TextDisabled] = kMuted;
    c[ImGuiCol_FrameBg] = ImVec4(0.11f, 0.10f, 0.085f, 1);
    c[ImGuiCol_FrameBgHovered] = ImVec4(0.20f, 0.16f, 0.09f, 1);
    c[ImGuiCol_FrameBgActive] = ImVec4(0.27f, 0.21f, 0.10f, 1);
    c[ImGuiCol_CheckMark] = kGold;
    c[ImGuiCol_Button] = ImVec4(0.14f, 0.12f, 0.09f, 1);
    c[ImGuiCol_ButtonHovered] = ImVec4(0.32f, 0.25f, 0.11f, 1);
    c[ImGuiCol_ButtonActive] = ImVec4(0.45f, 0.35f, 0.14f, 1);
    c[ImGuiCol_Header] = ImVec4(0.18f, 0.15f, 0.09f, 1);
    c[ImGuiCol_HeaderHovered] = ImVec4(0.30f, 0.24f, 0.11f, 1);
    c[ImGuiCol_HeaderActive] = ImVec4(0.40f, 0.31f, 0.13f, 1);
    c[ImGuiCol_Tab] = ImVec4(0.10f, 0.09f, 0.07f, 1);
    c[ImGuiCol_TabHovered] = ImVec4(0.32f, 0.25f, 0.11f, 1);
    c[ImGuiCol_TabSelected] = ImVec4(0.24f, 0.19f, 0.10f, 1);
    c[ImGuiCol_TabSelectedOverline] = kGold;
    c[ImGuiCol_Separator] = ImVec4(0.42f, 0.33f, 0.16f, 0.45f);
    c[ImGuiCol_NavCursor] = kGold;
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.30f, 0.24f, 0.12f, 1);
    c[ImGuiCol_TableRowBgAlt] = ImVec4(1, 1, 1, 0.025f);
}

static int vk_up(const MenuTarget *t)
{
    if (g_vk && g_fmt == t->format) return 1;
    if (g_vk) {                                         // the swapchain changed format: pipelines for the new one
        vk_queue_lock();
        vkQueueWaitIdle(t->queue);
        vk_queue_unlock();
        ImGui_ImplVulkan_Shutdown();
        g_vk = 0;
        g_font_scale = 0;
    }
    ImGui_ImplVulkan_InitInfo ii = {};
    ii.ApiVersion = VK_API_VERSION_1_3;
    ii.Instance = t->instance;
    ii.PhysicalDevice = t->phys;
    ii.Device = t->device;
    ii.QueueFamily = t->queue_family;
    ii.Queue = t->queue;
    ii.DescriptorPoolSize = 64;                         // the font + mod thumbnails (browser)
    ii.MinImageCount = 2;
    ii.ImageCount = 4;                                  // vertex buffers rotate per recorded frame (2 frames in flight)
    ii.MSAASamples = VK_SAMPLE_COUNT_1_BIT;
    ii.UseDynamicRendering = true;
    g_fmt = t->format;
    ii.PipelineRenderingCreateInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    ii.PipelineRenderingCreateInfo.colorAttachmentCount = 1;
    ii.PipelineRenderingCreateInfo.pColorAttachmentFormats = &g_fmt;
    if (!ImGui_ImplVulkan_Init(&ii)) return 0;
    g_vk = 1;
    return 1;
}

// CJK: Windows' Japanese, Korean and Chinese fonts merged into the menu's fonts - kana, jamo and punctuation always,
// other characters (kanji, hangul syllables) as the keyboard meets them (font_need: the atlas is built again)
static ImWchar g_cjk_more[2048];
static int g_cjk_n;
static int g_font_rebuild;
static void font_need(const wchar_t *t)
{
    for (; *t; t++) {
        wchar_t c = *t;
        if (c < 0x2e80) continue;
        bool have = false;
        for (int i = 0; i < g_cjk_n && !have; i++) have = g_cjk_more[i] == c;
        if (!have && g_cjk_n < 2048) { g_cjk_more[g_cjk_n++] = (ImWchar)c; g_font_rebuild = 1; }
    }
}
// The glyph ranges of the CJK fonts: built once per atlas (fonts_up) - the atlas keeps the pointer until it is built,
// so every merge must use the same, unchanged array (ImVector::clear frees it)
static ImVector<ImWchar> g_cjk_ranges;
static void cjk_ranges_build(void)
{
    g_cjk_ranges.clear();
    ImFontGlyphRangesBuilder rb;
    static const ImWchar base[] = {0x3000, 0x30ff, 0x3130, 0x318f, 0xff01, 0xff5e, 0};
    rb.AddRanges(base);
    for (int i = 0; i < g_cjk_n; i++) rb.AddChar(g_cjk_more[i]);
    rb.BuildRanges(&g_cjk_ranges);
}
static void merge_cjk(ImFontAtlas *fa, const char *win, float size)
{
    const ImVector<ImWchar> &ranges = g_cjk_ranges;
    static const char *const files[] = {"YuGothM.ttc", "msgothic.ttc", "malgun.ttf", "msyh.ttc"};   // first has it, wins
    for (const char *f : files) {
        char q[MAX_PATH + 32];
        snprintf(q, sizeof q, "%s\\Fonts\\%s", win, f);
        if (GetFileAttributesA(q) == INVALID_FILE_ATTRIBUTES) continue;
        ImFontConfig mc;
        mc.MergeMode = true;
        mc.OversampleH = 1;
        mc.PixelSnapH = true;
        fa->AddFontFromFileTTF(q, size, &mc, ranges.Data);
    }
}
static int fonts_up(float scale)
{
    ImFontAtlas *fa = ImGui::GetIO().Fonts;
    fa->Clear();
    cjk_ranges_build();
    char win[MAX_PATH], p[MAX_PATH + 32];
    UINT n = GetWindowsDirectoryA(win, MAX_PATH);
    if (!n || n >= MAX_PATH) strcpy(win, "C:\\Windows");
    static const ImWchar ranges[] = {0x0020, 0x00FF, 0x0100, 0x017F, 0x2010, 0x2027, 0x2190, 0x2193, 0};
    ImFontConfig fc;
    fc.OversampleH = 2;
    snprintf(p, sizeof p, "%s\\Fonts\\segoeui.ttf", win);
    ImFont *body = GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES ? fa->AddFontFromFileTTF(p, 22.0f * scale, &fc, ranges) : NULL;
    if (!body) { ImFontConfig d; d.SizePixels = 15.0f * scale; fa->AddFontDefault(&d); }
    merge_cjk(fa, win, 22.0f * scale);
    snprintf(p, sizeof p, "%s\\Fonts\\segoeuib.ttf", win);
    g_font_title = GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES ? fa->AddFontFromFileTTF(p, 34.0f * scale, &fc, ranges) : NULL;
    {   // the game menu: a serif for its title and tabs (journal feel), a small sans for hints; fall back to Segoe UI
        char q[MAX_PATH + 32];
        snprintf(q, sizeof q, "%s\\Fonts\\palab.ttf", win);
        if (GetFileAttributesA(q) == INVALID_FILE_ATTRIBUTES) snprintf(q, sizeof q, "%s\\Fonts\\georgiab.ttf", win);
        int serif = GetFileAttributesA(q) != INVALID_FILE_ATTRIBUTES;
        g_font_serif_big = serif ? fa->AddFontFromFileTTF(q, 40.0f * scale, &fc, ranges) : g_font_title;
        g_font_serif = serif ? fa->AddFontFromFileTTF(q, 26.0f * scale, &fc, ranges) : g_font_title;
        if (serif) merge_cjk(fa, win, 26.0f * scale);
        snprintf(q, sizeof q, "%s\\Fonts\\segoeui.ttf", win);
        g_font_small = GetFileAttributesA(q) != INVALID_FILE_ATTRIBUTES ? fa->AddFontFromFileTTF(q, 18.0f * scale, &fc, ranges) : NULL;
        if (g_font_small) merge_cjk(fa, win, 18.0f * scale);
    }
    {   // the frame-rate counter: Bahnschrift (Windows 10 and later), Segoe UI Bold / Segoe UI before that
        char q[MAX_PATH + 32];
        snprintf(q, sizeof q, "%s\\Fonts\\bahnschrift.ttf", win);
        int bahn = GetFileAttributesA(q) != INVALID_FILE_ATTRIBUTES;
        g_font_hud_big = bahn ? fa->AddFontFromFileTTF(q, 30.0f * scale, &fc, ranges) : g_font_title;
        g_font_hud = bahn ? fa->AddFontFromFileTTF(q, 17.0f * scale, &fc, ranges) : g_font_small;
    }
    vk_queue_lock();                                    // the upload submits on the queue and waits for it
    int ok = ImGui_ImplVulkan_CreateFontsTexture();
    vk_queue_unlock();
    fa->ClearInputData();
    fa->ClearTexData();
    fprintf(stderr, "[overlay] fonts at %.0f px (%s)\n", 22.0f * scale, body ? "Segoe UI" : "built-in");
    g_font_scale = ok ? scale : 0;
    return ok;
}

static int gm_back_to_menu(void);
// ---- the mods menu (installed mods; the browser tabs come next)
static int g_sel_mod = -1;

static void badge(const char *text, ImVec4 col)
{
    ImGui::SameLine();
    ImGui::PushStyleColor(ImGuiCol_Text, col);
    ImGui::TextUnformatted(text);
    ImGui::PopStyleColor();
}

static void layout_mods(float W, float H, float scale)
{
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 0, 0, 150));   // dim the game
    float w = W * 0.90f < 1800 * scale ? W * 0.90f : 1800 * scale, h = H * 0.88f;
    ImGui::SetNextWindowPos(ImVec2(W * 0.5f, H * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
    ImGui::Begin("##mods", NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings);
    if (g_font_title) ImGui::PushFont(g_font_title);
    ImGui::TextColored(kGold, "Mods");
    if (g_font_title) ImGui::PopFont();
    ImGui::SameLine(ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize("B / Esc: close").x + ImGui::GetCursorPosX() - 6);
    ImGui::TextColored(kMuted, "B / Esc: close");
    {   /* the folder, shortened from the left to fit ("...\end\of\the\path") */
        const char *f = sw_mods_ui_folder();
        float avail = ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize("Folder: ...").x;
        while (*f && ImGui::CalcTextSize(f).x > avail) f++;
        ImGui::TextColored(kMuted, "Folder: %s%s", f == sw_mods_ui_folder() ? "" : "...", f);
    }
    // the mod browser lives in the launcher (Mods tab > Browse); in the game: the installed mods only
    bool browse = false;

    int n = sw_mods_ui_count();
    float footer = ImGui::GetFrameHeightWithSpacing() * 2.2f;
    if (!browse) ImGui::BeginChild("##list", ImVec2(0, -footer), ImGuiChildFlags_Borders);
    if (!browse) {
    if (!n) {
        ImGui::Spacing();
        ImGui::TextWrapped("No mods found.");
        ImGui::TextColored(kMuted, "Put mods into the folder above (any emulator layout: romfs/, exefs/, cheats/) and "
                                   "start the game again. Mods are off with --no-mods or when 'Load mods' is off in the "
                                   "launcher. See MODS.md.");
    }
    for (int i = 0; i < n; i++) {
        SwModUi m;
        if (!sw_mods_ui_get(i, &m)) continue;
        ImGui::PushID(i);
        bool on = m.enabled_next != 0;
        if (m.marker) ImGui::BeginDisabled();
        if (ImGui::Checkbox("##on", &on)) sw_mods_ui_set_enabled(i, on);
        if (m.marker) ImGui::EndDisabled();
        if (m.marker && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("Switched off by a .disabled file in the mod folder");
        ImGui::SameLine();
        char label[256];
        snprintf(label, sizeof label, "%d. %s", i + 1, m.name);
        bool sel = g_sel_mod == i;
        if (ImGui::Selectable(label, sel, ImGuiSelectableFlags_AllowOverlap, ImVec2(w * 0.34f, 0))) g_sel_mod = sel ? -1 : i;
        if (m.romfs_files >= 0) {
            char t[64];
            if (m.enabled_now) snprintf(t, sizeof t, "romfs %d (%d replaced, %d new)", m.romfs_files, m.romfs_replaced, m.romfs_added);
            else snprintf(t, sizeof t, "romfs %d files", m.romfs_files);
            badge(t, kMuted);
        }
        if (m.patches_applied) { char t[48]; snprintf(t, sizeof t, "patches %d", m.patches_applied); badge(t, kMuted); }
        if (m.ncheats) { char t[48]; snprintf(t, sizeof t, "cheats %d", m.ncheats); badge(t, kMuted); }
        if (m.code_patches) {
            badge("(!) code patches skipped", kWarn);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("This mod patches game code (e.g. a 60 FPS or camera patch). That cannot work in the\n"
                                  "recompiled game, so those patches are skipped - see mods.log. Use the frame rate\n"
                                  "setting of the in-game menu instead.");
        }
        if (m.enabled_now != m.enabled_next && !m.marker) badge(m.enabled_next ? "on after restart" : "off after restart", kGoldDim);
        // priority: move up / down
        float bw = ImGui::GetFrameHeight() * 1.6f;
        ImGui::SameLine(ImGui::GetWindowContentRegionMax().x - 2 * bw - ImGui::GetStyle().ItemSpacing.x);
        if (i == 0) ImGui::BeginDisabled();
        if (ImGui::Button("Up", ImVec2(bw, 0))) { sw_mods_ui_move(i, -1); if (g_sel_mod == i) g_sel_mod--; }
        if (i == 0) ImGui::EndDisabled();
        ImGui::SameLine();
        if (i == n - 1) ImGui::BeginDisabled();
        if (ImGui::Button("Down", ImVec2(bw, 0))) { sw_mods_ui_move(i, 1); if (g_sel_mod == i) g_sel_mod++; }
        if (i == n - 1) ImGui::EndDisabled();
        if (g_sel_mod == i) {                           // details: layout, cheats (live)
            ImGui::Indent(ImGui::GetFrameHeight() * 1.5f);
            ImGui::TextColored(kMuted, "%s%s%s", m.layout, m.why_off[0] ? " - " : "", m.why_off);
            for (int k = 0;; k++) {
                int con = 0;
                const char *cn = sw_mods_ui_cheat(i, k, &con);
                if (!cn) break;
                ImGui::PushID(1000 + k);
                bool c = con != 0;
                if (!m.enabled_now) ImGui::BeginDisabled();
                if (ImGui::Checkbox(cn, &c)) sw_mods_ui_set_cheat(i, k, c);
                if (!m.enabled_now) ImGui::EndDisabled();
                ImGui::PopID();
            }
            if (m.ncheats && !m.enabled_now) ImGui::TextColored(kMuted, "Cheats can be switched once the mod is loaded (restart).");
            ImGui::Unindent(ImGui::GetFrameHeight() * 1.5f);
        }
        ImGui::PopID();
    }
    bui_draw_installed_extra(scale);
    ImGui::EndChild();
    if (sw_mods_ui_restart_needed())
        ImGui::TextColored(kWarn, "Restart the game to apply mod changes (cheats switch at once). Changes are saved.");
    else
        ImGui::TextColored(kMuted, "On/off and order apply at the next start; cheats switch at once. First = highest priority.");
    ImGui::TextColored(kMuted, "A: select   B: close   D-pad / stick: move   (find new mods: launcher > Mods > Browse)");
    }
    // B / Esc: back from a sub page, else close - when nothing else wants them
    if ((ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) &&
        !ImGui::IsAnyItemActive() && !ImGui::IsPopupOpen(NULL, ImGuiPopupFlags_AnyPopup) && !bui_back()) {
        if (gm_back_to_menu()) sw_menu_overlay_open_page(SW_OVL_MENU);
        else sw_menu_overlay_set(0);
    }
    ImGui::End();
}


// ---- the game menu (Minus+Plus / F1): Graphics, Sound, Controls, Game ------------------------------------------
// Drawn like a page of the game's own menus: a cream journal page with a gold frame, serif title and tabs, a gold
// line under the chosen tab, a navy hint bar at the bottom.  Pad: d-pad / stick choose, left / right change, A
// select, B close, L / R tabs.  Keyboard: arrows, Enter, Esc, Q / E.  Mouse: hover, click, click the arrows.
extern "C" int sw_fps_get(void);
extern "C" void sw_fps_set(int fps);
extern "C" int sw_drawdist_get(void);        // sw_romfs.c: render distance level 0..4
extern "C" void sw_drawdist_set(int level);
extern "C" int sw_detail_get(void);          // sw_romfs.c: detail distance level 0..4
extern "C" void sw_detail_set(int level);
extern "C" int sw_npcdist_get(void);         // sw_romfs.c: people & pokemon distance 0..4
extern "C" void sw_npcdist_set(int level);
extern "C" int sw_shadow_get(void);          // sw_romfs.c: shadow quality 1..4 (next start)
extern "C" int sw_shadow_running(void);
extern "C" void sw_shadow_set(int scale);
extern "C" void sw_game_speed_set(float s);   // sw_hooks.c: world step multiplier
extern "C" float sw_game_speed_get(void);
extern "C" int sw_camera_pos(float out[3]);
extern "C" int sw_multicore(void);
static const float kSpeeds[6] = {0.25f, 0.5f, 0.75f, 1.0f, 1.5f, 2.0f};
extern "C" int sw_res_get(void);
extern "C" void sw_res_set(int scale);
extern "C" int sw_aniso_get(void);
extern "C" void sw_aniso_set(int level);
/* Presets: {resolution scale, shadow, tree, detail, simulation, texture filtering}; Simulation stays low (CPU) */
static const int kPreset[4][6] = {{1, 1, 0, 0, 0, 4}, {1, 2, 2, 2, 1, 4}, {2, 4, 4, 4, 1, 4}, {3, 4, 4, 4, 2, 4}};
static const char *const kPresetName[4] = {"Performance", "Balanced", "Quality", "Ultra (GPU)"};
static int preset_now(void)
{
    for (int i = 0; i < 4; i++) {
        const int *p = kPreset[i];
        if (sw_res_get() == p[0] && sw_shadow_get() == p[1] && sw_drawdist_get() == p[2] && sw_detail_get() == p[3] &&
            sw_npcdist_get() == p[4] && sw_aniso_get() == p[5]) return i;
    }
    return -1;
}
static void preset_apply(int i)
{
    const int *p = kPreset[i];
    sw_res_set(p[0]); sw_shadow_set(p[1]); sw_drawdist_set(p[2]); sw_detail_set(p[3]); sw_npcdist_set(p[4]); sw_aniso_set(p[5]);
}
static int speed_index(void) { float s = sw_game_speed_get(); int k = 3; for (int i = 0; i < 6; i++) if (kSpeeds[i] == s) k = i; return k; }
extern "C" int sw_dlaa_get(void);
extern "C" int sw_dlaa_state(void);
extern "C" void sw_dlaa_set(int on);
extern "C" int sw_upscale_get(void);         // sw_menu.c: picture settings
extern "C" void sw_upscale_set(int v);
extern "C" int sw_sharp_get(void);
extern "C" void sw_sharp_set(int v);
extern "C" int sw_colors_get(void);
extern "C" void sw_colors_set(int v);
extern "C" int sw_res_get(void);             // sw_menu.c: resolution scale 1..4
extern "C" void sw_res_set(int scale);
extern "C" int sw_aniso_get(void);           // sw_menu.c: anisotropic filtering 0 (game's) .. 4 (16x)
extern "C" void sw_aniso_set(int level);
extern "C" int sw_present_get(void);         // sw_menu.c: 0 V-Sync, 1 fast, 2 off
extern "C" void sw_present_set(int mode);
extern "C" int sw_fg_level(void);            // gfx/vk/sw_framegen.c: frame generation 1 (off) .. 10
extern "C" void sw_fg_set(int n);
extern "C" int sw_fg_effective(void);        // the multiplier in use (limited by the monitor)

namespace gm {
enum { T_GRAPHICS, T_WORLD, T_SOUND, T_CONTROLS, T_GAME, T_CHEATS, T_ONLINE, T_DEBUG, T_COUNT,
       T_KEYS = T_COUNT, T_PADS, T_ALL };              // T_KEYS / T_PADS: the Controls tab's pages (no tab of their own)
static const char *kTabs[T_COUNT] = {"Display", "World", "Sound", "Controls", "Game", "Cheats", "Online", "Debug"};
enum Kind { K_CHOICE, K_TOGGLE, K_SLIDER, K_ACTION, K_INFO, K_BIND };
struct Row { Kind kind; const char *label, *help; int id; };
enum {
    R_FPS, R_FRAMEGEN, R_DRAWDIST, R_DETAILDIST, R_NPCDIST, R_RES, R_DLAA, R_UPSCALE, R_SHARP, R_COLORS, R_SHADOW, R_ANISO, R_PRESENT, R_COUNTER, R_FULLSCREEN, R_VOLUME, R_SOUND, R_CONTINUE, R_MODS, R_SHOT, R_QUIT,
    R_PRESET, R_RESET, R_SPEED, R_I_CAM, R_I_CPU, R_I_GPU,
    R_I_MENU, R_I_FPS, R_I_PERF, R_I_MODS, R_I_FULL, R_KEYS, R_PAD,
    R_M_CAM, R_M_SENS, R_M_INV, R_KB_RESET, R_I_PADKIND, R_PAD_DZ, R_PAD_SWAP, R_PAD_ILY, R_PAD_IRY, R_PAD_RESET, R_PAD_RUMBLE, R_PAD_MOTION,
    R_PROF, R_PROF_SAVE, R_PROF_NEW, R_PROF_DEL,
    R_CH_ON, R_CH_FLY, R_CH_NOCLIP, R_CH_MOON, R_CH_SPEED, R_CH_GRAV, R_CH_NOFALL, R_CH_GOD, R_CH_SPOT,
    R_CH_SPOT_SAVE, R_CH_SPOT_GO, R_CH_UNSTUCK, R_CH_OFF,
    R_MP_STATUS, R_MP_PARTNER, R_MP_MARKER, R_MP_GO, R_MP_HOST,
    R_KB0 = 1000, R_PB0 = 2000                            // + the action / Switch button
};
static const Row kGraphics[] = {
    {K_CHOICE, "Preset", "Sets the World and Display options together. The higher presets put the extra work on the graphics card and keep Simulation distance (processor work) low.", R_PRESET},
    {K_CHOICE, "Frame rate", "30 is the original. 60 / 90 / 120 / 240 keep the world at real-time speed.", R_FPS},
    {K_CHOICE, "Frame generation", "Shows 2x to 10x the game's frame rate with pictures made in between (changes at once). Limited by your monitor's refresh rate; adds a little input delay.", R_FRAMEGEN},
    {K_CHOICE, "Resolution scale", "Draws the 3D world and the interface at 2x to 4x the game's resolution (2x docked = 3840x2160), shown at your window's size: much sharper edges and distant detail. Costs GPU time (2x about 4 times the pixels). Changes at once.", R_RES},
    {K_CHOICE, "Anti-aliasing (DLAA)", "NVIDIA DLAA: smooth edges without shimmer, using the graphics card's AI cores (RTX cards; more GPU work). The first time it applies at the next start, then it switches at once.", R_DLAA},
    {K_CHOICE, "Upscaling", "How the picture is scaled up when your window is larger than it: FSR 1 keeps edges sharp, Bilinear is softer. Changes at once.", R_UPSCALE},
    {K_CHOICE, "Sharpness", "Sharpening after FSR upscaling (0 = none). Changes at once.", R_SHARP},
    {K_CHOICE, "Colors", "Original, or a more vivid / rich picture (saturation and contrast). Changes at once.", R_COLORS},
    {K_CHOICE, "Texture filtering", "Anisotropic filtering: ground and walls seen at a shallow angle stay sharp into the distance. 16x costs almost nothing on a PC GPU. Changes at once.", R_ANISO},
    {K_CHOICE, "V-Sync", "On: no tearing, waits for the screen. Fast: no tearing, no waiting (more GPU work). Off: lowest input delay, may tear. Changes at once.", R_PRESENT},
    {K_CHOICE, "Performance overlay", "FPS: frame rate in the corner. Detailed: 1% lows, a frame-time graph, CPU / GPU load, memory and what limits the frame rate. F10 switches it.", R_COUNTER},
    {K_TOGGLE, "Fullscreen", "The whole screen, without a window frame.", R_FULLSCREEN},
};
static const Row kWorld[] = {
    {K_CHOICE, "Tree distance", "How far away trees are drawn in full (changes at once). Higher costs performance.", R_DRAWDIST},
    {K_CHOICE, "Detail distance", "How far away rocks, props and other objects keep their full detail, and thin far objects stay visible (changes at once). Higher costs performance.", R_DETAILDIST},
    {K_CHOICE, "Simulation distance", "How far away people, Pokemon and the world around them are loaded and kept running (the Switch: 100 m), also during events, and Jubilife Village's crowd. CPU work: higher lowers the frame rate on most PCs. Changes at once.", R_NPCDIST},
    {K_CHOICE, "Shadow quality", "Sharper sun shadows: the shadow map 2x to 4x larger on each side. Applies right away.", R_SHADOW},
};
static const Row kSound[] = {
    {K_SLIDER, "Volume", "Music, voices, Pokemon cries and effects together.", R_VOLUME},
    {K_TOGGLE, "Sound", "Mute and unmute the game.", R_SOUND},
};
static const Row kControls[] = {
    {K_ACTION, "Keyboard and mouse", "Change the keys and mouse buttons for every Switch button, and the mouse camera. New keys work at once; the launcher's Controls window shows them too.", R_KEYS},
    {K_ACTION, "Controller", "Change which controller button is which Switch button, the stick dead zone and the sticks. New buttons work at once; the launcher's Controls window shows them too.", R_PAD},
    {K_INFO, "Open this menu", "Minus + Plus on the controller, or F1 on the keyboard.", R_I_MENU},
    {K_INFO, "FPS counter", "Shows or hides the frame rate.", R_I_FPS},
    {K_INFO, "Performance overlay", "Off, FPS, then the detailed panel.", R_I_PERF},
    {K_INFO, "Mods", "Your installed mods, their order and their cheats.", R_I_MODS},
    {K_INFO, "Fullscreen", "Switches between the window and the whole screen.", R_I_FULL},
};
static const Row kGame[] = {
    {K_ACTION, "Continue", "Back to the game.", R_CONTINUE},
    {K_ACTION, "Mods", "Turn mods on and off, change their order, switch cheats.", R_MODS},
    {K_ACTION, "Reset graphics to defaults", "Display and World options back to their defaults (Original distances and resolution, FSR, 16x filtering, V-Sync on, DLAA off). Frame rate and frame generation stay.", R_RESET},
    {K_ACTION, "Take a screenshot", "Saved in the screenshots folder next to the game.", R_SHOT},
    {K_ACTION, "Quit game", "Closes the game. Progress is kept only where the game saved it.", R_QUIT},
};
static const Row kCheats[] = {
    {K_TOGGLE, "Enable cheats", "WARNING: cheats can get you stuck in walls or the sky, skip story events and break your save. Back up your save first (launcher > Saves & cheats). Press twice to turn them on; nothing below works until then.", R_CH_ON},
    {K_TOGGLE, "Fly", "Gravity off: you stay in the air. Hold the left stick button (L3) to rise, the right stick button (R3) to sink - or the keys you set for L3 / R3. Walk and run as usual.", R_CH_FLY},
    {K_TOGGLE, "No clipping", "Fly through walls, rocks, buildings and the ground: the left stick moves you the way the camera looks. L3 up, R3 down. Move speed sets how fast.", R_CH_NOCLIP},
    {K_TOGGLE, "Moon jump", "Hold L3 (left stick button) to float up; let go to come down again. Landing does not hurt.", R_CH_MOON},
    {K_CHOICE, "Move speed", "How fast you walk and run (and fly with No clipping). 1x is normal.", R_CH_SPEED},
    {K_CHOICE, "Gravity", "Lower: longer falls and jumps from Pokemon you ride. 100% is normal.", R_CH_GRAV},
    {K_TOGGLE, "No fall damage", "Falling from any height does not hurt or make you black out.", R_CH_NOFALL},
    {K_TOGGLE, "Invincible", "Wild Pokemon attacks do not hurt you or knock you down.", R_CH_GOD},
    {K_CHOICE, "Saved spot", "Which of the three spots the two buttons below use. Spots are kept until the game closes; use them in the same area you saved them in.", R_CH_SPOT},
    {K_ACTION, "Save this spot", "Remember the place you stand in the chosen spot.", R_CH_SPOT_SAVE},
    {K_ACTION, "Go to the spot", "Jump back to the chosen spot.", R_CH_SPOT_GO},
    {K_ACTION, "Get unstuck", "Stuck in a wall, a rock or the sky? Back to where you last stood on solid ground, a few seconds ago.", R_CH_UNSTUCK},
    {K_ACTION, "Turn all cheats off", "Everything back to normal (speed 1x, gravity 100%).", R_CH_OFF},
};
static const Row kOnline[] = {
    {K_INFO, "Status", "Join a friend, or host with a name and port of your choice: launcher > Options > Online. Hosting here uses UDP port 27630.", R_MP_STATUS},
    {K_INFO, "Partner", "Your friend's name, area and how far away they are.", R_MP_PARTNER},
    {K_TOGGLE, "Show partner marker", "A marker with your friend's name and distance where they stand, when you are in the same area.", R_MP_MARKER},
    {K_ACTION, "Go to partner", "Warp next to your friend (same area, both out in the world; game 1.0.0).", R_MP_GO},
    {K_ACTION, "Host / disconnect", "Start hosting on UDP port 27630, or end the session.", R_MP_HOST},
};
static int g_mp_marker = 1;                                // the Online tab: draw the partner's marker
static const char *area_name(const char *a)               // sw_net.c: ha_areaNN from the files the game streams
{
    static const char *k[6] = {"Jubilife Village", "Obsidian Fieldlands", "Crimson Mirelands", "Cobalt Coastlands",
                               "Coronet Highlands", "Alabaster Icelands"};
    int n = a && !strncmp(a, "ha_area", 7) ? atoi(a + 7) : -1;
    return n >= 0 && n < 6 ? k[n] : a && *a ? a : "somewhere";
}
static const int kChSpeed[] = {5, 10, 15, 20, 30, 50, 100}, kChGrav[] = {0, 3, 5, 10, 15, 20};
static const Row kDebug[] = {
    {K_CHOICE, "Game speed", "Slow motion or fast forward for the world (photos, testing). Effects and some animations keep their own pace. Back to 1x for normal play.", R_SPEED},
    {K_INFO, "Camera position", "Where the camera is in the area (x, height, z), in metres.", R_I_CAM},
    {K_INFO, "CPU mode", "How the game's threads run on your processor (launcher Options > Game).", R_I_CPU},
    {K_INFO, "GPU frame time", "Detailed numbers: the performance overlay (F10).", R_I_GPU},
};
// the Controls tab's pages, as in the launcher's Controls window: every action with its keys / buttons
static Row g_keys_rows[40], g_pad_rows[32];
static int g_keys_n, g_pad_n;
static void control_rows(void)
{
    if (g_keys_n) return;
    Row *k = g_keys_rows;
    int n = 0;
    k[n++] = {K_TOGGLE, "Mouse camera", "The mouse turns the camera while the game window has the focus (F2 frees the cursor).", R_M_CAM};
    k[n++] = {K_CHOICE, "Mouse sensitivity", "How fast the mouse turns the camera.", R_M_SENS};
    k[n++] = {K_TOGGLE, "Invert mouse up / down", "Moving the mouse up looks down.", R_M_INV};
    for (int i = 0; i < sw_keys_count() && n < 39; i++)
        k[n++] = {K_BIND, sw_keys_label(i), "A: press the new key or mouse button (it replaces the old ones).  Y: add one more key.  X: clear.  Esc: cancel.", R_KB0 + i};
    k[n++] = {K_ACTION, "Reset all keys", "Every key back to the default: W A S D move, mouse camera, E talk, Esc menu, Space dodge, C crouch, left / right mouse throw / aim...", R_KB_RESET};
    g_keys_n = n;
    Row *p = g_pad_rows;
    n = 0;
    p[n++] = {K_INFO, "Controller", "The buttons below are for this kind of controller (Xbox controllers and other controllers each have their own layout). The launcher's Controls window picks which controller is used.", R_I_PADKIND};
    p[n++] = {K_CHOICE, "Profile", "Your saved controller profiles (the same as in the launcher's Controls window). Left / right: choose one.  A: load it - it becomes the layout in use.", R_PROF};
    p[n++] = {K_ACTION, "Save to this profile", "Saves the buttons and options in use now into the chosen profile (press twice: it replaces what the profile had).", R_PROF_SAVE};
    p[n++] = {K_ACTION, "Save as a new profile", "Saves the buttons and options in use now as a new profile (Profile 1, Profile 2...). Rename it in the launcher's Controls window if you like.", R_PROF_NEW};
    p[n++] = {K_ACTION, "Delete this profile", "Deletes the chosen profile (press twice). The buttons in use stay as they are.", R_PROF_DEL};
    for (int b = 0; b < 18; b++)
        p[n++] = {K_BIND, sw_pad_action_label(b), "A: press the controller button for it (it leaves any other Switch button it was on).  X: clear.  Esc or 6 seconds: cancel.", R_PB0 + b};
    p[n++] = {K_CHOICE, "Stick dead zone", "How far a stick must move before the game sees it. Higher if the camera or Pokemon drift on their own.", R_PAD_DZ};
    p[n++] = {K_CHOICE, "Rumble", "How strongly the controller vibrates when the game rumbles. Xbox controllers.", R_PAD_RUMBLE};
    p[n++] = {K_TOGGLE, "Motion aiming", "Aim throws by moving a PlayStation controller (its gyro), as with Joy-Con. Also turn on the game's own motion controls in its Options.", R_PAD_MOTION};
    p[n++] = {K_TOGGLE, "Swap sticks", "The left stick turns the camera, the right stick moves (Xbox controllers).", R_PAD_SWAP};
    p[n++] = {K_TOGGLE, "Invert left stick up / down", "Up on the left stick moves down.", R_PAD_ILY};
    p[n++] = {K_TOGGLE, "Invert right stick up / down", "Up on the right stick looks down.", R_PAD_IRY};
    p[n++] = {K_ACTION, "Reset to the default layout", "This controller kind's buttons back to the Switch layout by position (Xbox B / PlayStation Circle = Switch A).", R_PAD_RESET};
    g_pad_n = n;
}
static const Row *rows_of(int t, int *n)
{
    switch (t) {
    case T_KEYS: control_rows(); *n = g_keys_n; return g_keys_rows;
    case T_PADS: control_rows(); *n = g_pad_n; return g_pad_rows;
    case T_DEBUG: *n = (int)(sizeof kDebug / sizeof *kDebug); return kDebug;
    case T_CHEATS: *n = (int)(sizeof kCheats / sizeof *kCheats); return kCheats;
    case T_ONLINE: *n = (int)(sizeof kOnline / sizeof *kOnline); return kOnline;
    case T_GRAPHICS: *n = (int)(sizeof kGraphics / sizeof *kGraphics); return kGraphics;
    case T_WORLD: *n = (int)(sizeof kWorld / sizeof *kWorld); return kWorld;
    case T_SOUND: *n = (int)(sizeof kSound / sizeof *kSound); return kSound;
    case T_CONTROLS: *n = (int)(sizeof kControls / sizeof *kControls); return kControls;
    default: *n = (int)(sizeof kGame / sizeof *kGame); return kGame;
    }
}
static int g_tab, g_row[T_ALL], g_quit_armed, g_mods_from_menu, g_last_volume = 100;
// "press the new key / button": the row's action, add (keys: one more), when it began, what was already held then
static int g_cap = -1, g_cap_add, g_cap_after;      // g_cap_after: input ignored until everything is let go
static double g_cap_t;
static bool g_cap_base[256];
static uint64_t g_cap_pbase;
static int g_reset_armed;
// controller profiles (Settings/controller_profiles): the list, the chosen one, and a short message after an action
static char g_prof[32][64];
static int g_prof_n, g_prof_sel;
static char g_prof_msg[96];
static int g_prof_msg_id;
static double g_prof_msg_t = -10, g_prof_listed = -10;
static void prof_refresh(bool now)
{
    double t = ImGui::GetTime();
    if (!now && t - g_prof_listed < 2.0) return;               // files changed by the launcher show up too
    g_prof_listed = t;
    char keep[64];
    snprintf(keep, sizeof keep, "%s", g_prof_sel < g_prof_n ? g_prof[g_prof_sel] : "");
    g_prof_n = sw_pad_profiles(g_prof, 32);
    g_prof_sel = 0;
    for (int i = 0; i < g_prof_n; i++) if (!strcmp(g_prof[i], keep)) g_prof_sel = i;
}
static void prof_say(int id, const char *fmt, const char *name)
{
    snprintf(g_prof_msg, sizeof g_prof_msg, fmt, name);
    g_prof_msg_id = id;
    g_prof_msg_t = ImGui::GetTime();
}                           // "Reset all keys" / "Reset to the default layout" pressed once
static const double kSens[] = {0.25, 0.5, 0.75, 1.0, 1.25, 1.5, 2.0, 2.5, 3.0, 4.0, 5.0, 7.5, 10.0};
static float g_tab_x0, g_tab_x1, g_open_t;           // the gold underline (eased), open fade (s)

static const char *info_value(int id)
{
    static char b[96];
    switch (id) {
    case R_I_CAM: {
        float p[3];
        if (sw_camera_pos(p)) snprintf(b, sizeof b, "%.1f   %.1f   %.1f", p[0], p[1], p[2]);
        else snprintf(b, sizeof b, "--");
        return b;
    }
    case R_I_CPU: {
        const char *c = getenv("SW_CORES");
        snprintf(b, sizeof b, "%s, %s cores", sw_multicore() ? "multi-core" : "single core", c && *c ? c : "auto");
        return b;
    }
    case R_MP_STATUS: sw_net_status(b, sizeof b); return b;
    case R_MP_PARTNER: {
        float p[3], c[3];
        char name[24], area[16];
        int same, st = sw_net_partner(p, name, sizeof name, area, sizeof area, &same);
        if (!st) return "--";
        if (st == 1 && sw_camera_pos(c)) {
            float dx = p[0] - c[0], dy = p[1] - c[1], dz = p[2] - c[2];
            snprintf(b, sizeof b, "%s  -  %s  -  %.0f m", name, area_name(area), sqrtf(dx * dx + dy * dy + dz * dz));
        } else snprintf(b, sizeof b, "%s  -  %s%s", name, area_name(area), same ? " (not out in the world)" : "");
        return b;
    }
    case R_I_GPU: return "F10";
    case R_I_MENU: return "-  +   /   F1";
    case R_I_FPS: return "F3";
    case R_I_PERF: return "F10";
    case R_I_MODS: return "F4";
    case R_I_FULL: return "F11";
    case R_I_PADKIND: {
        int l = sw_pad_layout_now();
        uint64_t bits;
        snprintf(b, sizeof b, "%s%s", l ? "Other controller (PlayStation, Switch Pro...)" : "Xbox controller",
                 sw_pad_raw(l, &bits) ? "" : "  -  not connected");
        return b;
    }
    default: return "";
    }
}
static bool toggled_on(int id);
static int g_ch_spot;                                    // the Cheats tab's chosen saved spot (0..2)
static void value_text(const Row &r, char *buf, size_t n)
{
    if (r.id >= R_CH_ON && r.id <= R_CH_OFF) {                // the Cheats tab
        bool en = sw_cheat_get(SW_CHEAT_ENABLED) != 0;
        if (!sw_cheat_available()) { snprintf(buf, n, "%s", r.id == R_CH_ON ? "Game 1.0.0 only" : ""); return; }
        if (r.id == R_CH_ON) { snprintf(buf, n, "%s", g_reset_armed == R_CH_ON ? "Press again to turn on" : en ? "On" : "Off"); return; }
        if (r.id == R_CH_OFF || ((r.id == R_CH_SPOT_SAVE || r.id == R_CH_SPOT_GO || r.id == R_CH_UNSTUCK) && en)) { buf[0] = 0; return; }
        if (!en) { snprintf(buf, n, "%s", r.kind == K_CHOICE ? "Cheats not on" : "Off"); return; }
        if (r.id == R_CH_SPEED) { int v = sw_cheat_get(SW_CHEAT_SPEED); snprintf(buf, n, v % 10 ? "%.1fx" : "%.0fx", v / 10.0); return; }
        if (r.id == R_CH_GRAV) { snprintf(buf, n, "%d%%", sw_cheat_get(SW_CHEAT_GRAVITY) * 10); return; }
        if (r.id == R_CH_SPOT) { snprintf(buf, n, "Spot %d%s", g_ch_spot + 1, sw_cheat_spot_saved(g_ch_spot) ? "" : " (empty)"); return; }
        snprintf(buf, n, "%s", toggled_on(r.id) ? "On" : "Off");
        return;
    }
    switch (r.id) {
    case R_FPS: snprintf(buf, n, "%d fps", sw_fps_get() ? sw_fps_get() : 30); break;
    case R_DRAWDIST: case R_DETAILDIST: {
        static const char *k[5] = {"Original", "High (2x)", "Very high (3x)", "Ultra (5x)", "Max (10x)"};
        snprintf(buf, n, "%s", k[r.id == R_DRAWDIST ? sw_drawdist_get() : sw_detail_get()]);
        break;
    }
    case R_NPCDIST: {
        static const char *k[5] = {"Original (100 m)", "150 m", "200 m", "300 m", "Max (400 m)"};
        snprintf(buf, n, "%s", k[sw_npcdist_get()]);
        break;
    }
    case R_SHADOW: {
        int s = sw_shadow_get(), run = sw_shadow_running();
        if (s == run) snprintf(buf, n, s == 1 ? "Original" : "%dx", s);
        else snprintf(buf, n, s == 1 ? "Original (next start)" : "%dx (next start)", s);
        break;
    }
    case R_SPEED: snprintf(buf, n, "%gx", (double)kSpeeds[speed_index()]); break;
    case R_PRESET: { int k = preset_now(); snprintf(buf, n, "%s", k < 0 ? "Custom" : kPresetName[k]); break; }
    case R_DLAA: { static const char *k[4] = {"Off", "On", "On (next start)", "On (not available)"}; snprintf(buf, n, "%s", k[sw_dlaa_state()]); break; }
    case R_UPSCALE: snprintf(buf, n, "%s", sw_upscale_get() ? "FSR 1" : "Bilinear"); break;
    case R_SHARP: snprintf(buf, n, "%d", sw_sharp_get() * 10); break;
    case R_COLORS: { static const char *k[3] = {"Original", "Vivid", "Rich"}; snprintf(buf, n, "%s", k[sw_colors_get()]); break; }
    case R_RES: { static const char *k[5] = {"", "Original", "2x", "3x", "4x"}; snprintf(buf, n, "%s", k[sw_res_get()]); break; }
    case R_ANISO: { static const char *k[5] = {"Original", "2x", "4x", "8x", "16x"}; snprintf(buf, n, "%s", k[sw_aniso_get()]); break; }
    case R_PRESENT: { static const char *k[3] = {"On", "Fast", "Off"}; snprintf(buf, n, "%s", k[sw_present_get()]); break; }
    case R_FRAMEGEN: {
        int lv = sw_fg_level(), e = sw_fg_effective();
        if (lv < 2) snprintf(buf, n, "Off");
        else if (e > 1 && e < lv) snprintf(buf, n, "%dx (%dx on this monitor)", lv, e);
        else snprintf(buf, n, "%dx", lv);
        break;
    }
    case R_COUNTER: { static const char *k[4] = {"Off", "FPS", "Compact", "Detailed"}; snprintf(buf, n, "%s", k[sw_menu_fps_counter() & 3]); break; }
    case R_FULLSCREEN: snprintf(buf, n, "%s", sw_menu_fullscreen_state() ? "On" : "Off"); break;
    case R_VOLUME: snprintf(buf, n, "%d%%", sw_audio_volume()); break;
    case R_SOUND: snprintf(buf, n, "%s", sw_audio_volume() > 0 ? "On" : "Off"); break;
    case R_QUIT: snprintf(buf, n, "%s", g_quit_armed ? "Press again to quit" : ""); break;
    case R_MP_MARKER: snprintf(buf, n, "%s", g_mp_marker ? "On" : "Off"); break;
    case R_MP_HOST: snprintf(buf, n, "%s", sw_net_mode() ? "Disconnect" : "Start hosting"); break;
    case R_KB_RESET: case R_PAD_RESET: snprintf(buf, n, "%s", g_reset_armed == r.id ? "Press again to reset" : ""); break;
    case R_PROF: case R_PROF_SAVE: case R_PROF_NEW: case R_PROF_DEL:
        prof_refresh(false);
        if (g_prof_msg_id == r.id && ImGui::GetTime() - g_prof_msg_t < 3.0) snprintf(buf, n, "%s", g_prof_msg);
        else if (g_reset_armed == r.id) snprintf(buf, n, "%s", r.id == R_PROF_DEL ? "Press again to delete" : "Press again to replace it");
        else if (r.id == R_PROF) snprintf(buf, n, "%s", g_prof_n ? g_prof[g_prof_sel] : "None saved yet");
        else buf[0] = 0;
        break;
    case R_M_CAM: case R_M_INV: case R_M_SENS: {
        int cam, inv; double sens;
        sw_mouse_get(&cam, &sens, &inv);
        if (r.id == R_M_SENS) snprintf(buf, n, "%.2g", sens);
        else snprintf(buf, n, "%s", (r.id == R_M_CAM ? cam : inv) ? "On" : "Off");
        break;
    }
    case R_PAD_MOTION:
        snprintf(buf, n, "%s", !sw_motion_enabled() ? "Off" : sw_motion_live() ? "On" : "On (no PlayStation controller)");
        break;
    case R_PAD_RUMBLE: {
        int st = sw_rumble_strength();
        if (st) snprintf(buf, n, "%d%%", st);
        else snprintf(buf, n, "Off");
        break;
    }
    case R_PAD_DZ: case R_PAD_SWAP: case R_PAD_ILY: case R_PAD_IRY: {
        int o[4];
        sw_pad_options(&o[0], &o[1], &o[2], &o[3]);
        if (r.id == R_PAD_DZ) snprintf(buf, n, "%d%%", o[0]);
        else snprintf(buf, n, "%s", o[r.id - R_PAD_DZ] ? "On" : "Off");
        break;
    }
    default: buf[0] = 0; break;
    }
}
static bool toggled_on(int id)
{
    if (id == R_M_CAM || id == R_M_INV) {
        int cam, inv; double sens;
        sw_mouse_get(&cam, &sens, &inv);
        return (id == R_M_CAM ? cam : inv) != 0;
    }
    if (id >= R_PAD_SWAP && id <= R_PAD_IRY) {
        int o[4];
        sw_pad_options(&o[0], &o[1], &o[2], &o[3]);
        return o[id - R_PAD_DZ] != 0;
    }
    switch (id) {
    case R_CH_ON: return sw_cheat_get(SW_CHEAT_ENABLED) != 0;
    case R_CH_FLY: return sw_cheat_get(SW_CHEAT_ENABLED) && sw_cheat_get(SW_CHEAT_FLY);
    case R_CH_NOCLIP: return sw_cheat_get(SW_CHEAT_ENABLED) && sw_cheat_get(SW_CHEAT_NOCLIP);
    case R_CH_MOON: return sw_cheat_get(SW_CHEAT_ENABLED) && sw_cheat_get(SW_CHEAT_MOONJUMP);
    case R_CH_NOFALL: return sw_cheat_get(SW_CHEAT_ENABLED) && sw_cheat_get(SW_CHEAT_NOFALL);
    case R_CH_GOD: return sw_cheat_get(SW_CHEAT_ENABLED) && sw_cheat_get(SW_CHEAT_GOD);
    case R_PAD_MOTION: return sw_motion_enabled() != 0;
    case R_MP_MARKER: return g_mp_marker != 0;
    case R_FULLSCREEN: return sw_menu_fullscreen_state() != 0;
    case R_SOUND: return sw_audio_volume() > 0;
    default: return false;
    }
}
static void change(const Row &r, int dir)       // left / right
{
    if (r.id >= R_CH_ON && r.id <= R_CH_SPOT) {               // the Cheats tab: nothing until they are enabled
        if (!sw_cheat_available()) return;
        bool en = sw_cheat_get(SW_CHEAT_ENABLED) != 0;
        if (r.id == R_CH_ON) {
            if (en) { sw_cheat_set(SW_CHEAT_ENABLED, 0); g_reset_armed = 0; }
            else if (g_reset_armed != R_CH_ON) g_reset_armed = R_CH_ON;   // the warning first: press again
            else { sw_cheat_set(SW_CHEAT_ENABLED, 1); g_reset_armed = 0; }
            return;
        }
        if (!en) return;
        if (r.id == R_CH_SPEED || r.id == R_CH_GRAV) {
            const int *v = r.id == R_CH_SPEED ? kChSpeed : kChGrav;
            int cnt = r.id == R_CH_SPEED ? 7 : 6, k = 0, cur = sw_cheat_get(r.id == R_CH_SPEED ? SW_CHEAT_SPEED : SW_CHEAT_GRAVITY);
            for (int i = 0; i < cnt; i++) if (v[i] == cur) k = i;
            k = (k + (dir < 0 ? cnt - 1 : 1)) % cnt;
            sw_cheat_set(r.id == R_CH_SPEED ? SW_CHEAT_SPEED : SW_CHEAT_GRAVITY, v[k]);
            return;
        }
        if (r.id == R_CH_SPOT) { g_ch_spot = (g_ch_spot + (dir < 0 ? 2 : 1)) % 3; return; }
        int key = r.id == R_CH_FLY ? SW_CHEAT_FLY : r.id == R_CH_NOCLIP ? SW_CHEAT_NOCLIP : r.id == R_CH_MOON ? SW_CHEAT_MOONJUMP :
                  r.id == R_CH_GOD ? SW_CHEAT_GOD : SW_CHEAT_NOFALL;
        sw_cheat_set(key, !sw_cheat_get(key));
        return;
    }
    switch (r.id) {
    case R_FPS: {
        static const int rates[] = {30, 60, 90, 120, 240};
        int cur = sw_fps_get() ? sw_fps_get() : 30, k = 0;
        for (int i = 0; i < 5; i++) if (rates[i] == cur) k = i;
        sw_fps_set(rates[(k + (dir < 0 ? 4 : 1)) % 5]);
        break;
    }
    case R_FRAMEGEN:
        sw_fg_set((sw_fg_level() - 1 + (dir < 0 ? 9 : 1)) % 10 + 1);   // Off, 2x .. 10x
        break;
    case R_DRAWDIST:
        sw_drawdist_set((sw_drawdist_get() + (dir < 0 ? 4 : 1)) % 5);
        break;
    case R_DETAILDIST:
        sw_detail_set((sw_detail_get() + (dir < 0 ? 4 : 1)) % 5);
        break;
    case R_NPCDIST:
        sw_npcdist_set((sw_npcdist_get() + (dir < 0 ? 4 : 1)) % 5);
        break;
    case R_SHADOW:
        sw_shadow_set((sw_shadow_get() - 1 + (dir < 0 ? 3 : 1)) % 4 + 1);   // Original, 2x, 3x, 4x
        break;
    case R_PRESET: { int k = preset_now(); preset_apply(k < 0 ? (dir < 0 ? 3 : 0) : (k + (dir < 0 ? 3 : 1)) % 4); break; }
    case R_SPEED: sw_game_speed_set(kSpeeds[(speed_index() + (dir < 0 ? 5 : 1)) % 6]); break;
    case R_DLAA: sw_dlaa_set(!sw_dlaa_get()); break;
    case R_UPSCALE: sw_upscale_set(!sw_upscale_get()); break;
    case R_SHARP: sw_sharp_set((sw_sharp_get() + (dir < 0 ? 10 : 1)) % 11); break;
    case R_COLORS: sw_colors_set((sw_colors_get() + (dir < 0 ? 2 : 1)) % 3); break;
    case R_RES:
        sw_res_set((sw_res_get() - 1 + (dir < 0 ? 3 : 1)) % 4 + 1);   // Original, 2x, 3x, 4x
        break;
    case R_ANISO:
        sw_aniso_set((sw_aniso_get() + (dir < 0 ? 4 : 1)) % 5);
        break;
    case R_PRESENT:
        sw_present_set((sw_present_get() + (dir < 0 ? 2 : 1)) % 3);
        break;
    case R_VOLUME: {
        int v = sw_audio_volume() + dir * 5;
        sw_audio_set_volume(v < 0 ? 0 : v > 100 ? 100 : v);
        if (sw_audio_volume() > 0) g_last_volume = sw_audio_volume();
        break;
    }
    case R_COUNTER:
        sw_menu_set_fps_counter((sw_menu_fps_counter() + (dir < 0 ? 3 : 1)) % 4);
        break;
    case R_FULLSCREEN: case R_SOUND: break;   // toggles: A or click (left / right too)
    case R_MP_MARKER: g_mp_marker = !g_mp_marker; break;
    case R_M_SENS: case R_M_CAM: case R_M_INV: {
        int cam, inv; double sens;
        sw_mouse_get(&cam, &sens, &inv);
        if (r.id == R_M_CAM) cam = !cam;
        else if (r.id == R_M_INV) inv = !inv;
        else {
            const int ns = (int)(sizeof kSens / sizeof *kSens);
            int k = 0;
            for (int i = 0; i < ns; i++) if (kSens[i] <= sens + 1e-6) k = i;
            sens = kSens[(k + (dir < 0 ? ns - 1 : 1)) % ns];
        }
        sw_mouse_set(cam, sens, inv);
        sw_keys_save();
        return;
    }
    case R_PROF:
        prof_refresh(false);
        if (g_prof_n) g_prof_sel = (g_prof_sel + (dir < 0 ? g_prof_n - 1 : 1)) % g_prof_n;
        g_reset_armed = 0;
        return;
    case R_PAD_MOTION: sw_motion_set_enabled(!sw_motion_enabled()); return;
    case R_PAD_RUMBLE:                                         // off, 25 % .. 100 % in steps of 25
        sw_rumble_set_strength(((sw_rumble_strength() / 25 + (dir < 0 ? 4 : 1)) % 5) * 25);
        return;
    case R_PAD_DZ: case R_PAD_SWAP: case R_PAD_ILY: case R_PAD_IRY: {
        int o[4];
        sw_pad_options(&o[0], &o[1], &o[2], &o[3]);
        if (r.id == R_PAD_DZ) o[0] = ((o[0] / 2 + (dir < 0 ? 25 : 1)) % 26) * 2;   // 0 .. 50 in steps of 2
        else o[r.id - R_PAD_DZ] = !o[r.id - R_PAD_DZ];
        sw_pad_set_options(o[0], o[1], o[2], o[3]);
        sw_pad_save();
        return;
    }
    default: return;
    }
    if (r.kind == K_TOGGLE) {
        if (r.id == R_FULLSCREEN) sw_menu_request(SW_MENU_ACT_FULLSCREEN);
        else if (r.id == R_SOUND) {
            if (sw_audio_volume() > 0) { g_last_volume = sw_audio_volume(); sw_audio_set_volume(0); }
            else sw_audio_set_volume(g_last_volume > 0 ? g_last_volume : 100);
        }
    }
}
static void capture_begin(int action, int add)
{
    g_cap = action;
    g_cap_add = add;
    g_cap_t = ImGui::GetTime();
    for (int vk = 1; vk < 256; vk++) g_cap_base[vk] = (GetAsyncKeyState(vk) & 0x8000) != 0;   // held now: not it
    uint64_t bits = 0;
    sw_pad_raw(sw_pad_layout_now(), &bits);
    g_cap_pbase = bits;
    sw_menu_set_capture(1);
}
static void capture_end(void) { g_cap = -1; g_cap_after = 1; sw_menu_set_capture(0); }
static bool key_capturable(int vk)
{
    switch (vk) {
    case VK_SHIFT: case VK_CONTROL: case VK_MENU:            // the left / right ones are reported too
    case VK_ESCAPE:                                         // cancels
    case VK_F1: case VK_F2: case VK_F3: case VK_F4: case VK_F10: case VK_F11:   // the game window's own keys
    case VK_LWIN: case VK_RWIN: case VK_APPS:
        return false;
    default: return vk != 0x07 && vk != 0x0A && vk != 0x0B && (vk < 0xE5 || vk > 0xFE) && vk != 0xFF;
    }
}
// each frame while a row waits: the first key / button pressed that was not held when it began
static void capture_poll(void)
{
    if (g_cap < 0) return;
    bool keys = g_tab == T_KEYS;
    if ((GetAsyncKeyState(VK_ESCAPE) & 0x8000) || ImGui::GetTime() - g_cap_t > 6.0 || (g_tab != T_KEYS && g_tab != T_PADS)) {
        capture_end();
        return;
    }
    if (keys) {
        for (int vk = 1; vk < 256; vk++) {
            bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
            if (!down) { g_cap_base[vk] = false; continue; }
            if (g_cap_base[vk] || !key_capturable(vk)) continue;
            int cur[4] = {0}, k[4] = {0};
            int n = g_cap_add ? sw_keys_get(g_cap, cur) : 0;
            for (int i = 0; i < n && i < 3; i++) k[i] = cur[i];
            if (n >= 4) { k[0] = cur[1]; k[1] = cur[2]; k[2] = cur[3]; n = 3; }   // full: the oldest goes
            k[n < 4 ? n : 3] = vk;
            sw_keys_set(g_cap, k);
            sw_keys_save();
            capture_end();
            return;
        }
        return;
    }
    int layout = sw_pad_layout_now();
    uint64_t bits = 0;
    if (!sw_pad_raw(layout, &bits)) return;
    g_cap_pbase &= bits;                                     // let go: may count when pressed again
    uint64_t fresh = bits & ~g_cap_pbase & sw_pad_capturable(layout);
    if (!fresh) return;
    int input = 0;
    while (!(fresh & (1ull << input))) input++;
    sw_pad_assign(layout, g_cap, input);
    sw_pad_save();
    capture_end();
}
static void activate(const Row &r)
{
    if (r.id != R_QUIT) g_quit_armed = 0;
    if (r.id != R_KB_RESET && r.id != R_PAD_RESET && r.id != R_PROF_SAVE && r.id != R_PROF_DEL && r.id != R_CH_ON) g_reset_armed = 0;
    if (r.id == R_PROF) {                                   // A on the profile: load it
        prof_refresh(true);
        if (!g_prof_n) prof_say(R_PROF, "%sNone saved yet", "");
        else if (sw_pad_profile_load(g_prof[g_prof_sel])) prof_say(R_PROF, "%s - loaded", g_prof[g_prof_sel]);
        else prof_say(R_PROF, "%s - could not load it", g_prof[g_prof_sel]);
        return;
    }
    if (r.kind == K_BIND) { capture_begin(r.id >= R_PB0 ? r.id - R_PB0 : r.id - R_KB0, 0); return; }
    switch (r.kind) {
    case K_CHOICE: case K_SLIDER: change(r, 1); return;
    case K_TOGGLE: change(r, 1); return;
    case K_INFO: return;
    default: break;
    }
    switch (r.id) {
    case R_CONTINUE: sw_menu_overlay_set(0); break;
    case R_MODS: g_mods_from_menu = 1; sw_menu_overlay_open_page(SW_OVL_MODS); break;
    case R_RESET:
        preset_apply(0);                           // resolution 1x, shadows 1x, distances Original, 16x filtering
        sw_upscale_set(1); sw_sharp_set(5); sw_colors_set(0); sw_present_set(0); sw_dlaa_set(0);
        break;
    case R_SHOT: sw_menu_request(SW_MENU_ACT_SCREENSHOT); sw_menu_overlay_set(0); break;   // the shot: the game only
    case R_KEYS: g_tab = T_KEYS; break;                                 // the Controls tab's pages
    case R_PAD: g_tab = T_PADS; prof_refresh(true); break;
    case R_PROF_NEW: {
        prof_refresh(true);
        char name[64];
        for (int k = 1; k < 1000; k++) {                    // the first free "Profile N"
            snprintf(name, sizeof name, "Profile %d", k);
            bool used = false;
            for (int i = 0; i < g_prof_n; i++) used |= !_stricmp(g_prof[i], name);
            if (!used) break;
        }
        if (sw_pad_profile_save(name)) {
            prof_refresh(true);
            for (int i = 0; i < g_prof_n; i++) if (!strcmp(g_prof[i], name)) g_prof_sel = i;
            prof_say(R_PROF_NEW, "Saved as %s", name);
        } else prof_say(R_PROF_NEW, "%sCould not save it", "");
        break;
    }
    case R_PROF_SAVE: case R_PROF_DEL:
        prof_refresh(true);
        if (!g_prof_n) { prof_say(r.id, "%sNo profile chosen", ""); g_reset_armed = 0; break; }
        if (g_reset_armed != r.id) { g_reset_armed = r.id; break; }
        g_reset_armed = 0;
        if (r.id == R_PROF_SAVE) {
            if (sw_pad_profile_save(g_prof[g_prof_sel])) prof_say(r.id, "Saved to %s", g_prof[g_prof_sel]);
            else prof_say(r.id, "%sCould not save it", "");
        } else {
            char gone[64];
            snprintf(gone, sizeof gone, "%s", g_prof[g_prof_sel]);
            if (sw_pad_profile_delete(gone)) { prof_refresh(true); prof_say(r.id, "%s deleted", gone); }
            else prof_say(r.id, "%sCould not delete it", "");
        }
        break;
    case R_KB_RESET: case R_PAD_RESET:
        if (g_reset_armed != r.id) { g_reset_armed = r.id; break; }
        g_reset_armed = 0;
        if (r.id == R_KB_RESET) { sw_keys_reset_all(); sw_keys_save(); }
        else { sw_pad_reset(sw_pad_layout_now()); sw_pad_save(); }
        break;
    case R_CH_SPOT_SAVE: case R_CH_SPOT_GO: case R_CH_UNSTUCK:   // done in the game's next frame (the menu closes)
        if (!sw_cheat_available() || !sw_cheat_get(SW_CHEAT_ENABLED)) break;
        sw_cheat_do(r.id == R_CH_SPOT_SAVE ? SW_CHEAT_SAVE_SPOT : r.id == R_CH_SPOT_GO ? SW_CHEAT_GO_SPOT : SW_CHEAT_UNSTUCK, g_ch_spot);
        sw_menu_overlay_set(0);
        break;
    case R_MP_GO: sw_net_warp_request(); sw_menu_overlay_set(0); break;   // done in the game's next frame
    case R_MP_HOST: if (sw_net_mode()) sw_net_stop(); else sw_net_host(27630); break;
    case R_CH_OFF:
        sw_cheat_set(SW_CHEAT_FLY, 0); sw_cheat_set(SW_CHEAT_NOCLIP, 0); sw_cheat_set(SW_CHEAT_MOONJUMP, 0);
        sw_cheat_set(SW_CHEAT_GOD, 0);
        sw_cheat_set(SW_CHEAT_NOFALL, 0); sw_cheat_set(SW_CHEAT_SPEED, 10); sw_cheat_set(SW_CHEAT_GRAVITY, 10);
        sw_cheat_set(SW_CHEAT_ENABLED, 0);
        break;
    case R_QUIT:
        if (g_quit_armed) sw_menu_request(SW_MENU_ACT_QUIT);
        else g_quit_armed = 1;
        break;
    }
}

// colours of the page (Hisui paper, the launcher's palette)
static ImU32 C(int r, int g, int b, float a = 1.0f) { return IM_COL32(r, g, b, (int)(255 * a)); }
static const int PAPER[3] = {246, 238, 218}, INK[3] = {43, 39, 33}, MUTED[3] = {139, 125, 99}, GOLD[3] = {176, 134, 47},
                 NAVY[3] = {43, 68, 112}, NAVYSOFT[3] = {221, 227, 238}, CREAM[3] = {251, 246, 234};
#define RGB3(c, a) C((c)[0], (c)[1], (c)[2], (a))

static ImVec2 text_size(ImFont *f, float size, const char *t) { return f->CalcTextSizeA(size, FLT_MAX, 0, t); }
static void text(ImDrawList *dl, ImFont *f, float size, ImVec2 pos, ImU32 col, const char *t)
{
    dl->AddText(f, size, pos, col, t);
}
static void diamond(ImDrawList *dl, ImVec2 c, float r, ImU32 col)
{
    dl->AddQuadFilled(ImVec2(c.x, c.y - r), ImVec2(c.x + r, c.y), ImVec2(c.x, c.y + r), ImVec2(c.x - r, c.y), col);
}
/* A hint's Switch button as the controller in use names it (sw_input_pad_style): Xbox and PlayStation by position (the
 * Switch's A, on the right, is Xbox B and PlayStation Circle).  PlayStation's face buttons are drawn as shapes ("@o",
 * "@x", "@t", "@s"); a name longer than a letter becomes a pill. */
static const char *pad_label(const char *sw, bool *round)
{
    int st = sw_input_pad_style();
    if (st == SW_PAD_STYLE_SWITCH) return sw;
    static const char *const map[][3] = {
        {"A", "B", "@o"}, {"B", "A", "@x"}, {"X", "Y", "@t"}, {"Y", "X", "@s"}, {"+", "Menu", "Options"},
        {"-", "View", "Create"}, {"L  R", "LB  RB", "L1  R1"}, {"ZL", "LT", "L2"}, {"ZR", "RT", "R2"}};
    for (auto &m : map)
        if (!strcmp(sw, m[0])) {
            const char *t = m[st == SW_PAD_STYLE_XBOX ? 1 : 2];
            if (t[0] != '@' && strlen(t) > 1) *round = false;
            return t;
        }
    return sw;
}
static void badge(ImDrawList *dl, ImFont *f, float size, ImVec2 c, const char *t, bool round, float a)
{   // a pad button as in the game's hints: a cream disc / pill with the letter in navy
    float r = size * 0.62f;
    if (t[0] == '@') {                                   // PlayStation: the shape, in navy on the cream disc
        dl->AddCircleFilled(c, r, RGB3(CREAM, a), 24);
        ImU32 col = RGB3(NAVY, a);
        float k = r * 0.5f, th = size * 0.11f;
        switch (t[1]) {
        case 'o': dl->AddCircle(c, k, col, 20, th); break;
        case 'x': dl->AddLine(ImVec2(c.x - k, c.y - k), ImVec2(c.x + k, c.y + k), col, th);
                  dl->AddLine(ImVec2(c.x - k, c.y + k), ImVec2(c.x + k, c.y - k), col, th); break;
        case 's': dl->AddRect(ImVec2(c.x - k * 0.85f, c.y - k * 0.85f), ImVec2(c.x + k * 0.85f, c.y + k * 0.85f), col, 0, 0, th); break;
        case 't': dl->AddTriangle(ImVec2(c.x, c.y - k), ImVec2(c.x + k, c.y + k * 0.75f), ImVec2(c.x - k, c.y + k * 0.75f), col, th); break;
        }
        return;
    }
    ImVec2 ts = text_size(f, size, t);
    if (round) dl->AddCircleFilled(c, r, RGB3(CREAM, a), 24);
    else dl->AddRectFilled(ImVec2(c.x - ts.x / 2 - r * 0.6f, c.y - r * 0.8f), ImVec2(c.x + ts.x / 2 + r * 0.6f, c.y + r * 0.8f),
                           RGB3(CREAM, a), r * 0.5f);
    text(dl, f, size, ImVec2(c.x - ts.x / 2, c.y - ts.y / 2), RGB3(NAVY, a), t);
}
}   // namespace gm

static void layout_menu(float W, float H, float s)
{
    using namespace gm;
    ImGuiIO &io = ImGui::GetIO();
    g_open_t += io.DeltaTime;
    float a = g_open_t / 0.16f;                                  // fade + rise in
    a = a > 1 ? 1 : a;
    float ease = 1 - (1 - a) * (1 - a) * (1 - a);
    ImFont *body = ImGui::GetFont(), *serif = g_font_serif ? g_font_serif : body,
           *big = g_font_serif_big ? g_font_serif_big : body, *small = g_font_small ? g_font_small : body;
    float fb = body->FontSize, fs = serif->FontSize, fbig = big->FontSize, fsm = small->FontSize;

    // --- input (own navigation: the window has no ImGui nav).  None while a Controls page waits for the key / button
    // to bind, and after it until everything is let go (the bound press must not also choose in this menu)
    int n = 0;
    const Row *rows = rows_of(g_tab, &n);
    int &sel = g_row[g_tab];
    if (sel >= n) sel = n - 1;
    capture_poll();
    if (g_cap_after) {
        bool held = sw_menu_pad_raw() != 0;
        for (int vk = 1; vk < 256 && !held; vk++) held = vk != VK_ESCAPE && key_capturable(vk) && (GetAsyncKeyState(vk) & 0x8000);
        if (!held) g_cap_after = 0;
    }
    const bool ctl_open = g_cap >= 0 || g_cap_after;
    const bool sub = g_tab == T_KEYS || g_tab == T_PADS;      // a Controls page: the tabs show Controls
    auto pressed = [ctl_open](ImGuiKey k) { return !ctl_open && ImGui::IsKeyPressed(k, true); };
    auto tapped = [ctl_open](ImGuiKey k) { return !ctl_open && ImGui::IsKeyPressed(k, false); };
    {
        int shown = sub ? T_CONTROLS : g_tab;
        if (pressed(ImGuiKey_GamepadL1) || pressed(ImGuiKey_Q) || pressed(ImGuiKey_PageUp)) { g_tab = (shown + T_COUNT - 1) % T_COUNT; g_quit_armed = g_reset_armed = 0; }
        if (pressed(ImGuiKey_GamepadR1) || pressed(ImGuiKey_E) || pressed(ImGuiKey_PageDown) || pressed(ImGuiKey_Tab)) { g_tab = (shown + 1) % T_COUNT; g_quit_armed = g_reset_armed = 0; }
    }
    rows = rows_of(g_tab, &n);
    int &cur = g_row[g_tab];
    if (cur >= n) cur = n - 1;
    if (pressed(ImGuiKey_GamepadDpadUp) || pressed(ImGuiKey_UpArrow) || pressed(ImGuiKey_W)) { cur = (cur + n - 1) % n; g_quit_armed = 0; }
    if (pressed(ImGuiKey_GamepadDpadDown) || pressed(ImGuiKey_DownArrow) || pressed(ImGuiKey_S)) { cur = (cur + 1) % n; g_quit_armed = 0; }
    if (pressed(ImGuiKey_GamepadDpadLeft) || pressed(ImGuiKey_LeftArrow) || pressed(ImGuiKey_A)) change(rows[cur], -1);
    if (pressed(ImGuiKey_GamepadDpadRight) || pressed(ImGuiKey_RightArrow) || pressed(ImGuiKey_D)) change(rows[cur], 1);
    if (tapped(ImGuiKey_GamepadFaceDown) || tapped(ImGuiKey_Enter) || tapped(ImGuiKey_Space))
        activate(rows[cur]);
    if (rows[cur].kind == K_BIND) {                         // X clear, Y add a key (keyboard page)
        if (tapped(ImGuiKey_GamepadFaceUp) || tapped(ImGuiKey_Delete)) {
            if (g_tab == T_KEYS) { int none[4] = {0}; sw_keys_set(rows[cur].id - R_KB0, none); sw_keys_save(); }
            else { sw_pad_clear(sw_pad_layout_now(), rows[cur].id - R_PB0); sw_pad_save(); }
        }
        if (g_tab == T_KEYS && (tapped(ImGuiKey_GamepadFaceLeft) || tapped(ImGuiKey_Insert)))
            capture_begin(rows[cur].id - R_KB0, 1);
    }
    if (sub && (tapped(ImGuiKey_GamepadFaceRight) || tapped(ImGuiKey_Escape) || tapped(ImGuiKey_Backspace))) {
        g_tab = T_CONTROLS;                                 // back to the Controls tab
        g_reset_armed = 0;
        rows = rows_of(g_tab, &n);
    } else if (tapped(ImGuiKey_GamepadFaceRight) || tapped(ImGuiKey_Escape) || tapped(ImGuiKey_Backspace)) {
        sw_menu_overlay_set(0);
        return;
    }

    // --- the page
    ImDrawList *bg = ImGui::GetBackgroundDrawList();
    bg->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(8, 10, 18, (int)(120 * ease)));   // dim the game
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(W, H));
    ImGui::Begin("##gamemenu", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                                         ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings |
                                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollWithMouse);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float pw = W * 0.80f < 1000 * s ? W * 0.80f : 1000 * s, ph = H * 0.84f < 640 * s ? H * 0.84f : 640 * s;
    float x0 = (W - pw) / 2, y0 = (H - ph) / 2 + (1 - ease) * 18 * s, x1 = x0 + pw, y1 = y0 + ph;
    float R = 14 * s;
    dl->AddRectFilled(ImVec2(x0 + 8 * s, y0 + 10 * s), ImVec2(x1 + 8 * s, y1 + 10 * s), IM_COL32(0, 0, 0, (int)(70 * ease)), R);
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), RGB3(PAPER, ease), R);
    dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), RGB3(GOLD, ease), R, 0, 2.5f * s);
    float in = 9 * s;
    dl->AddRect(ImVec2(x0 + in, y0 + in), ImVec2(x1 - in, y1 - in), RGB3(GOLD, 0.45f * ease), R * 0.7f, 0, 1.0f * s);
    for (int k = 0; k < 4; k++)                                   // small gold diamonds at the inner corners
        diamond(dl, ImVec2(k & 1 ? x1 - in : x0 + in, k & 2 ? y1 - in - 58 * s : y0 + in), 5 * s, RGB3(GOLD, ease));

    // header: title, and where the menu is opened from
    float hx = x0 + 44 * s, hy = y0 + 26 * s;
    text(dl, big, fbig, ImVec2(hx, hy), RGB3(INK, ease),
         g_tab == T_KEYS ? "Controls  -  Keyboard and mouse" : g_tab == T_PADS ? "Controls  -  Controller" : "Options");
    {
        const char *hint = "Minus + Plus   |   F1";
        ImVec2 ts = text_size(small, fsm, hint);
        text(dl, small, fsm, ImVec2(x1 - 44 * s - ts.x, hy + fbig - ts.y - 4 * s), RGB3(MUTED, ease), hint);
    }
    float ry = hy + fbig + 14 * s;                                 // gold rule with a centre diamond
    dl->AddLine(ImVec2(x0 + 40 * s, ry), ImVec2(x1 - 40 * s, ry), RGB3(GOLD, 0.8f * ease), 1.2f * s);
    diamond(dl, ImVec2((x0 + x1) / 2, ry), 4.5f * s, RGB3(GOLD, ease));

    // tabs, L / R on the sides, the gold underline easing to the chosen one
    float ty = ry + 18 * s, gap = 46 * s, total = 0;
    float tw[T_COUNT];
    for (int t = 0; t < T_COUNT; t++) { tw[t] = text_size(serif, fs, kTabs[t]).x; total += tw[t] + (t ? gap : 0); }
    float tx = (x0 + x1) / 2 - total / 2;
    badge(dl, small, fsm, ImVec2(tx - 40 * s, ty + fs / 2), "L", false, ease);
    badge(dl, small, fsm, ImVec2(tx + total + 40 * s, ty + fs / 2), "R", false, ease);
    float want0 = 0, want1 = 0;
    for (int t = 0; t < T_COUNT; t++) {
        bool on = t == (sub ? T_CONTROLS : g_tab);
        ImVec2 p(tx, ty);
        ImGui::SetCursorScreenPos(ImVec2(tx - 6 * s, ty - 4 * s));
        char id[16];
        snprintf(id, sizeof id, "##tab%d", t);
        if (ImGui::InvisibleButton(id, ImVec2(tw[t] + 12 * s, fs + 10 * s)) && !ctl_open) { g_tab = t; g_quit_armed = g_reset_armed = 0; }
        bool hov = ImGui::IsItemHovered();
        text(dl, serif, fs, p, on ? RGB3(INK, ease) : hov ? RGB3(INK, 0.75f * ease) : RGB3(MUTED, ease), kTabs[t]);
        if (on) { want0 = tx; want1 = tx + tw[t]; }
        tx += tw[t] + gap;
    }
    if (g_tab_x1 <= 0) { g_tab_x0 = want0; g_tab_x1 = want1; }
    float k = 1 - powf(0.0005f, io.DeltaTime);                   // ~0.15 s ease
    g_tab_x0 += (want0 - g_tab_x0) * k;
    g_tab_x1 += (want1 - g_tab_x1) * k;
    float uy = ty + fs + 6 * s;
    dl->AddRectFilled(ImVec2(g_tab_x0 - 4 * s, uy), ImVec2(g_tab_x1 + 4 * s, uy + 3 * s), RGB3(GOLD, ease), 2 * s);

    // rows
    rows = rows_of(g_tab, &n);
    float rx0 = x0 + 48 * s, rx1 = x1 - 48 * s, rh = 56 * s, rowy = uy + 26 * s;
    // a scrolling list: as many rows as fit above the help line; the view follows the chosen row (pad / keys), the
    // mouse wheel moves it (and the choice with it), and it slides there; gold arrows when rows are hidden
    float step = rh + 6 * s, list_y1 = y1 - 58 * s - 14 * s - 2 * fsm - 12 * s;   // room for two help lines
    int visible = (int)((list_y1 - rowy + 6 * s) / step);
    if (visible < 1) visible = 1;
    static int g_first[T_ALL];
    static float g_first_f[T_ALL];
    int &first = g_first[g_tab], &chosen = g_row[g_tab];
    int most = n > visible ? n - visible : 0;
    bool over_list = io.MousePos.x >= x0 && io.MousePos.x <= x1 && io.MousePos.y >= rowy && io.MousePos.y <= list_y1;
    if (over_list && io.MouseWheel != 0) {
        first -= io.MouseWheel > 0 ? 1 : -1;
        first = first < 0 ? 0 : first > most ? most : first;
        if (chosen < first) chosen = first;
        if (chosen > first + visible - 1) chosen = first + visible - 1;
    } else {
        if (chosen < first) first = chosen;
        if (chosen > first + visible - 1) first = chosen - visible + 1;
    }
    first = first < 0 ? 0 : first > most ? most : first;
    float &ff = g_first_f[g_tab];
    ff += (first - ff) * k;
    if (ff - first < 0.01f && first - ff < 0.01f) ff = (float)first;
    dl->PushClipRect(ImVec2(x0, rowy - 4 * s), ImVec2(x1, list_y1 + 4 * s), true);
    for (int i = 0; i < n; i++) {
        const Row &r = rows[i];
        float y = rowy + (i - ff) * step;
        if (y + rh < rowy - 4 * s || y > list_y1 + 4 * s) continue;         // out of the list: not drawn
        ImGui::SetCursorScreenPos(ImVec2(rx0, y));
        char id[16];
        snprintf(id, sizeof id, "##row%d", i);
        bool clicked = ImGui::InvisibleButton(id, ImVec2(rx1 - rx0, rh)) && !ctl_open;
        if (ImGui::IsItemHovered() && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0)) {
            if (g_row[g_tab] != i) g_quit_armed = 0;
            g_row[g_tab] = i;
        }
        bool sel_row = g_row[g_tab] == i;
        if (sel_row) {
            dl->AddRectFilled(ImVec2(rx0, y), ImVec2(rx1, y + rh), RGB3(NAVYSOFT, ease), 10 * s);
            dl->AddRectFilled(ImVec2(rx0, y + 8 * s), ImVec2(rx0 + 4 * s, y + rh - 8 * s), RGB3(GOLD, ease), 2 * s);
        } else if (i < n - 1) {
            dl->AddLine(ImVec2(rx0 + 12 * s, y + rh + 3 * s), ImVec2(rx1 - 12 * s, y + rh + 3 * s), RGB3(GOLD, 0.25f * ease), 1);
        }
        float cy = y + rh / 2;
        ImU32 ink = r.kind == K_INFO ? RGB3(INK, 0.85f * ease) : RGB3(INK, ease);
        if (r.kind == K_BIND) {                             // the keys / buttons, or "press..." while it waits
            char v[160];
            bool waiting = g_cap >= 0 && g_row[g_tab] == i;
            if (waiting) snprintf(v, sizeof v, "%s", g_tab == T_KEYS ? (g_cap_add ? "Press one more key..." : "Press a key or mouse button...") : "Press a controller button...");
            else if (g_tab == T_KEYS) {
                int k[4], c = sw_keys_get(r.id - R_KB0, k);
                size_t u = 0;
                v[0] = 0;
                for (int j = 0; j < c && u < sizeof v; j++) u += (size_t)snprintf(v + u, sizeof v - u, "%s%s", j ? "  /  " : "", sw_key_name(k[j]));
                if (!c) snprintf(v, sizeof v, "(none)");
            } else sw_pad_describe(sw_pad_layout_now(), r.id - R_PB0, v, sizeof v);
            text(dl, body, fb, ImVec2(rx0 + 22 * s, cy - fb / 2), ink, r.label);
            ImVec2 ts = text_size(body, fb, v);
            float vx = rx1 - 22 * s - 24 * s - ts.x;
            if (waiting) {
                float a = 0.55f + 0.45f * sinf((float)ImGui::GetTime() * 6.0f);
                dl->AddRectFilled(ImVec2(vx - 12 * s, cy - fb * 0.8f), ImVec2(rx1 - 34 * s, cy + fb * 0.8f), RGB3(GOLD, 0.25f * a * ease), 6 * s);
            }
            text(dl, body, fb, ImVec2(vx, cy - fb / 2), waiting ? RGB3(NAVY, ease) : !strcmp(v, "(none)") ? RGB3(MUTED, ease) : RGB3(INK, ease), v);
            float t = 6 * s, vx1 = rx1 - 22 * s;
            dl->AddTriangleFilled(ImVec2(vx1, cy), ImVec2(vx1 - t, cy - t), ImVec2(vx1 - t, cy + t), RGB3(GOLD, ease));
            if (clicked) { g_row[g_tab] = i; activate(r); }
            continue;
        }
        text(dl, body, fb, ImVec2(rx0 + 22 * s, cy - fb / 2), ink, r.label);
        char val[64];
        value_text(r, val, sizeof val);
        float vx1 = rx1 - 22 * s;
        if (r.kind == K_CHOICE) {                           // < value >
            float vw = 170 * s, vx0 = vx1 - vw;
            ImVec2 ts = text_size(body, fb, val);
            text(dl, body, fb, ImVec2(vx0 + vw / 2 - ts.x / 2, cy - fb / 2), RGB3(INK, ease), val);
            float t = 7 * s;
            dl->AddTriangleFilled(ImVec2(vx0, cy), ImVec2(vx0 + t, cy - t), ImVec2(vx0 + t, cy + t), RGB3(GOLD, ease));
            dl->AddTriangleFilled(ImVec2(vx1, cy), ImVec2(vx1 - t, cy - t), ImVec2(vx1 - t, cy + t), RGB3(GOLD, ease));
            if (clicked) change(r, io.MousePos.x < vx0 + vw / 2 ? -1 : 1);
        } else if (r.kind == K_TOGGLE) {                    // a switch: navy when on
            bool on = toggled_on(r.id);
            float sw = 58 * s, sh = 28 * s, sx0 = vx1 - sw;
            dl->AddRectFilled(ImVec2(sx0, cy - sh / 2), ImVec2(vx1, cy + sh / 2), on ? RGB3(NAVY, ease) : C(221, 210, 184, ease), sh / 2);
            float kx = on ? vx1 - sh / 2 : sx0 + sh / 2;
            dl->AddCircleFilled(ImVec2(kx, cy), sh / 2 - 3 * s, RGB3(CREAM, ease), 24);
            ImVec2 ts = text_size(body, fb, val);
            text(dl, body, fb, ImVec2(sx0 - 14 * s - ts.x, cy - fb / 2),
                 strstr(val, "again") ? C(168, 64, 47, ease) : on ? RGB3(INK, ease) : RGB3(MUTED, ease), val);
            if (clicked) change(r, 1);
        } else if (r.kind == K_SLIDER) {                    // volume: gold fill on a parchment track
            float bw = 260 * s, bx0 = vx1 - bw - 64 * s, bx1 = bx0 + bw, th = 6 * s;
            float f = sw_audio_volume() / 100.0f;
            dl->AddRectFilled(ImVec2(bx0, cy - th / 2), ImVec2(bx1, cy + th / 2), C(221, 210, 184, ease), th);
            dl->AddRectFilled(ImVec2(bx0, cy - th / 2), ImVec2(bx0 + bw * f, cy + th / 2), RGB3(GOLD, ease), th);
            dl->AddCircleFilled(ImVec2(bx0 + bw * f, cy), 10 * s, RGB3(CREAM, ease), 24);
            dl->AddCircle(ImVec2(bx0 + bw * f, cy), 10 * s, RGB3(GOLD, ease), 24, 2 * s);
            ImVec2 ts = text_size(body, fb, val);
            text(dl, body, fb, ImVec2(vx1 - ts.x, cy - fb / 2), RGB3(INK, ease), val);
            if (ImGui::IsItemActive() && io.MousePos.x >= bx0 - 10 * s && io.MousePos.x <= bx1 + 10 * s) {
                float v = (io.MousePos.x - bx0) / bw;
                int pct = (int)((v < 0 ? 0 : v > 1 ? 1 : v) * 100 + 0.5f);
                sw_audio_set_volume(pct);
            }
        } else if (r.kind == K_INFO) {                      // a key: a small cream badge, muted
            ImVec2 ts = text_size(small, fsm, info_value(r.id));
            float bx0 = vx1 - ts.x - 20 * s;
            dl->AddRectFilled(ImVec2(bx0, cy - fsm * 0.8f), ImVec2(vx1, cy + fsm * 0.8f), C(241, 227, 191, ease), 6 * s);
            text(dl, small, fsm, ImVec2(bx0 + 10 * s, cy - ts.y / 2), C(135, 99, 28, ease), info_value(r.id));
        } else {                                            // an action: a chevron, or the quit warning
            if (val[0]) {
                ImVec2 ts = text_size(body, fb, val);
                text(dl, body, fb, ImVec2(vx1 - 24 * s - ts.x, cy - fb / 2), (strstr(val, "again") || strstr(val, "not ")) ? C(168, 64, 47, ease) : RGB3(NAVY, ease), val);
            }
            float t = 6 * s;
            dl->AddTriangleFilled(ImVec2(vx1, cy), ImVec2(vx1 - t, cy - t), ImVec2(vx1 - t, cy + t), RGB3(GOLD, ease));
            if (clicked) { g_row[g_tab] = i; activate(r); }
        }
        if (clicked && r.kind != K_ACTION) g_row[g_tab] = i;
    }
    dl->PopClipRect();
    {   // more rows above / below: small gold arrows at the list's right edge
        float ax = rx1 + 22 * s, t = 7 * s;
        if (first > 0)
            dl->AddTriangleFilled(ImVec2(ax, rowy + 2 * s), ImVec2(ax - t, rowy + 2 * s + t), ImVec2(ax + t, rowy + 2 * s + t),
                                  RGB3(GOLD, ease));
        if (first + visible < n)
            dl->AddTriangleFilled(ImVec2(ax, list_y1 - 2 * s), ImVec2(ax - t, list_y1 - 2 * s - t),
                                  ImVec2(ax + t, list_y1 - 2 * s - t), RGB3(GOLD, ease));
    }
    // the chosen row's explanation, above the hint bar
    {
        int c = g_row[g_tab] < n ? g_row[g_tab] : 0;
        float wrap = (x1 - x0) - 140 * s;                     // long help wraps; a second line moves it up
        const char *help = g_cap >= 0 ? (g_tab == T_KEYS ? "Press the key or mouse button for it now.  Esc: cancel."
                                                        : "Press the controller button for it now.  Esc or wait 6 seconds: cancel.")
                                      : rows[c].help;
        ImVec2 hs = small->CalcTextSizeA(fsm, FLT_MAX, wrap, help);
        float hy2 = y1 - 58 * s - 10 * s - hs.y;
        dl->AddText(small, fsm, ImVec2(x0 + 70 * s, hy2), g_cap >= 0 ? RGB3(NAVY, ease) : RGB3(MUTED, ease), help, NULL, wrap);
    }
    // hint bar: navy, the pad buttons like the game shows them
    float by0 = y1 - 58 * s;
    dl->AddRectFilled(ImVec2(x0 + 1.5f * s, by0), ImVec2(x1 - 1.5f * s, y1 - 1.5f * s), RGB3(NAVY, ease), R,
                      ImDrawFlags_RoundCornersBottom);
    {
        struct H { const char *b; const char *t; bool round; };
        static const H main_h[] = {{"A", "Select", true}, {"B", "Back", true}, {"<  >", "Change", false}, {"L  R", "Tabs", false}};
        static const H keys_h[] = {{"A", "Set", true}, {"Y", "Add", true}, {"X", "Clear", true}, {"B", "Back", true}, {"<  >", "Change", false}};
        static const H pad_h[] = {{"A", "Set", true}, {"X", "Clear", true}, {"B", "Back", true}, {"<  >", "Change", false}};
        const H *hs = g_tab == T_KEYS ? keys_h : g_tab == T_PADS ? pad_h : main_h;
        int hn = g_tab == T_KEYS ? 5 : g_tab == T_PADS ? 4 : 4;
        float hx2 = x0 + 48 * s, cy = by0 + 29 * s;
        for (int hi = 0; hi < hn; hi++) {
            const H &h = hs[hi];
            bool round = h.round;
            const char *lb = pad_label(h.b, &round);
            ImVec2 bs = text_size(small, fsm, lb);
            float bw = round ? fsm * 1.24f : bs.x + fsm * 1.2f;
            badge(dl, small, fsm, ImVec2(hx2 + bw / 2, cy), lb, round, ease);
            text(dl, small, fsm, ImVec2(hx2 + bw + 8 * s, cy - fsm / 2 - 1), RGB3(CREAM, ease), h.t);
            hx2 += bw + 8 * s + text_size(small, fsm, h.t).x + 34 * s;
        }
        const char *brand = "Kimo's Lodestar";
        ImVec2 ts = text_size(small, fsm, brand);
        text(dl, small, fsm, ImVec2(x1 - 44 * s - ts.x, cy - fsm / 2 - 1), RGB3(CREAM, 0.6f * ease), brand);
    }
    ImGui::End();
}

// ---- the software keyboard (src/sw_swkbd.c): the game asks for a name and waits.  Switch style: a key grid moved with
// the D-pad / stick, A types, B deletes, Y space, L / R move the cursor, left stick click Shift, Plus OK, Minus cancel.
// Typing on the PC keyboard works too: the letters go into the same box and their keys light up on the grid.
namespace kb {
using namespace gm;
struct Key { int row; float x0, x1; int id; };          // id: index into the page's characters, or a special
enum { K_SHIFT = -1, K_SYMS = -2, K_SPACE = -3, K_DEL = -4, K_OK = -5 };
// The modes (X or the mode key cycles them).  Kana: the three keys at the end of the last row change the kana before
// the cursor (voiced, semi-voiced, small), as on a Japanese keyboard.  Hangul: the letters join into syllables.
// Pinyin: the letters gather (no tones; v for u-umlaut) and the top row turns into the characters they read as, most
// used first - a digit key / 1-0 on the PC picks one, '-' shows more, Space the first, Delete a letter back, OK the
// letters as they are.  "nihao": pick for "ni", then the rest is "hao".  Table: ui/pinyin_table.h (Unihan).
enum { P_ABC, P_SYM, P_HIRA, P_KATA, P_HANGUL, P_PINYIN, P_COUNT };
struct Page { const wchar_t *rows[4]; int cols; const char *name; };
static const Page kPages[P_COUNT] = {
    {{L"1234567890-", L"qwertyuiop/", L"asdfghjkl:'", L"zxcvbnm,.?!"}, 11, "abc"},
    {{L"1234567890=;", L"@#$%&*()_+\"~",
      L"\x00e9\x00e8\x00ea\x00eb\x00e0\x00e2\x00e4\x00e7\x00f1\x00f6\x00fc\x0153",
      L"\x00ef\x00ee\x00f4\x00f9\x00fb\x00e1\x00ed\x00f3\x00fa\x00df\x00a1\x00bf"}, 12, "\xc3\xa9#+"},
    {{L"\x3042\x3044\x3046\x3048\x304a\x304b\x304d\x304f\x3051\x3053\x3055\x3057\x3059",
      L"\x305b\x305d\x305f\x3061\x3064\x3066\x3068\x306a\x306b\x306c\x306d\x306e\x306f",
      L"\x3072\x3075\x3078\x307b\x307e\x307f\x3080\x3081\x3082\x3084\x3086\x3088\x3089",
      L"\x308a\x308b\x308c\x308d\x308f\x3092\x3093\x30fc\x309b\x309c\x5c0f\x3001\x3002"}, 13, "\xe3\x81\x82"},
    {{L"\x30a2\x30a4\x30a6\x30a8\x30aa\x30ab\x30ad\x30af\x30b1\x30b3\x30b5\x30b7\x30b9",
      L"\x30bb\x30bd\x30bf\x30c1\x30c4\x30c6\x30c8\x30ca\x30cb\x30cc\x30cd\x30ce\x30cf",
      L"\x30d2\x30d5\x30d8\x30db\x30de\x30df\x30e0\x30e1\x30e2\x30e4\x30e6\x30e8\x30e9",
      L"\x30ea\x30eb\x30ec\x30ed\x30ef\x30f2\x30f3\x30fc\x309b\x309c\x5c0f\x3001\x3002"}, 13, "\xe3\x82\xa2"},
    {{L"1234567890-",
      L"\x3142\x3148\x3137\x3131\x3145\x315b\x3155\x3151\x3150\x3154!",
      L"\x3141\x3134\x3147\x3139\x314e\x3157\x3153\x314f\x3163.,",
      L"\x314b\x314c\x314a\x314d\x3160\x315c\x3161?~'\""}, 11, "\xed\x95\x9c"},
    {{L"1234567890-", L"qwertyuiop'", L"asdfghjkl\x3001\x3002", L"zxcvbnm\xff0c\xff1f\xff01\xff1a"}, 11, "\xe6\x8b\xbc"},
};
static const wchar_t K_DAKU = 0x309b, K_HANDAKU = 0x309c, K_SMALL = 0x5c0f;
static Key g_keys[64];
static int g_nkeys, g_sel, g_page, g_shift, g_inited, g_len, g_caret, g_cancel_armed, g_built = -1;
static int g_compose;                                    // hangul: the syllable before the cursor can still take letters
static wchar_t g_text[501];
static float g_flash[64];                                // a key lit by a PC key press (seconds left)
static double g_msg_t = -10;
static char g_msg[96];
static uint64_t g_raw_prev;

static char g_py[32];                                    // pinyin: the letters typed, not yet a character
static int g_pyn, g_cpage;
static int cols(void) { return kPages[g_page].cols; }
static wchar_t page_char(int p, int id) { int c = kPages[p].cols; return kPages[p].rows[id / c][id % c]; }
static void build(void)                                  // the keys of this mode (x in columns of the mode)
{
    int keep_row = g_nkeys ? g_keys[g_sel].row : 0;
    float keep_x = g_nkeys ? (g_keys[g_sel].x0 + g_keys[g_sel].x1) / 2 / (float)kPages[g_built < 0 ? 0 : g_built].cols : 0;
    int n = cols();
    g_nkeys = 0;
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < n; c++) g_keys[g_nkeys++] = {r, (float)c, (float)c + 1, r * n + c};
    const struct { float w; int id; } bottom[] = {{2, K_SHIFT}, {1.5f, K_SYMS}, {4.5f, K_SPACE}, {1.5f, K_DEL}, {1.5f, K_OK}};
    float x = 0, k = n / 11.0f;
    for (const auto &b : bottom) { g_keys[g_nkeys++] = {4, x, x + b.w * k, b.id}; x += b.w * k; }
    g_built = g_page;
    int best = 0;                                        // the same place on the new keys
    float bd = 1e9f;
    for (int i = 0; i < g_nkeys; i++) {
        if (g_keys[i].row != keep_row) continue;
        float d = fabsf((g_keys[i].x0 + g_keys[i].x1) / 2 / n - keep_x);
        if (d < bd) { bd = d; best = i; }
    }
    g_sel = best;
}
static wchar_t shifted(wchar_t ch)                       // Shift on this mode
{
    if (g_page == P_HANGUL) {
        static const wchar_t from[] = L"\x3142\x3148\x3137\x3131\x3145\x3150\x3154", to[] = L"\x3143\x3149\x3138\x3132\x3146\x3152\x3156";
        for (int i = 0; from[i]; i++) if (from[i] == ch) return to[i];
        return ch;
    }
    if (g_page == P_HIRA || g_page == P_KATA) return ch;
    return (wchar_t)towupper(ch);
}
static wchar_t key_char(int id)
{
    wchar_t ch = page_char(g_page, id);
    return g_shift ? shifted(ch) : ch;
}
static void say(const char *m) { snprintf(g_msg, sizeof g_msg, "%s", m); g_msg_t = ImGui::GetTime(); }
static void put(wchar_t ch)
{
    if (g_len >= sw_kbd_max()) { say("That is as long as it can be"); return; }
    memmove(g_text + g_caret + 1, g_text + g_caret, (size_t)(g_len - g_caret + 1) * sizeof(wchar_t));
    g_text[g_caret++] = ch;
    g_len++;
}
// ---- hangul: compatibility jamo -> syllables (initial 19, vowel 21, final 27)
static const wchar_t kL[] = L"\x3131\x3132\x3134\x3137\x3138\x3139\x3141\x3142\x3143\x3145\x3146\x3147\x3148\x3149\x314a\x314b\x314c\x314d\x314e";
static const wchar_t kT[] = L"\x3131\x3132\x3133\x3134\x3135\x3136\x3137\x3139\x313a\x313b\x313c\x313d\x313e\x313f\x3140\x3141\x3142\x3144\x3145\x3146\x3147\x3148\x314a\x314b\x314c\x314d\x314e";
static int idx(const wchar_t *set, wchar_t c) { for (int i = 0; set[i]; i++) if (set[i] == c) return i; return -1; }
static int vowel(wchar_t c) { return c >= 0x314f && c <= 0x3163 ? c - 0x314f : -1; }
static wchar_t syl(int l, int v, int t) { return (wchar_t)(0xac00 + (l * 21 + v) * 28 + t); }
static const struct { wchar_t a, b, ab; } kVV[] = {{0x3157, 0x314f, 0x3158}, {0x3157, 0x3150, 0x3159}, {0x3157, 0x3163, 0x315a},
    {0x315c, 0x3153, 0x315d}, {0x315c, 0x3154, 0x315e}, {0x315c, 0x3163, 0x315f}, {0x3161, 0x3163, 0x3162}};
static const struct { wchar_t a, b, ab; } kTT[] = {{0x3131, 0x3145, 0x3133}, {0x3134, 0x3148, 0x3135}, {0x3134, 0x314e, 0x3136},
    {0x3139, 0x3131, 0x313a}, {0x3139, 0x3141, 0x313b}, {0x3139, 0x3142, 0x313c}, {0x3139, 0x3145, 0x313d},
    {0x3139, 0x314c, 0x313e}, {0x3139, 0x314d, 0x313f}, {0x3139, 0x314e, 0x3140}, {0x3142, 0x3145, 0x3144}};
static bool hangul_join(wchar_t c)                       // c joined to the syllable before the cursor (true), else typed
{
    if (!g_compose || !g_caret) return false;
    wchar_t p = g_text[g_caret - 1];
    int v = vowel(c);
    if (p >= 0xac00 && p <= 0xd7a3) {
        int n = p - 0xac00, l = n / (21 * 28), pv = n / 28 % 21, t = n % 28;
        if (v < 0) {                                         // a consonant: the final, or a double final
            if (!t) { int ti = idx(kT, c); if (ti < 0) return false; g_text[g_caret - 1] = syl(l, pv, ti + 1); return true; }
            for (const auto &d : kTT)
                if (kT[t - 1] == d.a && c == d.b) { g_text[g_caret - 1] = syl(l, pv, idx(kT, d.ab) + 1); return true; }
            return false;
        }
        if (!t) {                                            // a vowel after a vowel: a double vowel
            for (const auto &d : kVV)
                if (0x314f + pv == d.a && c == d.b) { g_text[g_caret - 1] = syl(l, vowel(d.ab), 0); return true; }
            return false;
        }
        wchar_t fin = kT[t - 1], keep = 0, move = fin;      // a vowel after a final: the final starts the next syllable
        for (const auto &d : kTT) if (d.ab == fin) { keep = d.a; move = d.b; }
        int nl = idx(kL, move);
        if (nl < 0 || g_len >= sw_kbd_max()) return false;
        g_text[g_caret - 1] = syl(l, pv, keep ? idx(kT, keep) + 1 : 0);
        memmove(g_text + g_caret + 1, g_text + g_caret, (size_t)(g_len - g_caret + 1) * sizeof(wchar_t));
        g_text[g_caret++] = syl(nl, v, 0);
        g_len++;
        return true;
    }
    if (v >= 0 && idx(kL, p) >= 0) { g_text[g_caret - 1] = syl(idx(kL, p), v, 0); return true; }   // consonant + vowel
    if (v >= 0 && vowel(p) >= 0)
        for (const auto &d : kVV) if (p == d.a && c == d.b) { g_text[g_caret - 1] = d.ab; return true; }
    return false;
}
// ---- kana: voiced / semi-voiced / small forms of the kana before the cursor (hiragana; katakana is +0x60)
static wchar_t kana_mod(wchar_t c, wchar_t how)
{
    int kata = c >= 0x30a1 && c <= 0x30f6;
    int h = kata ? c - 0x60 : c;
    if (h < 0x3041 || h > 0x3096) return 0;
    int r = 0;
    if (how == K_DAKU) {
        if (h == 0x3046) r = 0x3094; else if (h == 0x3094) r = 0x3046;     // u <-> vu
        else if (h >= 0x304b && h <= 0x3069) {                                // ka .. do: base and voiced alternate
            int base = 0;
            if (h <= 0x3062) base = h - ((h - 0x304b) & 1);
            else if (h == 0x3064 || h == 0x3065) base = 0x3064;          // tsu (small tsu has none)
            else if (h >= 0x3066) base = h - ((h - 0x3066) & 1);
            if (base) r = h == base ? base + 1 : base;
        } else if (h >= 0x306f && h <= 0x307d) {                              // ha .. po: base, voiced, semi-voiced
            int base = h - (h - 0x306f) % 3;
            r = h == base + 1 ? base : base + 1;
        }
    } else if (how == K_HANDAKU) {
        if (h >= 0x306f && h <= 0x307d) { int base = h - (h - 0x306f) % 3; r = h == base + 2 ? base : base + 2; }
    } else {                                                                  // small
        static const int big[] = {0x3042, 0x3044, 0x3046, 0x3048, 0x304a, 0x3064, 0x3084, 0x3086, 0x3088, 0x308f};
        for (int b2 : big) { if (h == b2) r = b2 - 1; else if (h == b2 - 1) r = b2; }
    }
    if (!r) return 0;
    return (wchar_t)(kata && r != 0x3094 ? r + 0x60 : kata ? 0x30f4 : r);
}
// ---- pinyin: the characters the letters read as (the longest syllable they start with; letters that start no
// syllable yet, as "zh": the first characters of each syllable they begin).  *used: the letters a pick takes.
static int py_cands(wchar_t *out, int max, int *used)
{
    *used = 0;
    if (!g_pyn) return 0;
    for (int L = g_pyn; L > 0; L--)
        for (const auto &e : kPinyin)
            if ((int)strlen(e.py) == L && !strncmp(e.py, g_py, (size_t)L)) {
                static wchar_t w[4096];
                int n = MultiByteToWideChar(CP_UTF8, 0, e.chars, -1, w, 4096) - 1;
                if (n <= 0) return 0;
                if (n > max) n = max;
                memcpy(out, w, (size_t)n * sizeof(wchar_t));
                *used = L;
                return n;
            }
    int n = 0;                                           // a beginning: round robin over the syllables it begins
    for (int rank = 0; rank < 4 && n < max; rank++)
        for (const auto &e : kPinyin) {
            if (strncmp(e.py, g_py, (size_t)g_pyn) || n >= max) continue;
            wchar_t w[2048];
            int m = MultiByteToWideChar(CP_UTF8, 0, e.chars, -1, w, 2048) - 1;
            if (m > rank) out[n++] = w[rank];
        }
    *used = g_pyn;
    return n;
}
static void py_take(int n)                               // the first n letters gone (a pick, or Delete)
{
    if (n > g_pyn) n = g_pyn;
    memmove(g_py, g_py + n, (size_t)(g_pyn - n + 1));
    g_pyn -= n;
    g_cpage = 0;
}
static bool py_pick(int i)                               // candidate i of this page typed
{
    static wchar_t c[600];
    int used, n = py_cands(c, 600, &used), at = g_cpage * 10 + i;
    if (!n) { say("No characters read like that"); return false; }
    if (at >= n) return false;
    put(c[at]);
    py_take(used);
    return true;
}
static void py_flush(void)                               // the letters typed as letters (OK, another mode)
{
    for (int i = 0; i < g_pyn; i++) put((wchar_t)g_py[i]);
    py_take(g_pyn);
}
// a key in pinyin mode: true when it was for the letters (else it is typed as usual)
static bool py_key(wchar_t ch)
{
    if (g_page != P_PINYIN) return false;
    if (ch >= L'a' && ch <= L'z') {
        if (g_pyn < 30) { g_py[g_pyn++] = (char)ch; g_py[g_pyn] = 0; g_cpage = 0; }
        return true;
    }
    if (!g_pyn) return false;
    if (ch >= L'0' && ch <= L'9') { py_pick(ch == L'0' ? 9 : ch - L'1'); return true; }
    if (ch == L'-' || ch == L'=') {                      // the next ten (round to the first after the last)
        static wchar_t c[600];
        int used, n = py_cands(c, 600, &used);
        g_cpage = (g_cpage + 1) * 10 < n ? g_cpage + 1 : 0;
        return true;
    }
    if (ch == L' ') { py_pick(0); return true; }
    if (ch == L'\'') return true;                        // a syllable mark: picks split them anyway
    py_pick(0);                                          // punctuation: the first character, then the mark
    return false;
}
static bool py_back(void) { if (!g_pyn) return false; g_py[--g_pyn] = 0; g_cpage = 0; return true; }
static void next_page(void)
{
    py_flush();
    g_page = (g_page + 1) % P_COUNT;
    g_compose = 0;
}
static void del(void)
{
    if (!g_caret) return;
    memmove(g_text + g_caret - 1, g_text + g_caret, (size_t)(g_len - g_caret + 1) * sizeof(wchar_t));
    g_caret--;
    g_len--;
}
static void finish(int ok)
{
    if (ok && g_len < sw_kbd_min()) {
        char m[96];
        snprintf(m, sizeof m, "At least %d character%s, please", sw_kbd_min(), sw_kbd_min() == 1 ? "" : "s");
        say(m);
        return;
    }
    sw_kbd_finish(ok, g_text);
    g_inited = 0;
    sw_menu_overlay_set(0);
}
static void press(const Key &k)
{
    g_cancel_armed = 0;
    switch (k.id) {
    case K_SHIFT: g_shift = !g_shift; break;
    case K_SYMS: next_page(); break;
    case K_SPACE: if (!py_key(L' ')) put(L' '); g_compose = 0; break;
    case K_DEL: if (!py_back()) del(); g_compose = 0; break;
    case K_OK: if (g_pyn) py_flush(); else finish(1); break;
    default: {
        wchar_t ch = key_char(k.id);
        if (g_page == P_PINYIN && !(g_shift && ch >= L'a' && ch <= L'z') && py_key(ch)) break;   // Shift: a capital
        if (ch == K_DAKU || ch == K_HANDAKU || ch == K_SMALL) {   // changes the kana before the cursor
            wchar_t m = g_caret ? kana_mod(g_text[g_caret - 1], ch) : 0;
            if (m) g_text[g_caret - 1] = m;
            else say("No kana before the cursor to change");
            break;
        }
        if (g_page == P_HANGUL && (idx(kL, ch) >= 0 || vowel(ch) >= 0)) {
            if (!hangul_join(ch)) put(ch);
            g_compose = 1;
        } else { put(ch); g_compose = 0; }
        if (g_shift == 1) g_shift = 0;                        // Shift: one capital (2: Caps, held on)
        break;
    }
    }
}
static void flash_char(wchar_t ch)                       // the grid key for a letter typed on the PC keyboard
{
    for (int i = 0; i < 4 * cols(); i++)                 // on this mode's keys (another mode's: nothing lit)
        if (towlower(page_char(g_page, i)) == towlower(ch)) { g_flash[i] = 0.35f; return; }
    if (ch == L' ') for (int i = 0; i < g_nkeys; i++) if (g_keys[i].id == K_SPACE) g_flash[i] = 0.35f;
}
static int nearest(int row, float cx)                    // the key of that row under x (up / down)
{
    int best = -1;
    float bd = 1e9f;
    for (int i = 0; i < g_nkeys; i++) {
        if (g_keys[i].row != row) continue;
        float d = fabsf((g_keys[i].x0 + g_keys[i].x1) / 2 - cx);
        if (d < bd) { bd = d; best = i; }
    }
    return best;
}
}   // namespace kb

static void layout_kbd(float W, float H, float s)
{
    using namespace kb;
    ImGuiIO &io = ImGui::GetIO();
    if (!sw_kbd_active()) { g_inited = 0; sw_menu_overlay_set(0); return; }
    if (!g_inited) {                                     // a new request: the game's text to start from
        build();
        wcsncpy(g_text, sw_kbd_initial(), 500);
        g_text[sw_kbd_max() < 500 ? sw_kbd_max() : 500] = 0;
        g_len = g_caret = (int)wcslen(g_text);
        g_sel = 0; g_page = 0; g_shift = 0; g_cancel_armed = 0; g_msg_t = -10; g_compose = 0; g_nkeys = 0;
        build();
        g_raw_prev = sw_menu_pad_raw();                   // a button held now counts once let go
        memset(g_flash, 0, sizeof g_flash);
        g_open_t = 0;
        g_inited = 1;
        io.InputQueueCharacters.resize(0);
    }
    sw_kbd_drawn();
    font_need(sw_kbd_prompt());
    font_need(g_text);
    g_open_t += io.DeltaTime;
    float a = g_open_t / 0.16f;
    a = a > 1 ? 1 : a;
    float ease = 1 - (1 - a) * (1 - a) * (1 - a);
    ImFont *body = ImGui::GetFont(), *big = g_font_serif ? g_font_serif : body, *small = g_font_small ? g_font_small : body;
    float fb = body->FontSize, fbig = big->FontSize, fsm = small->FontSize;

    // --- input: the pad (ImGui's gamepad keys, sw_overlay.cpp pad_events), Plus / Minus / stick click from the raw bits
    uint64_t raw = sw_menu_pad_raw(), down = raw & ~g_raw_prev;
    g_raw_prev = raw;
    const Key &cur = g_keys[g_sel];
    auto rep = [](ImGuiKey k) { return ImGui::IsKeyPressed(k, true); };
    auto tap = [](ImGuiKey k) { return ImGui::IsKeyPressed(k, false); };
    if (rep(ImGuiKey_GamepadDpadLeft)) {
        int i = g_sel;
        do i = (i + g_nkeys - 1) % g_nkeys; while (g_keys[i].row != cur.row);
        g_sel = i;
    }
    if (rep(ImGuiKey_GamepadDpadRight)) {
        int i = g_sel;
        do i = (i + 1) % g_nkeys; while (g_keys[i].row != cur.row);
        g_sel = i;
    }
    if (rep(ImGuiKey_GamepadDpadUp)) g_sel = nearest((cur.row + 4) % 5, (cur.x0 + cur.x1) / 2);
    if (rep(ImGuiKey_GamepadDpadDown)) g_sel = nearest((cur.row + 1) % 5, (cur.x0 + cur.x1) / 2);
    if (tap(ImGuiKey_GamepadFaceDown)) press(g_keys[g_sel]);
    if (!g_inited) return;                               // OK answered it
    if (rep(ImGuiKey_GamepadFaceRight)) { if (!py_back()) del(); g_cancel_armed = 0; }
    if (rep(ImGuiKey_GamepadFaceUp)) { if (!py_key(L' ')) put(L' '); g_cancel_armed = 0; }
    if (rep(ImGuiKey_GamepadL1) && g_caret > 0) { g_caret--; g_compose = 0; }
    if (rep(ImGuiKey_GamepadR1) && g_caret < g_len) { g_caret++; g_compose = 0; }
    if (down & (1ull << 4)) g_shift = g_shift ? 0 : 2;  // left stick click: Caps on / off
    if (tap(ImGuiKey_GamepadFaceLeft)) next_page();
    if (g_built != g_page) build();
    bool minus = (raw >> 11) & 1, plus = (raw >> 10) & 1;
    if ((down >> 10) & 1 && !minus) { if (g_pyn) py_flush(); else { finish(1); if (!g_inited) return; } }
    if ((down >> 11) & 1 && !plus) {                     // Minus: cancel (twice: the name typed is lost)
        if (g_cancel_armed) { finish(0); return; }
        g_cancel_armed = 1;
    }
    // the PC keyboard: typed letters, Backspace / Delete, arrows, Enter OK, Esc cancel (twice)
    for (int i = 0; i < io.InputQueueCharacters.Size; i++) {
        ImWchar ch = io.InputQueueCharacters[i];
        if (ch < 32 || ch == 127) continue;
        g_cancel_armed = 0;
        if (py_key((wchar_t)ch)) continue;
        put((wchar_t)ch);
        g_compose = 0;
        flash_char((wchar_t)ch);
        g_cancel_armed = 0;
    }
    io.InputQueueCharacters.resize(0);
    if (rep(ImGuiKey_Backspace)) { if (!py_back()) del(); g_cancel_armed = 0; }
    if (rep(ImGuiKey_Delete) && g_caret < g_len) {
        g_caret++;
        del();
    }
    if (rep(ImGuiKey_LeftArrow) && g_caret > 0) { g_caret--; g_compose = 0; }
    if (rep(ImGuiKey_RightArrow) && g_caret < g_len) { g_caret++; g_compose = 0; }
    if (tap(ImGuiKey_Home)) g_caret = 0;
    if (tap(ImGuiKey_End)) g_caret = g_len;
    if (tap(ImGuiKey_Enter) || tap(ImGuiKey_KeypadEnter)) { if (g_pyn) py_flush(); else { finish(1); if (!g_inited) return; } }
    if (tap(ImGuiKey_Escape)) {
        if (g_cancel_armed) { finish(0); return; }
        g_cancel_armed = 1;
    }
    {   // test: SW_KBD_SCRIPT=<keys> presses the on-screen keys with those characters, one a frame ('>' the mode key,
        // '#' OK), as the A button does
        static wchar_t script[256];
        static int pos = -1;
        if (pos < 0) {
            script[0] = 0;                               // wide: getenv would turn kana / hangul into '?'
            if (!GetEnvironmentVariableW(L"SW_KBD_SCRIPT", script, 256)) script[0] = 0;
            pos = 0;
        }
        if (script[pos]) {
            wchar_t ch = script[pos++];
            for (int i = 0; i < g_nkeys; i++) {
                const Key &k = g_keys[i];
                if ((ch == L'>' && k.id == K_SYMS) || (ch == L'#' && k.id == K_OK) || (k.id >= 0 && key_char(k.id) == ch)) {
                    g_sel = i;
                    press(k);
                    break;
                }
            }
            if (!g_inited) return;
            if (g_built != g_page) build();
        }
    }
    for (int i = 0; i < 64; i++) g_flash[i] = g_flash[i] > io.DeltaTime ? g_flash[i] - io.DeltaTime : 0;
    bool caps = g_shift || io.KeyShift;

    // --- the page: the game's picture above, the keyboard panel in the lower part (as on the Switch)
    ImDrawList *bg = ImGui::GetBackgroundDrawList();
    bg->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(8, 10, 18, (int)(110 * ease)));
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(ImVec2(W, H));
    ImGui::Begin("##keyboard", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoBackground |
                                         ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoSavedSettings |
                                         ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollWithMouse);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    float pw = W * 0.86f < 1060 * s ? W * 0.86f : 1060 * s;
    float kw11 = (pw - 96 * s) / 11, kw = (pw - 96 * s) / cols(), kh = kw11 * 0.72f < 66 * s ? kw11 * 0.72f : 66 * s, kg = 6 * s;
    float ph = 26 * s + fbig + 18 * s + 64 * s + 30 * s + 5 * (kh + kg) + 20 * s + 58 * s;
    if (ph > H * 0.96f) ph = H * 0.96f;
    float x0 = (W - pw) / 2, x1 = x0 + pw, y1 = H - 24 * s + (1 - ease) * 30 * s, y0 = y1 - ph;
    float R = 14 * s;
    dl->AddRectFilled(ImVec2(x0 + 8 * s, y0 + 10 * s), ImVec2(x1 + 8 * s, y1 + 10 * s), IM_COL32(0, 0, 0, (int)(70 * ease)), R);
    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), RGB3(PAPER, ease), R);
    dl->AddRect(ImVec2(x0, y0), ImVec2(x1, y1), RGB3(GOLD, ease), R, 0, 2.5f * s);
    float in = 9 * s;
    dl->AddRect(ImVec2(x0 + in, y0 + in), ImVec2(x1 - in, y1 - in), RGB3(GOLD, 0.45f * ease), R * 0.7f, 0, 1.0f * s);
    for (int k = 0; k < 4; k++)
        diamond(dl, ImVec2(k & 1 ? x1 - in : x0 + in, k & 2 ? y1 - in - 58 * s : y0 + in), 5 * s, RGB3(GOLD, ease));

    // the game's question
    char prompt[512];
    if (!WideCharToMultiByte(CP_UTF8, 0, sw_kbd_prompt()[0] ? sw_kbd_prompt() : L"Enter a name", -1, prompt, sizeof prompt, NULL, NULL))
        snprintf(prompt, sizeof prompt, "Enter a name");
    float hx = x0 + 48 * s, hy = y0 + 24 * s;
    text(dl, big, fbig, ImVec2(hx, hy), RGB3(INK, ease), prompt);
    float ry = hy + fbig + 12 * s;
    dl->AddLine(ImVec2(x0 + 40 * s, ry), ImVec2(x1 - 40 * s, ry), RGB3(GOLD, 0.8f * ease), 1.2f * s);
    diamond(dl, ImVec2((x0 + x1) / 2, ry), 4.5f * s, RGB3(GOLD, ease));

    // the text box: what is typed (pad or PC keyboard), the blinking cursor, the count
    float bx0 = x0 + 48 * s, bx1 = x1 - 48 * s, by0 = ry + 16 * s, by1 = by0 + 56 * s;
    dl->AddRectFilled(ImVec2(bx0, by0), ImVec2(bx1, by1), RGB3(CREAM, ease), 10 * s);
    dl->AddRect(ImVec2(bx0, by0), ImVec2(bx1, by1), RGB3(NAVY, ease), 10 * s, 0, 2 * s);
    char before[1600], all[1600];
    {
        wchar_t tmp[501];
        wcsncpy(tmp, g_text, (size_t)g_caret);
        tmp[g_caret] = 0;
        WideCharToMultiByte(CP_UTF8, 0, tmp, -1, before, sizeof before, NULL, NULL);
        WideCharToMultiByte(CP_UTF8, 0, g_text, -1, all, sizeof all, NULL, NULL);
    }
    float tyy = (by0 + by1) / 2 - fbig / 2, tx = bx0 + 18 * s;
    if (g_len) text(dl, big, fbig, ImVec2(tx, tyy), RGB3(INK, ease), all);
    float cx = tx + text_size(big, fbig, before).x + 1 * s;
    if (fmodf((float)ImGui::GetTime(), 1.0f) < 0.6f)
        dl->AddRectFilled(ImVec2(cx, tyy + 3 * s), ImVec2(cx + 2.5f * s, tyy + fbig - 3 * s), RGB3(NAVY, ease));
    {
        char cnt[32];
        snprintf(cnt, sizeof cnt, "%d / %d", g_len, sw_kbd_max());
        ImVec2 ts = text_size(small, fsm, cnt);
        text(dl, small, fsm, ImVec2(bx1 - 16 * s - ts.x, (by0 + by1) / 2 - ts.y / 2), RGB3(MUTED, ease), cnt);
    }
    // pinyin: the letters gathering, and the characters they read as (also on the top row's keys)
    static wchar_t cand[600];
    int cand_used = 0, cand_n = g_page == P_PINYIN ? py_cands(cand, 600, &cand_used) : 0;
    char pyline[400];
    if (g_pyn) {
        wchar_t w[200];
        int o = swprintf(w, 200, L"%hs   ", g_py);
        for (int i = 0; i < 10 && g_cpage * 10 + i < cand_n && o < 180; i++)
            o += swprintf(w + o, 200 - o, L"%d %lc  ", (i + 1) % 10, cand[g_cpage * 10 + i]);
        if (!cand_n) swprintf(w + o, 200 - o, L"(no characters)");
        else if (cand_n > 10) swprintf(w + o, 200 - o, L"  - more (%d/%d)", g_cpage + 1, (cand_n + 9) / 10);
        font_need(w);
        WideCharToMultiByte(CP_UTF8, 0, w, -1, pyline, sizeof pyline, NULL, NULL);
    }
    const char *note = g_cancel_armed ? "Press again to cancel - the game gets no name"
                     : ImGui::GetTime() - g_msg_t < 2.5 ? g_msg
                     : g_pyn ? pyline
                     : g_page == P_PINYIN ? "Pinyin: type the letters (v for \xc3\xbc), then pick the character"
                     : "You can also type on your keyboard";
    text(dl, small, fsm, ImVec2(bx0 + 6 * s, by1 + 6 * s), g_cancel_armed || ImGui::GetTime() - g_msg_t < 2.5 ? C(168, 64, 47, ease) : RGB3(MUTED, ease), note);

    // the keys
    float gx0 = x0 + 48 * s, gy0 = by1 + 30 * s;
    for (int i = 0; i < g_nkeys; i++) {
        const Key &k = g_keys[i];
        ImVec2 p0(gx0 + k.x0 * kw + kg / 2, gy0 + k.row * (kh + kg)), p1(gx0 + k.x1 * kw - kg / 2, p0.y + kh);
        ImGui::SetCursorScreenPos(p0);
        char id[16];
        snprintf(id, sizeof id, "##key%d", i);
        bool clicked = ImGui::InvisibleButton(id, ImVec2(p1.x - p0.x, p1.y - p0.y));
        if (ImGui::IsItemHovered() && (io.MouseDelta.x != 0 || io.MouseDelta.y != 0)) g_sel = i;
        bool on = g_sel == i, lit = g_flash[i] > 0;
        bool special = k.id < 0, active = k.id == K_SHIFT && g_shift;
        ImU32 fill = on ? RGB3(NAVY, ease) : lit ? RGB3(GOLD, ease) : active ? RGB3(NAVYSOFT, ease)
                   : special ? C(232, 220, 192, ease) : RGB3(CREAM, ease);
        dl->AddRectFilled(ImVec2(p0.x, p0.y + 2 * s), ImVec2(p1.x, p1.y + 2 * s), C(190, 172, 132, ease), 8 * s);   // its edge
        dl->AddRectFilled(p0, p1, fill, 8 * s);
        if (on) dl->AddRect(ImVec2(p0.x - 2 * s, p0.y - 2 * s), ImVec2(p1.x + 2 * s, p1.y + 2 * s), RGB3(GOLD, ease), 9 * s, 0, 2.5f * s);
        char lab[16];
        ImFont *f = body;
        float fz = fb;
        switch (k.id) {
        case K_SHIFT: snprintf(lab, sizeof lab, "%s", g_shift == 2 ? "CAPS" : "Shift"); f = small; fz = fsm; break;
        case K_SYMS: snprintf(lab, sizeof lab, "%s  >", kPages[(g_page + 1) % P_COUNT].name); f = small; fz = fsm; break;
        case K_SPACE: snprintf(lab, sizeof lab, "Space"); f = small; fz = fsm; break;
        case K_DEL: snprintf(lab, sizeof lab, "Delete"); f = small; fz = fsm; break;
        case K_OK: snprintf(lab, sizeof lab, "OK"); break;
        default: {
            wchar_t ch[2] = {page_char(g_page, k.id), 0};
            if (caps) ch[0] = shifted(ch[0]);
            if (g_pyn && k.row == 0) {                    // the characters to pick, '-' more
                int at = g_cpage * 10 + k.id;
                ch[0] = k.id == 10 ? (cand_n > 10 ? L'\x00bb' : L' ') : at < cand_n ? cand[at] : L' ';
                if (k.id < 10) f = big, fz = fbig;
            }
            WideCharToMultiByte(CP_UTF8, 0, ch, -1, lab, sizeof lab, NULL, NULL);
        }
        }
        ImVec2 ts = text_size(f, fz, lab);
        ImU32 ink = on ? RGB3(CREAM, ease) : k.id == K_OK ? RGB3(NAVY, ease) : RGB3(INK, ease);
        text(dl, f, fz, ImVec2((p0.x + p1.x) / 2 - ts.x / 2, (p0.y + p1.y) / 2 - ts.y / 2), ink, lab);
        if (clicked) { g_sel = i; press(k); if (!g_inited) break; }
    }

    // hint bar: the pad buttons, as in the game menu
    float hb0 = y1 - 58 * s;
    dl->AddRectFilled(ImVec2(x0 + 1.5f * s, hb0), ImVec2(x1 - 1.5f * s, y1 - 1.5f * s), RGB3(NAVY, ease), R,
                      ImDrawFlags_RoundCornersBottom);
    {
        struct Hh { const char *b; const char *t; bool round; };
        static const Hh hs[] = {{"A", "Type", true}, {"B", "Delete", true}, {"Y", "Space", true}, {"X", "Mode", true},
                                {"L  R", "Cursor", false}, {"+", "OK", true}, {"-", "Cancel", true}};
        float hx2 = x0 + 44 * s, cyy = hb0 + 29 * s;
        for (const Hh &h : hs) {
            bool round = h.round;
            const char *lb = pad_label(h.b, &round);
            ImVec2 bs = text_size(small, fsm, lb);
            float bw = round ? fsm * 1.24f : bs.x + fsm * 1.2f;
            badge(dl, small, fsm, ImVec2(hx2 + bw / 2, cyy), lb, round, ease);
            text(dl, small, fsm, ImVec2(hx2 + bw + 8 * s, cyy - fsm / 2 - 1), RGB3(CREAM, ease), h.t);
            hx2 += bw + 8 * s + text_size(small, fsm, h.t).x + 26 * s;
        }
        const char *brand = "Kimo's Lodestar";
        ImVec2 ts = text_size(small, fsm, brand);
        if (hx2 + ts.x < x1 - 40 * s) text(dl, small, fsm, ImVec2(x1 - 44 * s - ts.x, cyy - fsm / 2 - 1), RGB3(CREAM, 0.6f * ease), brand);
    }
    ImGui::End();
}

// ---- online play: the partner's marker where they stand (sw_net.c).  The field camera keeps its view matrix at
// +0x50 and its projection at +0x90 (4x4, column-major; found 2026-12-20 with SW_MP_PROBE).
// shortcut: the picture is taken as filling the window (no letterbox); off-screen partners show at the edge.
static void mp_marker(float W, float H, float s)
{
    float p[3];
    char name[24];
    if (!gm::g_mp_marker || sw_net_partner(p, name, sizeof name, NULL, 0, NULL) != 1) return;
    unsigned long long cam = sw_camera_obj();
    if (!cam) return;
    const float *v = (const float *)(uintptr_t)(cam + 0x50), *pr = (const float *)(uintptr_t)(cam + 0x90);
    const float *cp = (const float *)(uintptr_t)(cam + 0x40);
    float w[4] = {p[0], p[1] + 2.1f, p[2], 1}, e[4], c[4];  // above the head
    for (int i = 0; i < 4; i++) e[i] = v[i] * w[0] + v[4 + i] * w[1] + v[8 + i] * w[2] + v[12 + i] * w[3];
    for (int i = 0; i < 4; i++) c[i] = pr[i] * e[0] + pr[4 + i] * e[1] + pr[8 + i] * e[2] + pr[12 + i] * e[3];
    float dx = p[0] - cp[0], dy = p[1] - cp[1], dz = p[2] - cp[2], dist = sqrtf(dx * dx + dy * dy + dz * dz);
    if (!isfinite(c[0] + c[1] + c[3])) return;
    float m = 40 * s, x, y;
    bool edge = c[3] <= 0.01f;
    if (!edge) { x = (c[0] / c[3] * 0.5f + 0.5f) * W; y = (0.5f - c[1] / c[3] * 0.5f) * H; edge = x < m || x > W - m || y < m || y > H - m; }
    if (edge) {                                         // behind or off-screen: at the edge, the way to turn
        float ax = e[0], ay = -e[1];
        if (c[3] <= 0.01f && fabsf(ax) < 1e-3f) ax = 1;
        float k = fmaxf(fabsf(ax) / (W * 0.5f - m), fabsf(ay) / (H * 0.5f - m));
        if (c[3] <= 0.01f) k = fabsf(ax) / (W * 0.5f - m), ay = 0;   // behind: left or right edge, middle height
        if (!(k > 0)) return;
        x = W * 0.5f + ax / k; y = H * 0.5f + ay / k;
    }
    ImDrawList *dl = ImGui::GetForegroundDrawList();
    ImFont *f = ImGui::GetFont();
    float fs = ImGui::GetFontSize(), r = 9 * s;
    ImU32 col = IM_COL32(255, 200, 70, 235), ink = IM_COL32(20, 22, 30, 220);
    dl->AddQuadFilled(ImVec2(x, y - r * 1.4f), ImVec2(x + r, y), ImVec2(x, y + r * 1.4f), ImVec2(x - r, y), col);
    dl->AddQuad(ImVec2(x, y - r * 1.4f), ImVec2(x + r, y), ImVec2(x, y + r * 1.4f), ImVec2(x - r, y), ink, 1.5f * s);
    char label[48];
    snprintf(label, sizeof label, "%s  %.0f m", name, dist);
    ImVec2 ts = f->CalcTextSizeA(fs, 1e9f, 0, label);
    float tx = fminf(fmaxf(x - ts.x * 0.5f, 6 * s), W - ts.x - 6 * s), ty = y - r * 1.4f - ts.y - 8 * s;
    if (ty < 4 * s) ty = y + r * 1.4f + 6 * s;
    dl->AddRectFilled(ImVec2(tx - 6 * s, ty - 2 * s), ImVec2(tx + ts.x + 6 * s, ty + ts.y + 2 * s), ink, 6 * s);
    dl->AddText(f, fs, ImVec2(tx, ty), IM_COL32(255, 236, 190, 255), label);
}

// ---- present-path hooks
extern "C" int ovl_frame(const MenuTarget *t)
{
    static long long test_at = -2;
    static uint64_t frames;
    frames++;
    if (test_at == -2) { const char *e = getenv("SW_OVL_TEST"); test_at = e ? atoll(e) : -1; }
    if (test_at >= 0 && frames >= (uint64_t)test_at) {   // SW_OVL_ROW=<n>: test, the Graphics row chosen at open
        test_at = -1; sw_menu_overlay_set(1);
        const char *r = getenv("SW_OVL_ROW");
        const char *tb = getenv("SW_OVL_TAB");   /* the tab chosen at open (0 Graphics .. 4 Debug) */
        if (tb) gm::g_tab = atoi(tb) % gm::T_ALL;
        if (r) gm::g_row[gm::g_tab] = atoi(r);
    }
    int open = sw_menu_overlay_open();
    int hud = sw_menu_fps_counter() != 0;               // the performance overlay, every mode (sw_perfhud.cpp)
    char toast[160];
    int toast_ms = 0, toast_on = sw_menu_toast_get(toast, sizeof toast, &toast_ms);
    g_have = 0;
    if (!open) g_was_open = 0;
    float mp_p[3];
    int mp = gm::g_mp_marker && sw_net_partner(mp_p, NULL, 0, NULL, 0, NULL) == 1;   // online play: the partner's marker
    if (!open && !hud && !toast_on && !mp) return 0;                 // closed: nothing to lay out or draw
    if (g_failed || !t || !t->width || !t->height) { if (open) sw_menu_overlay_set(0); return 0; }
    if (!g_ctx) {
        ImGui::CreateContext();
        ImGuiIO &io = ImGui::GetIO();
        io.IniFilename = NULL;
        io.LogFilename = NULL;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        io.BackendPlatformName = "sw_overlay";
        style_init(g_base);
        ImGui::GetStyle() = g_base;
        QueryPerformanceFrequency(&g_qpf);
        g_ctx = 1;
    }
    /* sizes are for 1080 lines; a smaller window keeps text readable (at least 0.85), a high-DPI display scales up */
    float scale = (float)t->height / 1080.0f;
    {
        HWND fg = GetForegroundWindow();
        UINT dpi = fg ? GetDpiForWindow(fg) : 96;
        float least = 0.85f * (float)(dpi ? dpi : 96) / 96.0f;
        if (scale < least) scale = least;
    }
    scale = (float)(int)(scale * 8 + 0.5f) / 8;         // steps of 1/8: the atlas is not rebuilt for a pixel of resizing
    if (g_font_rebuild) { g_font_rebuild = 0; g_font_scale = 0; }   // characters the keyboard needs (font_need)
    if (!vk_up(t) || (g_font_scale != scale && !fonts_up(scale))) {
        fprintf(stderr, "[overlay] Dear ImGui Vulkan set-up failed: overlay off for this session\n");
        g_failed = 1;
        sw_menu_overlay_set(0);
        return 0;
    }
    if (g_style_scale != scale) {
        ImGui::GetStyle() = g_base;
        ImGui::GetStyle().ScaleAllSizes(scale);
        g_style_scale = scale;
    }
    ImGuiIO &io = ImGui::GetIO();
    int opening = open && !g_was_open;
    if (open) g_was_open = 1;
    if (opening) {
        io.ClearInputKeys();
        io.ClearInputMouse();
        g_last.QuadPart = 0;
        AcquireSRWLockExclusive(&g_ev_lock);
        g_nev = 0;
        ReleaseSRWLockExclusive(&g_ev_lock);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double dt = g_last.QuadPart ? (double)(now.QuadPart - g_last.QuadPart) / (double)g_qpf.QuadPart : 1.0 / 60;
    g_last = now;
    io.DeltaTime = (float)(dt < 1e-4 ? 1e-4 : dt > 0.1 ? 0.1 : dt);
    io.DisplaySize = ImVec2((float)t->width, (float)t->height);
    if (open) {                                         // the panel alone takes no input
        drain(io);
        pad_events(io, opening);
    }
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();
    if (opening) gm::g_open_t = 0;
    if (!open) {
    } else if (sw_menu_overlay_page() == SW_OVL_KBD) {
        layout_kbd((float)t->width, (float)t->height, scale);
    } else if (sw_menu_overlay_page() == SW_OVL_MENU) {
        gm::g_mods_from_menu = 0;
        layout_menu((float)t->width, (float)t->height, scale);
    } else {
        bui_frame(t, frames);
        layout_mods((float)t->width, (float)t->height, scale);
    }
    if (hud) {
        ImFont *body = ImGui::GetFont();
        perfhud_layout((float)t->width, (float)t->height, scale, body, g_font_small ? g_font_small : body,
                       g_font_hud_big ? g_font_hud_big : body, g_font_hud ? g_font_hud : body);
    }
    if (mp && !open) mp_marker((float)t->width, (float)t->height, scale);
    if (toast_on) {                                     // the controller in use changed (sw_input.c)
        float a = toast_ms < 200 ? toast_ms / 200.0f : toast_ms > 2600 ? (3000 - toast_ms) / 400.0f : 1.0f;
        ImDrawList *dl = ImGui::GetForegroundDrawList();
        ImFont *f = ImGui::GetFont();
        float fs = ImGui::GetFontSize(), pad = 14 * scale;
        ImVec2 ts = f->CalcTextSizeA(fs, 1e9f, 0, toast);
        ImVec2 p0((t->width - ts.x) * 0.5f - pad, 40 * scale), p1(p0.x + ts.x + pad * 2, p0.y + ts.y + pad * 1.3f);
        dl->AddRectFilled(p0, p1, IM_COL32(18, 20, 28, (int)(225 * a)), 10 * scale);
        dl->AddRect(p0, p1, IM_COL32(120, 160, 255, (int)(200 * a)), 10 * scale, 0, 1.5f * scale);
        dl->AddText(f, fs, ImVec2(p0.x + pad, p0.y + pad * 0.65f), IM_COL32(235, 238, 245, (int)(255 * a)), toast);
    }
    ImGui::Render();
    g_have = ImGui::GetDrawData()->TotalVtxCount > 0;
    return g_have;
}

extern "C" void ovl_draw(VkCommandBuffer cb)
{
    if (!g_have || !g_vk) return;                     // exactly what ovl_frame laid out this frame
    ImDrawData *d = ImGui::GetDrawData();
    if (d && d->TotalVtxCount) ImGui_ImplVulkan_RenderDrawData(d, cb);
}

extern "C" void ovl_release(void)
{
    if (g_vk) bui_release();                        // thumbnails, before the back end goes
    if (g_vk) {
        ImGui_ImplVulkan_Shutdown();
        g_vk = 0;
        g_font_scale = 0;
    }
}

static int gm_back_to_menu(void) { return gm::g_mods_from_menu; }
