// webkit_engine.cpp — WKC peer implementations + SDL integration
// All signatures match vendor/webkit-wiiu/include/wkc/wkc*.h exactly.

#include "webkit_engine.h"
#ifdef WKC_AVAILABLE
#include "font_data.h"

#include <SDL.h>
#include <SDL_ttf.h>

extern "C" {
#include <coreinit/time.h>
#include <coreinit/thread.h>
#include <coreinit/mutex.h>
}

#include <wkc/wkcbase.h>
#include <wkc/wkcpeer.h>   // defines wkcTimeoutProc, wkc_uint64, wkc_int64, all file/timer/thread peers
#include <wkc/wkcgpeer.h>  // defines fontPeerMalloc, fontPeerFree, wkcFontDrawTextPeer
#include <wkc/wkcmpeer.h>
#include <wkc/wkcmediapeer.h>
#include <wkc/wkcsocket.h>
#include <wkc/wkcheappeer.h>
#include <wkc/WKCWebView.h>
#include <wkc/WKCClientBuilders.h>
#include <wkc/helpers/ChromeClientIf.h>
#include <wkc/helpers/EditorClientIf.h>
#include <wkc/helpers/ContextMenuClientIf.h>
#include <wkc/helpers/DragClientIf.h>
#include <wkc/helpers/DropDownListClientIf.h>
#include <wkc/helpers/WKCString.h>
#include <wkc/helpers/WKCResourceError.h>


#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <unistd.h>
#include <math.h>

// ─── State ───────────────────────────────────────────────────────────────────

static const int MAX_WEBKIT_TABS = 8;

struct WebKitPage {
    WKC::WKCWebView* view { nullptr };
    unsigned char* pixels { nullptr };
    SDL_Texture* texture { nullptr };
    bool dirty { false };
    WKC::AccessibilityObject accessibility_focus;
    char accessibility_announcement[256] { };
    unsigned int accessibility_announcement_frames { 0 };
};

static bool           s_available = false;
static int            s_w = 1280, s_h = 720;
static SDL_Renderer*  s_renderer = nullptr;
static bool           s_webkit_initialized = false;
static WebKitPage     s_pages[MAX_WEBKIT_TABS] = {};
static int            s_page_count = 0;
static int            s_active_page = -1;
static bool           s_accessibility_enabled = false;

static WebKitPage* webkit_page_for_view(WKC::WKCWebView* view)
{
    if (!view)
        return nullptr;
    for (int i = 0; i < s_page_count; ++i) {
        if (s_pages[i].view == view)
            return &s_pages[i];
    }
    return nullptr;
}

static void refresh_accessibility_focus(WKC::WKCWebView* view)
{
    WebKitPage* page = webkit_page_for_view(view);
    if (!page)
        return;
    page->accessibility_focus = s_accessibility_enabled
        ? view->accessibilityFocusedObject()
        : WKC::AccessibilityObject();
    page->dirty = true;
}

// ─── Timer ───────────────────────────────────────────────────────────────────
// wkcTimeoutProc returns bool (from wkcpeer.h)

struct WKCTimer {
    wkcTimeoutProc proc;
    void*          data;
    unsigned int   fire_at;
    unsigned int   interval;
    bool           active;
    bool           wkc_wakeup;
    WKCTimer*      next;
};
static WKCTimer* s_timers     = nullptr;
static OSMutex   s_timer_mtx;
static bool      s_timer_init = false;
static unsigned int now_ms();

static void schedule_wkc_wakeup(unsigned int ms, void* data)
{
    if (!s_timer_init) {
        OSInitMutex(&s_timer_mtx);
        s_timer_init = true;
    }

    const bool cancel = ms == 0xFFFFFFFFu;
    OSLockMutex(&s_timer_mtx);

    // WebKit frequently reschedules a wake-up for the same client data. Reuse
    // its existing queue node instead of allocating another node on every
    // animation/network/timer update.
    for (WKCTimer* t = s_timers; t; t = t->next) {
        if (!t->wkc_wakeup || t->data != data)
            continue;

        if (cancel) {
            t->active = false;
        } else {
            t->fire_at = now_ms() + ms;
            t->active = true;
        }
        OSUnlockMutex(&s_timer_mtx);
        return;
    }

    if (cancel) {
        OSUnlockMutex(&s_timer_mtx);
        return;
    }

    auto* t = (WKCTimer*)calloc(1, sizeof(WKCTimer));
    if (t) {
        t->data = data;
        t->fire_at = now_ms() + ms;
        t->active = true;
        t->wkc_wakeup = true;
        t->next = s_timers;
        s_timers = t;
    }
    OSUnlockMutex(&s_timer_mtx);
}


static unsigned int now_ms() {
    return (unsigned int)OSTicksToMilliseconds(OSGetTick());
}

class WaveMemoryEventHandler final : public WKC::WKCMemoryEventHandler {
public:
    bool checkMemoryAvailability(unsigned int, bool) override { return true; }
    bool checkMemoryAllocatable(unsigned int, AllocationReason) override { return true; }
    void* notifyMemoryExhaust(unsigned int requested, unsigned int& allocated) override {
        allocated = requested;
        return malloc(requested);
    }
    void notifyMemoryAllocationError(unsigned int, AllocationReason) override {}
    void notifyCrash(const char*, int, const char*, const char*) override {}
    void notifyStackOverflow(bool, unsigned int, unsigned int, unsigned int,
                             void*, void*, void*, const char*, int, const char*) override {}
};

class WaveTimerEventHandler final : public WKC::WKCTimerEventHandler {
public:
    bool requestWakeUp(unsigned int ms, void* data) override {
        schedule_wkc_wakeup(ms, data);
        return true;
    }
};


/* Default embedder clients required to create and navigate a WKC page. */
// The legacy helper interfaces define several parameter/return types inside
// WKC without qualifying each occurrence in the interface declarations.
using namespace WKC;
class WaveChromeClient final : public WKC::ChromeClientIf {
public:
    explicit WaveChromeClient(WKC::WKCWebView* view)
        : m_view(view)
    {
    }

    void chromeDestroyed() override { }
    void setWindowRect(const WKCFloatRect&) override { }
    WKCFloatRect windowRect() override { WKCFloatRect rect{}; WKCFloatRect_SetXYWH(&rect, 0, 0, static_cast<float>(s_w), static_cast<float>(s_h)); return rect; }
    WKCFloatRect pageRect() override { WKCFloatRect rect{}; WKCFloatRect_SetXYWH(&rect, 0, 0, static_cast<float>(s_w), static_cast<float>(s_h)); return rect; }
    void focus() override { }
    void unfocus() override { }
    bool canTakeFocus(WKC::WKCFocusDirection) override { return false; }
    void takeFocus(WKC::WKCFocusDirection) override { }
    void focusedNodeChanged(WKC::Node*) override
    {
        refresh_accessibility_focus(m_view);
    }
    WKC::Page* createWindow(WKC::Frame*, const WKC::FrameLoadRequest&, const WKC::WindowFeatures&) override { return {}; }
    void show() override { }
    bool canRunModal() override { return false; }
    void runModal() override { }
    void setToolbarsVisible(bool) override { }
    bool toolbarsVisible() override { return {}; }
    void setStatusbarVisible(bool) override { }
    bool statusbarVisible() override { return {}; }
    void setScrollbarsVisible(bool) override { }
    bool scrollbarsVisible() override { return {}; }
    void setMenubarVisible(bool) override { }
    bool menubarVisible() override { return {}; }
    void setResizable(bool) override { }
    void addMessageToConsole(WKC::MessageSource, WKC::MessageType, WKC::MessageLevel, const WKC::String&, unsigned int, const WKC::String&) override { }
    bool canRunBeforeUnloadConfirmPanel() override { return false; }
    bool runBeforeUnloadConfirmPanel(const WKC::String&, WKC::Frame*) override { return false; }
    void closeWindowSoon() override { }
    void runJavaScriptAlert(WKC::Frame*, const WKC::String&) override { }
    bool runJavaScriptConfirm(WKC::Frame*, const WKC::String&) override { return false; }
    bool runJavaScriptPrompt(WKC::Frame*, const WKC::String&, const WKC::String&, WKC::String&) override { return false; }
    void setStatusbarText(const WKC::String&) override { }
    bool shouldInterruptJavaScript() override { return false; }
    void registerProtocolHandler(const WKC::String&, const WKC::String&, const WKC::String&, const WKC::String&) override { }
    WKCRect windowResizerRect() const override { return {}; }
    void repaint(const WKCRect&, bool, bool, bool) override { /* the selected page is repainted every frame */ }
    void invalidateContentsForSlowScroll(const WKCRect&, bool) override { /* the selected page is repainted every frame */ }
    void scroll(const WKCSize&, const WKCRect&, const WKCRect&) override { /* the selected page is repainted every frame */ }
    WKCPoint screenToWindow(const WKCPoint&) const override { return {}; }
    WKCRect windowToScreen(const WKCRect&) const override { return {}; }
    PlatformPageClient platformPageClient() const override { return {}; }
    void contentsSizeChanged(WKC::Frame*, const WKCSize&) const override { /* the selected page is repainted every frame */ }
    void scheduleAnimation() override { /* the selected page is repainted every frame */ }
    void scrollbarsModeDidChange() const override { }
    void mouseDidMoveOverElement(const WKC::HitTestResult&, unsigned) override { }
    void setToolTip(const WKC::String&, WKC::TextDirection) override { }
    void print(WKC::Frame*) override { }
    void exceededDatabaseQuota(WKC::Frame*, const WKC::String&) override { }
    void reachedMaxAppCacheSize(int64_t) override { }
    void reachedApplicationCacheOriginQuota(WKC::SecurityOrigin*, int64_t) override { }
    void runOpenPanel(WKC::Frame*, WKC::FileChooser*) override { }
    void enumerateChosenDirectory(WKC::FileChooser*) override { }
    void formStateDidChange(const WKC::Node*) override
    {
        refresh_accessibility_focus(m_view);
    }
    void elementDidFocus(const WKC::Node*) override
    {
        refresh_accessibility_focus(m_view);
    }
    void elementDidBlur(const WKC::Node*) override
    {
        refresh_accessibility_focus(m_view);
    }
    void postAccessibilityNotification(const WKC::AccessibilityObject& object,
                                       const WKC::String& notificationName) override
    {
        if (!s_accessibility_enabled || !object.isValid() || object.isSecureField())
            return;
        WKC::CString& eventName = notificationName.utf8();
        if (!eventName.data() || strcmp(eventName.data(), "LiveRegionChanged"))
            return;
        WebKitPage* page = webkit_page_for_view(m_view);
        if (!page)
            return;
        WKC::String announcement = object.announcementText();
        WKC::CString& text = announcement.utf8();
        if (!text.data() || text.length() <= 0)
            return;
        size_t length = static_cast<size_t>(text.length());
        if (length >= sizeof(page->accessibility_announcement))
            length = sizeof(page->accessibility_announcement) - 1;
        while (length && (static_cast<unsigned char>(text.data()[length]) & 0xC0) == 0x80)
            --length;
        memcpy(page->accessibility_announcement, text.data(), length);
        page->accessibility_announcement[length] = '\0';
        page->accessibility_announcement_frames = 240;
        page->dirty = true;
    }
    void postAccessibilityNodeTextChangeNotification(const WKC::AccessibilityObject&,
                                                       const WKC::String&,
                                                       unsigned,
                                                       const WKC::String&) override
    {
        refresh_accessibility_focus(m_view);
    }
    WKC::HTMLParserQuirks* createHTMLParserQuirks() override { return {}; }
    void setCursor(WKC::PlatformCursorHandle) override { }
    void dispatchViewportDataDidChange(const WKC::ViewportArguments&) override { }
    bool shouldUnavailablePluginMessageBeButton(int) const override { return false; }
    void unavailablePluginButtonClicked(WKC::Element*, int) const override { }
    void scrollRectIntoView(const WKCRect&) const override { }
    void focusedFrameChanged(WKC::Frame*) override { }
    WKC::KeyboardUIMode keyboardUIMode() override { return {}; }
    bool shouldRubberBandInDirection(WKC::ScrollDirection) const override { return false; }
    bool selectItemWritingDirectionIsNatural() override { return false; }
    bool selectItemAlignmentFollowsMenuWritingDirection() override { return false; }
    void numWheelEventHandlersChanged(unsigned) override { }
    void numTouchEventHandlersChanged(unsigned) override { }
    bool hasOpenedPopup() override { return false; }
    void populateVisitedLinks() override { }
    WKCFloatRect customHighlightRect(WKC::Node*, const WKC::String&, const WKCFloatRect&) override { return {}; }
    void paintCustomHighlight(WKC::Node*, const WKC::String&, const WKCFloatRect&, const WKCFloatRect&, bool, bool) override { }
    bool shouldReplaceWithGeneratedFileForUpload(const WKC::String&, WKC::String&) override { return false; }
    WKC::String generateReplacementFile(const WKC::String&) override { return WKC::String(); }
    void attachRootGraphicsLayer(WKC::Frame*, WKC::GraphicsLayer*) override { }
    void setNeedsOneShotDrawingSynchronization() override { /* the selected page is repainted every frame */ }
    void scheduleCompositingLayerSync() override { /* the selected page is repainted every frame */ }
    bool allowsAcceleratedCompositing() const override { return false; }
    CompositingTriggerFlags allowedCompositingTriggers() const override { return {}; }
    bool supportsFullscreenForNode(const WKC::Node*) override { return false; }
    void enterFullscreenForNode(WKC::Node*) override { }
    void exitFullscreenForNode(WKC::Node*) override { }
    bool requiresFullscreenForVideoPlayback() override { return false; }
    bool supportsFullScreenForElement(const WKC::Element*, bool) override { return false; }
    void enterFullScreenForElement(WKC::Element*) override { }
    void exitFullScreenForElement(WKC::Element*) override { }
    void notifyScrollerThumbIsVisibleInRect(const WKCRect&) override { }
    void recommendedScrollbarStyleDidChange(int) override { }
    void needTouchEvents(bool) override { }

private:
    WKC::WKCWebView* m_view;
};

class WaveEditorClient final : public WKC::EditorClientIf {
public:
    void pageDestroyed() override { }
    bool shouldDeleteRange(WKC::Range*) override { return true; }
    bool shouldShowDeleteInterface(WKC::HTMLElement*) override { return true; }
    bool smartInsertDeleteEnabled() override { return {}; }
    bool isSelectTrailingWhitespaceEnabled() override { return {}; }
    bool isContinuousSpellCheckingEnabled() override { return {}; }
    void toggleContinuousSpellChecking() override { }
    bool isGrammarCheckingEnabled() override { return {}; }
    void toggleGrammarChecking() override { }
    int spellCheckerDocumentTag() override { return {}; }
    bool shouldBeginEditing(WKC::Range*) override { return true; }
    bool shouldEndEditing(WKC::Range*) override { return true; }
    bool shouldInsertNode(WKC::Node*, WKC::Range*, WKC::EditorInsertAction) override { return true; }
    bool shouldInsertText(const WKC::String&, WKC::Range*, WKC::EditorInsertAction) override { return true; }
    bool shouldChangeSelectedRange(WKC::Range*, WKC::Range*, WKC::EAffinity, bool) override { return true; }
    bool shouldApplyStyle(WKC::CSSStyleDeclaration*, WKC::Range*) override { return true; }
    bool shouldMoveRangeAfterDelete(WKC::Range*, WKC::Range*) override { return true; }
    void didBeginEditing() override { }
    void respondToChangedContents() override { }
    void respondToChangedSelection(WKC::Frame*) override { }
    void didEndEditing() override { }
    void didWriteSelectionToPasteboard() override { }
    void didSetSelectionTypesForPasteboard() override { }
    void registerUndoStep(WKC::EditCommand*) override { }
    void registerRedoStep(WKC::EditCommand*) override { }
    void clearUndoRedoOperations() override { }
    bool canCopyCut(Frame*, bool) override { return false; }
    bool canPaste(Frame*, bool) override { return false; }
    bool canUndo() const override { return {}; }
    bool canRedo() const override { return {}; }
    void undo() override { }
    void redo() override { }
    void handleKeyboardEvent(WKC::KeyboardEvent*) override { }
    void handleInputMethodKeydown(WKC::KeyboardEvent*) override { }
    void textFieldDidBeginEditing(WKC::Element*) override { }
    void textFieldDidEndEditing(WKC::Element*) override { }
    void textDidChangeInTextField(WKC::Element*) override { }
    bool doTextFieldCommandFromEvent(WKC::Element*, WKC::KeyboardEvent*) override { return {}; }
    void textWillBeDeletedInTextField(WKC::Element*) override { }
    void textDidChangeInTextArea(WKC::Element*) override { }
    void updateSpellingUIWithGrammarString(const WKC::String&, const WKC::GrammarDetail&) override { }
    void updateSpellingUIWithMisspelledWord(const WKC::String&) override { }
    void showSpellingUI(bool) override { }
    bool spellingUIIsShowing() override { return {}; }
    void willSetInputMethodState() override { }
    void setInputMethodState(bool) override { }
};

class WaveContextMenuClient final : public WKC::ContextMenuClientIf {
public:
    void contextMenuDestroyed() override { }
    WKC::PlatformMenuDescription getCustomMenuFromDefaultItems(WKC::ContextMenu*) override { return nullptr; }
    void contextMenuItemSelected(WKC::ContextMenuItem*, const WKC::ContextMenu*) override { }
    void downloadURL(const WKC::URL&) override { }
    void searchWithGoogle(const WKC::Frame*) override { }
    void lookUpInDictionary(WKC::Frame*) override { }
    void speak(const WKC::String&) override { }
    void stopSpeaking() override { }
    bool isSpeaking() override { return false; }
};

class WaveDragClient final : public WKC::DragClientIf {
public:
    void willPerformDragDestinationAction(WKC::DragDestinationAction, WKC::DragData*) override { }
    void willPerformDragSourceAction(WKC::DragSourceAction, const WKCPoint&, WKC::DataTransfer*) override { }
    WKC::DragSourceAction dragSourceActionMaskForPoint(const WKCPoint&) override { return {}; }
    void startDrag(WKC::DragImageRef, const WKCPoint&, const WKCPoint&, WKC::DataTransfer*, WKC::Frame*, bool) override { }
};

class WaveDropDownListClient final : public WKC::DropDownListClientIf {
public:
    void show(const WKCRect&, WKC::FrameView*, int, WKC::PopupMenuClient *) override { }
    void hide(WKC::PopupMenuClient *) override { }
    void updateFromElement(WKC::PopupMenuClient *) override { }
};

class WaveClientBuilders final : public WKC::WKCClientBuilders {
public:
    WKC::ChromeClientIf* createChromeClient(WKC::WKCWebView* view) override { return new WaveChromeClient(view); }
    void deleteChromeClient(WKC::ChromeClientIf* client) override { delete static_cast<WaveChromeClient*>(client); }
    WKC::ContextMenuClientIf* createContextMenuClient(WKC::WKCWebView*) override { return new WaveContextMenuClient(); }
    void deleteContextMenuClient(WKC::ContextMenuClientIf* client) override { delete static_cast<WaveContextMenuClient*>(client); }
    WKC::DragClientIf* createDragClient(WKC::WKCWebView*) override { return new WaveDragClient(); }
    void deleteDragClient(WKC::DragClientIf* client) override { delete static_cast<WaveDragClient*>(client); }
    WKC::EditorClientIf* createEditorClient(WKC::WKCWebView*) override { return new WaveEditorClient(); }
    void deleteEditorClient(WKC::EditorClientIf* client) override { delete static_cast<WaveEditorClient*>(client); }
    WKC::InspectorClientIf* createInspectorClient(WKC::WKCWebView*) override { return nullptr; }
    void deleteInspectorClient(WKC::InspectorClientIf*) override {}
    WKC::DropDownListClientIf* createDropDownListClient(WKC::WKCWebView*) override { return new WaveDropDownListClient(); }
    void deleteDropDownListClient(WKC::DropDownListClientIf* client) override { delete static_cast<WaveDropDownListClient*>(client); }
    WKC::GeolocationClientIf* createGeolocationClient(WKC::WKCWebView*) override { return nullptr; }
    void deleteGeolocationClient(WKC::GeolocationClientIf*) override {}
    WKC::DeviceMotionClientIf* createDeviceMotionClient(WKC::WKCWebView*) override { return nullptr; }
    void deleteDeviceMotionClient(WKC::DeviceMotionClientIf*) override {}
    WKC::DeviceOrientationClientIf* createDeviceOrientationClient(WKC::WKCWebView*) override { return nullptr; }
    void deleteDeviceOrientationClient(WKC::DeviceOrientationClientIf*) override {}
    WKC::BackForwardClientIf* createBackForwardClient(WKC::WKCWebView*) override { return nullptr; }
    void deleteBackForwardClient(WKC::BackForwardClientIf*) override {}
    WKC::BatteryClientIf* createBatteryClient(WKC::WKCWebView*) override { return nullptr; }
    void deleteBatteryClient(WKC::BatteryClientIf*) override {}
};

static WaveMemoryEventHandler s_memory_event_handler;
static WaveTimerEventHandler s_timer_event_handler;
static WaveClientBuilders s_client_builders;

// ─── Thread ──────────────────────────────────────────────────────────────────

struct WKCThread {
    OSThread  ost;
    uint8_t*  stack;
    void*   (*fn)(void*);
    void*     arg;
    void*     result;
    const char* argv[1];
};

// The worker receives its own argument vector. A thread-local value set by the
// creator is not inherited by the new Wii U thread.
#define WKC_THREAD_SLOT ((OSThreadSpecificID)0)

static int thread_trampoline(int argc, void* argvRaw) {
    const char** argv = static_cast<const char**>(argvRaw);
    if (argc < 1 || !argv || !argv[0])
        return -1;
    WKCThread* t = (WKCThread*)(uintptr_t)strtoull(argv[0], nullptr, 16);
    if (!t)
        return -1;
    OSSetThreadSpecific(WKC_THREAD_SLOT, t);
    if (t->fn)
        t->result = t->fn(t->arg);
    return 0;
}

// ─── TLS ─────────────────────────────────────────────────────────────────────

#define TLS_KEYS  32
#define TLS_THRDS 16
struct TLSKey  { bool used; void(*dtor)(void*); };
struct ThrTLS  { void* thr; void* val[TLS_KEYS]; };
static TLSKey  s_tls_keys[TLS_KEYS] = {};
static ThrTLS  s_tls_thr[TLS_THRDS] = {};
static OSMutex s_tls_mtx;

static ThrTLS* tls_get(void* thr) {
    OSLockMutex(&s_tls_mtx);
    for (auto& t : s_tls_thr) if (t.thr==thr)  { OSUnlockMutex(&s_tls_mtx); return &t; }
    for (auto& t : s_tls_thr) if (!t.thr)       { t.thr=thr; OSUnlockMutex(&s_tls_mtx); return &t; }
    OSUnlockMutex(&s_tls_mtx);
    return nullptr;
}

// ─── Font / Offscreen ────────────────────────────────────────────────────────

struct WKCFont { TTF_Font* f; int size; };
struct WKCOff  { unsigned char* bmp; int rb, w, h; bool owned; };
static const unsigned char k_white[4] = {0xFF,0xFF,0xFF,0xFF};

// ─── UTF-16 → UTF-8 ──────────────────────────────────────────────────────────

static int u16_to_u8(const unsigned short* in, int len, char* out, int max) {
    int j=0;
    for (int i=0; i<len && j<max-4; i++) {
        unsigned short c=in[i];
        if      (c<0x80)  { out[j++]=(char)c; }
        else if (c<0x800) { out[j++]=0xC0|(c>>6); out[j++]=0x80|(c&0x3F); }
        else               { out[j++]=0xE0|(c>>12); out[j++]=0x80|((c>>6)&0x3F); out[j++]=0x80|(c&0x3F); }
    }
    out[j]='\0'; return j;
}

// =============================================================================
extern "C" {
// =============================================================================

// ── Timer ────────────────────────────────────────────────────────────────────

bool wkcTimerInitializePeer(bool(*)(unsigned int, void*)) {
    if (!s_timer_init) { OSInitMutex(&s_timer_mtx); s_timer_init=true; }
    return true;
}
void wkcTimerFinalizePeer(void)        {}
void wkcTimerForceTerminatePeer(void)  {}

void* wkcTimerNewPeer(void) {
    auto* t=(WKCTimer*)calloc(1,sizeof(WKCTimer));
    if (!t) return nullptr;
    OSLockMutex(&s_timer_mtx); t->next=s_timers; s_timers=t; OSUnlockMutex(&s_timer_mtx);
    return t;
}
void wkcTimerDeletePeer(void* p) {
    if (!p) return;
    auto* t=(WKCTimer*)p;
    OSLockMutex(&s_timer_mtx);
    t->active=false;
    WKCTimer** pp=&s_timers;
    while (*pp&&*pp!=t) pp=&(*pp)->next;
    if (*pp) *pp=t->next;
    OSUnlockMutex(&s_timer_mtx);
    free(t);
}
bool wkcTimerStartOneShotPeer(void* p, unsigned int ms, wkcTimeoutProc cb, void* d) {
    if (!p) return false;
    auto* t=(WKCTimer*)p;
    OSLockMutex(&s_timer_mtx);
    t->proc=cb; t->data=d; t->fire_at=now_ms()+ms; t->interval=0; t->active=true; t->wkc_wakeup=false;
    OSUnlockMutex(&s_timer_mtx);
    return true;
}
bool wkcTimerStartPeriodicPeer(void* p, unsigned int ms, wkcTimeoutProc cb, void* d) {
    if (!p) return false;
    auto* t=(WKCTimer*)p;
    OSLockMutex(&s_timer_mtx);
    t->proc=cb; t->data=d; t->fire_at=now_ms()+ms; t->interval=ms; t->active=true; t->wkc_wakeup=false;
    OSUnlockMutex(&s_timer_mtx);
    return true;
}
void wkcTimerCancelPeer(void* p)       { if (p) ((WKCTimer*)p)->active=false; }
void wkcTimerWakeUpPeer(void*)         {}
unsigned int wkcGetTickCountPeer(void) { return now_ms(); }

// ── Thread ───────────────────────────────────────────────────────────────────

bool wkcThreadInitializePeer(void) {
    OSInitMutex(&s_tls_mtx);
    return true;
}
void wkcThreadFinalizePeer(void)             {}
void wkcThreadForceTerminatePeer(void)       {}
void wkcThreadForceTerminateThreadsPeer(void){}
void wkcThreadForceTerminateExceptThreadsPeer(void){}

void* wkcThreadCreatePeer(void*(*fn)(void*), void* arg) {
    auto* t=(WKCThread*)calloc(1,sizeof(WKCThread));
    if (!t) return nullptr;
    t->fn=fn; t->arg=arg;
    t->stack=(uint8_t*)malloc(64*1024);
    if (!t->stack) { free(t); return nullptr; }

    char context[2 * sizeof(uintptr_t) + 1];
    snprintf(context, sizeof(context), "%llx",
             (unsigned long long)(uintptr_t)t);
    t->argv[0] = strdup(context);
    if (!t->argv[0]) {
        free(t->stack);
        free(t);
        return nullptr;
    }

    if (!OSCreateThread(&t->ost, thread_trampoline, 1, t->argv,
                        t->stack+64*1024, 64*1024, 16, OS_THREAD_ATTRIB_AFFINITY_ANY)) {
        free((void*)t->argv[0]);
        free(t->stack);
        free(t);
        return nullptr;
    }
    OSResumeThread(&t->ost);
    return t;
}
void* wkcThreadCreateForMultiCorePeer(void*(*fn)(void*), void* a) { return wkcThreadCreatePeer(fn,a); }

int wkcThreadJoinPeer(void* p, void** res) {
    if (!p) return -1;
    auto* t=(WKCThread*)p;
    OSJoinThread(&t->ost, nullptr);
    if (res) *res=t->result;
    free((void*)t->argv[0]);
    free(t->stack); free(t);
    return 0;
}
void wkcThreadDetachPeer(void* p)             { if (p) OSDetachThread(&((WKCThread*)p)->ost); }
void wkcThreadSetCurrentThreadNamePeer(const char* n) { if(n) OSSetThreadName(OSGetCurrentThread(),n); }
void* wkcThreadCurrentThreadPeer(void)        { return OSGetCurrentThread(); }
void* wkcThreadGetStackBasePeer(void*)        { return nullptr; }  // not accessible via WUT
unsigned int wkcThreadGetStackSizePeer(void*) { return 64*1024; }
void wkcThreadSetStackSizePeer(void*,unsigned int) {}
int  wkcThreadEqualPeer(void* a, void* b)     { return a==b ? 1 : 0; }
void wkcThreadSuspendPeer(void* t)            { if(t) OSSuspendThread((OSThread*)t); }
void wkcThreadResumePeer(void* t)             { if(t) OSResumeThread((OSThread*)t); }
void wkcThreadSuspendAllThreadsPeer(void)     {}
bool wkcThreadTimedSleepPeer(unsigned int ms) { OSSleepTicks(OSMillisecondsToTicks(ms)); return true; }
void wkcThreadYieldPeer(void)                 { OSYieldThread(); }
void wkcThreadSetMainThreadInfoPeer(void*,void*) {}
void* wkcThreadGetMainThreadPeer(void)        { return nullptr; }
bool wkcThreadIsSuspendedPeer(void*)          { return false; }
void wkcThreadSetMutexPeer(void*,void*)       {}
void* wkcThreadGetMutexPeer(void*)            { return nullptr; }
void wkcThreadSetCondPeer(void*,void*)        {}
void* wkcThreadGetCondPeer(void*)             { return nullptr; }
void wkcThreadStoreRegistersPeer(void*,int)   {}
int  wkcThreadStoreThreadRegistersPeer(void*,void*,int) { return 0; }
void* wkcThreadGetStackPointerPeer(const void*) { return nullptr; }
int  wkcThreadAtomicIncrementPeer(int volatile* v) { return ++(*v); }
int  wkcThreadAtomicDecrementPeer(int volatile* v) { return --(*v); }

int wkcThreadKeyNewPeer(void** out, void(*dtor)(void*)) {
    OSLockMutex(&s_tls_mtx);
    for (int i=0; i<TLS_KEYS; i++) {
        if (!s_tls_keys[i].used) {
            s_tls_keys[i]={true,dtor};
            *out=(void*)(uintptr_t)(i+1);
            OSUnlockMutex(&s_tls_mtx);
            return 0;
        }
    }
    OSUnlockMutex(&s_tls_mtx);
    return -1;
}
void wkcThreadKeyDeletePeer(void* k) {
    int i=(int)(uintptr_t)k-1;
    if (i>=0&&i<TLS_KEYS) { OSLockMutex(&s_tls_mtx); s_tls_keys[i]={false,nullptr}; OSUnlockMutex(&s_tls_mtx); }
}
void wkcThreadKeySetSpecificPeer(void* k, void* v) {
    int i=(int)(uintptr_t)k-1;
    if (i<0||i>=TLS_KEYS) return;
    if (auto* t=tls_get(OSGetCurrentThread())) t->val[i]=v;
}
void* wkcThreadKeyGetSpecificPeer(void* k) {
    int i=(int)(uintptr_t)k-1;
    if (i<0||i>=TLS_KEYS) return nullptr;
    auto* t=tls_get(OSGetCurrentThread());
    return t ? t->val[i] : nullptr;
}

// ── Memory ───────────────────────────────────────────────────────────────────

bool wkcMemoryInitializePeer(wkcPeerMallocProc,wkcPeerFreeProc,wkcPeerReallocProc){ return true; }
bool wkcMemoryIsInitializedPeer(void)    { return true; }
void wkcMemoryFinalizePeer(void)         {}
void wkcMemoryForceTerminatePeer(void)   {}
void wkcMemorySetNotifyNoMemoryProcPeer(void*(*)(unsigned int)){}
void wkcMemorySetNotifyMemoryAllocationErrorProcPeer(void(*)(unsigned int,int)){}
void wkcMemorySetNotifyCrashProcPeer(void(*)(const char*,int,const char*,const char*)){}
void wkcMemorySetNotifyStackOverflowProcPeer(void(*)(bool,unsigned int,unsigned int,unsigned int,void*,void*,void*,const char*,int,const char*)){}
void wkcMemorySetCheckAvailabilityProcPeer(bool(*)(unsigned int,bool)){}
void wkcMemorySetCheckMemoryAllocatableProcPeer(bool(*)(unsigned int,int)){}
void* wkcMemoryNotifyNoMemoryPeer(unsigned int)    { return nullptr; }
void  wkcMemorySetCrashReasonPeer(const char*,int,const char*,const char*){}
void  wkcMemoryNotifyCrashPeer(void)               {}
void  wkcMemoryNotifyStackOverflowPeer(bool,unsigned int,unsigned int,void*,const char*,int,const char*){}
bool  wkcMemoryIsStackOverflowPeer(unsigned int,unsigned int*,void**) { return false; }
bool  wkcMemoryCheckAvailabilityPeer(unsigned int)  { return true; }
void  wkcMemorySetAllocatingForSVGPeer(bool)        {}
void  wkcMemorySetAllocatingForImagesPeer(bool)     {}
void  wkcMemorySetAllocationForAnimatedImage(bool)  {}
bool  wkcMemoryIsAllocatingForSVGPeer(void)         { return false; }
int   wkcMemoryGetAllocationStatePeer(void)         { return 0; }
bool  wkcMemoryIsCrashingPeer(void)                 { return false; }
bool  wkcMemoryCheckMemoryAllocatablePeer(unsigned int,int){ return true; }
void  wkcMemoryNotifyMemoryAllocationErrorPeer(unsigned int,int){}
void  wkcMemoryRegisterGlobalObjPeer(volatile void*,int){}
size_t wkcMemoryGetPageSizePeer(void)               { return 4096; }
void  wkcMemorySetExecutablePeer(void*,size_t,bool) {}
void  wkcMemoryCacheFlushPeer(void*,size_t)         {}
void* wkcMemoryFillMem16Peer(void* d,unsigned short v,unsigned int n){
    auto* p=(unsigned short*)d; for(unsigned int i=0;i<n/2;i++) p[i]=v; return d;
}
unsigned short* wkcMemoryFillRange16Peer(unsigned short* d,unsigned short s,unsigned int x,unsigned int y,unsigned int w,unsigned int h,unsigned int v){
    for(unsigned int r=0;r<h;r++){auto* row=d+(y+r)*s+x;for(unsigned int c=0;c<w;c++)row[c]=(unsigned short)v;}return d;
}
void* wkcMemoryFillMem32Peer(void* d,unsigned int v,unsigned int n){
    auto* p=(unsigned int*)d; for(unsigned int i=0;i<n/4;i++) p[i]=v; return d;
}
unsigned int* wkcMemoryFillRange32Peer(unsigned int* d,unsigned int s,unsigned int x,unsigned int y,unsigned int w,unsigned int h,unsigned int v){
    for(unsigned int r=0;r<h;r++){auto* row=d+(y+r)*s+x;for(unsigned int c=0;c<w;c++)row[c]=v;}return d;
}
void* wkcMemoryMoveMemPeer(void* d,void* s,unsigned int n)        { return memmove(d,s,n); }
void* wkcMemoryCopyAlignedMemPeer(void* d,void* s,unsigned int n) { return memcpy(d,s,n); }

// ── File ─────────────────────────────────────────────────────────────────────
// Signatures match wkcpeer.h exactly: int usage, wkc_uint64, wkc_int64

void*      wkcFileFOpenPeer(int /*usage*/, const char* p, const char* m) { return fopen(p,m); }
int        wkcFileFClosePeer(void* f)                    { return fclose((FILE*)f); }
wkc_uint64 wkcFileFReadPeer(void* b, wkc_uint64 s, wkc_uint64 n, void* f) { return (wkc_uint64)fread(b,(size_t)s,(size_t)n,(FILE*)f); }
wkc_uint64 wkcFileFWritePeer(const void* b, wkc_uint64 s, wkc_uint64 n, void* f) { return (wkc_uint64)fwrite(b,(size_t)s,(size_t)n,(FILE*)f); }
int        wkcFileFSeekPeer(void* f, wkc_int64 o, int w) { return fseek((FILE*)f,(long)o,w); }
wkc_int64  wkcFileFTellPeer(void* f)                     { return (wkc_int64)ftell((FILE*)f); }
bool       wkcFileFEofPeer(void* f)                      { return feof((FILE*)f)!=0; }
char*      wkcFileFGetsPeer(char* s, int n, void* f)     { return fgets(s,n,(FILE*)f); }
int        wkcFileFPutsPeer(const char* s, void* f)      { return fputs(s,(FILE*)f); }
int        wkcFileFFlushPeer(void* f)                    { return fflush((FILE*)f); }
int        wkcFileFErrorPeer(void* f)                    { return ferror((FILE*)f); }
int        wkcFileAccessPeer(const char* p, int m)       { return access(p,m); }
bool       wkcFileUnlinkPeer(const char* p)              { return remove(p)==0; }
int        wkcFileStatPeer(const char* p, struct stat* s){ return stat(p,s); }
int        wkcFileErrnoPeer(void)                        { return errno; }

bool wkcFileMakeAllDirectoriesPeer(const char* path) {
    char t[512]; strncpy(t,path,511);
    for (char* p=t+1;*p;p++) if(*p=='/'){*p='\0';mkdir(t,0777);*p='/';}
    return mkdir(t,0777)==0||errno==EEXIST;
}
int wkcFilePathGetFileNamePeer(const char* p,char* out,int mx){
    const char* s=strrchr(p,'/'); s=s?s+1:p;
    strncpy(out,s,mx-1); return (int)strlen(out);
}
int wkcFilePathByAppendingComponentPeer(const char* p,const char* c,char* out,int mx){
    snprintf(out,mx,"%s/%s",p,c); return (int)strlen(out);
}
int wkcFileHomeDirectoryPathPeer(char* out,int mx){
    strncpy(out,"fs:/vol/external01/wiiu/apps/WaveBrowser",mx-1); return (int)strlen(out);
}
int  wkcFileListDirectoryPeer(const char*,const char*,char**,int,int){ return 0; }
int  wkcFileDirectoryNamePeer(const char* p,char* out,int mx){
    const char* s=strrchr(p,'/');
    if(!s){strncpy(out,".",mx-1);return 1;}
    int n=(int)(s-p);if(n>=mx)n=mx-1;
    strncpy(out,p,n);out[n]='\0';return n;
}
void* wkcFileOpenTemporaryFilePeer(const char* prefix,char* out,int mx){
    if (!out || mx <= 1) return nullptr;

    // WebKit uses temporary files for cache and intermediate resource data.
    // Return an actual open FILE* as required by the peer API; returning a
    // directory name with a null handle silently breaks those code paths.
    static unsigned int serial = 0;
    const char* dir = "fs:/vol/external01/wiiu/apps/WaveBrowser/tmp";
    (void)mkdir("fs:/vol/external01/wiiu/apps/WaveBrowser", 0777);
    (void)mkdir(dir, 0777);

    for (unsigned int attempt = 0; attempt < 32; ++attempt) {
        const unsigned int id = ++serial;
        const char* safePrefix = (prefix && prefix[0]) ? prefix : "wkc";
        int n = snprintf(out, (size_t)mx, "%s/%s-%08x.tmp", dir, safePrefix, id);
        if (n < 0 || n >= mx) {
            out[0] = '\0';
            return nullptr;
        }
        FILE* file = fopen(out, "w+b");
        if (file) return file;
        if (errno != EEXIST) break;
    }

    out[0] = '\0';
    return nullptr;
}
void* wkcFileOpenDirectoryPeer(int,const char*,const char*){ return nullptr; }
void  wkcFileCloseDirectoryPeer(void*)      {}
int   wkcFileReadDirectoryPeer(void*,char*,int){ return 0; }

bool wkcFileInitializePeer(void)     { return true; }
void wkcFileFinalizePeer(void)       {}
void wkcFileForceTerminatePeer(void) {}

// ── Debug ────────────────────────────────────────────────────────────────────

bool wkcDebugPrintInitializePeer(void)     { return true; }
void wkcDebugPrintFinalizePeer(void)       {}
void wkcDebugPrintForceTerminatePeer(void) {}
void wkcDebugPrintfPeer(const char* fmt,...){ va_list v;va_start(v,fmt);vprintf(fmt,v);va_end(v); }
void wkcDebugPutsPeer(const char* s)       { puts(s); }
int  wkcDebugGetBacktracePeer(void**,int)  { return 0; }
void wkcDebugPrintBacktracePeer(void**,int){}
void peerDebugPrintf(const char* fmt,...)  { va_list v;va_start(v,fmt);vprintf(fmt,v);va_end(v); }

// ── System ───────────────────────────────────────────────────────────────────

bool wkcSystemInitializePeer(void)  { return true; }
void wkcSystemFinalizePeer(void)    {}

static const unsigned short kPlatform[]={'W','i','i','U',0};
static const unsigned short kProduct[] ={'G','e','c','k','o',0};
static const unsigned short kVendor[]  ={'W','a','v','e','B','r','o','w','s','e','r',0};
static const unsigned short kLang[]    ={'e','n',0};
static const unsigned short kEmpty[]   ={0};
static const unsigned short kSubmit[]  ={'S','u','b','m','i','t',0};
static const unsigned short kReset[]   ={'R','e','s','e','t',0};
static const unsigned short kFile[]    ={'C','h','o','o','s','e',' ','F','i','l','e',0};

const unsigned short* wkcSystemGetNavigatorPlatformPeer(void)   { return kPlatform; }
const unsigned short* wkcSystemGetNavigatorProductPeer(void)    { return kProduct; }
const unsigned short* wkcSystemGetNavigatorProductSubPeer(void) { return kEmpty; }
const unsigned short* wkcSystemGetNavigatorVendorPeer(void)     { return kVendor; }
const unsigned short* wkcSystemGetNavigatorVendorSubPeer(void)  { return kEmpty; }
const unsigned short* wkcSystemGetLanguagePeer(void)            { return kLang; }
const unsigned short* wkcSystemGetButtonLabelSubmitPeer(void)   { return kSubmit; }
const unsigned short* wkcSystemGetButtonLabelResetPeer(void)    { return kReset; }
const unsigned short* wkcSystemGetButtonLabelFilePeer(void)     { return kFile; }
void wkcSystemSetNavigatorPlatformPeer(const unsigned short*)   {}
void wkcSystemSetNavigatorProductPeer(const unsigned short*)    {}
void wkcSystemSetNavigatorProductSubPeer(const unsigned short*) {}
void wkcSystemSetNavigatorVendorPeer(const unsigned short*)     {}
void wkcSystemSetNavigatorVendorSubPeer(const unsigned short*)  {}
void wkcSystemSetLanguagePeer(const unsigned short*)            {}
void wkcSystemSetButtonLabelSubmitPeer(const unsigned short*)   {}
void wkcSystemSetButtonLabelResetPeer(const unsigned short*)    {}
void wkcSystemSetButtonLabelFilePeer(const unsigned short*)     {}
bool wkcSystemSetSystemStringPeer(const unsigned char*,const unsigned char*){ return true; }
const unsigned char* wkcSystemGetSystemStringPeer(const unsigned char*)     { return nullptr; }

// ── SSL ──────────────────────────────────────────────────────────────────────
// WKC passes PEM data directly to these registration peers. Keep real opaque
// handles and expose the registered material through the OpenSSL pseudo-file
// hooks so libcurl/OpenSSL can actually load it for peer verification.

struct WaveSSLBlob {
    unsigned char* data;
    size_t length;
    WaveSSLBlob* next;
};
static WaveSSLBlob* s_root_cas = nullptr;
static WaveSSLBlob* s_crls = nullptr;
static OSMutex s_ssl_mtx;
static bool s_ssl_initialized = false;

static bool wave_ssl_has_pem_pair(const char* data, int length,
                                  const char* begin, const char* end)
{
    if (!data || length <= 0) return false;
    const size_t n = (size_t)length;
    const size_t beginLen = strlen(begin), endLen = strlen(end);
    bool hasBegin = false, hasEnd = false;
    for (size_t i = 0; i + beginLen <= n; ++i)
        if (!memcmp(data + i, begin, beginLen)) { hasBegin = true; break; }
    for (size_t i = 0; i + endLen <= n; ++i)
        if (!memcmp(data + i, end, endLen)) { hasEnd = true; break; }
    return hasBegin && hasEnd;
}

static void wave_ssl_delete_list(WaveSSLBlob*& head)
{
    while (head) {
        WaveSSLBlob* next = head->next;
        free(head->data);
        free(head);
        head = next;
    }
}

static void* wave_ssl_register_blob(WaveSSLBlob*& head, const char* data,
                                    int length, const char* begin, const char* end)
{
    if (!s_ssl_initialized || !wave_ssl_has_pem_pair(data, length, begin, end))
        return nullptr;
    WaveSSLBlob* blob = (WaveSSLBlob*)calloc(1, sizeof(WaveSSLBlob));
    if (!blob) return nullptr;
    blob->data = (unsigned char*)malloc((size_t)length);
    if (!blob->data) { free(blob); return nullptr; }
    memcpy(blob->data, data, (size_t)length);
    blob->length = (size_t)length;
    OSLockMutex(&s_ssl_mtx);
    blob->next = head;
    head = blob;
    OSUnlockMutex(&s_ssl_mtx);
    return blob;
}

static int wave_ssl_unregister_blob(WaveSSLBlob*& head, void* handle)
{
    if (!handle || !s_ssl_initialized) return -1;
    OSLockMutex(&s_ssl_mtx);
    WaveSSLBlob** cursor = &head;
    while (*cursor && *cursor != handle) cursor = &(*cursor)->next;
    WaveSSLBlob* found = *cursor;
    if (found) *cursor = found->next;
    OSUnlockMutex(&s_ssl_mtx);
    if (!found) return -1;
    free(found->data);
    free(found);
    return 0;
}

static bool wave_ssl_has_blobs(WaveSSLBlob* head)
{
    bool found;
    OSLockMutex(&s_ssl_mtx);
    found = head != nullptr;
    OSUnlockMutex(&s_ssl_mtx);
    return found;
}

bool wkcSSLInitializePeer(void)
{
    if (!s_ssl_initialized) {
        OSInitMutex(&s_ssl_mtx);
        s_root_cas = nullptr;
        s_crls = nullptr;
        s_ssl_initialized = true;
    }
    return true;
}
void wkcSSLFinalizePeer(void)
{
    if (!s_ssl_initialized) return;
    OSLockMutex(&s_ssl_mtx);
    wave_ssl_delete_list(s_root_cas);
    wave_ssl_delete_list(s_crls);
    OSUnlockMutex(&s_ssl_mtx);
    s_ssl_initialized = false;
}
void wkcSSLForceTerminatePeer(void) { wkcSSLFinalizePeer(); }

void* wkcSSLRegisterRootCAPeer(const char* cert, int length)
{
    return wave_ssl_register_blob(s_root_cas, cert, length,
        "-----BEGIN CERTIFICATE-----", "-----END CERTIFICATE-----");
}
int wkcSSLUnregisterRootCAPeer(void* handle)
{
    return wave_ssl_unregister_blob(s_root_cas, handle);
}
void wkcSSLRootCADeleteAllPeer(void)
{
    if (!s_ssl_initialized) return;
    OSLockMutex(&s_ssl_mtx);
    wave_ssl_delete_list(s_root_cas);
    OSUnlockMutex(&s_ssl_mtx);
}
void* wkcSSLRegisterCRLPeer(const char* crl, int length)
{
    return wave_ssl_register_blob(s_crls, crl, length,
        "-----BEGIN X509 CRL-----", "-----END X509 CRL-----");
}
int wkcSSLUnregisterCRLPeer(void* handle)
{
    return wave_ssl_unregister_blob(s_crls, handle);
}
void wkcSSLCRLDeleteAllPeer(void)
{
    if (!s_ssl_initialized) return;
    OSLockMutex(&s_ssl_mtx);
    wave_ssl_delete_list(s_crls);
    OSUnlockMutex(&s_ssl_mtx);
}

FILE* wkcOsslCertfOpenPeer(const char* path, const char* /*mode*/)
{
    if (!path || !s_ssl_initialized) return nullptr;
    // WKC's OpenSSL port passes pseudo-paths for the CA bundle and CRL file.
    // The CRL path is identifiable by its filename; all other supported
    // certificate pseudo-paths map to the registered root CA bundle.
    const char* leaf = strrchr(path, '/');
    if (!leaf) leaf = strrchr(path, ':');
    leaf = leaf ? leaf + 1 : path;
    bool isCRL = (strstr(leaf, "crl") || strstr(leaf, "CRL") ||
                  strstr(leaf, "Crl")) != nullptr;
    FILE* stream = tmpfile();
    if (!stream) return nullptr;

    OSLockMutex(&s_ssl_mtx);
    WaveSSLBlob* item = isCRL ? s_crls : s_root_cas;
    size_t written = 0;
    for (; item; item = item->next) {
        if (item->length && fwrite(item->data, 1, item->length, stream) != item->length) {
            written = 0;
            break;
        }
        written += item->length;
        if (fwrite("\n", 1, 1, stream) != 1) { written = 0; break; }
        ++written;
    }
    OSUnlockMutex(&s_ssl_mtx);
    if (!written || fflush(stream) != 0 || fseek(stream, 0, SEEK_SET) != 0) {
        fclose(stream);
        return nullptr;
    }
    return stream;
}
int   wkcOsslCertfClosePeer(FILE* f) { return f ? fclose(f) : EOF; }
size_t wkcOsslCertfReadPeer(void* b,size_t s,size_t n,FILE* f) { return (f && b && s && n) ? fread(b,s,n,f) : 0; }
size_t wkcOsslCertfWritePeer(const void* b,size_t s,size_t n,FILE* f) { return (f && b && s && n) ? fwrite(b,s,n,f) : 0; }
char* wkcOsslCertfGetsPeer(char* s,int n,FILE* f) { return (f && s && n > 0) ? fgets(s,n,f) : nullptr; }
size_t wkcOsslCertfFlushPeer(FILE* f) { return f ? (size_t)fflush(f) : (size_t)-1; }
int    wkcOsslCertfSeekPeer(FILE* f,long o,int w) { return f ? fseek(f,o,w) : -1; }
long   wkcOsslCertfTellPeer(FILE* f) { return f ? ftell(f) : -1; }
bool   wkcOsslCertfIsRegistPeer(void) { return wave_ssl_has_blobs(s_root_cas); }
bool   wkcOsslCRLIsRegistPeer(void) { return wave_ssl_has_blobs(s_crls); }

FILE*  wkcOsslRandFilefOpenPeer(const char* p,const char* m)         { return fopen(p,m); }
int    wkcOsslRandFilefClosePeer(FILE* f)                            { return fclose(f); }
int    wkcOsslRandFileStatPeer(const char* p,struct stat* s)         { return stat(p,s); }
size_t wkcOsslRandFilefReadPeer(void* b,size_t s,size_t n,FILE* f)  { return fread(b,s,n,f); }
size_t wkcOsslRandFilefWritePeer(const void* b,size_t s,size_t n,FILE* f){ return fwrite(b,s,n,f); }

int          wkcNetCheckCorrectIPAddressPeer(const char*) { return 1; }
unsigned int wkcRandomNumberPeer(void)            { return (unsigned int)rand(); }
int          wkcRandomNumbersPeer(unsigned char* b,int n){
    // Reject invalid requests instead of dereferencing a null buffer or
    // reporting a negative byte count as a successful result.
    if (n < 0 || (n > 0 && !b)) return -1;
    for (int i = 0; i < n; ++i) b[i] = (unsigned char)rand();
    return n;
}
unsigned int wkcRandomMaxPeer(void)               { return RAND_MAX; }

// ── PCAP ─────────────────────────────────────────────────────────────────────

bool wkcPCAPInitializePeer(const char*) { return true; }
void wkcPCAPFinalizePeer(void)          {}
void wkcPCAPForceTerminatePeer(void)    {}

// ── Pasteboard ───────────────────────────────────────────────────────────────

void wkcPasteboardCallbackSetPeer(const WKCPasteboardProcs*) {}
void wkcPasteboardClearPeer(void)                {}
void wkcPasteboardWriteHTMLPeer(const char*,int,const char*,int,const char*,int,bool){}
void wkcPasteboardWritePlainTextPeer(const char*,int) {}
void wkcPasteboardWriteURIPeer(const char*,int,const char*,int) {}
void wkcPasteboardWriteImagePeer(int,void*,int,void*,int,const WKCSize*) {}
int  wkcPasteboardReadHTMLPeer(char*,int)        { return 0; }
int  wkcPasteboardReadHTMLURIPeer(char*,int)     { return 0; }
int  wkcPasteboardReadPlainTextPeer(char*,int)   { return 0; }
bool wkcPasteboardIsFormatAvailablePeer(int)     { return false; }

// ── Misc ─────────────────────────────────────────────────────────────────────

const char* wkcGuessMIMETypeByContentPeer(const unsigned char*,size_t){ return "application/octet-stream"; }

// ── Font engine ──────────────────────────────────────────────────────────────
// fontPeerMalloc/fontPeerFree already typedef'd in wkcgpeer.h — do NOT redefine

bool wkcFontEngineInitializePeer(void*,int,fontPeerMalloc,fontPeerFree,bool){ return true; }
void wkcFontEngineFinalizePeer(void)       {}
void wkcFontEngineForceTerminatePeer(void) {}
bool wkcFontEngineCanSuspendPeer(void)     { return false; }
bool wkcFontEngineSupportsNonSpacingMarksPeer(void){ return false; }
bool wkcFontEngineCanSupportPeer(const unsigned char*,unsigned int){ return true; }
bool wkcFontEngineCanSupportByFormatNamePeer(const unsigned char*,unsigned int){ return true; }
int  wkcFontEngineRegisterSystemFontPeer(int,const unsigned char*,unsigned int){ return 0; }
int  wkcFontEngineRegisterFontPeer(int,const unsigned char*,unsigned int)      { return 1; }
void wkcFontEngineUnregisterFontPeer(int)  {}
void wkcFontEngineUnregisterFontsPeer()    {}
bool wkcFontEngineGetFamilyNamePeer(int,char* out,int mx){ strncpy(out,"Roboto",mx-1);return true; }
bool wkcFontEngineSetPrimaryFontPeer(int)  { return true; }
int  wkcFontEngineHeapSizePeer(void)       { return 0; }
bool wkcFontEngineSetFontScalePeer(int,float){ return true; }

void* wkcFontNewPeer(int size,int,bool,bool,bool,int,const char*){
    auto* f=(WKCFont*)malloc(sizeof(WKCFont));
    if (!f) return nullptr;
    f->size=size;
    f->f=TTF_OpenFontRW(SDL_RWFromConstMem(font_data,font_data_len),0,size);
    return f;
}
void* wkcFontNewCopyPeer(void* p){
    return p ? wkcFontNewPeer(((WKCFont*)p)->size,0,false,false,false,0,nullptr) : nullptr;
}
void wkcFontDeletePeer(void* p){ if(p){auto*f=(WKCFont*)p;TTF_CloseFont(f->f);free(f);} }
int  wkcFontSizeOfFontInstancePeer(void*)    { return sizeof(WKCFont); }
bool wkcFontCanScalePeer(void*)              { return true; }
bool wkcFontCanSupportDrawComplexPeer(void*) { return false; }
bool wkcFontCanTransformPeer(void*)          { return false; }
bool wkcFontIsEqualPeer(void* a,void* b){
    if(!a||!b) return a==b;
    return ((WKCFont*)a)->size==((WKCFont*)b)->size;
}
void wkcFontSetMatrixPeer(void*,float,float,float,float,float,float){}
int  wkcFontGetSizePeer(void* p)     { return p?((WKCFont*)p)->size:0; }
int  wkcFontGetAscentPeer(void* p)   { return (p&&((WKCFont*)p)->f)?TTF_FontAscent(((WKCFont*)p)->f):0; }
int  wkcFontGetDescentPeer(void* p)  { return (p&&((WKCFont*)p)->f)?-TTF_FontDescent(((WKCFont*)p)->f):0; }
int  wkcFontGetLineSpacingPeer(void* p){ return (p&&((WKCFont*)p)->f)?TTF_FontLineSkip(((WKCFont*)p)->f):0; }
int  wkcFontGetLineGapPeer(void* p)  {
    if(!p||!((WKCFont*)p)->f) return 0;
    return TTF_FontLineSkip(((WKCFont*)p)->f)-TTF_FontHeight(((WKCFont*)p)->f);
}
int wkcFontGetXHeightPeer(void* p)        { int w,h=0;if(p&&((WKCFont*)p)->f)TTF_SizeUTF8(((WKCFont*)p)->f,"x",&w,&h);return h; }
int wkcFontGetAverageCharWidthPeer(void* p){ int w=0,h;if(p&&((WKCFont*)p)->f)TTF_SizeUTF8(((WKCFont*)p)->f,"M",&w,&h);return w; }
int wkcFontGetMaxCharWidthPeer(void* p)   { int w=0,h;if(p&&((WKCFont*)p)->f)TTF_SizeUTF8(((WKCFont*)p)->f,"W",&w,&h);return w; }
bool wkcFontIsFixedFontPeer(void*)        { return false; }

int wkcFontGetTextWidthPeer(void* p,int,const unsigned short* str,int len,int* clip){
    if(!p||!str||!((WKCFont*)p)->f) return 0;
    char buf[512]; u16_to_u8(str,len,buf,512);
    int w=0,h; TTF_SizeUTF8(((WKCFont*)p)->f,buf,&w,&h);
    if(clip) *clip=w;
    return w;
}

// Exact signature from wkcgpeer.h line 460
int wkcFontDrawTextPeer(void* in_font, int /*flags*/,
                        const unsigned short* in_str, int in_strlen,
                        void* in_offscreen, const WKCSize* /*in_offscreensize*/,
                        int in_rowbytes, int /*in_fmt*/,
                        const WKCFloatRect* in_textbox, const WKCFloatRect* /*in_clip*/,
                        int /*in_drawingmode*/, unsigned int in_color, unsigned int /*strokecolor*/,
                        int /*strokestyle*/, float /*strokethickness*/, float /*zoomlevel*/)
{
    if (!in_font||!in_str||!in_offscreen||!((WKCFont*)in_font)->f) return 0;
    char buf[512]; u16_to_u8(in_str,in_strlen,buf,512);
    SDL_Color sc={(uint8_t)((in_color>>16)&0xFF),(uint8_t)((in_color>>8)&0xFF),(uint8_t)(in_color&0xFF),0xFF};
    SDL_Surface* surf=TTF_RenderUTF8_Blended(((WKCFont*)in_font)->f,buf,sc);
    if (!surf) return 0;
    int dx=in_textbox?(int)in_textbox->fPoint.fX:0;
    int dy=in_textbox?(int)in_textbox->fPoint.fY:0;
    SDL_LockSurface(surf);
    for (int y=0;y<surf->h;y++) {
        int by=dy+y; if(by<0||by>=s_h) continue;
        auto* sr=(uint8_t*)surf->pixels+y*surf->pitch;
        auto* dr=(uint8_t*)in_offscreen+by*in_rowbytes+dx*4;
        for (int x=0;x<surf->w;x++) {
            auto* s=sr+x*4; auto* d=dr+x*4;
            uint8_t a=s[3];
            d[0]=(uint8_t)(s[0]*a/255+d[0]*(255-a)/255);
            d[1]=(uint8_t)(s[1]*a/255+d[1]*(255-a)/255);
            d[2]=(uint8_t)(s[2]*a/255+d[2]*(255-a)/255);
            d[3]=255;
        }
    }
    SDL_UnlockSurface(surf);
    SDL_FreeSurface(surf);
    return in_strlen;
}

// ── Stock image ───────────────────────────────────────────────────────────────

const unsigned char* wkcStockImageGetBitmapPeer(int)               { return k_white; }
void wkcStockImageGetSizePeer(int,unsigned int* w,unsigned int* h)  { *w=1;*h=1; }
const WKCPoint* wkcStockImageGetLayoutPointsPeer(int)              { return nullptr; }
unsigned int wkcStockImageGetSkinColorPeer(int)                    { return 0xFFFFFFFF; }
float wkcStockImageGetSystemFontSizePeer(int)                      { return 13.f; }
const char* wkcStockImageGetSystemFontFamilyNamePeer(int)          { return "Roboto"; }
void wkcStockImageRegisterSkinPeer(const wkcSkin*)                 {}
const char* wkcStockImageGetDefaultStyleSheetPeer(void)            { return nullptr; }
const char* wkcStockImageGetQuirksStyleSheetPeer(void)             { return nullptr; }
const unsigned char* wkcStockImageGetPlatformResourceImagePeer(const char*,unsigned int* w,unsigned int* h)
{ *w=1;*h=1; return k_white; }

// ── Offscreen ────────────────────────────────────────────────────────────────
// WKCRect: { WKCPoint fPoint{fX,fY}; WKCSize fSize{fWidth,fHeight}; }

void* wkcOffscreenNewPeer(int,void* bmp,int rb,const WKCSize* sz){
    const int w=sz?sz->fWidth:s_w, h=sz?sz->fHeight:s_h;
    if(w<=0||h<=0||w>INT_MAX/4) return nullptr;
    const int stride=rb?rb:w*4;
    if(stride<w*4) return nullptr;
    const size_t bytes=(size_t)stride*(size_t)h;
    if(bytes/(size_t)h!=(size_t)stride) return nullptr;
    auto* o=(WKCOff*)calloc(1,sizeof(WKCOff));
    if(!o) return nullptr;
    o->w=w; o->h=h; o->rb=stride;
    if(bmp){o->bmp=(unsigned char*)bmp;o->owned=false;}
    else{o->bmp=(unsigned char*)malloc(bytes);o->owned=true;if(o->bmp)memset(o->bmp,0xFF,bytes);}
    if(!o->bmp){free(o);return nullptr;}
    return o;
}bool wkcOffscreenIsAcceleratedPeer(void*) { return false; }
void* wkcTextureNewPeer(const WKCSize*)   { return nullptr; }
void wkcTextureSetImagePeer(void*,void*)  {}
void wkcTextureClearImagePeer(void*,void*){}
void wkcOffscreenDeletePeer(void* p)      { if(p){auto*o=(WKCOff*)p;if(o->owned)free(o->bmp);free(o);} }
void wkcTextureDeletePeer(void*)          {}
void wkcOffscreenForceTerminatePeer(void) {}
void wkcOffscreenResizePeer(void* p,const WKCSize* sz){
    if(!p||!sz||sz->fWidth<=0||sz->fHeight<=0||sz->fWidth>INT_MAX/4) return;
    auto* o=(WKCOff*)p;
    const int stride=sz->fWidth*4;
    const size_t bytes=(size_t)stride*(size_t)sz->fHeight;
    if(bytes/(size_t)sz->fHeight!=(size_t)stride) return;
    unsigned char* next=(unsigned char*)malloc(bytes);
    if(!next) return;
    memset(next,0xFF,bytes);
    if(o->owned) free(o->bmp);
    o->bmp=next; o->w=sz->fWidth; o->h=sz->fHeight; o->rb=stride; o->owned=true;
}
void wkcOffscreenGetSizePeer(void* p,WKCSize* sz){
    if(p&&sz){sz->fWidth=((WKCOff*)p)->w;sz->fHeight=((WKCOff*)p)->h;}
}
void wkcOffscreenScrollPeer(void* p,const WKCRect* r,const WKCSize* d){
    // Clip source and translated destination before calculating any copy size.
    if(!p||!r||!d) return;
    auto* o=(WKCOff*)p;
    if(!o->bmp||o->w<=0||o->h<=0||o->rb<o->w*4) return;
    int rx=r->fPoint.fX, ry=r->fPoint.fY;
    int rw=r->fSize.fWidth, rh=r->fSize.fHeight;
    int dx=d->fWidth, dy=d->fHeight;
    if(rw<=0||rh<=0||(dx==0&&dy==0)) return;
    int sx0=rx<0?0:rx, sy0=ry<0?0:ry;
    int sx1=rx+rw, sy1=ry+rh;
    if(sx1>o->w) sx1=o->w;
    if(sy1>o->h) sy1=o->h;
    if(dx<0&&sx0 < -dx) sx0=-dx;
    if(dy<0&&sy0 < -dy) sy0=-dy;
    if(dx>0&&sx1>o->w-dx) sx1=o->w-dx;
    if(dy>0&&sy1>o->h-dy) sy1=o->h-dy;
    if(sx0>=sx1||sy0>=sy1) return;
    size_t bytes=(size_t)(sx1-sx0)*4;
    int y=dy>0?sy1-1:sy0, end=dy>0?sy0-1:sy1, step=dy>0?-1:1;
    for(;y!=end;y+=step){
        unsigned char* src=o->bmp+(size_t)y*o->rb+(size_t)sx0*4;
        unsigned char* dst=o->bmp+(size_t)(y+dy)*o->rb+(size_t)(sx0+dx)*4;
        if(dx>0){ for(size_t x=bytes;x>0;x-=4) memcpy(dst+x-4,src+x-4,4); }
        else if(dx<0){ for(size_t x=0;x<bytes;x+=4) memcpy(dst+x,src+x,4); }
        else memmove(dst,src,bytes);
    }
}
void wkcOffscreenSetOpticalZoomPeer(void*,float,const WKCFloatPoint*){}
void wkcOffscreenSetUseInterpolationForImagePeer(void*,bool){}
void wkcOffscreenSetUseAntiAliasForPolygonPeer(void*,bool)  {}
void* wkcOffscreenBitmapPeer(void* p,int* rb){
    if(!p) return nullptr;
    auto*o=(WKCOff*)p;
    if(rb) *rb=o->rb;
    if(!o->bmp||o->w<=0||o->h<=0||o->rb<o->w*4) return nullptr;
    // setOffscreen() receives the owning tab's framebuffer. Return that
    // buffer directly: copying into one global SDL surface would overwrite
    // another tab's pixels whenever its WebKit page paints.
    return o->bmp;
}

// =============================================================================
} // extern "C"
// =============================================================================

static WebKitPage* active_webkit_page()
{
    if (s_active_page < 0 || s_active_page >= s_page_count)
        return nullptr;
    return &s_pages[s_active_page];
}

static WKC::WKCWebView* active_webkit_view()
{
    WebKitPage* page = active_webkit_page();
    return page ? page->view : nullptr;
}

static void release_webkit_page(WebKitPage& page, bool had_focus)
{
    page.accessibility_focus = WKC::AccessibilityObject();
    page.accessibility_announcement[0] = '\0';
    page.accessibility_announcement_frames = 0;
    if (page.view) {
        if (had_focus)
            page.view->notifyFocusOut();
        page.view->setVisibilityState(WKC::WKCWebView::PageVisibilityStateHidden, false);
        WKC::WKCWebView::deleteWKCWebView(page.view);
        page.view = nullptr;
    }
    if (page.texture) {
        SDL_DestroyTexture(page.texture);
        page.texture = nullptr;
    }
    free(page.pixels);
    page.pixels = nullptr;
    page.dirty = false;
}

bool webkit_engine_init(int w, int h)
{
    if (w <= 0 || h <= 0)
        return false;
    if (s_webkit_initialized || s_page_count)
        webkit_engine_shutdown();

    s_w = w;
    s_h = h;
    for (int i = 0; i < MAX_WEBKIT_TABS; ++i)
        s_pages[i] = WebKitPage { };
    s_page_count = 0;
    s_active_page = -1;
    s_accessibility_enabled = false;

    // WKCWebKitInitialize initializes platform peers (including the SSL
    // registry) in its required order before creating WebCore networking.
    if (!WKC::WKCWebKitInitialize(nullptr, 0, nullptr, 0,
                                  s_memory_event_handler, s_timer_event_handler))
        return false;
    s_webkit_initialized = true;
    s_available = true;

    // A single WebKit runtime owns multiple independent WKCWebView/Page
    // instances. Each browser tab gets a separate page and backing surface.
    if (!webkit_engine_create_tab(0)) {
        webkit_engine_shutdown();
        return false;
    }
    webkit_engine_select_tab(0);
    return true;
}

bool webkit_engine_create_tab(int tab_index)
{
    if (!s_available || !s_webkit_initialized
        || tab_index != s_page_count
        || tab_index < 0 || tab_index >= MAX_WEBKIT_TABS)
        return false;

    // Check width/height arithmetic before allocating the RGBA framebuffer.
    if ((size_t)s_w > ((size_t)-1) / 4 / (size_t)s_h)
        return false;
    const size_t pixel_bytes = (size_t)s_w * (size_t)s_h * 4;

    WebKitPage page = {};
    page.pixels = static_cast<unsigned char*>(malloc(pixel_bytes));
    if (!page.pixels)
        return false;
    memset(page.pixels, 0xFF, pixel_bytes);

    page.view = WKC::WKCWebView::create(s_client_builders);
    if (!page.view) {
        free(page.pixels);
        return false;
    }

    WKC::WKCSize size = { s_w, s_h };
    if (!page.view->setOffscreen(WKC::EOffscreenFormatARGB8888,
                                 page.pixels, s_w * 4, size, size, true, &size, true)) {
        WKC::WKCWebView::deleteWKCWebView(page.view);
        free(page.pixels);
        return false;
    }

    page.view->setVisibilityState(WKC::WKCWebView::PageVisibilityStateHidden, false);
    if (s_accessibility_enabled)
        page.view->setAccessibilityEnabled(true);
    if (s_renderer) {
        page.texture = SDL_CreateTexture(s_renderer, SDL_PIXELFORMAT_ARGB8888,
                                         SDL_TEXTUREACCESS_STREAMING, s_w, s_h);
        if (!page.texture) {
            WKC::WKCWebView::deleteWKCWebView(page.view);
            free(page.pixels);
            return false;
        }
    }

    page.dirty = true;
    s_pages[tab_index] = page;
    ++s_page_count;
    return true;
}

void webkit_engine_select_tab(int tab_index)
{
    if (!s_available || tab_index < 0 || tab_index >= s_page_count
        || !s_pages[tab_index].view)
        return;
    if (s_active_page == tab_index)
        return;

    WebKitPage* previous = active_webkit_page();
    if (previous && previous->view) {
        WKC::AccessibilityObject previousAccessibilityFocus = previous->accessibility_focus;
        previous->view->notifyFocusOut();
        if (previousAccessibilityFocus.isValid())
            previous->accessibility_focus = previousAccessibilityFocus;
        previous->view->setVisibilityState(WKC::WKCWebView::PageVisibilityStateHidden, false);
    }

    s_active_page = tab_index;
    WebKitPage& next = s_pages[s_active_page];
    next.view->setVisibilityState(WKC::WKCWebView::PageVisibilityStateVisible, false);
    next.view->notifyFocusIn();
    next.dirty = true;
}

void webkit_engine_close_tab(int tab_index)
{
    if (!s_available || s_page_count <= 1
        || tab_index < 0 || tab_index >= s_page_count)
        return;

    const bool was_active = (tab_index == s_active_page);
    release_webkit_page(s_pages[tab_index], was_active);

    for (int i = tab_index; i < s_page_count - 1; ++i)
        s_pages[i] = s_pages[i + 1];

    --s_page_count;
    s_pages[s_page_count] = WebKitPage { };

    if (s_active_page > tab_index) {
        // The same active page moved left in the array; its WebKit state and
        // backing resources remain untouched.
        --s_active_page;
    } else if (was_active) {
        // The tab to the right becomes active, or the previous final tab when
        // the closed tab was at the end.
        s_active_page = -1;
        const int next_index = tab_index < s_page_count ? tab_index : s_page_count - 1;
        webkit_engine_select_tab(next_index);
    }
}

void webkit_engine_set_renderer(SDL_Renderer* ren)
{
    s_renderer = ren;
    if (!s_renderer)
        return;

    for (int i = 0; i < s_page_count; ++i) {
        WebKitPage& page = s_pages[i];
        if (!page.texture && page.view) {
            page.texture = SDL_CreateTexture(s_renderer, SDL_PIXELFORMAT_ARGB8888,
                                             SDL_TEXTUREACCESS_STREAMING, s_w, s_h);
            page.dirty = true;
        }
    }
}

void webkit_engine_navigate(const char* url)
{
    WKC::WKCWebView* view = active_webkit_view();
    WebKitPage* page = active_webkit_page();
    if (!url || !url[0] || !s_available || !view || !page)
        return;
    page->accessibility_focus = WKC::AccessibilityObject();
    page->accessibility_announcement[0] = '\0';
    page->accessibility_announcement_frames = 0;
    if (view->loadURLOrSearch(url))
        page->dirty = true;
}

bool webkit_engine_get_url(char* out_url, unsigned int out_size)
{
    if (!out_url || !out_size)
        return false;
    out_url[0] = '\0';

    WKC::WKCWebView* view = active_webkit_view();
    if (!s_available || !view)
        return false;
    const char* uri = view->uri();
    if (!uri || !uri[0])
        return false;

    strncpy(out_url, uri, out_size - 1);
    out_url[out_size - 1] = '\0';
    return true;
}

bool webkit_engine_can_go_back(void)
{
    WKC::WKCWebView* view = active_webkit_view();
    return s_available && view && view->canGoBack();
}

bool webkit_engine_can_go_forward(void)
{
    WKC::WKCWebView* view = active_webkit_view();
    return s_available && view && view->canGoForward();
}

void webkit_engine_go_back(void)
{
    WKC::WKCWebView* view = active_webkit_view();
    WebKitPage* page = active_webkit_page();
    if (s_available && view && page && view->canGoBack()) {
        view->goBack();
        page->dirty = true;
    }
}

void webkit_engine_go_forward(void)
{
    WKC::WKCWebView* view = active_webkit_view();
    WebKitPage* page = active_webkit_page();
    if (s_available && view && page && view->canGoForward()) {
        view->goForward();
        page->dirty = true;
    }
}

void webkit_engine_reload(void)
{
    WKC::WKCWebView* view = active_webkit_view();
    WebKitPage* page = active_webkit_page();
    if (s_available && view && page) {
        view->reload();
        page->dirty = true;
    }
}

void webkit_engine_tick(void)
{
    for (int i = 0; i < s_page_count; ++i) {
        WebKitPage& page = s_pages[i];
        if (page.accessibility_announcement_frames
            && !--page.accessibility_announcement_frames) {
            page.accessibility_announcement[0] = '\0';
            page.dirty = true;
        }
    }

    // Network callbacks and other worker completions are serialized through
    // WebCore's one process-wide main RunLoop, so pump it once for all tabs.
    if (s_webkit_initialized)
        WKC::WKCWebKitProcessEvents();

    if (s_timer_init) {
        const unsigned int now = now_ms();
        OSLockMutex(&s_timer_mtx);
        for (WKCTimer* t = s_timers; t; t = t->next) {
            if (!t->active || now < t->fire_at)
                continue;

            t->active = false;
            wkcTimeoutProc cb = t->proc;
            void* data = t->data;
            const unsigned int interval = t->interval;
            const bool wake_up = t->wkc_wakeup;
            if (interval) {
                t->fire_at = now + interval;
                t->active = true;
            }

            // A callback can schedule/cancel timers, so never invoke it while
            // holding the shared timer-list mutex.
            OSUnlockMutex(&s_timer_mtx);
            if (wake_up)
                WKC::WKCWebKitWakeUp(data);
            else if (cb)
                cb(data);
            OSLockMutex(&s_timer_mtx);
        }
        OSUnlockMutex(&s_timer_mtx);
    }

    if (!s_available)
        return;

    WKC::WKCWebKitWakeUp(nullptr);
    for (int i = 0; i < s_page_count; ++i) {
        WebKitPage& page = s_pages[i];
        if (page.view)
            page.view->notifyServiceScriptedAnimations();
    }

    // Only the selected tab is painted to its offscreen backing store. Every
    // other tab keeps its own page, document, JS heap and history in memory.
    WebKitPage* page = active_webkit_page();
    if (page && page->view) {
        WKC::WKCRect rect = { 0, 0, s_w, s_h };
        page->view->notifyPaintOffscreen(rect);
        page->dirty = true;
    }
}

void webkit_engine_draw(int cx, int cy, int cw, int ch)
{
    WebKitPage* page = active_webkit_page();
    if (!s_renderer || !page || !page->pixels || !page->view)
        return;

    if (!page->texture) {
        page->texture = SDL_CreateTexture(s_renderer, SDL_PIXELFORMAT_ARGB8888,
                                          SDL_TEXTUREACCESS_STREAMING, s_w, s_h);
        if (!page->texture)
            return;
    }

    if (page->dirty) {
        SDL_UpdateTexture(page->texture, nullptr, page->pixels, s_w * 4);
        page->dirty = false;
    }

    SDL_Rect src = { 0, 0, s_w, s_h };
    SDL_Rect dst = { cx, cy, cw, ch };
    SDL_RenderCopy(s_renderer, page->texture, &src, &dst);
}

void webkit_engine_input_text(const char* u)
{
    WKC::WKCWebView* view = active_webkit_view();
    if (!u || !view || !s_available) return;

    // Decode only when the entire UTF-8 sequence is present. Checking p[1]
    // and p[2] directly can read past the NUL terminator on truncated input.
    const unsigned char* p = reinterpret_cast<const unsigned char*>(u);
    size_t remaining = strlen(u);
    while (remaining) {
        unsigned int ch = *p;
        size_t consumed = 1;
        if (ch < 0x80) {
            // ASCII
        } else if (ch >= 0xC2 && ch <= 0xDF && remaining >= 2 &&
                   (p[1] & 0xC0) == 0x80) {
            ch = ((ch & 0x1F) << 6) | (p[1] & 0x3F);
            consumed = 2;
        } else if (ch >= 0xE0 && ch <= 0xEF && remaining >= 3 &&
                   (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
            ch = ((ch & 0x0F) << 12) | ((p[1] & 0x3F) << 6) | (p[2] & 0x3F);
            if (ch >= 0x800 && !(ch >= 0xD800 && ch <= 0xDFFF))
                consumed = 3;
            else
                ch = 0xFFFD;
        } else if (ch >= 0xF0 && ch <= 0xF4 && remaining >= 4 &&
                   (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 &&
                   (p[3] & 0xC0) == 0x80) {
            ch = ((ch & 0x07) << 18) | ((p[1] & 0x3F) << 12) |
                 ((p[2] & 0x3F) << 6) | (p[3] & 0x3F);
            if (ch >= 0x10000 && ch <= 0x10FFFF)
                consumed = 4;
            else
                ch = 0xFFFD;
        } else {
            // Malformed or truncated input: replace one byte and keep going.
            ch = 0xFFFD;
        }
        view->notifyKeyChar(ch);
        p += consumed;
        remaining -= consumed;
    }
}
void webkit_engine_scroll(int x, int y)
{
    WKC::WKCWebView* view = active_webkit_view();
    if (s_available && view)
        view->notifyScroll(x, y);
}

void webkit_engine_touch_down(int x, int y)
{
    WKC::WKCWebView* view = active_webkit_view();
    if (!s_available || !view)
        return;
    WKC::WKCPoint p = { x, y };
    view->notifyMouseDown(p, WKC::EMouseButtonLeft, WKC::EModifierNone);
}

void webkit_engine_touch_up(int x, int y)
{
    WKC::WKCWebView* view = active_webkit_view();
    if (!s_available || !view)
        return;
    WKC::WKCPoint p = { x, y };
    view->notifyMouseUp(p, WKC::EMouseButtonLeft, WKC::EModifierNone);
}

bool webkit_engine_available(void)
{
    return s_available;
}

void webkit_engine_shutdown(void)
{
    // Destroy every page before finalizing the single shared WebKit runtime.
    for (int i = 0; i < s_page_count; ++i)
        release_webkit_page(s_pages[i], i == s_active_page);
    for (int i = 0; i < MAX_WEBKIT_TABS; ++i)
        s_pages[i] = WebKitPage { };
    s_page_count = 0;
    s_active_page = -1;
    s_accessibility_enabled = false;

    if (s_webkit_initialized) {
        WKC::WKCWebKitFinalize();
        s_webkit_initialized = false;
    }
    // WKCWebKitFinalize owns the platform-peer shutdown sequence, including
    // releasing the SSL certificate registry.
    s_available = false;

    if (s_timer_init) {
        OSLockMutex(&s_timer_mtx);
        WKCTimer* t = s_timers;
        s_timers = nullptr;
        while (t) {
            WKCTimer* next = t->next;
            free(t);
            t = next;
        }
        OSUnlockMutex(&s_timer_mtx);
    }
}

void webkit_engine_key_down(int keycode)
{
    WKC::WKCWebView* view = active_webkit_view();
    if (!s_available || !view || keycode < 0 || keycode > 0xFF)
        return;

    // The public Wave API specifies browser/virtual-key codes, matching WKC::Key
    // values (for example Backspace=0x08, Enter=0x0D, arrows=0x25..0x28).
    // Do not pass raw SDL scancode-masked key symbols through this interface.
    view->notifyKeyPress(static_cast<WKC::Key>(keycode), WKC::EModifierNone, false);
}

void webkit_engine_key_up(int keycode)
{
    WKC::WKCWebView* view = active_webkit_view();
    if (!s_available || !view || keycode < 0 || keycode > 0xFF)
        return;
    view->notifyKeyRelease(static_cast<WKC::Key>(keycode), WKC::EModifierNone);
}


namespace {

static bool accessibility_object_is_navigable(const WKC::AccessibilityObject& object,
                                               bool headings_only)
{
    if (!object.isValid() || object.isIgnored() || object.isARIAHidden())
        return false;
    if (headings_only)
        return object.isHeading();
    return object.isWebArea() || object.isHeading() || object.isLandmark() ||
           object.isLink() || object.isImage() || object.isKeyboardFocusable() ||
           object.isTextControl() || object.isButton() || object.isCheckbox() ||
           object.isRadioButton() || object.isSwitch() || object.isList() ||
           object.isListItem() || object.isListBox() || object.isListBoxOption() ||
           object.isMenu() || object.isMenuBar() || object.isMenuItem() ||
           object.isProgressIndicator() || object.isSlider() || object.isSpinButton() ||
           object.isToggleButton() || object.isTabList() || object.isTabItem() ||
           object.isRadioGroup() || object.isComboBox() || object.isDateTime() ||
           object.isGrid() || object.isTree() || object.isTreeGrid() ||
           object.isTreeItem() || object.isToolbar() || object.isMeter() ||
           object.isPopUpButton() || object.isTable() || object.isTableRow() ||
           object.isTableCell() || object.isOutput();
}

static WKC::AccessibilityObject accessibility_next_in_tree(WKC::AccessibilityObject object)
{
    if (!object.isValid())
        return { };
    auto child = object.childAt(0);
    if (child.isValid())
        return child;
    for (unsigned depth = 0; depth < 4096 && object.isValid(); ++depth) {
        auto sibling = object.nextSibling();
        if (sibling.isValid())
            return sibling;
        object = object.parent();
    }
    return { };
}

static WKC::AccessibilityObject accessibility_previous_in_tree(WKC::AccessibilityObject object)
{
    if (!object.isValid())
        return { };
    auto previous = object.previousSibling();
    if (!previous.isValid())
        return object.parent();
    for (unsigned depth = 0; depth < 4096; ++depth) {
        unsigned count = previous.childCount();
        if (!count)
            return previous;
        auto last_child = previous.childAt(count - 1);
        if (!last_child.isValid())
            return previous;
        previous = last_child;
    }
    return previous;
}

static WKC::AccessibilityObject accessibility_last_descendant(WKC::AccessibilityObject object)
{
    for (unsigned depth = 0; depth < 4096 && object.isValid(); ++depth) {
        unsigned count = object.childCount();
        if (!count)
            break;
        auto last_child = object.childAt(count - 1);
        if (!last_child.isValid())
            break;
        object = last_child;
    }
    return object;
}

static void focus_accessibility_object(const WKC::AccessibilityObject& object)
{
    WebKitPage* page = active_webkit_page();
    if (!page || !object.isValid())
        return;
    if (object.canSetFocus() || object.isKeyboardFocusable() || object.isTextControl())
        object.setFocused(true);
    object.scrollToMakeVisible();
    page->accessibility_focus = object;
    page->dirty = true;
}

static bool copy_accessibility_string(const WKC::String& value,
                                      char* output, size_t capacity)
{
    if (!output || !capacity)
        return false;
    output[0] = '\0';
    WKC::CString& utf8 = value.utf8();
    if (!utf8.data() || utf8.length() <= 0)
        return false;
    size_t length = static_cast<size_t>(utf8.length());
    if (length >= capacity)
        length = capacity - 1;
    while (length && (static_cast<unsigned char>(utf8.data()[length]) & 0xC0) == 0x80)
        --length;
    if (!length)
        return false;
    for (size_t i = 0; i < length; ++i) {
        const unsigned char character = static_cast<unsigned char>(utf8.data()[i]);
        output[i] = (character == '\n' || character == '\r')
            ? ' ' : static_cast<char>(character);
    }
    output[length] = '\0';
    return true;
}

static void append_accessibility_state(char* output, size_t capacity, const char* state)
{
    if (!output || !capacity || !state || !state[0])
        return;
    size_t used = strlen(output);
    if (used >= capacity - 1)
        return;
    if (used) {
        const char separator[] = "; ";
        size_t count = sizeof(separator) - 1;
        if (count > capacity - used - 1)
            count = capacity - used - 1;
        memcpy(output + used, separator, count);
        used += count;
    }
    size_t count = strlen(state);
    if (count > capacity - used - 1)
        count = capacity - used - 1;
    memcpy(output + used, state, count);
    output[used + count] = '\0';
}

} // anonymous namespace

void webkit_engine_accessibility_set_enabled(bool enabled)
{
    s_accessibility_enabled = enabled;
    if (!s_available)
        return;
    for (int i = 0; i < s_page_count; ++i) {
        WebKitPage& page = s_pages[i];
        if (page.view)
            page.view->setAccessibilityEnabled(enabled);
        if (!enabled) {
            if (page.accessibility_focus.isValid())
                page.accessibility_focus.setFocused(false);
            page.accessibility_focus = WKC::AccessibilityObject();
            page.accessibility_announcement[0] = '\0';
            page.accessibility_announcement_frames = 0;
            page.dirty = true;
        }
    }
    if (enabled)
        refresh_accessibility_focus(active_webkit_view());
}

bool webkit_engine_accessibility_move(int direction, bool headings_only)
{
    WebKitPage* page = active_webkit_page();
    WKC::WKCWebView* view = active_webkit_view();
    if (!s_available || !s_accessibility_enabled || !page || !view || !direction)
        return false;
    auto root = view->accessibilityRootObject();
    if (!root.isValid())
        return false;

    WKC::AccessibilityObject cursor = page->accessibility_focus;
    bool include_cursor = false;
    if (!cursor.isValid()) {
        if (direction > 0)
            cursor = root;
        else {
            cursor = accessibility_last_descendant(root);
            include_cursor = true;
        }
    }
    for (unsigned visited = 0; visited < 16384; ++visited) {
        auto candidate = include_cursor ? cursor :
            (direction > 0 ? accessibility_next_in_tree(cursor)
                           : accessibility_previous_in_tree(cursor));
        include_cursor = false;
        if (!candidate.isValid())
            return false;
        cursor = candidate;
        if (accessibility_object_is_navigable(candidate, headings_only)) {
            focus_accessibility_object(candidate);
            return true;
        }
    }
    return false;
}

bool webkit_engine_accessibility_activate(void)
{
    WebKitPage* page = active_webkit_page();
    if (!s_available || !s_accessibility_enabled || !page ||
        !page->accessibility_focus.isValid())
        return false;
    page->accessibility_focus.setFocused(true);
    return page->accessibility_focus.press();
}

bool webkit_engine_accessibility_is_text_control(void)
{
    WebKitPage* page = active_webkit_page();
    return s_accessibility_enabled && page && page->accessibility_focus.isValid() &&
           (page->accessibility_focus.isTextControl() ||
            page->accessibility_focus.isEditableWebArea());
}

bool webkit_engine_accessibility_get_focus_bounds(float* x, float* y,
                                                   float* width, float* height)
{
    WebKitPage* page = active_webkit_page();
    if (!s_accessibility_enabled || !page || !page->accessibility_focus.isValid() ||
        !x || !y || !width || !height)
        return false;
    WKCFloatRect bounds = page->accessibility_focus.frame();
    if (!isfinite(bounds.fPoint.fX) || !isfinite(bounds.fPoint.fY) ||
        !isfinite(bounds.fSize.fWidth) || !isfinite(bounds.fSize.fHeight) ||
        bounds.fSize.fWidth <= 0 || bounds.fSize.fHeight <= 0)
        return false;
    *x = bounds.fPoint.fX;
    *y = bounds.fPoint.fY;
    *width = bounds.fSize.fWidth;
    *height = bounds.fSize.fHeight;
    return true;
}

bool webkit_engine_accessibility_get_focus_summary(char* role, size_t role_capacity,
                                                    char* name, size_t name_capacity)
{
    WebKitPage* page = active_webkit_page();
    if (!s_accessibility_enabled || !page || !page->accessibility_focus.isValid())
        return false;
    WKC::String role_name = page->accessibility_focus.ariaRoleDescription();
    if (!copy_accessibility_string(role_name, role, role_capacity))
        copy_accessibility_string(page->accessibility_focus.roleDescription(),
                                  role, role_capacity);
    copy_accessibility_string(page->accessibility_focus.accessibleName(),
                              name, name_capacity);
    return true;
}

bool webkit_engine_accessibility_get_focus_description(char* output, size_t capacity)
{
    WebKitPage* page = active_webkit_page();
    if (!s_accessibility_enabled || !page || !page->accessibility_focus.isValid() ||
        !output || !capacity)
        return false;
    if (copy_accessibility_string(page->accessibility_focus.description(), output, capacity))
        return true;
    return copy_accessibility_string(page->accessibility_focus.extendedDescription(),
                                     output, capacity);
}

bool webkit_engine_accessibility_get_focus_value(char* output, size_t capacity)
{
    WebKitPage* page = active_webkit_page();
    if (!s_accessibility_enabled || !page || !page->accessibility_focus.isValid() ||
        !output || !capacity)
        return false;
    output[0] = '\0';
    const WKC::AccessibilityObject& object = page->accessibility_focus;
    if (object.isSecureField()) {
        snprintf(output, capacity, "Secure input; value hidden");
        return true;
    }
    char value[192] = { };
    if (copy_accessibility_string(object.value(), value, sizeof(value))) {
        snprintf(output, capacity, "Value: %s", value);
        return true;
    }
    if (copy_accessibility_string(object.valueDescription(), value, sizeof(value))) {
        snprintf(output, capacity, "Value: %s", value);
        return true;
    }
    if (object.supportsRangeValue()) {
        snprintf(output, capacity, "Value: %.3g (%.3g to %.3g)",
                 object.rangeValue(), object.minimumRangeValue(),
                 object.maximumRangeValue());
        return true;
    }
    if (copy_accessibility_string(object.placeholderValue(), value, sizeof(value))) {
        snprintf(output, capacity, "Placeholder: %s", value);
        return true;
    }
    return false;
}

bool webkit_engine_accessibility_get_focus_state(char* output, size_t capacity)
{
    WebKitPage* page = active_webkit_page();
    if (!s_accessibility_enabled || !page || !page->accessibility_focus.isValid() ||
        !output || !capacity)
        return false;
    output[0] = '\0';
    const WKC::AccessibilityObject& object = page->accessibility_focus;
    if (!object.isEnabled())
        append_accessibility_state(output, capacity, "Disabled");
    if (object.isSecureField())
        append_accessibility_state(output, capacity, "Secure input");
    if (object.isCheckbox() || object.isRadioButton() || object.isSwitch()) {
        if (object.isIndeterminate())
            append_accessibility_state(output, capacity, "Mixed");
        else
            append_accessibility_state(output, capacity,
                                       object.isChecked() ? "Checked" : "Not checked");
    }
    if (object.isSelected())
        append_accessibility_state(output, capacity, "Selected");
    if (object.hasPopup())
        append_accessibility_state(output, capacity,
                                   object.isExpanded() ? "Expanded" : "Collapsed");
    else if (object.isExpanded())
        append_accessibility_state(output, capacity, "Expanded");
    if (object.isRequired())
        append_accessibility_state(output, capacity, "Required");
    if (object.isBusy())
        append_accessibility_state(output, capacity, "Busy");
    if (object.isPressed())
        append_accessibility_state(output, capacity, "Pressed");
    if (object.isMultiSelectable())
        append_accessibility_state(output, capacity, "Multiselectable");
    if (object.isModal())
        append_accessibility_state(output, capacity, "Modal");
    if (object.isVisited())
        append_accessibility_state(output, capacity, "Visited");
    if (object.isTextControl() && object.isEnabled() && !object.canSetValue())
        append_accessibility_state(output, capacity, "Not editable");
    if (object.isHeading() && object.headingLevel()) {
        char level[32] = { };
        snprintf(level, sizeof(level), "Heading level %u", object.headingLevel());
        append_accessibility_state(output, capacity, level);
    }
    if (object.posInSet() > 0 && object.setSize() > 0) {
        char position[48] = { };
        snprintf(position, sizeof(position), "Item %d of %d",
                 object.posInSet(), object.setSize());
        append_accessibility_state(output, capacity, position);
    }
    if (!output[0])
        snprintf(output, capacity, "No additional state");
    return true;
}

bool webkit_engine_accessibility_get_announcement(char* output, size_t capacity)
{
    WebKitPage* page = active_webkit_page();
    if (!output || !capacity)
        return false;
    output[0] = '\0';
    if (!s_accessibility_enabled || !page || !page->accessibility_announcement[0])
        return false;
    size_t length = strlen(page->accessibility_announcement);
    if (length >= capacity)
        length = capacity - 1;
    memcpy(output, page->accessibility_announcement, length);
    output[length] = '\0';
    return true;
}

#else

// Stub implementation used when the optional WebKit-WiiU/WKC library is not
// present. This keeps the main Wave Browser build working without WKC headers
// or a prebuilt static WebKit archive.

bool webkit_engine_init(int, int) { return true; }
bool webkit_engine_create_tab(int) { return true; }
void webkit_engine_select_tab(int) {}
void webkit_engine_close_tab(int) {}
bool webkit_engine_get_url(char* out_url, unsigned int out_size)
{
    if (out_url && out_size) out_url[0] = '\0';
    return false;
}
void webkit_engine_set_renderer(SDL_Renderer*) {}
void webkit_engine_navigate(const char*) {}
bool webkit_engine_can_go_back(void) { return false; }
bool webkit_engine_can_go_forward(void) { return false; }
void webkit_engine_go_back(void) {}
void webkit_engine_go_forward(void) {}
void webkit_engine_reload(void) {}
void webkit_engine_tick(void) {}
void webkit_engine_draw(int, int, int, int) {}
void webkit_engine_input_text(const char*) {}
void webkit_engine_scroll(int, int) {}
void webkit_engine_touch_down(int, int) {}
void webkit_engine_touch_up(int, int) {}
bool webkit_engine_available(void) { return false; }
void webkit_engine_shutdown(void) {}
void webkit_engine_key_down(int) {}
void webkit_engine_key_up(int) {}
void webkit_engine_accessibility_set_enabled(bool) {}
bool webkit_engine_accessibility_move(int, bool) { return false; }
bool webkit_engine_accessibility_activate(void) { return false; }
bool webkit_engine_accessibility_is_text_control(void) { return false; }
bool webkit_engine_accessibility_get_focus_bounds(float*, float*, float*, float*) { return false; }
bool webkit_engine_accessibility_get_focus_summary(char*, size_t, char*, size_t) { return false; }
bool webkit_engine_accessibility_get_focus_description(char*, size_t) { return false; }
bool webkit_engine_accessibility_get_focus_value(char*, size_t) { return false; }
bool webkit_engine_accessibility_get_focus_state(char*, size_t) { return false; }
bool webkit_engine_accessibility_get_announcement(char*, size_t) { return false; }

#endif
