#pragma once
// webkit_engine.h — WKC (NetFront/WebKit) integration for Wave Browser
//
// Links against the full-engine libWebKitWKC.a downloaded by the WiiU CI workflow.

#include <stdbool.h>
#include <stddef.h>

#ifdef __cplusplus
#include <SDL.h>
extern "C" {
#endif

// Call once at startup after SDL_CreateRenderer().
bool webkit_engine_init(int screen_w, int screen_h);

// Give the engine access to the SDL renderer so it can upload its
// framebuffer as a texture and blit it into the content area.
void webkit_engine_set_renderer(SDL_Renderer* ren);

// Each browser tab owns an independent WKCWebView and navigation history.
bool webkit_engine_create_tab(int tab_index);
void webkit_engine_select_tab(int tab_index);
void webkit_engine_close_tab(int tab_index);
bool webkit_engine_get_url(char* out_url, unsigned int out_size);

// Load a URL.
typedef void (*WebKitEngineTitleCallback)(const char* utf8_title);
void webkit_engine_set_title_callback(WebKitEngineTitleCallback callback);
void webkit_engine_navigate(const char* url);
bool webkit_engine_can_go_back(void);
bool webkit_engine_can_go_forward(void);
bool webkit_engine_go_back(void);
bool webkit_engine_go_forward(void);
void webkit_engine_reload(void);

// Per-frame tick (timers, JS, layout). Call every frame.
void webkit_engine_tick(void);

// Draw the current page into the content area of the screen.
// content_x/y/w/h define where to blit (pixels).
void webkit_engine_draw(int content_x, int content_y, int content_w, int content_h);

// Feed keyboard text input.
void webkit_engine_input_text(const char* utf8);

// Scroll delta in pixels.
void webkit_engine_scroll(int dx, int dy);

// Touch/click at screen coordinates.
void webkit_engine_touch_down(int x, int y);
void webkit_engine_touch_move(int x, int y);
void webkit_engine_touch_up(int x, int y);
void webkit_engine_mouse_move(int x, int y);

// Synthetic key events (keyCode = standard browser keyCode value)
void webkit_engine_key_down(int keycode);
void webkit_engine_key_up(int keycode);

// Webpage accessibility browse mode. Direction is -1 (previous) or +1 (next).
typedef enum WebKitAccessibilityNavigationType {
    WEBKIT_ACCESSIBILITY_NAVIGATION_ALL = 0,
    WEBKIT_ACCESSIBILITY_NAVIGATION_HEADINGS,
    WEBKIT_ACCESSIBILITY_NAVIGATION_LINKS,
    WEBKIT_ACCESSIBILITY_NAVIGATION_LANDMARKS,
    WEBKIT_ACCESSIBILITY_NAVIGATION_CONTROLS,
    WEBKIT_ACCESSIBILITY_NAVIGATION_IMAGES,
    WEBKIT_ACCESSIBILITY_NAVIGATION_TEXT,
    WEBKIT_ACCESSIBILITY_NAVIGATION_TABLES,
    WEBKIT_ACCESSIBILITY_NAVIGATION_COUNT
} WebKitAccessibilityNavigationType;

void webkit_engine_accessibility_set_enabled(bool enabled);
bool webkit_engine_accessibility_move(int direction, bool headings_only);
bool webkit_engine_accessibility_move_to_type(int direction, WebKitAccessibilityNavigationType type);
bool webkit_engine_accessibility_activate(void);
bool webkit_engine_accessibility_is_text_control(void);
bool webkit_engine_accessibility_get_focus_bounds(float* x, float* y, float* width, float* height);
bool webkit_engine_accessibility_get_focus_summary(char* role, size_t role_capacity,
                                                     char* name, size_t name_capacity);
bool webkit_engine_accessibility_get_announcement(char* output, size_t capacity);

bool webkit_engine_popup_is_open(void);
unsigned int webkit_engine_popup_item_count(void);
int webkit_engine_popup_selected_item(void);
bool webkit_engine_popup_get_item(unsigned int index, char* text, size_t capacity,
                                  bool* enabled, bool* separator, bool* label);
void webkit_engine_popup_move(int direction);
void webkit_engine_popup_accept(void);
void webkit_engine_popup_cancel(void);
bool webkit_engine_accessibility_get_focus_description(char* output, size_t capacity);
bool webkit_engine_accessibility_get_focus_value(char* output, size_t capacity);
bool webkit_engine_accessibility_get_focus_state(char* output, size_t capacity);
bool webkit_engine_accessibility_get_focus_braille_label(char* output, size_t capacity);
bool webkit_engine_accessibility_get_focus_braille_role_description(char* output, size_t capacity);
bool webkit_engine_accessibility_get_focus_language(char* output, size_t capacity);
bool webkit_engine_accessibility_get_focus_link_url(char* output, size_t capacity);
bool webkit_engine_accessibility_get_focus_key_shortcuts(char* output, size_t capacity);
bool webkit_engine_accessibility_get_focus_selected_text(char* output, size_t capacity);
bool webkit_engine_accessibility_get_focus_invalid_status(char* output, size_t capacity);
bool webkit_engine_accessibility_get_focus_table_context(char* output, size_t capacity);

// True if WKC was successfully initialised and can render pages.
bool webkit_engine_available(void);

// Clean shutdown.
void webkit_engine_shutdown(void);

#ifdef __cplusplus
}
#endif
