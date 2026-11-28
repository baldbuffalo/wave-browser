#include <proc_ui/procui.h>
#include <padscore/wpad.h>
#include <padscore/kpad.h>
#include <coreinit/foreground.h>
#include <coreinit/memdefaultheap.h>
#include <sysapp/launch.h>
#include <rpxloader/rpxloader.h>
#include <vpad/input.h>
#include <nn/swkbd.h>
#include <curl/curl.h>
#include <sndcore2/core.h>

#include "font_data.h"
#include "settings.h"
#include "ui_common.h"
#include "webkit_engine.h"
#include "gamepad_keyboard.h"

// WiiU Pro Controller — extensionType value and button masks.
// Values from devkitPro WUT padscore/kpad.h (Classic Controller Pro layout).
// Pro Controller data lives in kpad.classic (same KPADClassicStatus struct).
#ifndef WPAD_EXT_PRO_CONTROLLER
#  define WPAD_EXT_PRO_CONTROLLER    31
#endif
#ifndef WPAD_CLASSIC_BUTTON_UP
#  define WPAD_CLASSIC_BUTTON_UP     0x0001
#  define WPAD_CLASSIC_BUTTON_LEFT   0x0002
#  define WPAD_CLASSIC_BUTTON_ZR     0x0004
#  define WPAD_CLASSIC_BUTTON_X      0x0008
#  define WPAD_CLASSIC_BUTTON_A      0x0010
#  define WPAD_CLASSIC_BUTTON_Y      0x0020
#  define WPAD_CLASSIC_BUTTON_B      0x0040
#  define WPAD_CLASSIC_BUTTON_ZL     0x0080
#  define WPAD_CLASSIC_BUTTON_R      0x0200
#  define WPAD_CLASSIC_BUTTON_PLUS   0x0400
#  define WPAD_CLASSIC_BUTTON_HOME   0x0800
#  define WPAD_CLASSIC_BUTTON_MINUS  0x1000
#  define WPAD_CLASSIC_BUTTON_L      0x2000
#  define WPAD_CLASSIC_BUTTON_DOWN   0x4000
#  define WPAD_CLASSIC_BUTTON_RIGHT  0x8000
#endif

#include <SDL.h>
#include <SDL_ttf.h>
#include "unzip.h"

#include <sys/stat.h>
#include <errno.h>
#include <malloc.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdint.h>
#include <unistd.h>
#include <math.h>

// ─── Install / update paths ───────────────────────────────────────────────────

#define INSTALL_DIR     "fs:/vol/external01/wiiu/apps/WaveBrowser"
#define INSTALL_WUHB    "fs:/vol/external01/wiiu/apps/WaveBrowser/WaveBrowser.wuhb"
#define INSTALL_META    "fs:/vol/external01/wiiu/apps/WaveBrowser/meta.xml"
#define RUN_ID_PATH     "fs:/vol/external01/wiiu/apps/WaveBrowser/wave-browser-run-id.txt"
#define SESSION_PATH    "fs:/vol/external01/wiiu/apps/WaveBrowser/wave-browser-session.cfg"
#define ZIP_TMP_PATH    "fs:/vol/external01/wave-browser-update.zip"
#define UPDATE_STAGE_DIR "fs:/vol/external01/WaveBrowser-update-stage"
#define STAGE_WUHB       UPDATE_STAGE_DIR "/WaveBrowser.wuhb"
#define STAGE_META       UPDATE_STAGE_DIR "/meta.xml"
#define ZIP_FOLDER_PFX   "WaveBrowser/"

#define MAX_UPDATE_ATTEMPTS 3

#define ACTIONS_API_URL \
    "https://api.github.com/repos/baldbuffalo/wave-browser/actions/runs" \
    "?branch=main&status=success&per_page=1"

#define ARTIFACT_ZIP_URL \
    "https://nightly.link/baldbuffalo/wave-browser/workflows/build.yml/main/WaveBrowser.zip"

// ─── Tab constants ────────────────────────────────────────────────────────────

#define MAX_TABS  8
#define MAX_URL   512

#define TOOLBAR_H    48
#define TAB_BAR_H    36
#define TAB_W       180
#define TAB_H        34
#define ADDR_BAR_X  120
#define ADDR_BAR_W  860
#define ADDR_BAR_H   32
#define ADDR_BAR_Y    8
#define BTN_SIZE     36
#define BTN_BACK_X    8
#define BTN_FWD_X    52
#define BTN_RELOAD_X 96
#define CONTENT_Y   (TOOLBAR_H + TAB_BAR_H)
#define CONTENT_H   (TV_H - CONTENT_Y)

#define ACCESSIBILITY_BTN_X (TV_W - 92)
#define ACCESSIBILITY_BTN_Y 6
#define ACCESSIBILITY_BTN_SIZE 36
#define GEAR_BTN_X   (TV_W - 44)
#define GEAR_BTN_Y    6
#define GEAR_BTN_SIZE 36

#define SWKBD_WORK_SIZE 0x20000

#define STICK_DEAD    0.45f
#define STICK_REPEAT  18

// ─── Tab state ────────────────────────────────────────────────────────────────

typedef struct { char url[MAX_URL]; char title[64]; } Tab;

static Tab s_tabs[MAX_TABS];
static int s_tab_count  = 1;
static int s_active_tab = 0;
static bool s_active_tab_is_new_tab = true;

static const char* search_engine_home();

static void on_webkit_page_title_changed(const char* title)
{
    if (!title || !title[0] || s_active_tab < 0 || s_active_tab >= s_tab_count)
        return;
    if (s_active_tab_is_new_tab) {
        char current_url[MAX_URL] = {};
        if (!webkit_engine_get_url(current_url, sizeof(current_url)))
            return;
        const char* home = search_engine_home();
        if (home && strncmp(current_url, home, strlen(home)) == 0)
            return;
        s_active_tab_is_new_tab = false;
        strncpy(s_tabs[s_active_tab].url, current_url, MAX_URL - 1);
        s_tabs[s_active_tab].url[MAX_URL - 1] = '\0';
    }
    strncpy(s_tabs[s_active_tab].title, title, sizeof(s_tabs[s_active_tab].title) - 1);
    s_tabs[s_active_tab].title[sizeof(s_tabs[s_active_tab].title) - 1] = '\0';
}

// The New Tab document is the selected provider's real homepage. Keep its
// browser-chrome URL empty so it remains a true New Tab rather than a fake
// google.com address.
static const char* search_engine_name()
{
    static const char* names[] = { "Google", "Bing", "DuckDuckGo", "Yahoo" };
    int n = g_settings.search_engine;
    return (n >= 0 && n <= 3) ? names[n] : names[0];
}

static const char* search_engine_home()
{
    static const char* homes[] = {
        "https://www.google.com/",
        "https://www.bing.com/",
        "https://duckduckgo.com/",
        "https://search.yahoo.com/"
    };
    int n = g_settings.search_engine;
    return (n >= 0 && n <= 3) ? homes[n] : homes[0];
}

static void open_new_tab_page()
{
    s_active_tab_is_new_tab = true;
    s_tabs[s_active_tab].url[0] = '\0';
    strncpy(s_tabs[s_active_tab].title, "New Tab", sizeof(s_tabs[s_active_tab].title) - 1);
    s_tabs[s_active_tab].title[sizeof(s_tabs[s_active_tab].title) - 1] = '\0';
    webkit_engine_navigate(search_engine_home());
}

static void sync_active_tab_url()
{
    if (s_active_tab < 0 || s_active_tab >= s_tab_count)
        return;
    char current_url[MAX_URL] = {};
    if (!webkit_engine_get_url(current_url, sizeof(current_url)))
        return;
    const char* home = search_engine_home();
    if (s_active_tab_is_new_tab && home &&
        strncmp(current_url, home, strlen(home)) == 0)
        return;
    s_active_tab_is_new_tab = false;
    strncpy(s_tabs[s_active_tab].url, current_url, MAX_URL - 1);
    s_tabs[s_active_tab].url[MAX_URL - 1] = '\0';
}

static void select_tab(int tab_index)
{
    if (tab_index < 0 || tab_index >= s_tab_count || tab_index == s_active_tab)
        return;
    sync_active_tab_url();
    s_active_tab = tab_index;
    s_active_tab_is_new_tab = !s_tabs[tab_index].url[0] &&
        (!s_tabs[tab_index].title[0] || strcmp(s_tabs[tab_index].title, "New Tab") == 0);
    webkit_engine_select_tab(tab_index);
}

static void close_tab_at(int tab_index)
{
    if (s_tab_count <= 1 || tab_index < 0 || tab_index >= s_tab_count)
        return;
    sync_active_tab_url();
    const int previous_active = s_active_tab;
    webkit_engine_close_tab(tab_index);
    for (int i = tab_index; i < s_tab_count - 1; ++i)
        s_tabs[i] = s_tabs[i + 1];
    --s_tab_count;
    if (previous_active > tab_index)
        s_active_tab = previous_active - 1;
    else if (previous_active == tab_index)
        s_active_tab = tab_index < s_tab_count ? tab_index : s_tab_count - 1;
    else
        s_active_tab = previous_active;
    if (s_active_tab < 0 || s_active_tab >= s_tab_count)
        s_active_tab = s_tab_count - 1;
    s_focus_row = 1;
    s_focus_col = s_active_tab;
    s_active_tab_is_new_tab = !s_tabs[s_active_tab].url[0] &&
        (!s_tabs[s_active_tab].title[0] || strcmp(s_tabs[s_active_tab].title, "New Tab") == 0);
    webkit_engine_select_tab(s_active_tab);
}

static void create_new_tab()
{
    if (s_tab_count >= MAX_TABS)
        return;
    sync_active_tab_url();
    const int new_index = s_tab_count;
    if (!webkit_engine_create_tab(new_index)) {
        fprintf(stderr, "Wave Browser: could not create WebKit page for tab %d\n", new_index + 1);
        return;
    }
    memset(&s_tabs[new_index], 0, sizeof(Tab));
    strncpy(s_tabs[new_index].title, "New Tab", sizeof(s_tabs[new_index].title) - 1);
    ++s_tab_count;
    s_active_tab = new_index;
    s_active_tab_is_new_tab = true;
    webkit_engine_select_tab(new_index);
    open_new_tab_page();
}

// Plain words are searched with the selected provider. Hostnames and explicit
// URLs continue through WebKit's normal URL handling.
static void navigate_address_input(const char* input)
{
    if (!input || !input[0]) return;
    s_active_tab_is_new_tab = false;

    bool looks_like_url = strstr(input, "://") != nullptr ||
                          strstr(input, ".") != nullptr ||
                          strcmp(input, "localhost") == 0;
    if (looks_like_url) {
        strncpy(s_tabs[s_active_tab].url, input, MAX_URL - 1);
        s_tabs[s_active_tab].url[MAX_URL - 1] = '\0';
        strncpy(s_tabs[s_active_tab].title, input, sizeof(s_tabs[s_active_tab].title) - 1);
        webkit_engine_navigate(input);
        return;
    }

    const char* prefix = "https://www.google.com/search?q=";
    switch (g_settings.search_engine) {
        case 1: prefix = "https://www.bing.com/search?q="; break;
        case 2: prefix = "https://duckduckgo.com/?q="; break;
        case 3: prefix = "https://search.yahoo.com/search?p="; break;
        default: break;
    }

    char search_url[MAX_URL] = {};
    size_t used = (size_t)snprintf(search_url, sizeof(search_url), "%s", prefix);
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char* p = (const unsigned char*)input;
         *p && used + 4 < sizeof(search_url); ++p) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' ||
            c == '.' || c == '~') {
            search_url[used++] = (char)c;
        } else {
            search_url[used++] = '%';
            search_url[used++] = hex[c >> 4];
            search_url[used++] = hex[c & 15];
        }
    }
    search_url[used] = '\0';
    strncpy(s_tabs[s_active_tab].url, search_url, MAX_URL - 1);
    s_tabs[s_active_tab].url[MAX_URL - 1] = '\0';
    strncpy(s_tabs[s_active_tab].title, input, sizeof(s_tabs[s_active_tab].title) - 1);
    webkit_engine_navigate(search_url);
}

// ─── UI state ─────────────────────────────────────────────────────────────────

static bool s_in_settings       = false;
static bool s_show_tab_switcher = false;

// ─── Focus ────────────────────────────────────────────────────────────────────

static int s_focus_row = 0;
static int s_focus_col = 3;
static bool s_page_accessibility_mode = false;
static int s_accessibility_navigation_type = WEBKIT_ACCESSIBILITY_NAVIGATION_ALL;
static void set_page_accessibility_mode(bool enabled);
static int s_stick_held   = 0;  // GamePad left stick repeat
static int s_wii_stick_held = 0;  // Nunchuk stick repeat

// ─── Touch state ──────────────────────────────────────────────────────────────

// Touch state – updated every frame by poll_touch()
static bool s_tp_touching = false;  // finger is currently down
static bool s_tp_pressed  = false;  // finger JUST went down this frame (use for UI hits)
static bool s_tp_released = false;  // finger JUST lifted this frame
static bool s_tp_page_touch = false; // current touch belongs to page content
static int  s_tp_x = 0, s_tp_y = 0;          // position when pressed (TV coords)
static int  s_tp_cur_x = 0, s_tp_cur_y = 0;  // live position while held

// Wii U Pro Controller has no pointer sensor, so its right stick drives a
// software Wii U-style hand pointer on the TV screen.
static bool s_pro_controller_connected = false;
static bool s_pro_pointer_visible = false;
static bool s_pro_pointer_click = false;
static float s_pro_pointer_x = TV_W * 0.5f;
static float s_pro_pointer_y = TV_H * 0.5f;

static void poll_touch(VPADStatus* vpad)
{
    VPADTouchData tp;
    VPADGetTPCalibratedPointEx(VPAD_CHAN_0, VPAD_TP_854X480, &tp, &vpad->tpNormal);

    bool touching = (tp.touched != 0) && (tp.validity == VPAD_VALID);

    // Update live position whenever finger is down
    if (touching) {
        s_tp_cur_x = (int)((float)tp.x * TV_W / DRC_W);
        s_tp_cur_y = (int)((float)tp.y * TV_H / DRC_H);
    }

    s_tp_pressed  = !s_tp_touching && touching;   // went down THIS frame
    s_tp_released = s_tp_touching  && !touching;  // lifted THIS frame

    // Snapshot position at the moment the finger lands — used for all hit tests
    if (s_tp_pressed) {
        s_tp_x = s_tp_cur_x;
        s_tp_y = s_tp_cur_y;
    }

    s_tp_touching = touching;
}

// ─── SDL globals ──────────────────────────────────────────────────────────────

static SDL_Window*   s_window   = nullptr;
static SDL_Renderer* s_renderer = nullptr;
static TTF_Font*     s_font_sm  = nullptr;
static TTF_Font*     s_font_md  = nullptr;
static TTF_Font*     s_font_lg  = nullptr;
static TTF_Font*     s_font_xl  = nullptr;

// ─── ProcUI ───────────────────────────────────────────────────────────────────

static bool s_running = true;

static uint32_t SaveCallback(void*)
{
    OSSavesDone_ReadyToRelease();
    return 0;
}

// ─── Session persistence ──────────────────────────────────────────────────────

static void save_session()
{
    sync_active_tab_url();
    FILE* f = fopen(SESSION_PATH, "w");
    if (!f) return;
    fprintf(f, "tab_count=%d\nactive_tab=%d\n", s_tab_count, s_active_tab);
    for (int i = 0; i < s_tab_count; i++)
        fprintf(f, "url_%d=%s\ntitle_%d=%s\n", i, s_tabs[i].url, i, s_tabs[i].title);
    fclose(f);
}

static void load_session()
{
    FILE* f = fopen(SESSION_PATH, "r");
    if (!f) return;
    char line[MAX_URL + 32];
    while (fgets(line, sizeof(line), f)) {
        size_t ln = strlen(line);
        if (ln && line[ln-1] == '\n') line[--ln] = '\0';
        int n;
        if      (sscanf(line, "tab_count=%d",  &n) == 1) s_tab_count  = (n > 0 && n <= MAX_TABS) ? n : 1;
        else if (sscanf(line, "active_tab=%d", &n) == 1) s_active_tab = n;
        else if (sscanf(line, "url_%d=",   &n) == 1) { char* eq = strchr(line,'='); if (eq && n>=0 && n<MAX_TABS) strncpy(s_tabs[n].url,   eq+1, MAX_URL-1); }
        else if (sscanf(line, "title_%d=", &n) == 1) { char* eq = strchr(line,'='); if (eq && n>=0 && n<MAX_TABS) strncpy(s_tabs[n].title, eq+1, 63); }
    }
    fclose(f);
    if (s_active_tab >= s_tab_count) s_active_tab = s_tab_count - 1;
}

// ─── Thin SDL wrappers ────────────────────────────────────────────────────────

static void sdl_rect(int x,int y,int w,int h,SDL_Color c)                        { ui_rect(s_renderer,x,y,w,h,c); }
static void sdl_outline(int x,int y,int w,int h,SDL_Color c,int t=1)             { ui_outline(s_renderer,x,y,w,h,c,t); }
static void sdl_text(TTF_Font* f,const char* t,int x,int y,SDL_Color c,int a=0)  { ui_text(s_renderer,f,t,x,y,c,a); }

static void draw_gear_icon(int x, int y, int size, SDL_Color c)
{
    int bh = size / 6; if (bh < 2) bh = 2;
    int gap = (size - bh * 3) / 2;
    for (int i = 0; i < 3; i++) sdl_rect(x, y + i*(bh+gap), size, bh, c);
}

// ─── Splash ───────────────────────────────────────────────────────────────────

static void draw_splash(const char* status, double pct)
{
    ui_gradient(s_renderer, COL_BG_TOP, COL_BG_BOT);
    sdl_text(s_font_xl, "Wave Browser", TV_W/2, TV_H/2 - 10, COL_WHITE, 1);
    if (status && status[0])
        sdl_text(s_font_lg, status, TV_W/2, TV_H/2 + 60, COL_WHITE_DIM, 1);
    if (pct >= 0.0) {
        int bx = (TV_W - 800) / 2, by = TV_H - 110;
        ui_progress_bar(s_renderer, bx, by, 800, 20, pct);
        char buf[16];
        snprintf(buf, sizeof(buf), "%d%%", (int)pct);
        sdl_text(s_font_lg, buf, TV_W/2, TV_H - 68, COL_WHITE, 1);
    }
    SDL_RenderPresent(s_renderer);
}

// ─── Tab switcher overlay ─────────────────────────────────────────────────────

static void draw_tab_switcher()
{
    ui_dim_overlay(s_renderer);
    sdl_text(s_font_lg, "Open Tabs", TV_W/2, 54, COL_WHITE, 1);

    const int CW=210, CH=130, CG=24;
    int total_w = s_tab_count*CW + (s_tab_count-1)*CG;
    int sx = (TV_W - total_w) / 2, cy = TV_H/2 - CH/2;

    for (int i = 0; i < s_tab_count; i++) {
        int cx = sx + i*(CW+CG);
        bool active = (i == s_active_tab);
        sdl_rect(cx+3, cy+3, CW, CH, {0x00,0x00,0x00,0x60});
        sdl_rect(cx, cy, CW, CH, COL_WHITE);
        if (active) for (int d=0;d<3;d++) sdl_outline(cx-d,cy-d,CW+d*2,CH+d*2,COL_BLUE);
        else sdl_outline(cx, cy, CW, CH, COL_WHITE_DIM);
        sdl_rect(cx, cy, CW, 28, COL_FAVICON_BG);
        const char* title = s_tabs[i].title[0] ? s_tabs[i].title : "New Tab";
        char short_title[20]; strncpy(short_title,title,18); short_title[18]='\0';
        sdl_text(s_font_sm, short_title, cx+CW/2, cy+20, COL_WHITE, 1);
        if (s_tabs[i].url[0]) {
            char su[28]; strncpy(su,s_tabs[i].url,26); su[26]='\0';
            sdl_text(s_font_sm, su, cx+8, cy+58, COL_GRAY, 0);
        } else {
            sdl_text(s_font_sm, "New Tab", cx+CW/2, cy+CH/2+10, COL_GRAY, 1);
        }
        char num[4]; snprintf(num,sizeof(num),"%d",i+1);
        sdl_rect(cx+CW-22, cy+32, 18, 18, active ? COL_BLUE : COL_GRAY);
        sdl_text(s_font_sm, num, cx+CW-13, cy+48, COL_WHITE, 1);
    }
    sdl_text(s_font_sm, "ZL/ZR: switch  |  A: open  |  B/SELECT: close",
             TV_W/2, TV_H-16, COL_WHITE_DIM, 1);
    SDL_RenderPresent(s_renderer);
}

static void handle_switcher_input(VPADStatus* vpad)
{
    uint32_t btn = vpad->trigger;
    if ((btn & VPAD_BUTTON_MINUS) || (btn & VPAD_BUTTON_B)) { s_show_tab_switcher = false; return; }
    if ((btn & VPAD_BUTTON_ZL) && s_active_tab > 0)               select_tab(s_active_tab - 1);
    if ((btn & VPAD_BUTTON_ZR) && s_active_tab < s_tab_count - 1) select_tab(s_active_tab + 1);
    if (btn & VPAD_BUTTON_A) { s_show_tab_switcher = false; return; }

    if (s_tp_pressed) {
        const int CW=210, CH=130, CG=24;
        int total_w=s_tab_count*CW+(s_tab_count-1)*CG;
        int sx=(TV_W-total_w)/2, cy=TV_H/2-CH/2;
        for (int i=0;i<s_tab_count;i++) {
            int cx=sx+i*(CW+CG);
            if (s_tp_x>=cx&&s_tp_x<cx+CW&&s_tp_y>=cy&&s_tp_y<cy+CH) {
                select_tab(i); s_show_tab_switcher=false; break;
            }
        }
    }
}
// ─── Browser UI ───────────────────────────────────────────────────────────────

static void draw_tab(int idx, bool active)
{
    int tx = idx*TAB_W, ty = TOOLBAR_H;
    sdl_rect(tx, ty+2, TAB_W-2, TAB_H, active ? COL_TAB_ACTIVE : COL_TAB_INACTIVE);
    sdl_rect(tx+8, ty+10, 14, 14, COL_FAVICON_BG);
    if (s_focus_row==1 && s_focus_col==idx)
        sdl_outline(tx+1, ty+2, TAB_W-3, TAB_H, COL_FOCUS_RING, 2);
    const char* title = s_tabs[idx].title[0] ? s_tabs[idx].title : "New Tab";
    char trunc[24]; strncpy(trunc,title,20); trunc[20]='\0';
    sdl_text(s_font_sm, trunc,    tx+28,       ty+TAB_H-4, COL_TAB_TEXT,  0);
    sdl_text(s_font_sm, "x",      tx+TAB_W-18, ty+TAB_H-4, COL_CLOSE_BTN, 0);
    if (active) sdl_rect(tx, ty+TAB_H, TAB_W-2, 2, COL_TAB_ACTIVE);
}

static void draw_pro_hand_pointer()
{
    if (!s_pro_pointer_visible) return;

    // Small pixel-style pointing hand, drawn above the page and browser chrome.
    static const char* rows[] = {
        "....##......", "....##......", "....##......", "....##......",
        "....##......", "....##......", "....##......", "....##......",
        "....##......", "....##......", "....########", "...#########",
        "..##########", "..##########", "...#########", "....#######.",
        ".....#####..", "......###..."
    };
    const int scale = 2;
    const int px = (int)s_pro_pointer_x;
    const int py = (int)s_pro_pointer_y;
    for (int y = 0; y < 18; ++y) {
        for (int x = 0; x < 12; ++x) {
            if (rows[y][x] != '#') continue;
            SDL_Rect outline = { px + x*scale - 1, py + y*scale - 1, scale + 2, scale + 2 };
            SDL_SetRenderDrawColor(s_renderer, 12, 18, 28, 255);
            SDL_RenderFillRect(s_renderer, &outline);
            SDL_Rect pixel = { px + x*scale, py + y*scale, scale, scale };
            SDL_SetRenderDrawColor(s_renderer, 255, 255, 255, 255);
            SDL_RenderFillRect(s_renderer, &pixel);
        }
    }
}

static void draw_webkit_dropdown_popup()
{
    if (!webkit_engine_popup_is_open())
        return;

    const unsigned count = webkit_engine_popup_item_count();
    const int selected = webkit_engine_popup_selected_item();
    const int visibleCount = count > 10 ? 10 : static_cast<int>(count);
    if (visibleCount <= 0)
        return;

    int first = selected - visibleCount / 2;
    if (first < 0) first = 0;
    if (first + visibleCount > static_cast<int>(count))
        first = static_cast<int>(count) - visibleCount;

    const int rowHeight = 32;
    const int panelWidth = 660;
    const int panelHeight = visibleCount * rowHeight + 54;
    const int panelX = (TV_W - panelWidth) / 2;
    const int panelY = (TV_H - panelHeight) / 2;

    ui_dim_overlay(s_renderer);
    ui_rect(s_renderer, panelX, panelY, panelWidth, panelHeight, SDL_Color{0x18, 0x20, 0x30, 0xFF});
    ui_outline(s_renderer, panelX, panelY, panelWidth, panelHeight, COL_FOCUS_RING, 2);
    ui_text(s_renderer, s_font_md, "Choose an option", panelX + 18, panelY + 28, COL_WHITE, 0);

    for (int row = 0; row < visibleCount; ++row) {
        const unsigned index = static_cast<unsigned>(first + row);
        char text[256] = {};
        bool enabled = false;
        bool separator = false;
        bool label = false;
        if (!webkit_engine_popup_get_item(index, text, sizeof(text), &enabled, &separator, &label))
            continue;

        const int rowY = panelY + 42 + row * rowHeight;
        if (separator) {
            sdl_rect(panelX + 14, rowY + rowHeight / 2, panelWidth - 28, 1, COL_TOOLBAR_LINE);
            continue;
        }

        const bool active = static_cast<int>(index) == selected;
        if (active)
            ui_rect(s_renderer, panelX + 8, rowY, panelWidth - 16, rowHeight, SDL_Color{0x2A, 0x55, 0x85, 0xFF});
        if (!enabled || label)
            ui_text(s_renderer, s_font_sm, text, panelX + 20, rowY + 23, COL_WHITE_DIM, 0);
        else
            ui_text(s_renderer, s_font_sm, text, panelX + 20, rowY + 23, COL_WHITE, 0);
        if (active)
            ui_focus_ring(s_renderer, panelX + 8, rowY, panelWidth - 16, rowHeight);
    }

    ui_text(s_renderer, s_font_sm, "UP/DOWN: move    A: choose    B: cancel",
            panelX + panelWidth / 2, panelY + panelHeight - 8, COL_WHITE_DIM, 1);
}

static void draw_browser_ui()
{
    sdl_rect(0, 0, TV_W, TV_H,      COL_CONTENT_BG);
    sdl_rect(0, 0, TV_W, TOOLBAR_H, COL_CHROME_BG);

    bool f0=(s_focus_row==0&&s_focus_col==0);
    bool f1=(s_focus_row==0&&s_focus_col==1);
    bool f2=(s_focus_row==0&&s_focus_col==2);
    bool f3=(s_focus_row==0&&s_focus_col==3);
    bool f4=(s_focus_row==0&&s_focus_col==4);
    bool f5=(s_focus_row==0&&s_focus_col==5);

    sdl_rect(BTN_BACK_X,   6, BTN_SIZE, BTN_SIZE, COL_CHROME_BG);
    if (f0) ui_focus_ring(s_renderer, BTN_BACK_X, 6, BTN_SIZE, BTN_SIZE);
    sdl_text(s_font_md, "<", BTN_BACK_X+BTN_SIZE/2, TOOLBAR_H-8, COL_GRAY, 1);

    sdl_rect(BTN_FWD_X,    6, BTN_SIZE, BTN_SIZE, COL_CHROME_BG);
    if (f1) ui_focus_ring(s_renderer, BTN_FWD_X, 6, BTN_SIZE, BTN_SIZE);
    sdl_text(s_font_md, ">", BTN_FWD_X+BTN_SIZE/2, TOOLBAR_H-8, COL_GRAY, 1);

    sdl_outline(BTN_RELOAD_X+4, 10, BTN_SIZE-8, BTN_SIZE-8, COL_GRAY);
    if (f2) ui_focus_ring(s_renderer, BTN_RELOAD_X, 6, BTN_SIZE, BTN_SIZE);

    sdl_rect(ADDR_BAR_X, ADDR_BAR_Y, ADDR_BAR_W, ADDR_BAR_H, COL_ADDR_BG);
    sdl_outline(ADDR_BAR_X, ADDR_BAR_Y, ADDR_BAR_W, ADDR_BAR_H,
                f3 ? COL_FOCUS_RING : COL_ADDR_BORDER, f3 ? 2 : 1);
    // A New Tab keeps the address field visually empty, like Chrome.
    // The selected search provider is shown by the page itself, not in the URL bar.
    if (s_tabs[s_active_tab].url[0])
        sdl_text(s_font_md, s_tabs[s_active_tab].url, ADDR_BAR_X+10,
                 ADDR_BAR_Y+ADDR_BAR_H-4, COL_ADDR_TEXT, 0);

    sdl_rect(ACCESSIBILITY_BTN_X, ACCESSIBILITY_BTN_Y,
             ACCESSIBILITY_BTN_SIZE, ACCESSIBILITY_BTN_SIZE, COL_CHROME_BG);
    if (f5) ui_focus_ring(s_renderer, ACCESSIBILITY_BTN_X, ACCESSIBILITY_BTN_Y,
                          ACCESSIBILITY_BTN_SIZE, ACCESSIBILITY_BTN_SIZE);
    ui_text(s_renderer, s_font_sm, "A11Y",
            ACCESSIBILITY_BTN_X + ACCESSIBILITY_BTN_SIZE / 2,
            ACCESSIBILITY_BTN_Y + ACCESSIBILITY_BTN_SIZE - 8,
            s_page_accessibility_mode ? COL_GREEN : COL_GRAY, 1);

    sdl_rect(GEAR_BTN_X, GEAR_BTN_Y, GEAR_BTN_SIZE, GEAR_BTN_SIZE, COL_CHROME_BG);
    if (f4) ui_focus_ring(s_renderer, GEAR_BTN_X, GEAR_BTN_Y, GEAR_BTN_SIZE, GEAR_BTN_SIZE);
    draw_gear_icon(GEAR_BTN_X+6, GEAR_BTN_Y+8, GEAR_BTN_SIZE-12, COL_GRAY);

    sdl_rect(0, TOOLBAR_H-1, TV_W, 1, COL_TOOLBAR_LINE);
    sdl_rect(0, TOOLBAR_H,   TV_W, TAB_BAR_H, COL_CHROME_BG);

    for (int i = 0; i < s_tab_count; i++) draw_tab(i, i == s_active_tab);

    int ntx = s_tab_count * TAB_W;
    bool fn = (s_focus_row==1 && s_focus_col==s_tab_count);
    sdl_text(s_font_md, "+", ntx+8, TOOLBAR_H+TAB_BAR_H-6, fn ? COL_FOCUS_RING : COL_NEW_TAB_BTN, 0);
    if (fn) sdl_outline(ntx+2, TOOLBAR_H+2, 28, TAB_H, COL_FOCUS_RING, 2);

    sdl_rect(0, TOOLBAR_H+TAB_BAR_H-1, TV_W, 1, COL_TOOLBAR_LINE);

    // Draw engine framebuffer into content area (or "New Tab" if no URL loaded)
    if (s_tabs[s_active_tab].url[0]) {
        webkit_engine_draw(0, CONTENT_Y, TV_W, CONTENT_H);
        // Overlay game-key mode indicator
        gamepad_keyboard_draw_hud(s_renderer, s_font_sm, TV_W, CONTENT_Y);
    } else {
        sdl_text(s_font_xl, "New Tab", TV_W/2, CONTENT_Y+CONTENT_H/2+24, COL_GRAY, 1);
    }

    char focus_label[192] = {};
    if (s_focus_row == 0) {
        static const char* toolbar_names[] = {
            "Back button", "Forward button", "Reload button",
            "Address and search field", "Settings button",
            "Page accessibility button"
        };
        if (s_focus_col == 3 && s_tabs[s_active_tab].url[0])
            snprintf(focus_label, sizeof(focus_label), "Address and search field: %s", s_tabs[s_active_tab].url);
        else
            snprintf(focus_label, sizeof(focus_label), "%s", toolbar_names[s_focus_col]);
    } else if (s_focus_col < s_tab_count) {
        snprintf(focus_label, sizeof(focus_label), "Tab %d of %d: %s",
                 s_focus_col + 1, s_tab_count,
                 s_tabs[s_focus_col].title[0] ? s_tabs[s_focus_col].title : "New Tab");
    } else {
        snprintf(focus_label, sizeof(focus_label), "New tab button");
    }
    ui_text(s_renderer, s_font_sm, focus_label, TV_W/2, TV_H-26, COL_WHITE_DIM, 1);

    const char* hint = s_page_accessibility_mode
        ? "ACCESSIBILITY: UP/DOWN browse category  LEFT/RIGHT headings  L/R: category  A: activate  B: exit"
        : (g_settings.improved_multitasking
            ? "UP/DOWN: rows  LEFT/RIGHT: move  A: select  B: back  X: new tab  Y: close tab  SELECT: tab view  R/1/A11Y: page reader"
            : "UP/DOWN: rows  LEFT/RIGHT: move  A: select  B: back  X: new tab  Y: close tab  R/1/A11Y: page reader");
    sdl_text(s_font_sm, hint, TV_W/2, TV_H-8, COL_GRAY, 1);

    if (s_page_accessibility_mode) {
        float x = 0, y = 0, width = 0, height = 0;
        if (webkit_engine_accessibility_get_focus_bounds(&x, &y, &width, &height)) {
            int rx = static_cast<int>(x);
            int ry = CONTENT_Y + static_cast<int>(y * CONTENT_H / TV_H);
            int rw = static_cast<int>(width);
            int rh = static_cast<int>(height * CONTENT_H / TV_H);
            if (rx < 0) { rw += rx; rx = 0; }
            if (ry < CONTENT_Y) { rh -= CONTENT_Y - ry; ry = CONTENT_Y; }
            if (rx + rw > TV_W) rw = TV_W - rx;
            if (ry + rh > TV_H) rh = TV_H - ry;
            if (rw > 0 && rh > 0)
                ui_focus_ring(s_renderer, rx, ry, rw, rh);
        }

        char role[80] = {};
        char name[160] = {};
        char description[160] = {};
        char value[160] = {};
        char states[160] = {};
        char announcement[192] = {};
        char braille_label[160] = {};
        char braille_role[160] = {};
        char language[96] = {};
        char link_url[192] = {};
        char shortcuts[96] = {};
        char table_context[128] = {};
        char selected_text[160] = {};
        char invalid_status[128] = {};
        ui_rect(s_renderer, 0, TV_H - 206, TV_W, 206, SDL_Color{0x12, 0x18, 0x28, 0xFF});
        if (webkit_engine_accessibility_get_focus_summary(role, sizeof(role), name, sizeof(name))) {
            ui_text(s_renderer, s_font_sm, role[0] ? role : "Page element", 14, TV_H - 166, COL_GREEN, 0);
            ui_text(s_renderer, s_font_sm, name[0] ? name : "Unnamed element", 14, TV_H - 144, COL_WHITE, 0);
        } else {
            ui_text(s_renderer, s_font_sm, "Waiting for webpage accessibility tree...", 14, TV_H - 144, COL_WHITE, 0);
        }
        if (webkit_engine_accessibility_get_focus_description(description, sizeof(description)))
            ui_text(s_renderer, s_font_sm, description, 14, TV_H - 122, COL_WHITE_DIM, 0);
        if (webkit_engine_accessibility_get_focus_value(value, sizeof(value)))
            ui_text(s_renderer, s_font_sm, value, 14, TV_H - 100, COL_WHITE, 0);
        if (webkit_engine_accessibility_get_focus_state(states, sizeof(states)))
            ui_text(s_renderer, s_font_sm, states, 14, TV_H - 78, COL_WHITE_DIM, 0);
        if (webkit_engine_accessibility_get_announcement(announcement, sizeof(announcement)))
            ui_text(s_renderer, s_font_sm, announcement, 14, TV_H - 56, COL_GREEN, 0);
        if (webkit_engine_accessibility_get_focus_invalid_status(invalid_status, sizeof(invalid_status))) {
            char invalid_line[160] = {};
            snprintf(invalid_line, sizeof(invalid_line), "Validation: %.120s", invalid_status);
            ui_text(s_renderer, s_font_sm, invalid_line, 650, TV_H - 56, COL_WHITE_DIM, 0);
        }
        if (webkit_engine_accessibility_get_focus_table_context(table_context, sizeof(table_context)))
            ui_text(s_renderer, s_font_sm, table_context, 14, TV_H - 34, COL_WHITE, 0);
        if (webkit_engine_accessibility_get_focus_selected_text(selected_text, sizeof(selected_text))) {
            char selected_line[192] = {};
            snprintf(selected_line, sizeof(selected_line), "Selected: %.160s", selected_text);
            ui_text(s_renderer, s_font_sm, selected_line, 14, TV_H - 12, COL_WHITE_DIM, 0);
        }

        if (!webkit_engine_accessibility_get_focus_braille_label(braille_label, sizeof(braille_label)))
            snprintf(braille_label, sizeof(braille_label), "(not supplied)");
        if (!webkit_engine_accessibility_get_focus_braille_role_description(braille_role, sizeof(braille_role)))
            snprintf(braille_role, sizeof(braille_role), "(default role)");
        if (!webkit_engine_accessibility_get_focus_language(language, sizeof(language)))
            snprintf(language, sizeof(language), "(not specified)");
        if (!webkit_engine_accessibility_get_focus_link_url(link_url, sizeof(link_url)))
            snprintf(link_url, sizeof(link_url), "(not a link)");
        if (!webkit_engine_accessibility_get_focus_key_shortcuts(shortcuts, sizeof(shortcuts)))
            snprintf(shortcuts, sizeof(shortcuts), "(none)");
        char metadata_line[224] = {};
        snprintf(metadata_line, sizeof(metadata_line), "Braille label: %.140s", braille_label);
        ui_text(s_renderer, s_font_sm, metadata_line, 650, TV_H - 166, COL_GREEN, 0);
        snprintf(metadata_line, sizeof(metadata_line), "Braille role: %.140s", braille_role);
        ui_text(s_renderer, s_font_sm, metadata_line, 650, TV_H - 144, COL_WHITE, 0);
        snprintf(metadata_line, sizeof(metadata_line), "Language: %.140s", language);
        ui_text(s_renderer, s_font_sm, metadata_line, 650, TV_H - 122, COL_WHITE_DIM, 0);
        snprintf(metadata_line, sizeof(metadata_line), "Link target: %.140s", link_url);
        ui_text(s_renderer, s_font_sm, metadata_line, 650, TV_H - 100, COL_WHITE, 0);
        snprintf(metadata_line, sizeof(metadata_line), "Keyboard shortcuts: %.140s", shortcuts);
        ui_text(s_renderer, s_font_sm, metadata_line, 650, TV_H - 78, COL_WHITE_DIM, 0);
        char mode_line[96] = {};
        snprintf(mode_line, sizeof(mode_line), "Browse mode: %s  |  L/R or +/-: change category",
                 accessibility_navigation_type_name());
        ui_text(s_renderer, s_font_sm, mode_line, TV_W - 14, TV_H - 34, COL_GREEN, 2);
        ui_text(s_renderer, s_font_sm,
                "UP/DOWN: previous/next  LEFT/RIGHT: headings  A: activate  B: exit",
                TV_W - 14, TV_H - 12, COL_WHITE_DIM, 2);
    }

    draw_webkit_dropdown_popup();
    draw_pro_hand_pointer();
    SDL_RenderPresent(s_renderer);
}

// ─── On-screen keyboard ───────────────────────────────────────────────────────

static bool convert_swkbd_text_to_utf8(const char16_t* input, char* output, size_t capacity)
{
    if (!output || !capacity)
        return false;
    output[0] = '\0';
    if (!input)
        return false;

    size_t used = 0;
    for (size_t i = 0; input[i]; ++i) {
        uint32_t codePoint = input[i];
        if (codePoint >= 0xD800 && codePoint <= 0xDBFF) {
            uint32_t low = input[i + 1];
            if (low >= 0xDC00 && low <= 0xDFFF) {
                codePoint = 0x10000 + ((codePoint - 0xD800) << 10) + (low - 0xDC00);
                ++i;
            } else
                codePoint = 0xFFFD;
        } else if (codePoint >= 0xDC00 && codePoint <= 0xDFFF)
            codePoint = 0xFFFD;

        unsigned char bytes[4];
        size_t count = 0;
        if (codePoint <= 0x7F) {
            bytes[0] = static_cast<unsigned char>(codePoint);
            count = 1;
        } else if (codePoint <= 0x7FF) {
            bytes[0] = static_cast<unsigned char>(0xC0 | (codePoint >> 6));
            bytes[1] = static_cast<unsigned char>(0x80 | (codePoint & 0x3F));
            count = 2;
        } else if (codePoint <= 0xFFFF) {
            bytes[0] = static_cast<unsigned char>(0xE0 | (codePoint >> 12));
            bytes[1] = static_cast<unsigned char>(0x80 | ((codePoint >> 6) & 0x3F));
            bytes[2] = static_cast<unsigned char>(0x80 | (codePoint & 0x3F));
            count = 3;
        } else {
            bytes[0] = static_cast<unsigned char>(0xF0 | (codePoint >> 18));
            bytes[1] = static_cast<unsigned char>(0x80 | ((codePoint >> 12) & 0x3F));
            bytes[2] = static_cast<unsigned char>(0x80 | ((codePoint >> 6) & 0x3F));
            bytes[3] = static_cast<unsigned char>(0x80 | (codePoint & 0x3F));
            count = 4;
        }
        if (used + count >= capacity)
            break;
        memcpy(output + used, bytes, count);
        used += count;
    }
    output[used] = '\0';
    return used > 0;
}

static bool collect_onscreen_text(char* output, size_t capacity)
{
    if (!output || !capacity)
        return false;
    output[0] = '\0';
    void* workMem = MEMAllocFromDefaultHeapEx(SWKBD_WORK_SIZE, 0x1000);
    if (!workMem)
        return false;

    nn::swkbd::CreateArg ca = {};
    ca.workMemory = workMem;
    ca.regionType = nn::swkbd::RegionType::Europe;
    if (!nn::swkbd::Create(ca)) {
        MEMFreeToDefaultHeap(workMem);
        return false;
    }

    nn::swkbd::AppearArg aa = {};
    if (!nn::swkbd::AppearInputForm(aa)) {
        nn::swkbd::Destroy();
        MEMFreeToDefaultHeap(workMem);
        return false;
    }

    bool accepted = false;
    bool done = false;
    while (!done) {
        VPADStatus vp;
        VPADReadError ve;
        VPADRead(VPAD_CHAN_0, &vp, 1, &ve);
        nn::swkbd::ControllerInfo ci = {};
        ci.vpad = &vp;
        nn::swkbd::Calc(ci);

        bool isFirst = false;
        if (nn::swkbd::IsDecideOkButton(&isFirst)) {
            accepted = convert_swkbd_text_to_utf8(nn::swkbd::GetInputFormString(), output, capacity);
            done = true;
        } else if (nn::swkbd::IsDecideCancelButton(&isFirst))
            done = true;

        if (!done) {
            nn::swkbd::DrawTV();
            nn::swkbd::DrawDRC();
            SDL_RenderPresent(s_renderer);
        }
        usleep(16000);
    }

    nn::swkbd::DisappearInputForm();
    nn::swkbd::Destroy();
    MEMFreeToDefaultHeap(workMem);
    return accepted;
}

static void open_url_keyboard()
{
    char result[MAX_URL] = {};
    if (collect_onscreen_text(result, sizeof(result)))
        navigate_address_input(result);
}

static void open_page_text_keyboard()
{
    char result[1024] = {};
    if (collect_onscreen_text(result, sizeof(result)))
        webkit_engine_input_text(result);
}
// ─── Network helpers ──────────────────────────────────────────────────────────

typedef struct { char* data; size_t size; } Buffer;

static size_t write_cb(void* c, size_t sz, size_t nm, void* up)
{
    if (!up || (!c && sz && nm) || (nm && sz > SIZE_MAX / nm))
        return 0;
    const size_t total = sz * nm;
    Buffer* b = (Buffer*)up;
    if (b->size == SIZE_MAX || total > SIZE_MAX - b->size - 1)
        return 0;
    char* p = (char*)realloc(b->data, b->size + total + 1);
    if (!p)
        return 0;
    b->data = p;
    if (total)
        memcpy(b->data + b->size, c, total);
    b->size += total;
    b->data[b->size] = '\0';
    return total;
}

static size_t file_write_cb(void* c, size_t sz, size_t nm, void* up)
{
    if (!up || (!c && sz && nm) || (nm && sz > SIZE_MAX / nm))
        return 0;

    const size_t requested = sz * nm;
    if (requested == 0)
        return 0;

    // libcurl expects a byte count, not fwrite()'s item count. Returning
    // items can make a short disk write look successful and corrupt updates.
    const size_t writtenItems = fwrite(c, sz, nm, (FILE*)up);
    if (writtenItems > SIZE_MAX / sz)
        return 0;
    return writtenItems * sz;
}

static int progress_cb(void*, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t)
{ if(dltotal>0) draw_splash("Downloading update...", (double)dlnow/dltotal*100.0); return 0; }

static void curl_common(CURL* curl)
{
    curl_easy_setopt(curl, CURLOPT_USERAGENT,      "wave-browser/1.0");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
}

static char* fetch_string(const char* url)
{
    CURL* curl = curl_easy_init(); if(!curl) return nullptr;
    Buffer buf = {(char*)malloc(1), 0};
    if (!buf.data) { curl_easy_cleanup(curl); return nullptr; }
    buf.data[0] = '\0';
    curl_easy_setopt(curl, CURLOPT_URL,           url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA,     &buf);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT,       15L);
    curl_common(curl);
    CURLcode res = curl_easy_perform(curl); curl_easy_cleanup(curl);
    if (res != CURLE_OK) { free(buf.data); return nullptr; }
    return buf.data;
}

static int fetch_file(const char* url, const char* path)
{
    if (!url || !path || !url[0] || !path[0])
        return 1;

    FILE* f = fopen(path, "wb");
    if (!f)
        return 1;

    CURL* curl = curl_easy_init();
    if (!curl) {
        fclose(f);
        remove(path);
        return 1;
    }

    curl_easy_setopt(curl, CURLOPT_URL,              url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,    file_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA,        f);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS,       0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_cb);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT,          180L);
    // HTTP 4xx/5xx responses must not be treated as a valid ZIP artifact.
    curl_easy_setopt(curl, CURLOPT_FAILONERROR,       1L);
    curl_common(curl);

    CURLcode res = curl_easy_perform(curl);
    const CURLcode closeResult = (fclose(f) == 0) ? CURLE_OK : CURLE_WRITE_ERROR;
    curl_easy_cleanup(curl);

    if (res != CURLE_OK || closeResult != CURLE_OK) {
        // Never leave a truncated download that a later update attempt could
        // mistake for a complete artifact.
        remove(path);
        return 1;
    }
    return 0;
}

// ─── Run-ID helpers ───────────────────────────────────────────────────────────

static long long read_stored_run_id()
{
    FILE* f = fopen(RUN_ID_PATH, "r");
    if (!f)
        return 0;

    long long id = 0;
    const bool parsed = fscanf(f, "%lld", &id) == 1 && id > 0;
    const bool closed = fclose(f) == 0;
    return parsed && closed ? id : 0;
}

static bool write_run_id(long long id)
{
    FILE* f = fopen(RUN_ID_PATH, "w");
    if (!f)
        return false;

    const bool wrote = fprintf(f, "%lld\n", id) > 0;
    const bool closed = fclose(f) == 0;
    if (!wrote || !closed) {
        remove(RUN_ID_PATH);
        return false;
    }
    return true;
}

// ─── File backup / restore ────────────────────────────────────────────────────
// out_len == SIZE_MAX signals a read/backup failure. A missing optional file
// is represented by nullptr and length zero; an existing empty file is valid.

static char* file_backup(const char* path, size_t* out_len)
{
    if (!out_len)
        return nullptr;
    *out_len = 0;

    FILE* f = fopen(path, "rb");
    if (!f) {
        // A missing session is optional; permission, device, and other I/O
        // errors are not. Do not proceed if an existing session could not be read.
        if (errno != ENOENT)
            *out_len = SIZE_MAX;
        return nullptr;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        *out_len = SIZE_MAX;
        return nullptr;
    }
    long end = ftell(f);
    if (end < 0 || (uint64_t)end >= (uint64_t)SIZE_MAX) {
        fclose(f);
        *out_len = SIZE_MAX;
        return nullptr;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        *out_len = SIZE_MAX;
        return nullptr;
    }

    size_t len = (size_t)end;
    char* buf = (char*)malloc(len + 1);
    if (!buf) {
        fclose(f);
        *out_len = SIZE_MAX;
        return nullptr;
    }

    const bool read_ok = fread(buf, 1, len, f) == len;
    const bool close_ok = fclose(f) == 0;
    if (!read_ok || !close_ok) {
        free(buf);
        *out_len = SIZE_MAX;
        return nullptr;
    }

    buf[len] = '\0';
    *out_len = len;
    return buf;
}

static bool file_restore(const char* path, const char* buf, size_t len)
{
    if (!path || (!buf && len != 0))
        return false;
    FILE* f = fopen(path, "wb");
    if (!f)
        return false;

    const bool wrote = len == 0 || fwrite(buf, 1, len, f) == len;
    const bool closed = fclose(f) == 0;
    if (!wrote || !closed) {
        remove(path);
        return false;
    }
    return true;
}

// ─── Install directory helpers ────────────────────────────────────────────────

static bool mkdir_p(const char* path)
{
    if (!path || !path[0])
        return false;

    char tmp[512];
    size_t len = strlen(path);
    if (len >= sizeof(tmp))
        return false;
    memcpy(tmp, path, len + 1);

    // Skip the Wii U mounted-SD prefix; it is not a directory to create.
    char* scan = tmp;
    if (strncmp(tmp, "fs:/vol/external01/", 19) == 0)
        scan = tmp + 19;
    else if (strncmp(tmp, "fs:/vol/external01", 18) == 0)
        scan = tmp + 18;
    else if (tmp[0] == '/')
        scan = tmp + 1;

    for (char* p = scan; ; ++p) {
        if (*p != '/' && *p != '\0')
            continue;
        char saved = *p;
        *p = '\0';
        if (tmp[0] && mkdir(tmp, 0777) != 0 && errno != EEXIST) {
            *p = saved;
            return false;
        }
        struct stat st;
        if (tmp[0] && (stat(tmp, &st) != 0 || !S_ISDIR(st.st_mode))) {
            *p = saved;
            return false;
        }
        *p = saved;
        if (saved == '\0')
            break;
    }
    return true;
}
// ─── ZIP extraction ───────────────────────────────────────────────────────────

static bool safe_zip_relative_path(const char* path)
{
    if (!path || !path[0] || path[0] == '/' || path[0] == '\\')
        return false;
    if (strchr(path, '\\'))        return false;

    const char* component = path;
    for (const char* p = path; ; ++p) {
        if (*p == '/' || *p == '\0') {
            const size_t length = (size_t)(p - component);
            if (length == 0 || (length == 1 && component[0] == '.') ||
                (length == 2 && component[0] == '.' && component[1] == '.'))
                return false;
            if (*p == '\0')
                break;
            component = p + 1;
        }
    }
    return true;
}

static int extract_zip_to_dir(const char* zip_path, const char* out_dir)
{
    if (!zip_path || !out_dir || !zip_path[0] || !out_dir[0])
        return 1;

    unzFile zf = unzOpen(zip_path);
    if (!zf)
        return 1;

    if (!mkdir_p(out_dir)) {
        unzClose(zf);
        return 1;
    }

    const size_t pfx_len = strlen(ZIP_FOLDER_PFX);
    int result = 0;
    int zipStatus = unzGoToFirstFile(zf);
    if (zipStatus == UNZ_OK) {
        do {
            char fname[256] = {0};
            unz_file_info fi;
            if (unzGetCurrentFileInfo(zf, &fi, fname, sizeof(fname)-1,
                                      nullptr, 0, nullptr, 0) != UNZ_OK ||
                fi.size_filename >= sizeof(fname)) {
                // Reject truncated names instead of validating or writing a
                // different path from the one actually stored in the archive.
                result = 1;
                break;
            }
            fname[sizeof(fname)-1] = '\0';
            size_t nlen = strlen(fname);
            if (nlen == 0) {
                result = 1;
                break;
            }

            const bool is_dir = fname[nlen-1] == '/';
            if (is_dir)
                fname[nlen-1] = '\0';

            // ZIP tools commonly include the top-level "WaveBrowser/"
            // directory as an explicit entry. It maps to the staging root,
            // so accept and skip that entry rather than treating it as unsafe.
            const bool is_root_folder = is_dir &&
                strlen(fname) == pfx_len - 1 &&
                strncmp(fname, ZIP_FOLDER_PFX, pfx_len - 1) == 0;
            // Do not use continue here: the ZIP cursor must advance through
            // the loop condition, otherwise an explicit root entry loops forever.
            if (!is_root_folder) {
            const char* rel = (strncmp(fname, ZIP_FOLDER_PFX, pfx_len) == 0)
                ? fname + pfx_len : fname;
            if (!safe_zip_relative_path(rel)) {
                fprintf(stderr, "Rejected unsafe update ZIP path: %s\n", fname);
                result = 1;
                break;
            }

            char out_path[512];
            int written = snprintf(out_path, sizeof(out_path), "%s/%s", out_dir, rel);
            if (written < 0 || (size_t)written >= sizeof(out_path)) {
                result = 1;
                break;
            }

            if (is_dir) {
                if (!mkdir_p(out_path)) {
                    result = 1;
                    break;
                }
            } else {
                char parent[512];
                memcpy(parent, out_path, (size_t)written + 1);
                char* slash = strrchr(parent, '/');
                if (!slash) {
                    result = 1;
                    break;
                }
                *slash = '\0';
                if (!mkdir_p(parent)) {
                    result = 1;
                    break;
                }

                if (unzOpenCurrentFile(zf) != UNZ_OK) {
                    result = 1;
                    break;
                }
                FILE* out = fopen(out_path, "wb");
                if (!out) {
                    unzCloseCurrentFile(zf);
                    result = 1;
                    break;
                }

                uint8_t buf[8192];
                int br = 0;
                bool ok = true;
                while ((br = unzReadCurrentFile(zf, buf, sizeof(buf))) > 0) {
                    if (fwrite(buf, 1, (size_t)br, out) != (size_t)br) {
                        ok = false;
                        break;
                    }
                }
                if (br < 0)
                    ok = false;
                if (fclose(out) != 0)
                    ok = false;
                // minizip reports CRC/data errors here; do not accept an entry
                // merely because some bytes were written successfully.
                if (unzCloseCurrentFile(zf) != UNZ_OK)
                    ok = false;
                if (!ok) {
                    remove(out_path);
                    result = 1;
                    break;
                }
            }
            } // !is_root_folder; always advance the ZIP cursor below.
        } while ((zipStatus = unzGoToNextFile(zf)) == UNZ_OK);

        if (zipStatus != UNZ_END_OF_LIST_OF_FILE)
            result = 1;
    } else if (zipStatus != UNZ_END_OF_LIST_OF_FILE) {
        result = 1;
    }

    if (unzClose(zf) != UNZ_OK)
        result = 1;
    return result;
}

// ─── Update splash ────────────────────────────────────────────────────────────

// Update flow adapted from the GPL-3.0 NUSspli updater architecture:
// download and unpack into a temporary location first, validate the package,
// and only then replace the installed app files. NUSspli is by V10lator and
// contributors; see https://github.com/V10lator/NUSspli and its GPL-3.0 license.
static void run_splash_and_update()
{
    draw_splash("Loading...", -1.0);
    curl_global_init(CURL_GLOBAL_ALL);
    draw_splash("Checking for updates...", -1.0);

    char* json = fetch_string(ACTIONS_API_URL);
    if (!json) {
        draw_splash("No network. Starting...", -1.0);
        usleep(16000*90);
        return;
    }

    long long latest_run_id = 0;
    const char* id_ptr = strstr(json, "\\"id\\":");
    if (id_ptr) {
        id_ptr += 5;
        while (*id_ptr == ' ') id_ptr++;
        latest_run_id = atoll(id_ptr);
    }
    free(json);

    if (latest_run_id <= 0) {
        draw_splash("Couldn't read run ID. Starting...", -1.0);
        usleep(16000*90);
        return;
    }
    if (latest_run_id == read_stored_run_id()) {
        draw_splash("You're up to date!", -1.0);
        usleep(16000*60);
        return;
    }

    char msg[80];
    snprintf(msg, sizeof(msg), "New build #%lld found. Downloading...", latest_run_id);
    draw_splash(msg, 0.0);
    usleep(800000);

    size_t session_len = 0;
    char* session_buf = file_backup(SESSION_PATH, &session_len);
    if (session_len == SIZE_MAX) {
        draw_splash("Could not preserve browser session. Update cancelled.", -1.0);
        usleep(16000*120);
        return;
    }
    remove(ZIP_TMP_PATH);
    remove(STAGE_WUHB);
    remove(STAGE_META);
    rmdir(UPDATE_STAGE_DIR);

    if (fetch_file(ARTIFACT_ZIP_URL, ZIP_TMP_PATH) != 0) {
        draw_splash("Download failed. Starting anyway...", -1.0);
        usleep(16000*120);
        free(session_buf);
        return;
    }

    bool success = false;
    for (int attempt = 1; attempt <= MAX_UPDATE_ATTEMPTS && !success; ++attempt) {
        if (attempt > 1) {
            char retry[72];
            snprintf(retry, sizeof(retry), "Retrying extraction... (%d/%d)",
                     attempt, MAX_UPDATE_ATTEMPTS);
            draw_splash(retry, 100.0);
            usleep(2000000);
            remove(STAGE_WUHB);
            remove(STAGE_META);
            rmdir(UPDATE_STAGE_DIR);
        }

        draw_splash("Preparing update...", 35.0);
        if (extract_zip_to_dir(ZIP_TMP_PATH, UPDATE_STAGE_DIR) != 0) {
            draw_splash("Update archive is invalid. Starting anyway...", -1.0);
            usleep(16000*60);
            continue;
        }

        // Reject incomplete artifacts before touching the working installation.
        struct stat staged_bundle;
        struct stat staged_meta;
        if (stat(STAGE_WUHB, &staged_bundle) != 0 ||
            stat(STAGE_META, &staged_meta) != 0 ||
            staged_bundle.st_size <= 0 || staged_meta.st_size <= 0) {
            draw_splash("Update package is incomplete. Starting anyway...", -1.0);
            usleep(16000*60);
            remove(STAGE_WUHB);
            remove(STAGE_META);
            rmdir(UPDATE_STAGE_DIR);
            continue;
        }

        draw_splash("Preparing to restart with the update...", 75.0);
        if (!mkdir_p(INSTALL_DIR)) {
            draw_splash("Could not prepare install directory. Starting current version...", -1.0);
            usleep(16000*120);
            remove(STAGE_WUHB);
            remove(STAGE_META);
            rmdir(UPDATE_STAGE_DIR);
            continue;
        }

        // A WUHB cannot safely replace itself while its bundle is mounted.
        // Use the same RPXLoader handoff as NUSspli: resolve the running bundle,
        // unmount it, replace the bundle, then launch the updated WUHB.
        RPXLoaderStatus loader_status = RPXLoader_InitLibrary();
        char running_relative[512] = {0};
        char running_bundle[512] = {0};
        if (loader_status != RPX_LOADER_RESULT_SUCCESS) {
            draw_splash("Update needs Aroma RPXLoader. Starting current version...", -1.0);
            usleep(16000*120);
            remove(STAGE_WUHB);
            remove(STAGE_META);
            rmdir(UPDATE_STAGE_DIR);
            continue;
        }
        if (RPXLoader_GetPathOfRunningExecutable(running_relative, sizeof(running_relative)) != RPX_LOADER_RESULT_SUCCESS ||
            running_relative[0] == '\0') {
            RPXLoader_DeInitLibrary();
            draw_splash("Could not resolve the running app path. Update cancelled.", -1.0);
            usleep(16000*120);
            remove(STAGE_WUHB);
            remove(STAGE_META);
            rmdir(UPDATE_STAGE_DIR);
            continue;
        }
        // RPXLoader returns the path relative to the SD volume (NUSspli uses
        // the same API and prefixes NUSDIR_SD before file operations). Accept
        // either "wiiu/apps/..." or "/wiiu/apps/..." from the loader.
        const char* relative_path = running_relative[0] == '/'
            ? running_relative + 1 : running_relative;
        int bundle_path_len = snprintf(running_bundle, sizeof(running_bundle),
                                       "fs:/vol/external01/%s", relative_path);
        if (bundle_path_len < 0 || (size_t)bundle_path_len >= sizeof(running_bundle)) {
            RPXLoader_DeInitLibrary();
            draw_splash("Running bundle path is too long. Update cancelled.", -1.0);
            usleep(16000*120);
            remove(STAGE_WUHB);
            remove(STAGE_META);
            rmdir(UPDATE_STAGE_DIR);
            continue;
        }

        // Keep backups beside the actual running WUHB, just as NUSspli does.
        // This prevents replacing a different path if launched from another folder.
        char old_bundle_backup[544] = {0};
        char running_meta[512] = {0};
        char old_meta_backup[544] = {0};
        int backup_len = snprintf(old_bundle_backup, sizeof(old_bundle_backup),
                                  "%s.old", running_bundle);
        const char* slash = strrchr(running_bundle, '/');
        int meta_len = slash
            ? snprintf(running_meta, sizeof(running_meta), "%.*s/meta.xml",
                       (int)(slash - running_bundle), running_bundle)
            : -1;
        int meta_backup_len = snprintf(old_meta_backup, sizeof(old_meta_backup),
                                       "%s.old", running_meta);
        if (backup_len < 0 || (size_t)backup_len >= sizeof(old_bundle_backup) ||
            meta_len < 0 || (size_t)meta_len >= sizeof(running_meta) ||
            meta_backup_len < 0 || (size_t)meta_backup_len >= sizeof(old_meta_backup)) {
            RPXLoader_DeInitLibrary();
            draw_splash("Install paths are too long. Update cancelled.", -1.0);
            usleep(16000*120);
            remove(STAGE_WUHB);
            remove(STAGE_META);
            rmdir(UPDATE_STAGE_DIR);
            continue;
        }

        remove(old_bundle_backup);
        remove(old_meta_backup);

        // Preserve metadata before unmounting, then replace the actual running
        // bundle path. The new WUHB is never copied over the mounted executable.
        struct stat old_meta_stat;
        bool had_meta = stat(running_meta, &old_meta_stat) == 0;
        bool meta_backed_up = !had_meta || rename(running_meta, old_meta_backup) == 0;
        if (!meta_backed_up ||
            RPXLoader_UnmountCurrentRunningBundle() != RPX_LOADER_RESULT_SUCCESS) {
            if (had_meta && meta_backed_up && rename(old_meta_backup, running_meta) != 0)
                draw_splash("Warning: metadata restore failed.", -1.0);
            RPXLoader_DeInitLibrary();
            draw_splash("Could not unmount Wave Browser. Update cancelled.", -1.0);
            usleep(16000*120);
            remove(STAGE_WUHB);
            remove(STAGE_META);
            rmdir(UPDATE_STAGE_DIR);
            continue;
        }

        bool bundle_backed_up = rename(running_bundle, old_bundle_backup) == 0;
        bool bundle_ok = bundle_backed_up && rename(STAGE_WUHB, running_bundle) == 0;
        bool meta_ok = bundle_ok && rename(STAGE_META, running_meta) == 0;
        if (!bundle_ok || !meta_ok) {
            if (bundle_ok) remove(running_bundle);
            if (meta_ok) remove(running_meta);
            const bool bundle_restored = !bundle_backed_up ||
                rename(old_bundle_backup, running_bundle) == 0;
            const bool meta_restored = !had_meta || !meta_backed_up ||
                rename(old_meta_backup, running_meta) == 0;
            RPXLoader_DeInitLibrary();
            draw_splash(bundle_restored && meta_restored
                ? "Install failed; previous files restored."
                : "Install failed; recovery needs attention.", -1.0);
            usleep(16000*120);
            remove(STAGE_WUHB);
            remove(STAGE_META);
            rmdir(UPDATE_STAGE_DIR);
            continue;
        }

        // The update marker is part of the transaction. If it cannot be saved,
        // roll back instead of reinstalling the same build on every launch.
        if (!write_run_id(latest_run_id)) {
            remove(running_bundle);
            remove(running_meta);
            const bool bundle_restored = rename(old_bundle_backup, running_bundle) == 0;
            const bool meta_restored = !had_meta ||
                rename(old_meta_backup, running_meta) == 0;
            RPXLoader_DeInitLibrary();
            draw_splash(bundle_restored && meta_restored
                ? "Could not save update state; previous version restored."
                : "Update state failed; recovery needs attention.", -1.0);
            usleep(16000*150);
            remove(STAGE_WUHB);
            remove(STAGE_META);
            rmdir(UPDATE_STAGE_DIR);
            continue;
        }

        const bool session_restored = session_buf
            ? file_restore(SESSION_PATH, session_buf, session_len)
            : (session_len == 0);
        remove(old_bundle_backup);
        remove(old_meta_backup);
        remove(ZIP_TMP_PATH);
        remove(STAGE_WUHB);
        remove(STAGE_META);
        rmdir(UPDATE_STAGE_DIR);
        free(session_buf);
        session_buf = nullptr;

        draw_splash(session_restored
            ? "Update installed! Restarting Wave Browser..."
            : "Update installed; session could not be restored. Restarting...", 100.0);
        usleep(16000*90);
        // RPXLoader performs the in-place title handoff; no Home Menu detour.
        RPXLoaderStatus launch_status = RPXLoader_LaunchHomebrew(relative_path);
        if (launch_status != RPX_LOADER_RESULT_SUCCESS) {
            draw_splash("Update installed. Please reopen Wave Browser.", -1.0);
            RPXLoader_DeInitLibrary();
            usleep(16000*180);
        }
        return;
    }

    remove(ZIP_TMP_PATH);
    remove(STAGE_WUHB);
    remove(STAGE_META);
    rmdir(UPDATE_STAGE_DIR);
    free(session_buf);

    if (!success) {
        draw_splash("Update failed. Starting anyway...", -1.0);
        usleep(16000*180);
        return;
    }

    draw_splash("Update failed. Starting current version...", -1.0);
    usleep(16000*120);
}

static bool touch_hit(int tx,int ty,int x,int y,int w,int h)
{ return tx>=x&&tx<x+w&&ty>=y&&ty<y+h; }

// ─── Focus helpers ────────────────────────────────────────────────────────────

static void focus_clamp()
{
    if (s_focus_row==0) {
        if (s_focus_col<0) s_focus_col=0;
        if (s_focus_col>5) s_focus_col=5;
    } else {
        if (s_focus_col<0) s_focus_col=0;
        if (s_focus_col>s_tab_count) s_focus_col=s_tab_count;
    }
}

static void focus_activate()
{
    if (s_focus_row==0) {
        switch(s_focus_col) {
            case 0: webkit_engine_go_back(); break;
            case 1: webkit_engine_go_forward(); break;
            case 2: webkit_engine_reload(); break;
            case 3: open_url_keyboard(); break;
            case 4: s_in_settings = true; settings_open(); break;
            case 5: set_page_accessibility_mode(!s_page_accessibility_mode); break;
        }
    } else {
        if (s_focus_col < s_tab_count) {
            select_tab(s_focus_col);
        } else if (s_tab_count < MAX_TABS) {
            create_new_tab();
            s_focus_col  = s_active_tab;
        }
    }
}

static const char* accessibility_navigation_type_name()
{
    static const char* names[] = {
        "All content", "Headings", "Links", "Landmarks",
        "Form controls", "Images", "Text", "Tables"
    };
    if (s_accessibility_navigation_type < 0 ||
        s_accessibility_navigation_type >= WEBKIT_ACCESSIBILITY_NAVIGATION_COUNT)
        s_accessibility_navigation_type = WEBKIT_ACCESSIBILITY_NAVIGATION_ALL;
    return names[s_accessibility_navigation_type];
}

static void change_accessibility_navigation_type(int direction)
{
    const int count = WEBKIT_ACCESSIBILITY_NAVIGATION_COUNT;
    s_accessibility_navigation_type =
        (s_accessibility_navigation_type + direction + count) % count;
    webkit_engine_accessibility_move_to_type(
        1, static_cast<WebKitAccessibilityNavigationType>(s_accessibility_navigation_type));
}

static void set_page_accessibility_mode(bool enabled)
{
    if (s_page_accessibility_mode == enabled)
        return;
    s_page_accessibility_mode = enabled;
    webkit_engine_accessibility_set_enabled(enabled);
    if (enabled)
        webkit_engine_accessibility_move_to_type(
            1, static_cast<WebKitAccessibilityNavigationType>(s_accessibility_navigation_type));
}

static void handle_page_accessibility_input(uint32_t buttons)
{
    if (webkit_engine_popup_is_open()) {
        if (buttons & VPAD_BUTTON_UP) webkit_engine_popup_move(-1);
        if (buttons & VPAD_BUTTON_DOWN) webkit_engine_popup_move(1);
        if (buttons & VPAD_BUTTON_A) webkit_engine_popup_accept();
        if (buttons & VPAD_BUTTON_B) webkit_engine_popup_cancel();
        return;
    }

    if (buttons & VPAD_BUTTON_B) {
        set_page_accessibility_mode(false);
        return;
    }
    if (buttons & VPAD_BUTTON_L)
        change_accessibility_navigation_type(-1);
    if (buttons & VPAD_BUTTON_R)
        change_accessibility_navigation_type(1);
    if (buttons & VPAD_BUTTON_UP)
        webkit_engine_accessibility_move_to_type(
            -1, static_cast<WebKitAccessibilityNavigationType>(s_accessibility_navigation_type));
    if (buttons & VPAD_BUTTON_DOWN)
        webkit_engine_accessibility_move_to_type(
            1, static_cast<WebKitAccessibilityNavigationType>(s_accessibility_navigation_type));
    if (buttons & VPAD_BUTTON_LEFT)
        webkit_engine_accessibility_move_to_type(-1, WEBKIT_ACCESSIBILITY_NAVIGATION_HEADINGS);
    if (buttons & VPAD_BUTTON_RIGHT)
        webkit_engine_accessibility_move_to_type(1, WEBKIT_ACCESSIBILITY_NAVIGATION_HEADINGS);
    if (buttons & VPAD_BUTTON_A) {
        if (webkit_engine_accessibility_is_text_control())
            open_page_text_keyboard();
        else
            webkit_engine_accessibility_activate();
    }
}


// ─── Wii Remote input ─────────────────────────────────────────────────────────

static void handle_wii_remote_input(KPADStatus* kp)
{
    if (!kp) return;
    uint32_t btn = kp->trigger;

    if (webkit_engine_popup_is_open()) {
        if (btn & WPAD_BUTTON_UP) webkit_engine_popup_move(-1);
        if (btn & WPAD_BUTTON_DOWN) webkit_engine_popup_move(1);
        if (btn & WPAD_BUTTON_A) webkit_engine_popup_accept();
        if (btn & WPAD_BUTTON_B) webkit_engine_popup_cancel();
        return;
    }

    if (s_page_accessibility_mode) {
        uint32_t accessibilityButtons = 0;
        if (btn & WPAD_BUTTON_UP) accessibilityButtons |= VPAD_BUTTON_UP;
        if (btn & WPAD_BUTTON_DOWN) accessibilityButtons |= VPAD_BUTTON_DOWN;
        if (btn & WPAD_BUTTON_LEFT) accessibilityButtons |= VPAD_BUTTON_LEFT;
        if (btn & WPAD_BUTTON_RIGHT) accessibilityButtons |= VPAD_BUTTON_RIGHT;
        if (btn & WPAD_BUTTON_MINUS) accessibilityButtons |= VPAD_BUTTON_L;
        if (btn & WPAD_BUTTON_PLUS) accessibilityButtons |= VPAD_BUTTON_R;
        if (btn & WPAD_BUTTON_A) accessibilityButtons |= VPAD_BUTTON_A;
        if (btn & WPAD_BUTTON_B) accessibilityButtons |= VPAD_BUTTON_B;
        handle_page_accessibility_input(accessibilityButtons);
        return;
    }

    if (btn & WPAD_BUTTON_UP) {
        if (s_focus_row == 1) { s_focus_row = 0; s_focus_col = 3; }
    }
    if (btn & WPAD_BUTTON_DOWN) {
        if (s_focus_row == 0) { s_focus_row = 1; s_focus_col = s_active_tab; }
    }
    if (btn & WPAD_BUTTON_LEFT) {
        s_focus_col--;
        focus_clamp();
        if (s_focus_row == 1 && s_focus_col < s_tab_count)
            select_tab(s_focus_col);
    }
    if (btn & WPAD_BUTTON_RIGHT) {
        s_focus_col++;
        focus_clamp();
        if (s_focus_row == 1 && s_focus_col < s_tab_count)
            select_tab(s_focus_col);
    }

    if (btn & WPAD_BUTTON_A)
        focus_activate();

    if (btn & WPAD_BUTTON_B) {
        if (s_show_tab_switcher) { s_show_tab_switcher = false; }
        else if (s_in_settings)  { s_in_settings = false; }
    }

    if ((btn & WPAD_BUTTON_PLUS) && s_tab_count < MAX_TABS) {
        create_new_tab();
        s_focus_row = 1;
        s_focus_col = s_active_tab;
    }

    if (btn & WPAD_BUTTON_MINUS) {
        if (g_settings.improved_multitasking) {
            s_show_tab_switcher = true;
        } else if (s_tab_count > 1) {
            int ci = (s_focus_row == 1 && s_focus_col < s_tab_count)
                     ? s_focus_col : s_active_tab;
            close_tab_at(ci);
        }
    }

    if (btn & WPAD_BUTTON_1) {
        // Wii Remote has no GamePad R button; use 1 as its page-accessibility shortcut.
        set_page_accessibility_mode(!s_page_accessibility_mode);
        return;
    }

    if (btn & WPAD_BUTTON_2) {
        s_focus_row = 0;
        s_focus_col = 3;
        open_url_keyboard();
    }

    if (kp->extensionType == WPAD_EXT_NUNCHUK ||
        kp->extensionType == WPAD_EXT_MPLUS_NUNCHUK)
    {
        float nx = kp->nunchuk.stick.x;
        float ny = kp->nunchuk.stick.y;
        bool any = (nx < -STICK_DEAD || nx > STICK_DEAD ||
                    ny > STICK_DEAD  || ny < -STICK_DEAD);
        if (any) {
            s_wii_stick_held++;
            bool fire = (s_wii_stick_held == 1 || s_wii_stick_held >= STICK_REPEAT);
            if (s_wii_stick_held >= STICK_REPEAT) s_wii_stick_held = STICK_REPEAT;
            if (fire) {
                if (ny > STICK_DEAD && s_focus_row == 1) {
                    s_focus_row = 0; s_focus_col = 3;
                }
                if (ny < -STICK_DEAD && s_focus_row == 0) {
                    s_focus_row = 1; s_focus_col = s_active_tab;
                }
                if (nx < -STICK_DEAD) {
                    s_focus_col--;
                    focus_clamp();
                    if (s_focus_row == 1 && s_focus_col < s_tab_count)
                        select_tab(s_focus_col);
                }
                if (nx > STICK_DEAD) {
                    s_focus_col++;
                    focus_clamp();
                    if (s_focus_row == 1 && s_focus_col < s_tab_count)
                        select_tab(s_focus_col);
                }
            }
        } else {
            s_wii_stick_held = 0;
        }

        uint32_t nbtn = kp->nunchuk.trigger;
        if ((nbtn & WPAD_NUNCHUK_BUTTON_C) && s_tab_count < MAX_TABS) {
            create_new_tab();
            s_focus_row = 1;
            s_focus_col = s_active_tab;
        }

        if ((nbtn & WPAD_NUNCHUK_BUTTON_Z) && g_settings.improved_multitasking)
            s_show_tab_switcher = true;
    }
}

// ─── Main input handler ───────────────────────────────────────────────────────

static void handle_input(VPADStatus* vpad)
{
    uint32_t btn = vpad->trigger;

    if (webkit_engine_popup_is_open()) {
        if (btn & VPAD_BUTTON_UP) webkit_engine_popup_move(-1);
        if (btn & VPAD_BUTTON_DOWN) webkit_engine_popup_move(1);
        if (btn & VPAD_BUTTON_A) webkit_engine_popup_accept();
        if (btn & VPAD_BUTTON_B) webkit_engine_popup_cancel();
        return;
    }

    // Complete page clicks on touch-up. Coordinates are transformed back from
    // the displayed content rectangle to the WebKit viewport dimensions.
    if (s_tp_touching && s_tp_page_touch) {
        const int pageX = s_tp_cur_x;
        int pageY = (s_tp_cur_y - CONTENT_Y) * TV_H / CONTENT_H;
        if (pageY < 0) pageY = 0;
        if (pageY >= TV_H) pageY = TV_H - 1;
        webkit_engine_touch_move(pageX, pageY);
    }

    if (s_tp_released && s_tp_page_touch) {
        const int pageX = s_tp_cur_x;
        int pageY = (s_tp_cur_y - CONTENT_Y) * TV_H / CONTENT_H;
        if (pageY < 0) pageY = 0;
        if (pageY >= TV_H) pageY = TV_H - 1;
        webkit_engine_touch_up(pageX, pageY);
        s_tp_page_touch = false;
    }

    // Keep the on-screen accessibility control available even while browse mode
    // owns the directional buttons for page navigation.
    if (s_tp_pressed && touch_hit(s_tp_x, s_tp_y,
            ACCESSIBILITY_BTN_X, ACCESSIBILITY_BTN_Y,
            ACCESSIBILITY_BTN_SIZE, ACCESSIBILITY_BTN_SIZE)) {
        set_page_accessibility_mode(!s_page_accessibility_mode);
        return;
    }

    if ((btn & VPAD_BUTTON_R) && !s_page_accessibility_mode) {
        set_page_accessibility_mode(true);
        return;
    }
    if (s_page_accessibility_mode) {
        handle_page_accessibility_input(btn);
        return;
    }

    if (btn&VPAD_BUTTON_UP)    { if(s_focus_row==1){s_focus_row=0;s_focus_col=3;} }
    if (btn&VPAD_BUTTON_DOWN)  { if(s_focus_row==0){s_focus_row=1;s_focus_col=s_active_tab;} }
    if (btn&VPAD_BUTTON_LEFT)  { s_focus_col--; focus_clamp(); if(s_focus_row==1&&s_focus_col<s_tab_count) select_tab(s_focus_col); }
    if (btn&VPAD_BUTTON_RIGHT) { s_focus_col++; focus_clamp(); if(s_focus_row==1&&s_focus_col<s_tab_count) select_tab(s_focus_col); }

    float sx=vpad->leftStick.x, sy=vpad->leftStick.y;
    bool any=(sx<-STICK_DEAD||sx>STICK_DEAD||sy>STICK_DEAD||sy<-STICK_DEAD);
    if (any) {
        s_stick_held++;
        bool fire = (s_stick_held==1||s_stick_held>=STICK_REPEAT);
        if (s_stick_held>=STICK_REPEAT) s_stick_held=STICK_REPEAT;
        if (fire) {
            if (sy> STICK_DEAD&&s_focus_row==1){s_focus_row=0;s_focus_col=3;}
            if (sy<-STICK_DEAD&&s_focus_row==0){s_focus_row=1;s_focus_col=s_active_tab;}
            if (sx<-STICK_DEAD){s_focus_col--;focus_clamp();if(s_focus_row==1&&s_focus_col<s_tab_count)select_tab(s_focus_col);}
            if (sx> STICK_DEAD){s_focus_col++;focus_clamp();if(s_focus_row==1&&s_focus_col<s_tab_count)select_tab(s_focus_col);}
        }
    } else s_stick_held=0;

    if ((btn&VPAD_BUTTON_ZL)&&s_active_tab>0)              { select_tab(s_active_tab-1);s_focus_row=1;s_focus_col=s_active_tab; }
    if ((btn&VPAD_BUTTON_ZR)&&s_active_tab<s_tab_count-1)  { select_tab(s_active_tab+1);s_focus_row=1;s_focus_col=s_active_tab; }
    if (btn&VPAD_BUTTON_A) focus_activate();

    if ((btn&VPAD_BUTTON_X)&&s_tab_count<MAX_TABS) {
        create_new_tab(); s_focus_row=1; s_focus_col=s_active_tab;
    }
    if ((btn&VPAD_BUTTON_Y)&&s_tab_count>1) {
        int ci=(s_focus_row==1&&s_focus_col<s_tab_count)?s_focus_col:s_active_tab;
        close_tab_at(ci);
    }
    if ((btn&VPAD_BUTTON_MINUS)&&g_settings.improved_multitasking) s_show_tab_switcher=true;

    // Touch — fires on finger-DOWN (s_tp_pressed) for instant response
    if (s_tp_pressed) {
        int tx=s_tp_x, ty=s_tp_y;

        if (touch_hit(tx,ty,GEAR_BTN_X,GEAR_BTN_Y,GEAR_BTN_SIZE,GEAR_BTN_SIZE)) {
            s_in_settings=true; settings_open(); return;
        }
        if (touch_hit(tx,ty,ADDR_BAR_X,ADDR_BAR_Y,ADDR_BAR_W,ADDR_BAR_H)) {
            s_focus_row=0; s_focus_col=3; open_url_keyboard(); return;
        }
        if (touch_hit(tx,ty,BTN_BACK_X,  6,BTN_SIZE,BTN_SIZE)) {
            s_focus_row=0; s_focus_col=0; return;
        }
        if (touch_hit(tx,ty,BTN_FWD_X,   6,BTN_SIZE,BTN_SIZE)) {
            s_focus_row=0; s_focus_col=1; return;
        }
        if (touch_hit(tx,ty,BTN_RELOAD_X, 6,BTN_SIZE,BTN_SIZE)) {
            s_focus_row=0; s_focus_col=2; return;
        }

        for (int i=0;i<s_tab_count;i++) {
            if (s_tab_count>1 &&
                touch_hit(tx,ty, i*TAB_W+TAB_W-20, TOOLBAR_H, 20, TAB_H)) {
                close_tab_at(i);
                return;
            }            if (touch_hit(tx,ty, i*TAB_W, TOOLBAR_H, TAB_W-20, TAB_H)) {
                select_tab(i); s_focus_row=1; s_focus_col=i; return;
            }
        }

        if (s_tab_count<MAX_TABS &&
            touch_hit(tx,ty, s_tab_count*TAB_W, TOOLBAR_H, 40, TAB_BAR_H)) {
            create_new_tab(); s_focus_row=1; s_focus_col=s_active_tab;
            return;
        }

        // Only touches inside the page viewport are sent to WebKit. Toolbar and
        // tab-strip taps above remain exclusively owned by browser chrome.
        if (ty >= CONTENT_Y && ty < TV_H) {
            int pageY = (ty - CONTENT_Y) * TV_H / CONTENT_H;
            if (pageY < 0) pageY = 0;
            if (pageY >= TV_H) pageY = TV_H - 1;
            webkit_engine_touch_down(tx, pageY);
            s_tp_page_touch = true;
        }
    }
}

// ─── Entry point ──────────────────────────────────────────────────────────────

int main(int, char**)
{
    // Keep WebKit site state on the browser's installed storage volume.
    // These paths are read before the first page is created.
    setenv("CURL_COOKIE_JAR_PATH", INSTALL_DIR "/cookie.jar.db", 1);
    setenv("WKC_INDEXEDDB_PATH", INSTALL_DIR "/IndexedDB", 1);
    setenv("WKC_LOCAL_STORAGE_PATH", INSTALL_DIR "/LocalStorage", 1);

    ProcUIInitEx(SaveCallback, nullptr);
    AXInit();
    SDL_Init(SDL_INIT_VIDEO);
    TTF_Init();

    s_window   = SDL_CreateWindow("Wave Browser",
                     SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, TV_W, TV_H, 0);
    s_renderer = SDL_CreateRenderer(s_window, -1,
                     SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);

    s_font_sm = TTF_OpenFontRW(SDL_RWFromConstMem(font_data, font_data_len), 0, 13);
    s_font_md = TTF_OpenFontRW(SDL_RWFromConstMem(font_data, font_data_len), 0, 15);
    s_font_lg = TTF_OpenFontRW(SDL_RWFromConstMem(font_data, font_data_len), 0, 28);
    s_font_xl = TTF_OpenFontRW(SDL_RWFromConstMem(font_data, font_data_len), 0, 48);

    VPADInit();
    WPADEnableURCC(true);
    WPADEnableWiiRemote(true);
    KPADInit();

    // Init WebKit engine and give it the SDL renderer for blitting
    webkit_engine_init(TV_W, TV_H);
    webkit_engine_accessibility_set_enabled(false);
    webkit_engine_set_title_callback(on_webkit_page_title_changed);
    webkit_engine_set_renderer(s_renderer);

    // Init gamepad-to-keyboard mapper for browser games
    gamepad_keyboard_init();

    memset(s_tabs, 0, sizeof(s_tabs));
    strncpy(s_tabs[0].title, "New Tab", sizeof(s_tabs[0].title) - 1);
    s_tab_count = 1;
    s_active_tab = 0;

    settings_load();
    if (g_settings.improved_multitasking) {
        load_session();
        if (s_tab_count == 0) {
            s_tab_count = 1;
            s_active_tab = 0;
            strncpy(s_tabs[0].title, "New Tab", sizeof(s_tabs[0].title) - 1);
        }
    }
    // Restore each saved tab into its own independent WKCWebView.
    for (int i = 1; i < s_tab_count; ++i) {
        if (!webkit_engine_create_tab(i)) {
            fprintf(stderr, "Wave Browser: could not restore WebKit tab %d; keeping earlier tabs\n", i + 1);
            s_tab_count = i;
            break;
        }
    }
    if (s_active_tab >= s_tab_count)
        s_active_tab = s_tab_count - 1;
    for (int i = 0; i < s_tab_count; ++i) {
        webkit_engine_select_tab(i);
        if (s_tabs[i].url[0])
            webkit_engine_navigate(s_tabs[i].url);
        else
            webkit_engine_navigate(search_engine_home());
    }
    webkit_engine_select_tab(s_active_tab);
    s_active_tab_is_new_tab = !s_tabs[s_active_tab].url[0] &&
        (!s_tabs[s_active_tab].title[0] || strcmp(s_tabs[s_active_tab].title, "New Tab") == 0);

    run_splash_and_update();

    while (s_running) {
        ProcUIStatus status = ProcUIProcessMessages(TRUE);

        if (status == PROCUI_STATUS_EXITING) {
            s_running = false;

        } else if (status == PROCUI_STATUS_RELEASE_FOREGROUND) {
            if (g_settings.improved_multitasking) save_session();
            ProcUIDrawDoneRelease();

        } else if (status == PROCUI_STATUS_IN_FOREGROUND) {
            VPADStatus vpad; VPADReadError error;
            VPADRead(VPAD_CHAN_0, &vpad, 1, &error);

            {
                s_pro_controller_connected = false;
                KPADStatus kpad;
                for (int ch = 0; ch < 4; ch++) {
                    int32_t nread = KPADRead((WPADChan)ch, &kpad, 1);
                    if (nread <= 0) continue;

                    // ── Wii Remote buttons ───────────────────────────────────
                    if (kpad.trigger & WPAD_BUTTON_UP)    vpad.trigger |= VPAD_BUTTON_UP;
                    if (kpad.trigger & WPAD_BUTTON_DOWN)  vpad.trigger |= VPAD_BUTTON_DOWN;
                    if (kpad.trigger & WPAD_BUTTON_LEFT)  vpad.trigger |= VPAD_BUTTON_LEFT;
                    if (kpad.trigger & WPAD_BUTTON_RIGHT) vpad.trigger |= VPAD_BUTTON_RIGHT;
                    if (kpad.trigger & WPAD_BUTTON_A) vpad.trigger |= VPAD_BUTTON_A;
                    if (kpad.trigger & WPAD_BUTTON_B) vpad.trigger |= VPAD_BUTTON_B;

                    // ── Nunchuk stick ────────────────────────────────────────
                    if (kpad.extensionType == WPAD_EXT_NUNCHUK ||
                        kpad.extensionType == WPAD_EXT_MPLUS_NUNCHUK)
                    {
                        float nx = kpad.nunchuk.stick.x;
                        float ny = kpad.nunchuk.stick.y;
                        if (fabsf(nx) > fabsf(vpad.leftStick.x)) vpad.leftStick.x = nx;
                        if (fabsf(ny) > fabsf(vpad.leftStick.y)) vpad.leftStick.y = ny;
                    }

                    // ── WiiU Pro Controller (extensionType == 31) ────────────
                    // Button data lives in kpad.classic (KPADClassicStatus).
                    // Sticks: kpad.classic.leftStick / rightStick (range -1..1).
                    if (kpad.extensionType == WPAD_EXT_PRO_CONTROLLER)
                    {
                        s_pro_controller_connected = true;
                        uint32_t c = kpad.classic.trigger;
                        // Face buttons → GamePad face buttons
                        if (c & WPAD_CLASSIC_BUTTON_A)     vpad.trigger |= VPAD_BUTTON_A;
                        if (c & WPAD_CLASSIC_BUTTON_B)     vpad.trigger |= VPAD_BUTTON_B;
                        if (c & WPAD_CLASSIC_BUTTON_X)     vpad.trigger |= VPAD_BUTTON_X;
                        if (c & WPAD_CLASSIC_BUTTON_Y)     vpad.trigger |= VPAD_BUTTON_Y;
                        // D-pad
                        if (c & WPAD_CLASSIC_BUTTON_UP)    vpad.trigger |= VPAD_BUTTON_UP;
                        if (c & WPAD_CLASSIC_BUTTON_DOWN)  vpad.trigger |= VPAD_BUTTON_DOWN;
                        if (c & WPAD_CLASSIC_BUTTON_LEFT)  vpad.trigger |= VPAD_BUTTON_LEFT;
                        if (c & WPAD_CLASSIC_BUTTON_RIGHT) vpad.trigger |= VPAD_BUTTON_RIGHT;
                        // Triggers / shoulders
                        if (c & WPAD_CLASSIC_BUTTON_ZL)    vpad.trigger |= VPAD_BUTTON_ZL;
                        if (c & WPAD_CLASSIC_BUTTON_ZR)    vpad.trigger |= VPAD_BUTTON_ZR;
                        if (c & WPAD_CLASSIC_BUTTON_L)     vpad.trigger |= VPAD_BUTTON_L;
                        if (c & WPAD_CLASSIC_BUTTON_R)     vpad.trigger |= VPAD_BUTTON_R;
                        // Menu buttons
                        if (c & WPAD_CLASSIC_BUTTON_PLUS)  vpad.trigger |= VPAD_BUTTON_PLUS;
                        if (c & WPAD_CLASSIC_BUTTON_MINUS) vpad.trigger |= VPAD_BUTTON_MINUS;
                        // Left stick → GamePad left stick (navigation, scrolling)
                        float lx = kpad.classic.leftStick.x;
                        float ly = kpad.classic.leftStick.y;
                        if (fabsf(lx) > fabsf(vpad.leftStick.x))  vpad.leftStick.x = lx;
                        if (fabsf(ly) > fabsf(vpad.leftStick.y))  vpad.leftStick.y = ly;
                        // Right stick → GamePad right stick
                        float rx = kpad.classic.rightStick.x;
                        float ry = kpad.classic.rightStick.y;
                        if (fabsf(rx) > fabsf(vpad.rightStick.x)) vpad.rightStick.x = rx;
                        if (fabsf(ry) > fabsf(vpad.rightStick.y)) vpad.rightStick.y = ry;
                        // Pro Controller has no Wii Remote-specific buttons —
                        // all inputs already merged into vpad above, skip wii handler.
                        continue;
                    }

                    if (!s_in_settings && !s_show_tab_switcher)
                        handle_wii_remote_input(&kpad);
                }
            }
            poll_touch(&vpad);

            // The Pro Controller's right stick acts as the Wii U hand pointer.
            // A presses the page/UI at the pointer location; it does not move
            // the keyboard-navigation focus while pointer mode is active.
            s_pro_pointer_visible = s_pro_controller_connected;
            s_pro_pointer_click = false;
            if (s_pro_controller_connected) {
                const float rx = vpad.rightStick.x;
                const float ry = vpad.rightStick.y;
                const float dead = 0.16f;
                if (fabsf(rx) > dead) s_pro_pointer_x += rx * 13.0f;
                if (fabsf(ry) > dead) s_pro_pointer_y -= ry * 13.0f;
                if (s_pro_pointer_x < 0) s_pro_pointer_x = 0;
                if (s_pro_pointer_y < 0) s_pro_pointer_y = 0;
                if (s_pro_pointer_x > TV_W - 25) s_pro_pointer_x = TV_W - 25;
                if (s_pro_pointer_y > TV_H - 37) s_pro_pointer_y = TV_H - 37;
                if (vpad.trigger & VPAD_BUTTON_A) {
                    s_pro_pointer_click = true;
                    s_tp_pressed = true;
                    s_tp_x = (int)s_pro_pointer_x;
                    s_tp_y = (int)s_pro_pointer_y;
                    vpad.trigger &= ~VPAD_BUTTON_A;
                }
            }
            webkit_engine_mouse_move((int)s_pro_pointer_x, (int)s_pro_pointer_y);

            // WebKit engine tick (timers, layout, JS)
            webkit_engine_tick();

            // Gamepad → keyboard mapping for browser games
            // ZL/ZR hold state from vpad.hold (not trigger — we need sustained press)
            gamepad_keyboard_update(
                vpad.leftStick.x,  vpad.leftStick.y,
                vpad.rightStick.x, vpad.rightStick.y,
                (vpad.hold & VPAD_BUTTON_ZL) != 0,
                (vpad.hold & VPAD_BUTTON_ZR) != 0,
                SDL_GetTicks());

            if (s_in_settings) {
                if (!settings_handle_input(&vpad, s_tp_pressed, s_tp_x, s_tp_y)) s_in_settings = false;
                else settings_draw(s_renderer, s_font_sm, s_font_md, s_font_lg);

            } else if (s_show_tab_switcher) {
                handle_switcher_input(&vpad);
                draw_tab_switcher();

            } else {
                handle_input(&vpad);
                if (s_pro_pointer_click && s_tp_page_touch) {
                    int pageY = ((int)s_pro_pointer_y - CONTENT_Y) * TV_H / CONTENT_H;
                    if (pageY < 0) pageY = 0;
                    if (pageY >= TV_H) pageY = TV_H - 1;
                    webkit_engine_touch_up((int)s_pro_pointer_x, pageY);
                    s_tp_page_touch = false;
                }
                draw_browser_ui();
            }
        }
    }

    if (g_settings.improved_multitasking) save_session();
    webkit_engine_shutdown();
    curl_global_cleanup();

    TTF_CloseFont(s_font_sm); TTF_CloseFont(s_font_md);
    TTF_CloseFont(s_font_lg); TTF_CloseFont(s_font_xl);
    TTF_Quit();
    SDL_DestroyRenderer(s_renderer);
    SDL_DestroyWindow(s_window);
    SDL_Quit();
    AXQuit();
    KPADShutdown();
    ProcUIShutdown();
    return 0;
}