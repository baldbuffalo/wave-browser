#include <proc_ui/procui.h>
#include <padscore/wpad.h>
#include <padscore/kpad.h>
#include <coreinit/foreground.h>
#include <coreinit/memdefaultheap.h>
#include <sysapp/launch.h>
#include <vpad/input.h>
#include <nn/swkbd.h>
#include <curl/curl.h>
#include <sndcore2/core.h>
#include <mbedtls/sha256.h>

#include "font_data.h"
#include "settings.h"
#include "ui_common.h"
#include "ui_focus.h"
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
#define SESSION_PATH    "fs:/vol/external01/wiiu/apps/WaveBrowser/wave-browser-session.cfg"
#define RELEASE_SHA_PATH "fs:/vol/external01/wiiu/apps/WaveBrowser/wave-browser-release-sha256.txt"
#define ZIP_TMP_PATH    "fs:/vol/external01/wave-browser-update.zip"
#define ZIP_FOLDER_PFX  "WaveBrowser/"

#define MAX_UPDATE_ATTEMPTS 3

#define RELEASE_API_URL \
    "https://api.github.com/repos/baldbuffalo/wave-browser/releases/tags/latest"

#define RELEASE_ZIP_URL \
    "https://github.com/baldbuffalo/wave-browser/releases/download/latest/WaveBrowser.zip"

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

// ─── UI state ─────────────────────────────────────────────────────────────────

static bool s_in_settings       = false;
static bool s_show_tab_switcher = false;
static bool s_page_accessibility_mode = false;

// ─── Data-driven UI focus ─────────────────────────────────────────────────────

enum BrowserFocusId {
    BROWSER_FOCUS_BACK = 1,
    BROWSER_FOCUS_FORWARD,
    BROWSER_FOCUS_RELOAD,
    BROWSER_FOCUS_ADDRESS,
    BROWSER_FOCUS_SETTINGS,
    BROWSER_FOCUS_TAB_BASE = 1000,
    BROWSER_FOCUS_SWITCHER_BASE = 5000
};

static int s_stick_held = 0;
static int s_switcher_stick_held = 0;

static void open_url_keyboard();
static void open_page_text_keyboard();
static void set_page_accessibility_mode(bool enabled);
static void handle_page_accessibility_input(uint32_t buttons);
static void select_tab(int index);
static void sync_active_tab_url();
static void close_tab_at(int index);
static void add_new_tab();
static void focus_open_address(void*);
static void focus_go_back(void*);
static void focus_go_forward(void*);
static void focus_reload_page(void*);
static void focus_open_settings(void*);
static void focus_select_tab(void*);
static void focus_close_tab(void*);
static void focus_switcher_focus_tab(void*);
static void focus_switcher_select_tab(void*);
static void focus_add_tab(void*);

// ─── Touch state ──────────────────────────────────────────────────────────────

// Touch state – updated every frame by poll_touch()
static bool s_tp_touching = false;  // finger is currently down
static bool s_tp_pressed  = false;  // finger JUST went down this frame (use for UI hits)
static bool s_tp_released = false;  // finger JUST lifted this frame
static int  s_tp_x = 0, s_tp_y = 0;          // position when pressed (TV coords)
static int  s_tp_cur_x = 0, s_tp_cur_y = 0;  // live position while held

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

static void sync_active_tab_url()
{
    if (s_active_tab < 0 || s_active_tab >= s_tab_count)
        return;

    char current_url[MAX_URL] = {};
    if (webkit_engine_get_url(current_url, sizeof(current_url)) && current_url[0]) {
        strncpy(s_tabs[s_active_tab].url, current_url, MAX_URL - 1);
        s_tabs[s_active_tab].url[MAX_URL - 1] = '\0';
    }
}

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
    ui_focus_begin_frame();
    ui_dim_overlay(s_renderer);
    sdl_text(s_font_lg, "Open Tabs", TV_W/2, 54, COL_WHITE, 1);

    const int CW=210, CH=130, CG=24;
    int total_w = s_tab_count*CW + (s_tab_count-1)*CG;
    int sx = (TV_W - total_w) / 2, cy = TV_H/2 - CH/2;

    for (int i = 0; i < s_tab_count; i++) {
        int cx = sx + i*(CW+CG);
        bool active = (i == s_active_tab);
        ui_focus_register(BROWSER_FOCUS_SWITCHER_BASE + i,
                          cx, cy, CW, CH,
                          focus_switcher_focus_tab,
                          focus_switcher_select_tab,
                          (void*)(intptr_t)i);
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
    sdl_text(s_font_sm, "Stick/D-pad: move  |  A: open  |  B/SELECT: close",
             TV_W/2, TV_H-16, COL_WHITE_DIM, 1);
    ui_focus_end_frame();
    ui_focus_draw_current(s_renderer);
    SDL_RenderPresent(s_renderer);
}

static void handle_switcher_input(VPADStatus* vpad)
{
    uint32_t btn = vpad->trigger;
    if ((btn & VPAD_BUTTON_MINUS) || (btn & VPAD_BUTTON_B)) {
        s_show_tab_switcher = false;
        ui_focus_set_current(BROWSER_FOCUS_TAB_BASE + s_active_tab * 2);
        return;
    }
    if (btn & VPAD_BUTTON_UP)    ui_focus_move(0, -1);
    if (btn & VPAD_BUTTON_DOWN)  ui_focus_move(0, 1);
    if (btn & VPAD_BUTTON_LEFT)  ui_focus_move(-1, 0);
    if (btn & VPAD_BUTTON_RIGHT) ui_focus_move(1, 0);

    float sx = vpad->leftStick.x, sy = vpad->leftStick.y;
    bool moving = sx < -STICK_DEAD || sx > STICK_DEAD ||
                  sy > STICK_DEAD || sy < -STICK_DEAD;
    if (moving) {
        ++s_switcher_stick_held;
        if (s_switcher_stick_held == 1 || s_switcher_stick_held >= STICK_REPEAT) {
            if (s_switcher_stick_held >= STICK_REPEAT) s_switcher_stick_held = STICK_REPEAT;
            if (fabsf(sx) > fabsf(sy)) ui_focus_move(sx < 0 ? -1 : 1, 0);
            else ui_focus_move(0, sy > 0 ? -1 : 1);
        }
    } else {
        s_switcher_stick_held = 0;
    }
    if (btn & VPAD_BUTTON_A) ui_focus_activate();

    if (s_tp_pressed) {
        const int CW=210, CH=130, CG=24;
        int total_w=s_tab_count*CW+(s_tab_count-1)*CG;
        int sx=(TV_W-total_w)/2, cy=TV_H/2-CH/2;
        for (int i=0;i<s_tab_count;i++) {
            int cx=sx+i*(CW+CG);
            if (s_tp_x>=cx&&s_tp_x<cx+CW&&s_tp_y>=cy&&s_tp_y<cy+CH) {
                select_tab(i);
                ui_focus_set_current(BROWSER_FOCUS_SWITCHER_BASE + i);
                s_show_tab_switcher=false;
                break;
            }
        }
    }
}

// ─── Browser UI ───────────────────────────────────────────────────────────────

static void draw_tab(int idx, bool active)
{
    int tx = idx*TAB_W, ty = TOOLBAR_H;
    ui_focus_register(BROWSER_FOCUS_TAB_BASE + idx * 2,
                      tx + 1, ty + 2, TAB_W - 28, TAB_H,
                      focus_select_tab, focus_select_tab,
                      (void*)(intptr_t)idx);
    // A close target only exists when another tab can remain open.
    if (s_tab_count > 1) {
        ui_focus_register(BROWSER_FOCUS_TAB_BASE + idx * 2 + 1,
                          tx + TAB_W - 25, ty + 4, 21, TAB_H - 4,
                          focus_select_tab, focus_close_tab,
                          (void*)(intptr_t)idx);
    }
    sdl_rect(tx, ty+2, TAB_W-2, TAB_H, active ? COL_TAB_ACTIVE : COL_TAB_INACTIVE);
    sdl_rect(tx+8, ty+10, 14, 14, COL_FAVICON_BG);
    const char* title = s_tabs[idx].title[0] ? s_tabs[idx].title : "New Tab";
    char trunc[24]; strncpy(trunc,title,20); trunc[20]='\0';
    sdl_text(s_font_sm, trunc,    tx+28,       ty+TAB_H-4, COL_TAB_TEXT,  0);
    if (s_tab_count > 1)
        sdl_text(s_font_sm, "x", tx+TAB_W-18, ty+TAB_H-4, COL_CLOSE_BTN, 0);
    if (active) sdl_rect(tx, ty+TAB_H, TAB_W-2, 2, COL_TAB_ACTIVE);
}


static void draw_page_accessibility_overlay()
{
    float x = 0, y = 0, width = 0, height = 0;
    if (webkit_engine_accessibility_get_focus_bounds(&x, &y, &width, &height)) {
        int rx = static_cast<int>(x);
        int ry = CONTENT_Y + static_cast<int>(y * CONTENT_H / TV_H);
        int rw = static_cast<int>(width);
        int rh = static_cast<int>(height * CONTENT_H / TV_H);
        if (rx < 0) { rw += rx; rx = 0; }
        if (ry < CONTENT_Y) { rh -= CONTENT_Y - ry; ry = CONTENT_Y; }
        if (rx + rw > TV_W) rw = TV_W - rx;
        const int panelTop = TV_H - 138;
        if (ry + rh > panelTop) rh = panelTop - ry;
        if (rw > 0 && rh > 0)
            ui_focus_ring(s_renderer, rx, ry, rw, rh);
    }

    ui_rect(s_renderer, 0, TV_H - 138, TV_W, 138,
            SDL_Color{0x12, 0x18, 0x28, 0xFF});

    char role[64] = { };
    char name[112] = { };
    char description[112] = { };
    char value[112] = { };
    char state[112] = { };
    char announcement[144] = { };

    if (webkit_engine_accessibility_get_focus_summary(
            role, sizeof(role), name, sizeof(name))) {
        ui_text(s_renderer, s_font_sm, role[0] ? role : "Page element",
                14, TV_H - 117, COL_GREEN, 0);
        ui_text(s_renderer, s_font_sm, name[0] ? name : "Unnamed element",
                14, TV_H - 96, COL_WHITE, 0);
    } else {
        ui_text(s_renderer, s_font_sm,
                "Waiting for the webpage accessibility tree...",
                14, TV_H - 96, COL_WHITE, 0);
    }
    if (webkit_engine_accessibility_get_focus_description(description, sizeof(description)))
        ui_text(s_renderer, s_font_sm, description, 14, TV_H - 75, COL_WHITE_DIM, 0);
    if (webkit_engine_accessibility_get_focus_value(value, sizeof(value)))
        ui_text(s_renderer, s_font_sm, value, 14, TV_H - 54, COL_WHITE, 0);
    if (webkit_engine_accessibility_get_focus_state(state, sizeof(state)))
        ui_text(s_renderer, s_font_sm, state, 14, TV_H - 33, COL_WHITE_DIM, 0);
    if (webkit_engine_accessibility_get_announcement(announcement, sizeof(announcement)))
        ui_text(s_renderer, s_font_sm, announcement, 14, TV_H - 12, COL_GREEN, 0);
}

static void draw_browser_ui()
{
    ui_focus_begin_frame();
    sdl_rect(0, 0, TV_W, TV_H,      COL_CONTENT_BG);
    sdl_rect(0, 0, TV_W, TOOLBAR_H, COL_CHROME_BG);

    ui_focus_register(BROWSER_FOCUS_BACK, BTN_BACK_X, 6, BTN_SIZE, BTN_SIZE,
                      nullptr, focus_go_back, nullptr);
    ui_focus_register(BROWSER_FOCUS_FORWARD, BTN_FWD_X, 6, BTN_SIZE, BTN_SIZE,
                      nullptr, focus_go_forward, nullptr);
    ui_focus_register(BROWSER_FOCUS_RELOAD, BTN_RELOAD_X, 6, BTN_SIZE, BTN_SIZE,
                      nullptr, focus_reload_page, nullptr);
    ui_focus_register(BROWSER_FOCUS_ADDRESS, ADDR_BAR_X, ADDR_BAR_Y,
                      ADDR_BAR_W, ADDR_BAR_H, nullptr,
                      focus_open_address, nullptr);
    ui_focus_register(BROWSER_FOCUS_SETTINGS, GEAR_BTN_X, GEAR_BTN_Y,
                      GEAR_BTN_SIZE, GEAR_BTN_SIZE, nullptr,
                      focus_open_settings, nullptr);

    sdl_rect(BTN_BACK_X,   6, BTN_SIZE, BTN_SIZE, COL_CHROME_BG);
    sdl_text(s_font_md, "<", BTN_BACK_X+BTN_SIZE/2, TOOLBAR_H-8, COL_GRAY, 1);

    sdl_rect(BTN_FWD_X,    6, BTN_SIZE, BTN_SIZE, COL_CHROME_BG);
    sdl_text(s_font_md, ">", BTN_FWD_X+BTN_SIZE/2, TOOLBAR_H-8, COL_GRAY, 1);

    sdl_outline(BTN_RELOAD_X+4, 10, BTN_SIZE-8, BTN_SIZE-8, COL_GRAY);

    sdl_rect(ADDR_BAR_X, ADDR_BAR_Y, ADDR_BAR_W, ADDR_BAR_H, COL_ADDR_BG);
    sdl_outline(ADDR_BAR_X, ADDR_BAR_Y, ADDR_BAR_W, ADDR_BAR_H, COL_ADDR_BORDER, 1);
    const char* url = s_tabs[s_active_tab].url[0]
        ? s_tabs[s_active_tab].url : "Select and press A to enter URL";
    sdl_text(s_font_md, url, ADDR_BAR_X+10, ADDR_BAR_Y+ADDR_BAR_H-4,
             s_tabs[s_active_tab].url[0] ? COL_ADDR_TEXT : COL_GRAY, 0);

    sdl_rect(GEAR_BTN_X, GEAR_BTN_Y, GEAR_BTN_SIZE, GEAR_BTN_SIZE, COL_CHROME_BG);
    draw_gear_icon(GEAR_BTN_X+6, GEAR_BTN_Y+8, GEAR_BTN_SIZE-12, COL_GRAY);

    sdl_rect(0, TOOLBAR_H-1, TV_W, 1, COL_TOOLBAR_LINE);
    sdl_rect(0, TOOLBAR_H,   TV_W, TAB_BAR_H, COL_CHROME_BG);

    for (int i = 0; i < s_tab_count; i++) draw_tab(i, i == s_active_tab);

    int ntx = s_tab_count * TAB_W;
    if (s_tab_count < MAX_TABS)
        ui_focus_register(BROWSER_FOCUS_TAB_BASE + s_tab_count * 2,
                          ntx + 2, TOOLBAR_H + 2, 28, TAB_H,
                          nullptr, focus_add_tab, nullptr);
    sdl_text(s_font_md, "+", ntx+8, TOOLBAR_H+TAB_BAR_H-6, COL_NEW_TAB_BTN, 0);

    sdl_rect(0, TOOLBAR_H+TAB_BAR_H-1, TV_W, 1, COL_TOOLBAR_LINE);

    // Draw engine framebuffer into content area (or "New Tab" if no URL loaded)
    if (s_tabs[s_active_tab].url[0]) {
        webkit_engine_draw(0, CONTENT_Y, TV_W, CONTENT_H);
        // Overlay game-key mode indicator
        gamepad_keyboard_draw_hud(s_renderer, s_font_sm, TV_W, CONTENT_Y);
    } else {
        sdl_text(s_font_xl, "New Tab", TV_W/2, CONTENT_Y+CONTENT_H/2+24, COL_GRAY, 1);
    }

    if (s_page_accessibility_mode) {
        draw_page_accessibility_overlay();
    } else {
        const char* hint = g_settings.improved_multitasking
            ? "UP/DOWN: rows  LEFT/RIGHT: move  A: select  B: back  X: new tab  SELECT: tab view  R: page accessibility"
            : "UP/DOWN: rows  LEFT/RIGHT: move  A: select  B: back  X: new tab  R: page accessibility";
        sdl_text(s_font_sm, hint, TV_W/2, TV_H-8, COL_GRAY, 1);
    }

    ui_focus_end_frame();
    if (!s_page_accessibility_mode)
        ui_focus_draw_current(s_renderer);
    SDL_RenderPresent(s_renderer);
}

// ─── On-screen keyboard ───────────────────────────────────────────────────────

static void open_url_keyboard()
{
    void* workMem = MEMAllocFromDefaultHeapEx(SWKBD_WORK_SIZE, 0x1000);
    if (!workMem) return;

    nn::swkbd::CreateArg ca = {};
    ca.workMemory = workMem;
    ca.regionType = nn::swkbd::RegionType::Europe;
    if (!nn::swkbd::Create(ca)) { MEMFreeToDefaultHeap(workMem); return; }

    nn::swkbd::AppearArg aa = {};
    if (!nn::swkbd::AppearInputForm(aa)) {
        nn::swkbd::Destroy(); MEMFreeToDefaultHeap(workMem); return;
    }

    char result[MAX_URL] = {};
    bool done = false;
    while (!done) {
        VPADStatus vp; VPADReadError ve;
        VPADRead(VPAD_CHAN_0, &vp, 1, &ve);
        nn::swkbd::ControllerInfo ci = {}; ci.vpad = &vp;
        nn::swkbd::Calc(ci);
        bool isFirst = false;
        if (nn::swkbd::IsDecideOkButton(&isFirst)) {
            const char16_t* str = nn::swkbd::GetInputFormString();
            if (str) { int i=0; while(str[i]&&i<MAX_URL-1){result[i]=(char)(str[i]&0x7F);i++;} result[i]='\0'; }
            done = true;
        } else if (nn::swkbd::IsDecideCancelButton(&isFirst)) done = true;
        if (!done) { nn::swkbd::DrawTV(); nn::swkbd::DrawDRC(); SDL_RenderPresent(s_renderer); }
        usleep(16000);
    }
    nn::swkbd::DisappearInputForm(); nn::swkbd::Destroy(); MEMFreeToDefaultHeap(workMem);
    if (result[0]) {
        memcpy(s_tabs[s_active_tab].url,   result, MAX_URL-1);
        memcpy(s_tabs[s_active_tab].title, result, 63);
        s_tabs[s_active_tab].url[MAX_URL-1] = '\0';
        s_tabs[s_active_tab].title[63] = '\0';
        // Tell the WebKit engine to load this URL
        webkit_engine_navigate(result);
    }
}

static bool utf16_to_utf8(const char16_t* input, char* output, size_t capacity)
{
    if (!input || !output || !capacity)
        return false;
    size_t used = 0;
    output[0] = '\0';

    for (size_t i = 0; input[i]; ++i) {
        unsigned int codepoint = static_cast<unsigned int>(input[i]);
        if (codepoint >= 0xD800 && codepoint <= 0xDBFF) {
            const unsigned int low = static_cast<unsigned int>(input[i + 1]);
            if (low >= 0xDC00 && low <= 0xDFFF) {
                codepoint = 0x10000 + ((codepoint - 0xD800) << 10) + (low - 0xDC00);
                ++i;
            } else {
                codepoint = 0xFFFD;
            }
        } else if (codepoint >= 0xDC00 && codepoint <= 0xDFFF) {
            codepoint = 0xFFFD;
        }

        char encoded[4];
        size_t count = 0;
        if (codepoint <= 0x7F) {
            encoded[count++] = static_cast<char>(codepoint);
        } else if (codepoint <= 0x7FF) {
            encoded[count++] = static_cast<char>(0xC0 | (codepoint >> 6));
            encoded[count++] = static_cast<char>(0x80 | (codepoint & 0x3F));
        } else if (codepoint <= 0xFFFF) {
            encoded[count++] = static_cast<char>(0xE0 | (codepoint >> 12));
            encoded[count++] = static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
            encoded[count++] = static_cast<char>(0x80 | (codepoint & 0x3F));
        } else {
            encoded[count++] = static_cast<char>(0xF0 | (codepoint >> 18));
            encoded[count++] = static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F));
            encoded[count++] = static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
            encoded[count++] = static_cast<char>(0x80 | (codepoint & 0x3F));
        }
        if (used + count >= capacity)
            break;
        memcpy(output + used, encoded, count);
        used += count;
    }
    output[used] = '\0';
    return used > 0;
}

static void open_page_text_keyboard()
{
    void* workMem = MEMAllocFromDefaultHeapEx(SWKBD_WORK_SIZE, 0x1000);
    if (!workMem)
        return;

    nn::swkbd::CreateArg createArg = { };
    createArg.workMemory = workMem;
    createArg.regionType = nn::swkbd::RegionType::Europe;
    if (!nn::swkbd::Create(createArg)) {
        MEMFreeToDefaultHeap(workMem);
        return;
    }

    nn::swkbd::AppearArg appearArg = { };
    if (!nn::swkbd::AppearInputForm(appearArg)) {
        nn::swkbd::Destroy();
        MEMFreeToDefaultHeap(workMem);
        return;
    }

    char utf8[512] = { };
    bool done = false;
    while (!done) {
        VPADStatus status;
        VPADReadError error;
        VPADRead(VPAD_CHAN_0, &status, 1, &error);
        nn::swkbd::ControllerInfo controller = { };
        controller.vpad = &status;
        nn::swkbd::Calc(controller);
        bool isFirst = false;
        if (nn::swkbd::IsDecideOkButton(&isFirst)) {
            utf16_to_utf8(nn::swkbd::GetInputFormString(), utf8, sizeof(utf8));
            done = true;
        } else if (nn::swkbd::IsDecideCancelButton(&isFirst)) {
            done = true;
        }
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

    if (utf8[0])
        webkit_engine_input_text(utf8);
}

// ─── Network helpers ──────────────────────────────────────────────────────────

typedef struct { char* data; size_t size; } Buffer;

static size_t write_cb(void* c, size_t sz, size_t nm, void* up)
{
    size_t total = sz*nm; Buffer* b=(Buffer*)up;
    char* p=(char*)realloc(b->data, b->size+total+1); if(!p) return 0;
    b->data=p; memcpy(b->data+b->size,c,total); b->size+=total; b->data[b->size]='\0'; return total;
}

static size_t file_write_cb(void* c, size_t sz, size_t nm, void* up)
{ return fwrite(c,sz,nm,(FILE*)up); }

static int progress_cb(void*, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t)
{ if(dltotal>0) draw_splash("Downloading update...", (double)dlnow/dltotal*100.0); return 0; }

static void curl_common(CURL* curl)
{
    curl_easy_setopt(curl, CURLOPT_USERAGENT,      "wave-browser/1.0");
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
}

static char* fetch_string(const char* url)
{
    CURL* curl = curl_easy_init(); if(!curl) return nullptr;
    Buffer buf = {(char*)malloc(1), 0}; buf.data[0]='\0';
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
    FILE* f = fopen(path,"wb"); if(!f) return 1;
    CURL* curl = curl_easy_init(); if(!curl){fclose(f);return 1;}
    curl_easy_setopt(curl, CURLOPT_URL,              url);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,    file_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA,        f);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS,       0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, progress_cb);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT,          180L);
    curl_common(curl);
    CURLcode res = curl_easy_perform(curl); curl_easy_cleanup(curl); fclose(f);
    return (res == CURLE_OK) ? 0 : 1;
}

// ─── Release file SHA-256 helpers ─────────────────────────────────────────────

static bool sha256_file(const char* path, char* out, size_t out_size)
{
    if (!path || !out || out_size < 65) return false;
    FILE* f = fopen(path, "rb");
    if (!f) return false;

    mbedtls_sha256_context ctx;
    mbedtls_sha256_init(&ctx);
    if (mbedtls_sha256_starts_ret(&ctx, 0) != 0) {
        mbedtls_sha256_free(&ctx); fclose(f); return false;
    }

    uint8_t buf[8192];
    size_t n;
    bool ok = true;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        if (mbedtls_sha256_update_ret(&ctx, buf, n) != 0) { ok = false; break; }
    }
    if (ferror(f)) ok = false;
    uint8_t digest[32];
    if (ok && mbedtls_sha256_finish_ret(&ctx, digest) != 0) ok = false;
    mbedtls_sha256_free(&ctx);
    fclose(f);
    if (!ok) return false;

    for (int i = 0; i < 32; i++)
        snprintf(out + i * 2, 3, "%02x", digest[i]);
    out[64] = '\0';
    return true;
}

static bool extract_json_digest(const char* json, const char* asset_name, char* out, size_t out_size)
{
    if (!json || !asset_name || !out || out_size < 65) return false;

    // Match the asset name while accepting compact or pretty-printed JSON.
    const char* p = json;
    while ((p = strstr(p, "\"name\"")) != nullptr) {
        const char* v = strchr(p, ':');
        if (!v) return false;
        ++v;
        while (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n') ++v;
        if (*v != '"') { p += 6; continue; }
        const char* name = ++v;
        const char* name_end = strchr(name, '"');
        if (!name_end) return false;

        if ((size_t)(name_end - name) == strlen(asset_name) &&
            memcmp(name, asset_name, strlen(asset_name)) == 0) {
            const char* asset_end = strstr(name_end, "\"browser_download_url\"");
            const char* d = strstr(name_end, "\"digest\"");
            if (!asset_end || !d || d > asset_end) return false;
            d = strchr(d, ':');
            if (!d || d > asset_end) return false;
            ++d;
            while (*d == ' ' || *d == '\t' || *d == '\r' || *d == '\n') ++d;
            if (*d++ != '"') return false;
            if (strncmp(d, "sha256:", 7) != 0) return false;
            d += 7;
            const char* digest_end = strchr(d, '"');
            if (!digest_end || digest_end > asset_end || (size_t)(digest_end - d) != 64) return false;
            memcpy(out, d, 64);
            out[64] = '\0';
            return true;
        }
        p = name_end + 1;
    }
    return false;
}

// ─── File backup / restore ────────────────────────────────────────────────────


static char* file_backup(const char* path, size_t* out_len)
{
    *out_len=0; FILE* f=fopen(path,"rb"); if(!f) return nullptr;
    fseek(f,0,SEEK_END); size_t len=(size_t)ftell(f); fseek(f,0,SEEK_SET);
    char* buf=(char*)malloc(len+1); if(!buf){fclose(f);return nullptr;}
    fread(buf,1,len,f); buf[len]='\0'; fclose(f); *out_len=len; return buf;
}

static void file_restore(const char* path, const char* buf, size_t len)
{ if(!buf||len==0) return; FILE* f=fopen(path,"wb"); if(!f) return; fwrite(buf,1,len,f); fclose(f); }

// ─── Install directory helpers ────────────────────────────────────────────────

static void mkdir_p(const char* path)
{
    char tmp[512]; strncpy(tmp,path,sizeof(tmp)-1); tmp[sizeof(tmp)-1]='\0';
    for (char* p=tmp+1;*p;p++){if(*p=='/'){*p='\0';mkdir(tmp,0777);*p='/';}} mkdir(tmp,0777);
}

// ─── ZIP extraction ───────────────────────────────────────────────────────────

static int extract_zip_to_dir(const char* zip_path, const char* out_dir)
{
    unzFile zf = unzOpen(zip_path); if(!zf) return 1;
    mkdir_p(out_dir);
    const size_t pfx_len = strlen(ZIP_FOLDER_PFX);
    int result = 0;
    if (unzGoToFirstFile(zf) == UNZ_OK) {
        do {
            char fname[256]={0}; unz_file_info fi;
            unzGetCurrentFileInfo(zf,&fi,fname,sizeof(fname)-1,nullptr,0,nullptr,0);
            size_t nlen=strlen(fname);
            if (nlen>0&&fname[nlen-1]=='/') continue;
            const char* rel = (strncmp(fname,ZIP_FOLDER_PFX,pfx_len)==0) ? fname+pfx_len : fname;
            if (rel[0]=='\0') continue;
            char out_path[512]; snprintf(out_path,sizeof(out_path),"%s/%s",out_dir,rel);
            if (unzOpenCurrentFile(zf)!=UNZ_OK){result=1;break;}
            FILE* out=fopen(out_path,"wb"); if(!out){unzCloseCurrentFile(zf);result=1;break;}
            uint8_t buf[8192]; int br; bool ok=true;
            while((br=unzReadCurrentFile(zf,buf,sizeof(buf)))>0)
                if(fwrite(buf,1,(size_t)br,out)!=(size_t)br){ok=false;break;}
            fclose(out); unzCloseCurrentFile(zf);
            if(!ok||br<0){result=1;break;}
        } while(unzGoToNextFile(zf)==UNZ_OK);
    }
    unzClose(zf); return result;
}

// ─── Update splash ────────────────────────────────────────────────────────────

static void run_splash_and_update()
{
    draw_splash("Loading...", -1.0);
    curl_global_init(CURL_GLOBAL_ALL);
    draw_splash("Checking for updates...", -1.0);

    char* json = fetch_string(RELEASE_API_URL);
    if (!json) { draw_splash("No network. Starting...", -1.0); usleep(16000*90); return; }

    char remote_wuhb_sha[65] = {};
    char remote_zip_sha[65] = {};
    bool have_wuhb_sha = extract_json_digest(json, "WaveBrowser.wuhb", remote_wuhb_sha, sizeof(remote_wuhb_sha));
    bool have_zip_sha  = extract_json_digest(json, "WaveBrowser.zip",  remote_zip_sha,  sizeof(remote_zip_sha));

    // Releases now publish WaveBrowser.zip only. Its GitHub asset digest is
    // the update identity; WaveBrowser.wuhb is contained inside that archive.
    if (!have_zip_sha && !have_wuhb_sha) {
        free(json);
        draw_splash("Couldn't read release SHA. Starting...", -1.0);
        usleep(16000*90);
        return;
    }

    char local_wuhb_sha[65] = {};
    if (have_wuhb_sha &&
        sha256_file(INSTALL_WUHB, local_wuhb_sha, sizeof(local_wuhb_sha)) &&
        strcmp(remote_wuhb_sha, local_wuhb_sha) == 0) {
        free(json);
        draw_splash("You're up to date!", -1.0);
        usleep(16000*60);
        return;
    }

    if (have_zip_sha) {
        FILE* marker = fopen(RELEASE_SHA_PATH, "rb");
        char installed_release_sha[80] = {};
        if (marker) {
            if (fgets(installed_release_sha, sizeof(installed_release_sha), marker))
                installed_release_sha[strcspn(installed_release_sha, "\r\n")] = '\0';
            fclose(marker);
        }
        if (strcmp(installed_release_sha, remote_zip_sha) == 0) {
            free(json);
            draw_splash("You're up to date!", -1.0);
            usleep(16000*60);
            return;
        }
    }

    draw_splash("New release found. Downloading...", 0.0);
    usleep(800000);

    size_t session_len=0; char* session_buf=file_backup(SESSION_PATH,&session_len);
    remove(ZIP_TMP_PATH);
    if (fetch_file(RELEASE_ZIP_URL, ZIP_TMP_PATH) != 0) {
        draw_splash("Download failed. Starting anyway...", -1.0); usleep(16000*120);
        free(json); free(session_buf); return;
    }

    // Verify the downloaded release archive against GitHub's release asset digest.
    if (have_zip_sha) {
        char local_zip_sha[65] = {};
        if (!sha256_file(ZIP_TMP_PATH, local_zip_sha, sizeof(local_zip_sha)) ||
            strcmp(remote_zip_sha, local_zip_sha) != 0) {
            remove(ZIP_TMP_PATH);
            free(json); free(session_buf);
            draw_splash("Update verification failed.", -1.0);
            usleep(16000*120);
            return;
        }
    }
    free(json);

    bool success = false;
    for (int attempt=1; attempt<=MAX_UPDATE_ATTEMPTS&&!success; attempt++) {
        if (attempt>1) {
            char rm[72]; snprintf(rm,sizeof(rm),"Retrying extraction... (%d/%d)",attempt,MAX_UPDATE_ATTEMPTS);
            draw_splash(rm, 100.0); usleep(2000000);
        }
        draw_splash("Extracting...", 100.0);
        if (extract_zip_to_dir(ZIP_TMP_PATH, INSTALL_DIR) != 0) {
            draw_splash("Extraction failed.", -1.0); usleep(16000*60); continue;
        }

        char installed_sha[65] = {};
        if (!sha256_file(INSTALL_WUHB, installed_sha, sizeof(installed_sha)) ||
            (have_wuhb_sha && strcmp(installed_sha, remote_wuhb_sha) != 0)) {
            draw_splash("Installed file verification failed.", -1.0);
            usleep(16000*60);
            continue;
        }

        // Remember the verified ZIP digest so a ZIP-only release is not
        // reinstalled on every startup.
        if (have_zip_sha) {
            FILE* marker = fopen(RELEASE_SHA_PATH, "wb");
            if (marker) {
                fwrite(remote_zip_sha, 1, strlen(remote_zip_sha), marker);
                fwrite("\n", 1, 1, marker);
                fclose(marker);
            }
        }

        file_restore(SESSION_PATH, session_buf, session_len);
        success = true;
    }
    remove(ZIP_TMP_PATH); free(session_buf);

    if (!success) { draw_splash("Update failed. Starting anyway...", -1.0); usleep(16000*180); return; }
    draw_splash("Update installed! Restarting...", 100.0);
    usleep(1000000);
    SYSRelaunchTitle(0, nullptr);
}

// ─── Touch hit test ───────────────────────────────────────────────────────────

static bool touch_hit(int tx,int ty,int x,int y,int w,int h)
{ return tx>=x&&tx<x+w&&ty>=y&&ty<y+h; }

// ─── Generic focus actions ────────────────────────────────────────────────────

static void select_tab(int index)
{
    if (index < 0 || index >= s_tab_count || index == s_active_tab)
        return;

    // Save the old page's live URL before changing which WebKit page is active.
    sync_active_tab_url();
    s_active_tab = index;
    webkit_engine_select_tab(index);
}

static void add_new_tab()
{
    if (s_tab_count >= MAX_TABS) return;
    int index = s_tab_count;
    if (!webkit_engine_create_tab(index))
        return;

    memset(&s_tabs[index], 0, sizeof(Tab));
    strcpy(s_tabs[index].title, "New Tab");
    ++s_tab_count;
    select_tab(index);
    ui_focus_set_current(BROWSER_FOCUS_TAB_BASE + index * 2);
}

static void focus_open_address(void*)
{
    open_url_keyboard();
}

static void focus_go_back(void*)
{
    webkit_engine_go_back();
}

static void focus_go_forward(void*)
{
    webkit_engine_go_forward();
}

static void focus_reload_page(void*)
{
    webkit_engine_reload();
}

static void focus_open_settings(void*)
{
    s_in_settings = true;
    settings_open();
}

static void focus_select_tab(void* user_data)
{
    int index = (int)(intptr_t)user_data;
    select_tab(index);
}

static void focus_close_tab(void* user_data)
{
    close_tab_at((int)(intptr_t)user_data);
}

static void focus_switcher_focus_tab(void* user_data)
{
    int index = (int)(intptr_t)user_data;
    select_tab(index);
}

static void focus_switcher_select_tab(void* user_data)
{
    focus_switcher_focus_tab(user_data);
    s_show_tab_switcher = false;
    ui_focus_set_current(BROWSER_FOCUS_TAB_BASE + s_active_tab * 2);
}

static void focus_add_tab(void*)
{
    add_new_tab();
}

static void close_tab_at(int index)
{
    if (s_tab_count <= 1 || index < 0 || index >= s_tab_count)
        return;

    if (index == s_active_tab)
        sync_active_tab_url();

    const int previous_active = s_active_tab;
    webkit_engine_close_tab(index);
    for (int i = index; i < s_tab_count - 1; ++i)
        s_tabs[i] = s_tabs[i + 1];
    --s_tab_count;

    if (previous_active > index)
        s_active_tab = previous_active - 1;
    else if (previous_active == index)
        s_active_tab = index < s_tab_count ? index : s_tab_count - 1;

    // Keep the engine/UI indices aligned after removing a tab. The engine's
    // close operation has already focused the replacement when needed.
    webkit_engine_select_tab(s_active_tab);
    ui_focus_set_current(BROWSER_FOCUS_TAB_BASE + s_active_tab * 2);
}

static void focus_activate()
{
    ui_focus_activate();
}


// ─── Wii Remote input ─────────────────────────────────────────────────────────

static void handle_wii_remote_input(KPADStatus* kp)
{
    if (!kp || s_page_accessibility_mode) return;
    uint32_t btn = kp->trigger;

    // The D-pad, A/B buttons and Nunchuk stick are merged into VPADStatus
    // in the main loop. Only Wii-Remote-specific shortcuts are handled here.
    if ((btn & WPAD_BUTTON_PLUS) && s_tab_count < MAX_TABS)
        add_new_tab();

    if (btn & WPAD_BUTTON_MINUS) {
        if (g_settings.improved_multitasking) {
            s_show_tab_switcher = true;
            ui_focus_set_current(BROWSER_FOCUS_SWITCHER_BASE + s_active_tab);
        } else if (s_tab_count > 1) {
            close_tab_at(s_active_tab);
        }
    }

    if (btn & WPAD_BUTTON_1)
        ui_focus_activate_id(BROWSER_FOCUS_RELOAD);
    if (btn & WPAD_BUTTON_2)
        ui_focus_activate_id(BROWSER_FOCUS_ADDRESS);

    if (kp->extensionType == WPAD_EXT_NUNCHUK ||
        kp->extensionType == WPAD_EXT_MPLUS_NUNCHUK)
    {
        uint32_t nbtn = kp->nunchuk.trigger;
        if ((nbtn & WPAD_NUNCHUK_BUTTON_C) && s_tab_count < MAX_TABS)
            add_new_tab();
        if ((nbtn & WPAD_NUNCHUK_BUTTON_Z) && g_settings.improved_multitasking) {
            s_show_tab_switcher = true;
            ui_focus_set_current(BROWSER_FOCUS_SWITCHER_BASE + s_active_tab);
        }
    }
}

// ─── Main input handler ───────────────────────────────────────────────────────

static void set_page_accessibility_mode(bool enabled)
{
    if (s_page_accessibility_mode == enabled)
        return;
    s_page_accessibility_mode = enabled;
    webkit_engine_accessibility_set_enabled(enabled);
    if (enabled)
        webkit_engine_accessibility_move(1, false);
}

static void handle_page_accessibility_input(uint32_t buttons)
{
    if (buttons & VPAD_BUTTON_B) {
        set_page_accessibility_mode(false);
        return;
    }
    if (buttons & VPAD_BUTTON_UP)
        webkit_engine_accessibility_move(-1, false);
    if (buttons & VPAD_BUTTON_DOWN)
        webkit_engine_accessibility_move(1, false);
    if (buttons & VPAD_BUTTON_LEFT)
        webkit_engine_accessibility_move(-1, true);
    if (buttons & VPAD_BUTTON_RIGHT)
        webkit_engine_accessibility_move(1, true);
    if (buttons & VPAD_BUTTON_A) {
        if (webkit_engine_accessibility_is_text_control())
            open_page_text_keyboard();
        else
            webkit_engine_accessibility_activate();
    }
}

static void handle_input(VPADStatus* vpad)
{
    uint32_t btn = vpad->trigger;
    if (btn & VPAD_BUTTON_R)
        set_page_accessibility_mode(!s_page_accessibility_mode);
    if (s_page_accessibility_mode) {
        handle_page_accessibility_input(btn);
        return;
    }

    if (btn & VPAD_BUTTON_UP)    ui_focus_move(0, -1);
    if (btn & VPAD_BUTTON_DOWN)  ui_focus_move(0, 1);
    if (btn & VPAD_BUTTON_LEFT)  ui_focus_move(-1, 0);
    if (btn & VPAD_BUTTON_RIGHT) ui_focus_move(1, 0);

    float sx = vpad->leftStick.x, sy = vpad->leftStick.y;
    bool moving = sx < -STICK_DEAD || sx > STICK_DEAD ||
                  sy > STICK_DEAD || sy < -STICK_DEAD;
    if (moving) {
        ++s_stick_held;
        if (s_stick_held == 1 || s_stick_held >= STICK_REPEAT) {
            if (s_stick_held >= STICK_REPEAT) s_stick_held = STICK_REPEAT;
            if (fabsf(sx) > fabsf(sy)) ui_focus_move(sx < 0 ? -1 : 1, 0);
            else ui_focus_move(0, sy > 0 ? -1 : 1);
        }
    } else {
        s_stick_held = 0;
    }

    if ((btn & VPAD_BUTTON_ZL) && s_active_tab > 0) {
        select_tab(s_active_tab - 1);
        ui_focus_set_current(BROWSER_FOCUS_TAB_BASE + s_active_tab * 2);
    }
    if ((btn & VPAD_BUTTON_ZR) && s_active_tab < s_tab_count - 1) {
        select_tab(s_active_tab + 1);
        ui_focus_set_current(BROWSER_FOCUS_TAB_BASE + s_active_tab * 2);
    }
    if (btn & VPAD_BUTTON_A) focus_activate();
    if ((btn & VPAD_BUTTON_X) && s_tab_count < MAX_TABS)
        add_new_tab();

    // Y is intentionally not assigned to close tabs. Closing a tab is an
    // explicit activation of that tab's registered close control.

    if ((btn & VPAD_BUTTON_MINUS) && g_settings.improved_multitasking) {
        s_show_tab_switcher = true;
        ui_focus_set_current(BROWSER_FOCUS_SWITCHER_BASE + s_active_tab);
    }

    if (s_tp_pressed) {
        int tx = s_tp_x, ty = s_tp_y;

        if (touch_hit(tx, ty, GEAR_BTN_X, GEAR_BTN_Y, GEAR_BTN_SIZE, GEAR_BTN_SIZE)) {
            ui_focus_activate_id(BROWSER_FOCUS_SETTINGS);
            return;
        }
        if (touch_hit(tx, ty, ADDR_BAR_X, ADDR_BAR_Y, ADDR_BAR_W, ADDR_BAR_H)) {
            ui_focus_activate_id(BROWSER_FOCUS_ADDRESS);
            return;
        }
        if (touch_hit(tx, ty, BTN_BACK_X, 6, BTN_SIZE, BTN_SIZE)) {
            ui_focus_set_current(BROWSER_FOCUS_BACK);
            return;
        }
        if (touch_hit(tx, ty, BTN_FWD_X, 6, BTN_SIZE, BTN_SIZE)) {
            ui_focus_set_current(BROWSER_FOCUS_FORWARD);
            return;
        }
        if (touch_hit(tx, ty, BTN_RELOAD_X, 6, BTN_SIZE, BTN_SIZE)) {
            ui_focus_set_current(BROWSER_FOCUS_RELOAD);
            return;
        }

        for (int i = 0; i < s_tab_count; ++i) {
            if (s_tab_count > 1 &&
                touch_hit(tx, ty, i * TAB_W + TAB_W - 20, TOOLBAR_H, 20, TAB_H)) {
                close_tab_at(i);
                return;
            }
            if (touch_hit(tx, ty, i * TAB_W, TOOLBAR_H, TAB_W - 20, TAB_H)) {
                select_tab(i);
                ui_focus_set_current(BROWSER_FOCUS_TAB_BASE + i * 2);
                return;
            }
        }

        if (s_tab_count < MAX_TABS &&
            touch_hit(tx, ty, s_tab_count * TAB_W, TOOLBAR_H, 40, TAB_BAR_H)) {
            add_new_tab();
        }
    }
}

// ─── Entry point ──────────────────────────────────────────────────────────────

int main(int, char**)
{
    // Keep WebKit site data on the browser's installed storage volume.
    // These paths must be set before the first WKC page is created.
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
    webkit_engine_set_renderer(s_renderer);

    // Init gamepad-to-keyboard mapper for browser games
    gamepad_keyboard_init();

    memset(s_tabs, 0, sizeof(s_tabs));
    strncpy(s_tabs[0].title, "New Tab", 63);

    settings_load();
    if (g_settings.improved_multitasking) load_session();

    // Always begin with Google, regardless of a previously saved session.
    // The session can be restored later by the user, but it must not replace
    // the requested default startup page.
    memset(&s_tabs[0], 0, sizeof(s_tabs[0]));
    strncpy(s_tabs[0].url, "https://www.google.com/", MAX_URL - 1);
    s_tabs[0].url[MAX_URL - 1] = '\0';
    strncpy(s_tabs[0].title, "Google", sizeof(s_tabs[0].title) - 1);
    s_tabs[0].title[sizeof(s_tabs[0].title) - 1] = '\0';
    s_active_tab = 0;
    if (s_tab_count < 1) s_tab_count = 1;
    ui_focus_set_current(BROWSER_FOCUS_ADDRESS);
    // Recreate a real WebKit page for every tab restored from the last
    // browser session. Each page is then loaded into its own WKCWebView.
    const int restored_tab_count = s_tab_count;
    for (int i = 1; i < restored_tab_count; ++i) {
        if (!webkit_engine_create_tab(i)) {
            // Do not leave UI tabs pointing at page indices that could not be
            // allocated (for example after WebKit reports memory pressure).
            s_tab_count = i;
            break;
        }
    }
    for (int i = 1; i < s_tab_count; ++i) {
        if (s_tabs[i].url[0]) {
            webkit_engine_select_tab(i);
            webkit_engine_navigate(s_tabs[i].url);
        }
    }
    webkit_engine_select_tab(0);
    webkit_engine_navigate(s_tabs[0].url);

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

            // WebKit engine tick (timers, layout, JS) for all live tab pages.
            webkit_engine_tick();
            sync_active_tab_url();

            // Gamepad → keyboard mapping for browser games
            // ZL/ZR hold state from vpad.hold (not trigger — we need sustained press)
            gamepad_keyboard_update(
                vpad.leftStick.x,  vpad.leftStick.y,
                vpad.rightStick.x, vpad.rightStick.y,
                (vpad.hold & VPAD_BUTTON_ZL) != 0,
                (vpad.hold & VPAD_BUTTON_ZR) != 0,
                SDL_GetTicks());

            if (s_in_settings) {
                if (!settings_handle_input(&vpad, s_tp_pressed, s_tp_x, s_tp_y)) {
                    s_in_settings = false;
                    ui_focus_set_current(BROWSER_FOCUS_SETTINGS);
                } else {
                    settings_draw(s_renderer, s_font_sm, s_font_md, s_font_lg);
                }

            } else if (s_show_tab_switcher) {
                handle_switcher_input(&vpad);
                if (s_show_tab_switcher) draw_tab_switcher();
                else draw_browser_ui();

            } else {
                handle_input(&vpad);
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
