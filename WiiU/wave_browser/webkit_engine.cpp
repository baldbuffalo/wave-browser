// webkit_engine.cpp — WKC peer implementations + SDL integration
// WKC API headers come from the matching WebKit-WiiU full-engine release artifact.

#include "webkit_engine.h"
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
#include <wkc/WKCWebView.h>
#include <wkc/WKCClientBuilders.h>
#include <wkc/helpers/ChromeClientIf.h>
#include <wkc/helpers/EditorClientIf.h>
#include <wkc/helpers/ContextMenuClientIf.h>
#include <wkc/helpers/DragClientIf.h>
#include <wkc/helpers/DropDownListClientIf.h>
#include <wkc/helpers/WKCPopupMenuClient.h>
#include <wkc/helpers/WKCString.h>

#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <dirent.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <unistd.h>
#include <math.h>

// WebCore's WKC event-loop bridge is part of the linked full WebKit engine.
// CurlRequest dispatches response/body callbacks through WTF's main RunLoop.
namespace WebCore {
void wkcRunLoopCycle();
}

// ─── State ───────────────────────────────────────────────────────────────────
static const int MAX_WEBKIT_TABS = 8;
struct WebKitPage {
    WKC::WKCWebView* view { nullptr };
    unsigned char* pixels { nullptr };
    SDL_Texture* texture { nullptr };
    bool dirty { false };
    char url[512] { };
    WKC::AccessibilityObject accessibility_focus;
    char accessibility_announcement[256] { };
    unsigned int accessibility_announcement_frames { 0 };
    WKC::PopupMenuClient* popup_menu_client { nullptr };
    int popup_selected_index { -1 };
};
static bool s_available = false;
static int s_w = 1280, s_h = 720;
static SDL_Renderer* s_renderer = nullptr;
static bool s_webkit_initialized = false;
static bool s_peers_initialized = false;
static WebKitPage s_pages[MAX_WEBKIT_TABS] = {};
static int s_page_count = 0;
static int s_active_page = -1;
static bool s_accessibility_enabled = false;
static char s_pending_url[512] = {};
static WebKitEngineTitleCallback s_title_callback = nullptr;
static char s_last_reported_title[256] = {};
static WKC::AccessibilityObject s_empty_accessibility_focus;
static char s_empty_announcement[256] = {};
static unsigned s_empty_announcement_frames = 0;
static WKC::PopupMenuClient* s_empty_popup_client = nullptr;
static int s_empty_popup_selected_index = -1;
static WebKitPage* active_webkit_page()
{
    return s_active_page >= 0 && s_active_page < s_page_count ? &s_pages[s_active_page] : nullptr;
}
static WKC::WKCWebView* active_webkit_view()
{
    WebKitPage* page = active_webkit_page();
    return page ? page->view : nullptr;
}
static WebKitPage* webkit_page_for_view(WKC::WKCWebView* view)
{
    if (!view) return nullptr;
    for (int i = 0; i < s_page_count; ++i)
        if (s_pages[i].view == view) return &s_pages[i];
    return nullptr;
}
static WebKitPage* webkit_page_for_buffer(const void* pixels)
{
    if (!pixels) return nullptr;
    for (int i = 0; i < s_page_count; ++i)
        if (s_pages[i].pixels == pixels) return &s_pages[i];
    return nullptr;
}
static void mark_page_dirty(WKC::WKCWebView* view)
{
    WebKitPage* page = webkit_page_for_view(view);
    if (page) page->dirty = true;
}
static WKC::AccessibilityObject& active_accessibility_focus()
{
    WebKitPage* page = active_webkit_page();
    return page ? page->accessibility_focus : s_empty_accessibility_focus;
}
static char* active_accessibility_announcement()
{
    WebKitPage* page = active_webkit_page();
    return page ? page->accessibility_announcement : s_empty_announcement;
}
static unsigned int& active_accessibility_announcement_frames()
{
    WebKitPage* page = active_webkit_page();
    return page ? page->accessibility_announcement_frames : s_empty_announcement_frames;
}
static WKC::PopupMenuClient*& active_popup_menu_client()
{
    WebKitPage* page = active_webkit_page();
    return page ? page->popup_menu_client : s_empty_popup_client;
}
static int& active_popup_selected_index()
{
    WebKitPage* page = active_webkit_page();
    return page ? page->popup_selected_index : s_empty_popup_selected_index;
}
static void set_accessibility_announcement(WebKitPage* page, const char* text, size_t length)
{
    if (!page)
        return;
    if (!text || !length) {
        page->accessibility_announcement[0] = '\0';
        page->accessibility_announcement_frames = 0;
        page->dirty = true;
        return;
    }
    if (length >= sizeof(page->accessibility_announcement))
        length = sizeof(page->accessibility_announcement) - 1;
    // Truncate only at a UTF-8 code point boundary.
    while (length && (static_cast<unsigned char>(text[length]) & 0xC0) == 0x80)
        --length;
    memcpy(page->accessibility_announcement, text, length);
    page->accessibility_announcement[length] = '\0';
    page->accessibility_announcement_frames = 240;
    page->dirty = true;
}
static void refresh_accessibility_focus(WKC::WKCWebView* view)
{
    WebKitPage* page = webkit_page_for_view(view);
    if (!page) return;
    page->accessibility_focus = s_accessibility_enabled ? view->accessibilityFocusedObject() : WKC::AccessibilityObject();
    page->dirty = true;
}
static void webkit_engine_report_page_title()
{
    WKC::WKCWebView* view = active_webkit_view();
    if (!view || !s_title_callback) return;
    const unsigned short* title = view->title();
    char utf8[sizeof(s_last_reported_title)] = {};
    size_t out = 0;
    if (title) for (size_t i = 0; title[i] && out + 4 < sizeof(utf8); ++i) {
        unsigned int cp = title[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && title[i + 1] >= 0xDC00 && title[i + 1] <= 0xDFFF)
            cp = 0x10000 + ((cp - 0xD800) << 10) + (title[++i] - 0xDC00);
        if (cp <= 0x7F) utf8[out++] = static_cast<char>(cp);
        else if (cp <= 0x7FF) { utf8[out++] = static_cast<char>(0xC0 | (cp >> 6)); utf8[out++] = static_cast<char>(0x80 | (cp & 0x3F)); }
        else if (cp <= 0xFFFF) { utf8[out++] = static_cast<char>(0xE0 | (cp >> 12)); utf8[out++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); utf8[out++] = static_cast<char>(0x80 | (cp & 0x3F)); }
        else { utf8[out++] = static_cast<char>(0xF0 | (cp >> 18)); utf8[out++] = static_cast<char>(0x80 | ((cp >> 12) & 0x3F)); utf8[out++] = static_cast<char>(0x80 | ((cp >> 6) & 0x3F)); utf8[out++] = static_cast<char>(0x80 | (cp & 0x3F)); }
    }
    utf8[out] = '\0';
    if (!strcmp(utf8, s_last_reported_title)) return;
    strncpy(s_last_reported_title, utf8, sizeof(s_last_reported_title) - 1);
    s_last_reported_title[sizeof(s_last_reported_title) - 1] = '\0';
    s_title_callback(s_last_reported_title);
}

namespace {
class WaveMemoryHandler final : public WKC::WKCMemoryEventHandler {
public:
    bool checkMemoryAvailability(unsigned int, bool) override { return true; }
    bool checkMemoryAllocatable(unsigned int, AllocationReason) override { return true; }
    void* notifyMemoryExhaust(unsigned int, unsigned int& allocated) override
    {
        allocated = 0;
        return nullptr;
    }
    void notifyMemoryAllocationError(unsigned int, AllocationReason) override {}
    void notifyCrash(const char* file, int line, const char* function, const char* assertion) override
    {
        fprintf(stderr, "WebKit-WiiU crash: %s:%d %s (%s)\n",
                file ? file : "?", line, function ? function : "?",
                assertion ? assertion : "?");
    }
    void notifyStackOverflow(bool, unsigned int, unsigned int, unsigned int,
                             void*, void*, void*, const char*, int, const char*) override {}
};

class WaveTimerHandler final : public WKC::WKCTimerEventHandler {
public:
    bool requestWakeUp(unsigned int, void*) override { return true; }
};

// WebCore creates and owns the native LocalFrameLoaderClient for each frame.
// Frame loading is deliberately not part of WKCClientBuilders.
// Native WKC peer clients. These are the platform-facing view, editor,
// context-menu, drag and popup clients. The LocalFrameLoaderClient remains
// entirely inside WebCore and is not a WKCClientBuilders extension.
using namespace WKC;

class WaveChromeClient final : public WKC::ChromeClientIf {
public:
    explicit WaveChromeClient(WKC::WKCWebView* view) : m_view(view) { }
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
    void postAccessibilityNotification(const WKC::AccessibilityObject& object,
                                       const WKC::String& notificationName) override
    {
        WebKitPage* page = webkit_page_for_view(m_view);
        if (!page || !s_accessibility_enabled || !object.isValid() || object.isSecureField())
            return;

        WKC::CString& eventName = notificationName.utf8();
        if (!eventName.data() || !eventName.length())
            return;

        if (!strcmp(eventName.data(), "LiveRegionChanged")) {
            WKC::String announcement = object.announcementText();
            WKC::CString& text = announcement.utf8();
            if (text.data() && text.length() > 0)
                set_accessibility_announcement(page, text.data(), static_cast<size_t>(text.length()));
            return;
        }

        // Preserve the important dynamic changes exposed by WebCore's AX tree.
        if (!strcmp(eventName.data(), "BrailleLabelChanged")) {
            WKC::String label = object.brailleLabel();
            WKC::CString& text = label.utf8();
            if (text.data() && text.length() > 0) {
                char message[256] = {};
                snprintf(message, sizeof(message), "Braille label: %.*s",
                         static_cast<int>(text.length()), text.data());
                set_accessibility_announcement(page, message, strlen(message));
            }
            return;
        }
        if (!strcmp(eventName.data(), "BrailleRoleDescriptionChanged")) {
            WKC::String role = object.brailleRoleDescription();
            WKC::CString& text = role.utf8();
            if (text.data() && text.length() > 0) {
                char message[256] = {};
                snprintf(message, sizeof(message), "Braille role: %.*s",
                         static_cast<int>(text.length()), text.data());
                set_accessibility_announcement(page, message, strlen(message));
            }
            return;
        }

        if (strcmp(eventName.data(), "FocusedUIElementChanged")
            && strcmp(eventName.data(), "ValueChanged")
            && strcmp(eventName.data(), "CheckedStateChanged")
            && strcmp(eventName.data(), "ExpandedChanged")
            && strcmp(eventName.data(), "SelectedTextChanged")
            && strcmp(eventName.data(), "SelectedChildrenChanged")
            && strcmp(eventName.data(), "InvalidStatusChanged")
            && strcmp(eventName.data(), "NameChanged")
            && strcmp(eventName.data(), "LabelChanged")
            && strcmp(eventName.data(), "RoleChanged")
            && strcmp(eventName.data(), "LanguageChanged")
            && strcmp(eventName.data(), "KeyShortcutsChanged")
            && strcmp(eventName.data(), "RequiredStatusChanged")
            && strcmp(eventName.data(), "DisabledStateChanged")
            && strcmp(eventName.data(), "ReadOnlyStatusChanged")
            && strcmp(eventName.data(), "URLChanged")
            && strcmp(eventName.data(), "LoadComplete")
            && strcmp(eventName.data(), "NewDocumentLoadComplete")
            && strcmp(eventName.data(), "FrameLoadComplete"))
            return;

        WKC::String accessibleName = object.accessibleName();
        WKC::CString& name = accessibleName.utf8();
        char message[256] = {};
        if (name.data() && name.length() > 0)
            snprintf(message, sizeof(message), "%s: %.*s", eventName.data(),
                     static_cast<int>(name.length()), name.data());
        else
            snprintf(message, sizeof(message), "%s", eventName.data());
        set_accessibility_announcement(page, message, strlen(message));
    }
    void postAccessibilityNodeTextChangeNotification(const WKC::AccessibilityObject& object,
                                                       const WKC::String& changeType,
                                                       unsigned offset,
                                                       const WKC::String& text) override
    {
        WebKitPage* page = webkit_page_for_view(m_view);
        if (!page || !s_accessibility_enabled || !object.isValid() || object.isSecureField())
            return;

        WKC::CString& kind = changeType.utf8();
        WKC::CString& changedText = text.utf8();
        char message[256] = {};
        const char* type = kind.data() ? kind.data() : "changed";
        if (changedText.data() && changedText.length() > 0
            && (!strcmp(type, "Inserted") || !strcmp(type, "Replaced"))) {
            snprintf(message, sizeof(message), "Text %s at %u: %.*s", type, offset + 1,
                     static_cast<int>(changedText.length()), changedText.data());
        } else {
            snprintf(message, sizeof(message), "Text %s at %u", type, offset + 1);
        }
        set_accessibility_announcement(page, message, strlen(message));
    }
    void postAccessibilityFrameLoadingEventNotification(const WKC::AccessibilityObject& object,
                                                          const WKC::String& eventName) override
    {
        WebKitPage* page = webkit_page_for_view(m_view);
        if (!page || !s_accessibility_enabled)
            return;

        WKC::CString& event = eventName.utf8();
        WKC::String accessibleName = object.isValid() ? object.accessibleName() : WKC::String();
        WKC::CString& name = accessibleName.utf8();
        char message[256] = {};
        if (name.data() && name.length() > 0)
            snprintf(message, sizeof(message), "Page %s: %.*s",
                     event.data() ? event.data() : "loading",
                     static_cast<int>(name.length()), name.data());
        else
            snprintf(message, sizeof(message), "Page %s",
                     event.data() ? event.data() : "loading");
        set_accessibility_announcement(page, message, strlen(message));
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
    void repaint(const WKCRect&, bool, bool, bool) override { mark_page_dirty(m_view); }
    void invalidateContentsForSlowScroll(const WKCRect&, bool) override { mark_page_dirty(m_view); }
    void scroll(const WKCSize&, const WKCRect&, const WKCRect&) override { mark_page_dirty(m_view); }
    WKCPoint screenToWindow(const WKCPoint&) const override { return {}; }
    WKCRect windowToScreen(const WKCRect&) const override { return {}; }
    PlatformPageClient platformPageClient() const override { return {}; }
    void contentsSizeChanged(WKC::Frame*, const WKCSize&) const override { mark_page_dirty(m_view); }
    void scheduleAnimation() override { mark_page_dirty(m_view); }
    void scrollbarsModeDidChange() const override { }
    void mouseDidMoveOverElement(const WKC::HitTestResult&, unsigned) override { }
    void setToolTip(const WKC::String&, WKC::TextDirection) override { }
    void print(WKC::Frame*) override { }
    void exceededDatabaseQuota(WKC::Frame*, const WKC::String&) override { }
    void reachedMaxAppCacheSize(int64_t) override { }
    void reachedApplicationCacheOriginQuota(WKC::SecurityOrigin*, int64_t) override { }
    void runOpenPanel(WKC::Frame*, WKC::FileChooser*) override { }
    void enumerateChosenDirectory(WKC::FileChooser*) override { }
    void formStateDidChange(const WKC::Node*) override { refresh_accessibility_focus(m_view); }
    void elementDidFocus(const WKC::Node*) override
    {
        refresh_accessibility_focus(m_view);
    }
    void elementDidBlur(const WKC::Node*) override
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
    bool hasOpenedPopup() override
    {
        WebKitPage* page = webkit_page_for_view(m_view);
        return page && page->popup_menu_client && page->popup_menu_client->listSize() > 0;
    }
    void populateVisitedLinks() override { }
    WKCFloatRect customHighlightRect(WKC::Node*, const WKC::String&, const WKCFloatRect&) override { return {}; }
    void paintCustomHighlight(WKC::Node*, const WKC::String&, const WKCFloatRect&, const WKCFloatRect&, bool, bool) override { }
    bool shouldReplaceWithGeneratedFileForUpload(const WKC::String&, WKC::String&) override { return false; }
    WKC::String generateReplacementFile(const WKC::String&) override { return WKC::String(); }
    void attachRootGraphicsLayer(WKC::Frame*, WKC::GraphicsLayer*) override { }
    void setNeedsOneShotDrawingSynchronization() override { mark_page_dirty(m_view); }
    void scheduleCompositingLayerSync() override { mark_page_dirty(m_view); }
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
    explicit WaveDropDownListClient(WKC::WKCWebView* view) : m_view(view) { }
    void show(const WKCRect&, WKC::FrameView*, int selected, WKC::PopupMenuClient* client) override
    {
        if (!client) return;
        WebKitPage* page = webkit_page_for_view(m_view);
        if (!page) return;
        page->popup_menu_client = client;
        const int count = client->listSize();
        page->popup_selected_index = selected;
        if (page->popup_selected_index < 0 || page->popup_selected_index >= count)
            page->popup_selected_index = client->selectedIndex();
        if (page->popup_selected_index < 0 || page->popup_selected_index >= count)
            page->popup_selected_index = 0;
        page->dirty = true;
    }

    void hide(WKC::PopupMenuClient* client) override
    {
        WebKitPage* page = webkit_page_for_view(m_view);
        if (page && client && page->popup_menu_client == client) {
            page->popup_menu_client = nullptr;
            page->popup_selected_index = -1;
            page->dirty = true;
        }
    }

    void updateFromElement(WKC::PopupMenuClient* client) override
    {
        WebKitPage* page = webkit_page_for_view(m_view);
        if (!client || !page || page->popup_menu_client != client)
            return;
        const int count = client->listSize();
        const int selected = client->selectedIndex();
        if (selected >= 0 && selected < count)
            page->popup_selected_index = selected;
        else if (page->popup_selected_index >= count)
            page->popup_selected_index = count > 0 ? count - 1 : -1;
        page->dirty = true;
    }
private:
    WKC::WKCWebView* m_view;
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
    WKC::DropDownListClientIf* createDropDownListClient(WKC::WKCWebView* view) override { return new WaveDropDownListClient(view); }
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


static WaveMemoryHandler s_memory_handler;
static WaveTimerHandler s_timer_handler;
static WaveClientBuilders s_client_builders;
}

// ─── Timer ───────────────────────────────────────────────────────────────────
// wkcTimeoutProc returns bool (from wkcpeer.h)

struct WKCTimer {
    wkcTimeoutProc proc;
    void*          data;
    unsigned int   fire_at;
    unsigned int   interval;
    bool           active;
    WKCTimer*      next;
};
static WKCTimer* s_timers     = nullptr;
static OSMutex   s_timer_mtx;
static bool      s_timer_init = false;

static unsigned int now_ms() {
    return (unsigned int)OSTicksToMilliseconds(OSGetTick());
}

// ─── Thread ──────────────────────────────────────────────────────────────────

struct WKCThread {
    OSThread  ost;
    uint8_t*  stack;
    void*   (*fn)(void*);
    void*     arg;
    void*     result;
    const char* argv[1];
};

// Store the thread context in the new thread's argv. Thread-specific storage
// belongs to the running thread, so setting it in the creator is incorrect.
#define WKC_THREAD_SLOT ((OSThreadSpecificID)0)

static int thread_trampoline(int argc, void* argvRaw) {
    const char** argv = static_cast<const char**>(argvRaw);
    if (argc < 1 || !argv || !argv[0]) return -1;
    WKCThread* t = (WKCThread*)(uintptr_t)strtoull(argv[0], nullptr, 16);
    if (!t) return -1;
    OSSetThreadSpecific(WKC_THREAD_SLOT, t);
    if (t->fn) t->result = t->fn(t->arg);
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
struct WKCOff  { unsigned char* bmp; int rb, w, h; bool owned; unsigned char* owner_pixels; };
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
    t->proc=cb; t->data=d; t->fire_at=now_ms()+ms; t->interval=0; t->active=true;
    OSUnlockMutex(&s_timer_mtx);
    return true;
}
bool wkcTimerStartPeriodicPeer(void* p, unsigned int ms, wkcTimeoutProc cb, void* d) {
    if (!p) return false;
    auto* t=(WKCTimer*)p;
    OSLockMutex(&s_timer_mtx);
    t->proc=cb; t->data=d; t->fire_at=now_ms()+ms; t->interval=ms; t->active=true;
    OSUnlockMutex(&s_timer_mtx);
    return true;
}
void wkcTimerCancelPeer(void* p) {
    if (!p || !s_timer_init) return;
    OSLockMutex(&s_timer_mtx);
    ((WKCTimer*)p)->active = false;
    OSUnlockMutex(&s_timer_mtx);
}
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
    // Pass the context as a hexadecimal string to avoid relying on the
    // creator's thread-specific storage being inherited by the worker.
    char context[2 * sizeof(uintptr_t) + 1];
    snprintf(context, sizeof(context), "%llx",
             (unsigned long long)(uintptr_t)t);
    t->argv[0] = strdup(context);
    if (!t->argv[0]) { free(t->stack); free(t); return nullptr; }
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
    if (!p || !out || mx <= 0) return 0;
    const char* s=strrchr(p,'/'); s=s?s+1:p;
    const size_t n=strlen(s);
    const size_t copy=n<(size_t)(mx-1)?n:(size_t)(mx-1);
    if (copy) memcpy(out,s,copy);
    out[copy]='\0';
    return (int)copy;
}
int wkcFilePathByAppendingComponentPeer(const char* p,const char* c,char* out,int mx){
    if (!p || !c || !out || mx <= 0) return 0;
    const int written=snprintf(out,(size_t)mx,"%s/%s",p,c);
    if (written < 0) { out[0]='\0'; return 0; }
    return written < mx ? written : mx-1;
}
int wkcFileHomeDirectoryPathPeer(char* out,int mx){
    static const char home[]="fs:/vol/external01/wiiu/apps/WaveBrowser";
    if (!out || mx <= 0) return 0;
    const size_t n=strlen(home);
    const size_t copy=n<(size_t)(mx-1)?n:(size_t)(mx-1);
    if (copy) memcpy(out,home,copy);
    out[copy]='\0';
    return (int)copy;
}
static bool wkc_filename_matches_filter(const char* name, const char* pattern)
{
    if (!pattern || !pattern[0] || !strcmp(pattern, "*"))
        return true;

    // Small glob matcher for the WKC filter contract: '*' matches any
    // sequence and '?' matches one character. No platform-specific fnmatch
    // dependency is required.
    const char* star = nullptr;
    const char* retry = nullptr;
    while (*name) {
        if (*pattern == '?' || *pattern == *name) {
            ++name;
            ++pattern;
        } else if (*pattern == '*') {
            star = pattern++;
            retry = name;
        } else if (star) {
            pattern = star + 1;
            name = ++retry;
        } else {
            return false;
        }
    }
    while (*pattern == '*')
        ++pattern;
    return *pattern == '\0';
}

int wkcFileListDirectoryPeer(const char* path, const char* filter,
                             char** entries, int maxEntryLength, int maxEntries)
{
    if (!path || !path[0] || !entries || maxEntryLength <= 0 || maxEntries < 0)
        return -1;
    if (maxEntries == 0)
        return 0;

    DIR* dir = opendir(path);
    if (!dir)
        return -1;

    const char* pattern = (filter && filter[0]) ? filter : nullptr;
    int count = 0;
    int readError = 0;
    errno = 0;

    for (;;) {
        struct dirent* entry = readdir(dir);
        if (!entry) {
            readError = errno;
            break;
        }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        // WKC callers provide a preallocated char buffer for each entry.
        // Support wildcard filters such as "*.html" instead of treating
        // the filter as a literal substring.
        if (!wkc_filename_matches_filter(entry->d_name, pattern))
            continue;

        const size_t nameLength = strlen(entry->d_name);
        if (nameLength >= (size_t)maxEntryLength) {
            readError = ENAMETOOLONG;
            break;
        }
        if (count >= maxEntries)
            break;

        if (!entries[count]) {
            readError = EINVAL;
            break;
        }
        memcpy(entries[count], entry->d_name, nameLength + 1);
        ++count;
    }

    closedir(dir);
    if (readError != 0 && count == 0) {
        errno = readError;
        return -1;
    }
    return count;
}
int  wkcFileDirectoryNamePeer(const char* p,char* out,int mx){
    if (!p || !out || mx <= 0) return 0;
    const char* s=strrchr(p,'/');
    if(!s){out[0]='.'; if(mx>1) out[1]='\0'; return 1;}
    size_t n=(size_t)(s-p);
    if(n>(size_t)(mx-1)) n=(size_t)(mx-1);
    if(n) memcpy(out,p,n);
    out[n]='\0';
    return (int)n;
}
void* wkcFileOpenTemporaryFilePeer(const char* prefix, char* out, int mx)
{
    if (!out || mx <= 0)
        return nullptr;
    out[0] = '\0';

    static unsigned int sequence = 0;
    const char* safePrefix = (prefix && prefix[0]) ? prefix : "wkc";
    char dirPath[160];
    int dirLength = snprintf(dirPath, sizeof(dirPath),
        "fs:/vol/external01/wiiu/apps/WaveBrowser/tmp");
    if (dirLength < 0 || (size_t)dirLength >= sizeof(dirPath))
        return nullptr;
    if (mkdir(dirPath, 0777) != 0 && errno != EEXIST)
        return nullptr;

    // Keep the caller's prefix to a basename so it cannot inject path
    // components into the temporary-file location.
    char basename[48];
    size_t j = 0;
    for (size_t i = 0; safePrefix[i] && j < sizeof(basename) - 1; ++i) {
        const unsigned char ch = (unsigned char)safePrefix[i];
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_')
            basename[j++] = (char)ch;
    }
    if (j == 0) {
        memcpy(basename, "wkc", 3);
        j = 3;
    }
    basename[j] = '\0';

    for (unsigned int attempt = 0; attempt < 32; ++attempt) {
        ++sequence;
        char candidate[256];
        int n = snprintf(candidate, sizeof(candidate), "%s/%s-%u-%u.tmp",
                         dirPath, basename, now_ms(), sequence);
        if (n < 0 || (size_t)n >= sizeof(candidate) ||
            (size_t)n >= (size_t)mx)
            return nullptr;

        // Avoid clobbering an existing temporary file from a previous run.
        struct stat st;
        if (stat(candidate, &st) == 0)
            continue;

        FILE* file = fopen(candidate, "w+b");
        if (!file) {
            if (errno == EEXIST)
                continue;
            return nullptr;
        }
        memcpy(out, candidate, (size_t)n + 1);
        return file;
    }
    return nullptr;
}
// WKC expects an opaque directory handle and a filename copied into the
// caller's buffer on each read. Use the platform C directory API rather than
// reporting an empty directory for every request.
void* wkcFileOpenDirectoryPeer(int, const char* path, const char*)
{
    if (!path || !path[0])
        return nullptr;
    return (void*)opendir(path);
}

void wkcFileCloseDirectoryPeer(void* handle)
{
    if (handle)
        closedir((DIR*)handle);
}

int wkcFileReadDirectoryPeer(void* handle, char* name, int maxLength)
{
    if (!handle || !name || maxLength <= 0)
        return -1;

    name[0] = '\\0';
    DIR* dir = (DIR*)handle;
    struct dirent* entry = nullptr;
    errno = 0;
    while ((entry = readdir(dir)) != nullptr) {
        // Skip the current and parent-directory entries; WebCore callers
        // should see real children, not traversal pseudo-entries.
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;

        const size_t length = strlen(entry->d_name);
        if (length >= (size_t)maxLength) {
            // Do not return a truncated name as if it were complete.
            errno = ENAMETOOLONG;
            return -1;
        }
        memcpy(name, entry->d_name, length + 1);
        return (int)length;
    }

    // A zero return indicates end-of-directory; distinguish an actual
    // directory read error with -1.
    return (errno == 0) ? 0 : -1;
}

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
    const int width = sz ? sz->fWidth : s_w;
    const int height = sz ? sz->fHeight : s_h;
    if (width <= 0 || height <= 0 || width > INT_MAX / 4)
        return nullptr;
    const int rowBytes = rb ? rb : width * 4;
    if (rowBytes < width * 4 || (size_t)height > SIZE_MAX / (size_t)rowBytes)
        return nullptr;

    auto* o = (WKCOff*)calloc(1, sizeof(WKCOff));
    if (!o)
        return nullptr;
    o->w = width;
    o->h = height;
    o->rb = rowBytes;
    if (bmp) {
        o->bmp = (unsigned char*)bmp;
        o->owned = false;
    } else {
        o->bmp = (unsigned char*)malloc((size_t)o->rb * (size_t)o->h);
        if (!o->bmp) {
            free(o);
            return nullptr;
        }
        o->owned = true;
        memset(o->bmp, 0xFF, (size_t)o->rb * (size_t)o->h);
    }
    // Remember the page whose setOffscreen() buffer was supplied by WebKit.
    // WKC can replace its internal bitmap during a resize.
    o->owner_pixels = bmp ? (unsigned char*)bmp : nullptr;
    return o;
}
bool wkcOffscreenIsAcceleratedPeer(void*) { return false; }
void* wkcTextureNewPeer(const WKCSize*)   { return nullptr; }
void wkcTextureSetImagePeer(void*,void*)  {}
void wkcTextureClearImagePeer(void*,void*){}
void wkcOffscreenDeletePeer(void* p)      { if(p){auto*o=(WKCOff*)p;if(o->owned)free(o->bmp);free(o);} }
void wkcTextureDeletePeer(void*)          {}
void wkcOffscreenForceTerminatePeer(void) {}
void wkcOffscreenResizePeer(void* p,const WKCSize* sz){
    if (!p || !sz || sz->fWidth <= 0 || sz->fHeight <= 0 ||
        sz->fWidth > INT_MAX / 4)
        return;
    auto* o = (WKCOff*)p;
    const int newRowBytes = sz->fWidth * 4;
    if ((size_t)sz->fHeight > SIZE_MAX / (size_t)newRowBytes)
        return;

    // Allocate before releasing the old bitmap. A failed resize must leave the
    // existing framebuffer usable instead of turning it into a null pointer.
    unsigned char* newBitmap = (unsigned char*)malloc((size_t)newRowBytes * (size_t)sz->fHeight);
    if (!newBitmap)
        return;
    memset(newBitmap, 0xFF, (size_t)newRowBytes * (size_t)sz->fHeight);

    if (o->owned)
        free(o->bmp);
    o->bmp = newBitmap;
    o->owned = true;
    o->w = sz->fWidth;
    o->h = sz->fHeight;
    o->rb = newRowBytes;
}
void wkcOffscreenGetSizePeer(void* p,WKCSize* sz){
    if(p&&sz){sz->fWidth=((WKCOff*)p)->w;sz->fHeight=((WKCOff*)p)->h;}
}
void wkcOffscreenScrollPeer(void* p,const WKCRect* r,const WKCSize* d){
    // Scroll only the requested rectangle and clip both source and destination
    // to the bitmap. Use 64-bit intermediates because caller-supplied rectangle
    // and delta values can overflow signed int before clipping.
    if (!p || !r || !d) return;
    auto* o = (WKCOff*)p;
    if (!o->bmp || o->w <= 0 || o->h <= 0 ||
        o->w > INT_MAX / 4 || o->rb < o->w * 4)
        return;

    const int64_t rx = r->fPoint.fX, ry = r->fPoint.fY;
    const int64_t rw = r->fSize.fWidth, rh = r->fSize.fHeight;
    const int64_t dx = d->fWidth, dy = d->fHeight;
    if (rw <= 0 || rh <= 0 || (!dx && !dy)) return;

    // Source pixels must be in bounds, as must their translated destination.
    int64_t sx0 = rx > 0 ? rx : 0;
    int64_t sy0 = ry > 0 ? ry : 0;
    int64_t sx1 = rx + rw;
    int64_t sy1 = ry + rh;
    if (sx0 < -dx) sx0 = -dx;
    if (sy0 < -dy) sy0 = -dy;
    if (sx1 > o->w) sx1 = o->w;
    if (sy1 > o->h) sy1 = o->h;
    if (sx1 > (int64_t)o->w - dx) sx1 = (int64_t)o->w - dx;
    if (sy1 > (int64_t)o->h - dy) sy1 = (int64_t)o->h - dy;
    if (sx0 < 0) sx0 = 0;
    if (sy0 < 0) sy0 = 0;
    if (sx0 >= sx1 || sy0 >= sy1) return;

    const size_t rowBytes = (size_t)(sx1 - sx0) * 4;
    if (dy > 0) {
        for (int64_t y = sy1 - 1; y >= sy0; --y) {
            const size_t src = (size_t)y * (size_t)o->rb + (size_t)sx0 * 4;
            const size_t dst = (size_t)(y + dy) * (size_t)o->rb + (size_t)(sx0 + dx) * 4;
            memmove(o->bmp + dst, o->bmp + src, rowBytes);
        }
    } else {
        for (int64_t y = sy0; y < sy1; ++y) {
            const size_t src = (size_t)y * (size_t)o->rb + (size_t)sx0 * 4;
            const size_t dst = (size_t)(y + dy) * (size_t)o->rb + (size_t)(sx0 + dx) * 4;
            memmove(o->bmp + dst, o->bmp + src, rowBytes);
        }
    }
}
void wkcOffscreenSetOpticalZoomPeer(void*,float,const WKCFloatPoint*){}
void wkcOffscreenSetUseInterpolationForImagePeer(void*,bool){}
void wkcOffscreenSetUseAntiAliasForPolygonPeer(void*,bool)  {}
void* wkcOffscreenBitmapPeer(void* p,int* rb){
    if(!p) return nullptr;
    auto* o=(WKCOff*)p;
    if(rb) *rb=o->rb;
    WebKitPage* owner = webkit_page_for_buffer(o->owner_pixels);
    if (owner && owner->pixels && o->w == s_w && o->h == s_h) {
        // Keep the browser-owned framebuffer stable even when WKC allocates a
        // replacement bitmap for this page during offscreen resizing.
        if (owner->pixels != o->bmp)
            memcpy(owner->pixels, o->bmp, (size_t)o->rb * (size_t)o->h);
        owner->dirty = true;
    }
    return o->bmp;
}

// =============================================================================
} // extern "C"
// =============================================================================

static void release_webkit_page(WebKitPage& page, bool had_focus)
{
    page.accessibility_focus=WKC::AccessibilityObject();
    page.accessibility_announcement[0]='\0';
    page.accessibility_announcement_frames=0;
    page.popup_menu_client=nullptr;
    page.popup_selected_index=-1;
    if(page.view) {
        if(had_focus) page.view->notifyFocusOut();
        page.view->setVisibilityState(WKC::WKCWebView::PageVisibilityStateHidden,false);
        WKC::WKCWebView::deleteWKCWebView(page.view);
        page.view=nullptr;
    }
    if(page.texture) { SDL_DestroyTexture(page.texture); page.texture=nullptr; }
    free(page.pixels); page.pixels=nullptr; page.dirty=false; page.url[0]='\0';
}
bool webkit_engine_init(int w,int h)
{
    if(w<=0||h<=0) return false;
    if(s_webkit_initialized||s_page_count||s_peers_initialized) webkit_engine_shutdown();
    if((size_t)w>SIZE_MAX/4/(size_t)h) return false;
    s_w=w;s_h=h;
    for(int i=0;i<MAX_WEBKIT_TABS;++i) s_pages[i]=WebKitPage { };
    s_page_count=0;s_active_page=-1;s_accessibility_enabled=false;
    wkcTimerInitializePeer(nullptr);
    wkcThreadInitializePeer();
    wkcMemoryInitializePeer(nullptr,nullptr,nullptr);
    wkcFileInitializePeer();
    wkcDebugPrintInitializePeer();
    wkcSystemInitializePeer();
    wkcSSLInitializePeer();
    wkcFontEngineInitializePeer(nullptr,0,nullptr,nullptr,false);
    s_peers_initialized=true;
    if(!WKC::WKCWebKitInitialize(nullptr,0,nullptr,0,s_memory_handler,s_timer_handler)) {
        fprintf(stderr,"WebKit-WiiU initialization failed\n");
        webkit_engine_shutdown(); return false;
    }
    s_webkit_initialized=true;s_available=true;
    if(!webkit_engine_create_tab(0)) {
        fprintf(stderr,"WebKit-WiiU could not create the initial tab\n");
        webkit_engine_shutdown(); return false;
    }
    webkit_engine_select_tab(0);
    if(s_pending_url[0]) {
        char pending[sizeof(s_pending_url)];
        strncpy(pending,s_pending_url,sizeof(pending)-1);
        pending[sizeof(pending)-1]='\0';s_pending_url[0]='\0';
        webkit_engine_navigate(pending);
    }
    return true;
}
bool webkit_engine_create_tab(int tab_index)
{
    if(!s_available||!s_webkit_initialized||tab_index!=s_page_count||tab_index<0||tab_index>=MAX_WEBKIT_TABS) return false;
    if((size_t)s_w>SIZE_MAX/4/(size_t)s_h) return false;
    const size_t pixelBytes=(size_t)s_w*(size_t)s_h*4;
    WebKitPage page={};
    page.pixels=(unsigned char*)malloc(pixelBytes);
    if(!page.pixels) return false;
    memset(page.pixels,0xFF,pixelBytes);
    page.view=WKC::WKCWebView::create(s_client_builders);
    if(!page.view) { free(page.pixels);return false; }
    WKCSize offscreen={};offscreen.fWidth=s_w;offscreen.fHeight=s_h;
    if(!page.view->setOffscreen(WKC::EOffscreenFormatARGB8888,page.pixels,s_w*4,offscreen,offscreen,true,&offscreen,true)) {
        WKC::WKCWebView::deleteWKCWebView(page.view);free(page.pixels);return false;
    }
    page.view->setVisibilityState(WKC::WKCWebView::PageVisibilityStateHidden,false);
    if(s_accessibility_enabled) page.view->setAccessibilityEnabled(true);
    if(s_renderer) {
        page.texture=SDL_CreateTexture(s_renderer,SDL_PIXELFORMAT_ARGB8888,SDL_TEXTUREACCESS_STREAMING,s_w,s_h);
        if(!page.texture) { WKC::WKCWebView::deleteWKCWebView(page.view);free(page.pixels);return false; }
    }
    page.dirty=true;s_pages[tab_index]=page;++s_page_count;return true;
}
void webkit_engine_select_tab(int tab_index)
{
    if(!s_available||tab_index<0||tab_index>=s_page_count||!s_pages[tab_index].view||s_active_page==tab_index) return;
    WebKitPage* previous=active_webkit_page();
    if(previous&&previous->view) {
        previous->view->notifyFocusOut();
        previous->view->setVisibilityState(WKC::WKCWebView::PageVisibilityStateHidden,false);
    }
    s_active_page=tab_index;
    WebKitPage& next=s_pages[s_active_page];
    next.view->setVisibilityState(WKC::WKCWebView::PageVisibilityStateVisible,false);
    next.view->notifyFocusIn();next.dirty=true;
    s_last_reported_title[0]='\0';
}
void webkit_engine_close_tab(int tab_index)
{
    if(!s_available||s_page_count<=1||tab_index<0||tab_index>=s_page_count) return;
    if(tab_index==s_active_page&&webkit_engine_popup_is_open()) webkit_engine_popup_cancel();
    const bool wasActive=tab_index==s_active_page;
    release_webkit_page(s_pages[tab_index],wasActive);
    for(int i=tab_index;i<s_page_count-1;++i)s_pages[i]=s_pages[i+1];
    --s_page_count;s_pages[s_page_count]=WebKitPage { };
    if(s_active_page>tab_index)--s_active_page;
    else if(wasActive){s_active_page=-1;webkit_engine_select_tab(tab_index<s_page_count?tab_index:s_page_count-1);}
}
void webkit_engine_set_renderer(SDL_Renderer* ren)
{
    s_renderer=ren;if(!s_renderer)return;
    for(int i=0;i<s_page_count;++i) {
        WebKitPage& page=s_pages[i];
        if(!page.texture&&page.view) {
            page.texture=SDL_CreateTexture(s_renderer,SDL_PIXELFORMAT_ARGB8888,SDL_TEXTUREACCESS_STREAMING,s_w,s_h);
            page.dirty=true;
        }
    }
}
void webkit_engine_set_title_callback(WebKitEngineTitleCallback callback)
{
    s_title_callback=callback;s_last_reported_title[0]='\0';
}
void webkit_engine_navigate(const char* url)
{
    if(!url||!url[0])return;
    WKC::WKCWebView* view=active_webkit_view();WebKitPage* page=active_webkit_page();
    if(!view||!page||!s_available) {
        strncpy(s_pending_url,url,sizeof(s_pending_url)-1);s_pending_url[sizeof(s_pending_url)-1]='\0';return;
    }
    page->accessibility_focus=WKC::AccessibilityObject();
    page->accessibility_announcement[0]='\0';page->accessibility_announcement_frames=0;
    page->popup_menu_client=nullptr;page->popup_selected_index=-1;
    strncpy(page->url,url,sizeof(page->url)-1);page->url[sizeof(page->url)-1]='\0';
    s_last_reported_title[0]='\0';
    if(view->loadURLOrSearch(url))page->dirty=true;
    else fprintf(stderr,"WebKit-WiiU rejected navigation URL: %s\n",url);
}
bool webkit_engine_get_url(char* out_url,unsigned int out_size)
{
    if(!out_url||!out_size)return false;out_url[0]='\0';
    WKC::WKCWebView* view=active_webkit_view();
    if(!s_available||!view)return false;
    const char* uri=view->uri();if(!uri||!uri[0])return false;
    strncpy(out_url,uri,out_size-1);out_url[out_size-1]='\0';return true;
}
bool webkit_engine_can_go_back(void)
{
    WKC::WKCWebView* view=active_webkit_view();return s_available&&view&&view->canGoBack();
}
bool webkit_engine_can_go_forward(void)
{
    WKC::WKCWebView* view=active_webkit_view();return s_available&&view&&view->canGoForward();
}
bool webkit_engine_go_back(void)
{
    WKC::WKCWebView* view=active_webkit_view();return s_available&&view&&view->canGoBack()&&view->goBack();
}
bool webkit_engine_go_forward(void)
{
    WKC::WKCWebView* view=active_webkit_view();return s_available&&view&&view->canGoForward()&&view->goForward();
}
void webkit_engine_reload(void)
{
    WKC::WKCWebView* view=active_webkit_view();if(s_available&&view)view->reload();
}
void webkit_engine_tick(void)
{
    for(int i=0;i<s_page_count;++i) {
        WebKitPage& page=s_pages[i];
        if(page.accessibility_announcement_frames&&!--page.accessibility_announcement_frames) {
            page.accessibility_announcement[0]='\0';page.dirty=true;
        }
    }
    if(s_webkit_initialized)WebCore::wkcRunLoopCycle();
    if(!s_available)return;
    WKC::WKCWebKitWakeUp(nullptr);
    for(int i=0;i<s_page_count;++i)if(s_pages[i].view)s_pages[i].view->notifyServiceScriptedAnimations();
    WebKitPage* page=active_webkit_page();
    if(page&&page->view){page->view->notifyPaintOffscreen(WKCRect{0,0,s_w,s_h});page->dirty=true;}
    webkit_engine_report_page_title();
    if(!s_timer_init)return;
    struct TimerCall{wkcTimeoutProc proc;void* data;};
    const unsigned int now=now_ms();OSLockMutex(&s_timer_mtx);
    size_t dueCount=0;for(WKCTimer* t=s_timers;t;t=t->next)if(t->active&&now>=t->fire_at&&t->proc)++dueCount;
    TimerCall* calls=dueCount?(TimerCall*)malloc(dueCount*sizeof(TimerCall)):nullptr;
    if(dueCount&&!calls){OSUnlockMutex(&s_timer_mtx);return;}
    size_t callCount=0;
    for(WKCTimer* t=s_timers;t;t=t->next) {
        if(!t->active||now<t->fire_at)continue;
        if(t->proc){calls[callCount].proc=t->proc;calls[callCount].data=t->data;++callCount;}
        if(t->interval){t->fire_at=now+t->interval;t->active=true;}else t->active=false;
    }
    OSUnlockMutex(&s_timer_mtx);
    for(size_t i=0;i<callCount;++i)calls[i].proc(calls[i].data);
    free(calls);
}
void webkit_engine_draw(int cx,int cy,int cw,int ch)
{
    WebKitPage* page=active_webkit_page();if(!s_renderer||!page||!page->pixels||!page->view)return;
    if(!page->texture){page->texture=SDL_CreateTexture(s_renderer,SDL_PIXELFORMAT_ARGB8888,SDL_TEXTUREACCESS_STREAMING,s_w,s_h);if(!page->texture)return;}
    if(page->dirty){SDL_UpdateTexture(page->texture,nullptr,page->pixels,s_w*4);page->dirty=false;}
    SDL_Rect src={0,0,s_w,s_h};SDL_Rect dst={cx,cy,cw,ch};SDL_RenderCopy(s_renderer,page->texture,&src,&dst);
}
void webkit_engine_input_text(const char* utf8)
{
    WKC::WKCWebView* view=active_webkit_view();if(!s_available||!view||!utf8)return;
    const auto* input=reinterpret_cast<const unsigned char*>(utf8);size_t remaining=strlen(utf8);
    while(remaining) {
        uint32_t cp=0xFFFD;size_t n=1;
        if(*input<0x80)cp=*input;
        else if((*input&0xE0)==0xC0&&remaining>=2&&(input[1]&0xC0)==0x80){cp=((*input&0x1F)<<6)|(input[1]&0x3F);n=2;if(cp<0x80)cp=0xFFFD;}
        else if((*input&0xF0)==0xE0&&remaining>=3&&(input[1]&0xC0)==0x80&&(input[2]&0xC0)==0x80){cp=((*input&0x0F)<<12)|((input[1]&0x3F)<<6)|(input[2]&0x3F);n=3;if(cp<0x800||(cp>=0xD800&&cp<=0xDFFF))cp=0xFFFD;}
        else if((*input&0xF8)==0xF0&&remaining>=4&&(input[1]&0xC0)==0x80&&(input[2]&0xC0)==0x80&&(input[3]&0xC0)==0x80){cp=((*input&0x07)<<18)|((input[1]&0x3F)<<12)|((input[2]&0x3F)<<6)|(input[3]&0x3F);n=4;if(cp<0x10000||cp>0x10FFFF)cp=0xFFFD;}
        view->notifyKeyChar(cp);input+=n;remaining-=n;
    }
}
static int s_pointer_x=0,s_pointer_y=0;
void webkit_engine_scroll(int dx,int dy)
{
    WKC::WKCWebView* view=active_webkit_view();
    if(s_available&&view)view->notifyMouseWheel(WKCPoint{s_pointer_x,s_pointer_y},WKCSize{dx,dy},WKC::EModifierNone);
}
void webkit_engine_touch_down(int x,int y)
{
    s_pointer_x=x;s_pointer_y=y;WKC::WKCWebView* view=active_webkit_view();
    if(s_available&&view)view->notifyMouseDown(WKCPoint{x,y},WKC::EMouseButtonLeft,WKC::EModifierNone);
}
void webkit_engine_touch_up(int x,int y)
{
    s_pointer_x=x;s_pointer_y=y;WKC::WKCWebView* view=active_webkit_view();
    if(s_available&&view)view->notifyMouseUp(WKCPoint{x,y},WKC::EMouseButtonLeft,WKC::EModifierNone);
}
void webkit_engine_touch_move(int x,int y)
{
    s_pointer_x=x;s_pointer_y=y;WKC::WKCWebView* view=active_webkit_view();
    if(s_available&&view)view->notifyMouseMove(WKCPoint{x,y},WKC::EModifierNone);
}
void webkit_engine_mouse_move(int x,int y)
{
    s_pointer_x=x;s_pointer_y=y;WKC::WKCWebView* view=active_webkit_view();
    if(s_available&&view)view->notifyMouseMove(WKCPoint{x,y},WKC::EModifierNone);
}
bool webkit_engine_available(void){return s_available;}
void webkit_engine_shutdown(void)
{
    if(s_page_count&&webkit_engine_popup_is_open())webkit_engine_popup_cancel();
    for(int i=0;i<s_page_count;++i)release_webkit_page(s_pages[i],i==s_active_page);
    for(int i=0;i<MAX_WEBKIT_TABS;++i)s_pages[i]=WebKitPage { };
    s_page_count=0;s_active_page=-1;
    if(s_webkit_initialized){WKC::WKCWebKitFinalize();s_webkit_initialized=false;}
    if(s_peers_initialized){
        wkcSSLFinalizePeer();wkcFontEngineFinalizePeer();wkcSystemFinalizePeer();wkcDebugPrintFinalizePeer();
        wkcFileFinalizePeer();wkcMemoryFinalizePeer();wkcThreadFinalizePeer();wkcTimerFinalizePeer();
        s_peers_initialized=false;
    }
    s_available=false;
    if(s_timer_init) {
        OSLockMutex(&s_timer_mtx);
        WKCTimer* timer=s_timers;
        s_timers=nullptr;
        while(timer) { WKCTimer* next=timer->next;free(timer);timer=next; }
        OSUnlockMutex(&s_timer_mtx);
    }
    s_pending_url[0]='\0';s_last_reported_title[0]='\0';
}
void webkit_engine_key_down(int keycode)
{
    WKC::WKCWebView* view=active_webkit_view();if(!s_available||!view||keycode<0||keycode>0xFF)return;
    view->notifyKeyPress((WKC::Key)keycode,WKC::EModifierNone,false);
}
void webkit_engine_key_up(int keycode)
{
    WKC::WKCWebView* view=active_webkit_view();if(!s_available||!view||keycode<0||keycode>0xFF)return;
    view->notifyKeyRelease((WKC::Key)keycode,WKC::EModifierNone);
}


namespace {
static bool accessibilityObjectHasReadableText(const WKC::AccessibilityObject& object)
{
    // Expose leaf text objects as browse targets so paragraphs and labels are
    // reachable even when they do not have an interactive ARIA role.
    if (object.childCount())
        return false;
    WKC::String content = object.text();
    WKC::CString& utf8 = content.utf8();
    return utf8.data() && utf8.length() > 0;
}

static bool accessibilityObjectIsControl(const WKC::AccessibilityObject& object)
{
    return object.isKeyboardFocusable() || object.isTextControl() || object.isButton()
        || object.isCheckbox() || object.isRadioButton() || object.isSwitch()
        || object.isToggleButton() || object.isListBox() || object.isListBoxOption()
        || object.isMenuItem() || object.isSlider() || object.isSpinButton()
        || object.isComboBox() || object.isDateTime() || object.isTreeItem()
        || object.isTabItem() || object.isPopUpButton();
}

static bool accessibilityObjectIsNavigable(const WKC::AccessibilityObject& object,
                                             WebKitAccessibilityNavigationType type)
{
    if (!object.isValid() || object.isIgnored() || object.isARIAHidden() || !object.isVisible())
        return false;

    switch (type) {
    case WEBKIT_ACCESSIBILITY_NAVIGATION_HEADINGS:
        return object.isHeading();
    case WEBKIT_ACCESSIBILITY_NAVIGATION_LINKS:
        return object.isLink();
    case WEBKIT_ACCESSIBILITY_NAVIGATION_LANDMARKS:
        return object.isLandmark();
    case WEBKIT_ACCESSIBILITY_NAVIGATION_CONTROLS:
        return accessibilityObjectIsControl(object);
    case WEBKIT_ACCESSIBILITY_NAVIGATION_IMAGES:
        return object.isImage();
    case WEBKIT_ACCESSIBILITY_NAVIGATION_TEXT:
        return accessibilityObjectHasReadableText(object);
    case WEBKIT_ACCESSIBILITY_NAVIGATION_TABLES:
        return object.isTable() || object.isTableRow() || object.isTableCell()
            || object.isGrid() || object.isTreeGrid();
    case WEBKIT_ACCESSIBILITY_NAVIGATION_ALL:
    default:
        return object.isHeading() || object.isLandmark() || object.isLink() || object.isImage()
            || accessibilityObjectIsControl(object) || object.isList() || object.isListItem()
            || object.isMenu() || object.isMenuBar() || object.isProgressIndicator()
            || object.isTabList() || object.isRadioGroup() || object.isGrid() || object.isTree()
            || object.isTreeGrid() || object.isToolbar() || object.isMeter() || object.isScrollArea()
            || object.isCanvas() || object.isTable() || object.isTableRow() || object.isTableCell()
            || object.isOutput() || accessibilityObjectHasReadableText(object);
    }
}

static WKC::AccessibilityObject accessibilityNextInTree(WKC::AccessibilityObject object)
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

static WKC::AccessibilityObject accessibilityPreviousInTree(WKC::AccessibilityObject object)
{
    if (!object.isValid())
        return { };
    auto previous = object.previousSibling();
    if (!previous.isValid())
        return object.parent();
    for (unsigned depth = 0; depth < 4096; ++depth) {
        unsigned count = previous.childCount();
        if (!count)
            break;
        auto lastChild = previous.childAt(count - 1);
        if (!lastChild.isValid())
            break;
        previous = lastChild;
    }
    return previous;
}

static WKC::AccessibilityObject accessibilityLastDescendant(WKC::AccessibilityObject object)
{
    for (unsigned depth = 0; depth < 4096 && object.isValid(); ++depth) {
        unsigned count = object.childCount();
        if (!count)
            break;
        auto lastChild = object.childAt(count - 1);
        if (!lastChild.isValid())
            break;
        object = lastChild;
    }
    return object;
}

static void focusAccessibilityObject(const WKC::AccessibilityObject& object)
{
    if (!object.isValid())
        return;
    object.setFocused(true);
    object.scrollToMakeVisible();
    active_accessibility_focus() = object;
    if (active_webkit_page()) active_webkit_page()->dirty = true;
}

static bool copyAccessibilityString(const WKC::String& value, char* output, size_t capacity)
{
    if (!output || !capacity)
        return false;
    output[0] = '\0';
    WKC::CString& utf8 = value.utf8();
    if (!utf8.data() || utf8.length() <= 0)
        return false;

    size_t sourceLength = static_cast<size_t>(utf8.length());
    size_t length = sourceLength;
    if (length >= capacity) {
        length = capacity - 1;
        // Do not leave a partial UTF-8 code point at the end of a truncated label.
        while (length && (static_cast<unsigned char>(utf8.data()[length]) & 0xC0) == 0x80)
            --length;
    }
    memcpy(output, utf8.data(), length);
    output[length] = '\0';
    return length > 0;
}

static void appendAccessibilityState(char* output, size_t capacity, const char* state)
{
    if (!output || !capacity || !state || !state[0])
        return;
    size_t used = strlen(output);
    if (used >= capacity - 1)
        return;
    if (used) {
        const char separator[] = "; ";
        size_t count = sizeof(separator) - 1;
        if (used + count >= capacity)
            return;
        memcpy(output + used, separator, count);
        used += count;
    }
    size_t count = strlen(state);
    if (count > capacity - used - 1)
        count = capacity - used - 1;
    memcpy(output + used, state, count);
    output[used + count] = '\0';
}
}

void webkit_engine_accessibility_set_enabled(bool enabled)
{
    s_accessibility_enabled=enabled;
    for(int i=0;i<s_page_count;++i) {
        WebKitPage& page=s_pages[i];
        if(page.view)page.view->setAccessibilityEnabled(enabled);
        if(!enabled){
            if(page.accessibility_focus.isValid())page.accessibility_focus.setFocused(false);
            page.accessibility_focus=WKC::AccessibilityObject();
            page.accessibility_announcement[0]='\0';
            page.accessibility_announcement_frames=0;
            page.dirty=true;
        }
    }
    if(enabled)refresh_accessibility_focus(active_webkit_view());
}
bool webkit_engine_accessibility_move_to_type(int direction, WebKitAccessibilityNavigationType type)
{
    if (!s_available || !active_webkit_view() || !s_accessibility_enabled || !direction)
        return false;
    if (type < WEBKIT_ACCESSIBILITY_NAVIGATION_ALL || type >= WEBKIT_ACCESSIBILITY_NAVIGATION_COUNT)
        type = WEBKIT_ACCESSIBILITY_NAVIGATION_ALL;

    auto root = active_webkit_view()->accessibilityRootObject();
    if (!root.isValid())
        return false;

    WKC::AccessibilityObject cursor = active_accessibility_focus();
    bool includeCursor = false;
    if (!cursor.isValid()) {
        if (direction > 0)
            cursor = root;
        else {
            cursor = accessibilityLastDescendant(root);
            includeCursor = true;
        }
    }

    for (unsigned visited = 0; visited < 16384; ++visited) {
        auto candidate = includeCursor ? cursor :
            (direction > 0 ? accessibilityNextInTree(cursor) : accessibilityPreviousInTree(cursor));
        includeCursor = false;
        if (!candidate.isValid())
            return false;
        cursor = candidate;
        if (accessibilityObjectIsNavigable(candidate, type)) {
            focusAccessibilityObject(candidate);
            return true;
        }
    }
    return false;
}

bool webkit_engine_accessibility_move(int direction, bool headings_only)
{
    return webkit_engine_accessibility_move_to_type(
        direction, headings_only ? WEBKIT_ACCESSIBILITY_NAVIGATION_HEADINGS
                                 : WEBKIT_ACCESSIBILITY_NAVIGATION_ALL);
}

bool webkit_engine_accessibility_activate(void)
{
    if (!s_available || !active_webkit_view() || !s_accessibility_enabled || !active_accessibility_focus().isValid())
        return false;
    active_accessibility_focus().setFocused(true);
    return active_accessibility_focus().press();
}

bool webkit_engine_accessibility_is_text_control(void)
{
    return s_accessibility_enabled && active_accessibility_focus().isValid() &&
           (active_accessibility_focus().isTextControl() || active_accessibility_focus().isEditableWebArea());
}

bool webkit_engine_accessibility_get_focus_bounds(float* x, float* y, float* width, float* height)
{
    if (!s_accessibility_enabled || !active_accessibility_focus().isValid() || !x || !y || !width || !height)
        return false;
    WKCFloatRect bounds = active_accessibility_focus().frame();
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
    if (!s_accessibility_enabled || !active_accessibility_focus().isValid())
        return false;
    if (!copyAccessibilityString(active_accessibility_focus().ariaRoleDescription(), role, role_capacity))
        copyAccessibilityString(active_accessibility_focus().roleDescription(), role, role_capacity);
    if (!copyAccessibilityString(active_accessibility_focus().accessibleName(), name, name_capacity))
        copyAccessibilityString(active_accessibility_focus().text(), name, name_capacity);
    return true;
}

bool webkit_engine_accessibility_get_focus_description(char* output, size_t capacity)
{
    if (!s_accessibility_enabled || !active_accessibility_focus().isValid() || !output || !capacity)
        return false;
    if (copyAccessibilityString(active_accessibility_focus().description(), output, capacity))
        return true;
    return copyAccessibilityString(active_accessibility_focus().extendedDescription(), output, capacity);
}

bool webkit_engine_accessibility_get_focus_value(char* output, size_t capacity)
{
    if (!s_accessibility_enabled || !active_accessibility_focus().isValid() || !output || !capacity)
        return false;
    output[0] = '\0';

    if (active_accessibility_focus().isSecureField()) {
        snprintf(output, capacity, "Secure input; value hidden");
        return true;
    }

    WKC::String currentValue = active_accessibility_focus().value();
    if (copyAccessibilityString(currentValue, output, capacity)) {
        char prefixed[192] = {};
        snprintf(prefixed, sizeof(prefixed), "Value: %s", output);
        snprintf(output, capacity, "%s", prefixed);
        return true;
    }

    if (copyAccessibilityString(active_accessibility_focus().valueDescription(), output, capacity)) {
        char prefixed[192] = {};
        snprintf(prefixed, sizeof(prefixed), "Value: %s", output);
        snprintf(output, capacity, "%s", prefixed);
        return true;
    }

    if (active_accessibility_focus().supportsRangeValue()) {
        snprintf(output, capacity, "Value: %.3g (%.3g to %.3g)",
                 active_accessibility_focus().rangeValue(),
                 active_accessibility_focus().minimumRangeValue(),
                 active_accessibility_focus().maximumRangeValue());
        return true;
    }

    if (copyAccessibilityString(active_accessibility_focus().placeholderValue(), output, capacity)) {
        char prefixed[192] = {};
        snprintf(prefixed, sizeof(prefixed), "Placeholder: %s", output);
        snprintf(output, capacity, "%s", prefixed);
        return true;
    }
    return false;
}

bool webkit_engine_accessibility_get_focus_state(char* output, size_t capacity)
{
    if (!s_accessibility_enabled || !active_accessibility_focus().isValid() || !output || !capacity)
        return false;
    output[0] = '\0';

    const auto& object = active_accessibility_focus();
    if (!object.isEnabled())
        appendAccessibilityState(output, capacity, "Disabled");
    if (object.isSecureField())
        appendAccessibilityState(output, capacity, "Secure input");
    if (object.isCheckbox() || object.isRadioButton() || object.isSwitch()) {
        if (object.isIndeterminate())
            appendAccessibilityState(output, capacity, "Mixed");
        else
            appendAccessibilityState(output, capacity, object.isChecked() ? "Checked" : "Not checked");
    }
    if (object.isSelected())
        appendAccessibilityState(output, capacity, "Selected");
    if (object.hasPopup())
        appendAccessibilityState(output, capacity, object.isExpanded() ? "Expanded" : "Collapsed");
    else if (object.isExpanded())
        appendAccessibilityState(output, capacity, "Expanded");
    if (object.isRequired())
        appendAccessibilityState(output, capacity, "Required");
    if (object.isBusy())
        appendAccessibilityState(output, capacity, "Busy");
    if (object.isPressed())
        appendAccessibilityState(output, capacity, "Pressed");
    if (object.isMultiSelectable())
        appendAccessibilityState(output, capacity, "Multiselectable");
    if (object.isModal())
        appendAccessibilityState(output, capacity, "Modal");
    if (object.isVisited())
        appendAccessibilityState(output, capacity, "Visited");
    if (object.isTextControl() && object.isEnabled() && !object.canSetValue())
        appendAccessibilityState(output, capacity, "Not editable");
    if (object.isHeading() && object.headingLevel()) {
        char level[32] = {};
        snprintf(level, sizeof(level), "Heading level %u", object.headingLevel());
        appendAccessibilityState(output, capacity, level);
    }
    if (object.posInSet() > 0 && object.setSize() > 0) {
        char position[48] = {};
        snprintf(position, sizeof(position), "Item %d of %d", object.posInSet(), object.setSize());
        appendAccessibilityState(output, capacity, position);
    }
    char invalidStatus[96] = {};
    if (copyAccessibilityString(object.invalidStatus(), invalidStatus, sizeof(invalidStatus)))
        appendAccessibilityState(output, capacity, invalidStatus);

    if (!output[0])
        snprintf(output, capacity, "No additional state");
    return true;
}

bool webkit_engine_accessibility_get_focus_braille_label(char* output, size_t capacity)
{
    if (!output || !capacity)
        return false;
    output[0] = '\0';
    return s_accessibility_enabled && active_accessibility_focus().isValid()
        && copyAccessibilityString(active_accessibility_focus().brailleLabel(), output, capacity);
}

bool webkit_engine_accessibility_get_focus_braille_role_description(char* output, size_t capacity)
{
    if (!output || !capacity)
        return false;
    output[0] = '\0';
    return s_accessibility_enabled && active_accessibility_focus().isValid()
        && copyAccessibilityString(active_accessibility_focus().brailleRoleDescription(), output, capacity);
}

bool webkit_engine_accessibility_get_focus_language(char* output, size_t capacity)
{
    if (!output || !capacity)
        return false;
    output[0] = '\0';
    return s_accessibility_enabled && active_accessibility_focus().isValid()
        && copyAccessibilityString(active_accessibility_focus().languageIncludingAncestors(), output, capacity);
}

bool webkit_engine_accessibility_get_focus_link_url(char* output, size_t capacity)
{
    if (!output || !capacity)
        return false;
    output[0] = '\0';
    return s_accessibility_enabled && active_accessibility_focus().isValid()
        && copyAccessibilityString(active_accessibility_focus().linkURL(), output, capacity);
}

bool webkit_engine_accessibility_get_focus_key_shortcuts(char* output, size_t capacity)
{
    if (!output || !capacity)
        return false;
    output[0] = '\0';
    return s_accessibility_enabled && active_accessibility_focus().isValid()
        && copyAccessibilityString(active_accessibility_focus().keyShortcuts(), output, capacity);
}

bool webkit_engine_accessibility_get_focus_selected_text(char* output, size_t capacity)
{
    if (!output || !capacity)
        return false;
    output[0] = '\0';
    if (!s_accessibility_enabled || !active_accessibility_focus().isValid()
        || active_accessibility_focus().isSecureField())
        return false;
    return copyAccessibilityString(active_accessibility_focus().selectedText(), output, capacity);
}

bool webkit_engine_accessibility_get_focus_invalid_status(char* output, size_t capacity)
{
    if (!output || !capacity)
        return false;
    output[0] = '\0';
    return s_accessibility_enabled && active_accessibility_focus().isValid()
        && copyAccessibilityString(active_accessibility_focus().invalidStatus(), output, capacity);
}

bool webkit_engine_accessibility_get_focus_table_context(char* output, size_t capacity)
{
    if (!output || !capacity)
        return false;
    output[0] = '\0';
    if (!s_accessibility_enabled || !active_accessibility_focus().isValid())
        return false;

    WKC::AccessibilityObject current = active_accessibility_focus();
    WKC::AccessibilityObject cell;
    WKC::AccessibilityObject row;
    WKC::AccessibilityObject table;

    for (unsigned depth = 0; depth < 64 && current.isValid(); ++depth) {
        if (current.isTableCell()) {
            cell = current;
            break;
        }
        if (current.isTableRow()) {
            row = current;
            break;
        }
        if (current.isTable()) {
            table = current;
            break;
        }
        current = current.parent();
    }

    if (cell.isValid()) {
        row = cell.parent();
        for (unsigned depth = 0; depth < 64 && row.isValid() && !row.isTableRow(); ++depth)
            row = row.parent();
        table = row.isValid() ? row.parent() : cell.parent();
    }

    for (unsigned depth = 0; depth < 64 && table.isValid() && !table.isTable(); ++depth)
        table = table.parent();

    if (table.isValid() && table.isTable()) {
        unsigned rows = table.rowCount();
        unsigned columns = table.columnCount();
        if (cell.isValid() && row.isValid()) {
            snprintf(output, capacity, "Row %u of %u, column %u of %u",
                     row.rowIndex() + 1, rows, cell.columnIndex() + 1, columns);
        } else if (row.isValid()) {
            snprintf(output, capacity, "Row %u of %u, %u columns",
                     row.rowIndex() + 1, rows, columns);
        } else {
            snprintf(output, capacity, "Table: %u rows, %u columns", rows, columns);
        }
        return true;
    }

    if (row.isValid()) {
        snprintf(output, capacity, "Table row %u", row.rowIndex() + 1);
        return true;
    }
    return false;
}

bool webkit_engine_accessibility_get_announcement(char* output, size_t capacity)
{
    if (!output || !capacity)
        return false;
    output[0] = '\0';
    if (!s_accessibility_enabled || !active_accessibility_announcement()[0])
        return false;
    size_t length = strlen(active_accessibility_announcement());
    if (length >= capacity)
        length = capacity - 1;
    memcpy(output, active_accessibility_announcement(), length);
    output[length] = '\0';
    return true;
}

bool webkit_engine_popup_is_open(void)
{
    return active_popup_menu_client() && active_popup_menu_client()->listSize() > 0;
}

unsigned int webkit_engine_popup_item_count(void)
{
    if (!webkit_engine_popup_is_open())
        return 0;
    return static_cast<unsigned int>(active_popup_menu_client()->listSize());
}

int webkit_engine_popup_selected_item(void)
{
    return webkit_engine_popup_is_open() ? active_popup_selected_index() : -1;
}

bool webkit_engine_popup_get_item(unsigned int index, char* text, size_t capacity,
                                  bool* enabled, bool* separator, bool* label)
{
    if (!webkit_engine_popup_is_open() || index >= webkit_engine_popup_item_count())
        return false;

    if (enabled)
        *enabled = active_popup_menu_client()->itemIsEnabledRespectingGroup(index);
    if (separator)
        *separator = active_popup_menu_client()->itemIsSeparator(index);
    if (label)
        *label = active_popup_menu_client()->itemIsLabel(index);

    WKC::String item = active_popup_menu_client()->itemText(index);
    if (text && capacity)
        copyAccessibilityString(item, text, capacity);
    return true;
}

void webkit_engine_popup_move(int direction)
{
    if (!webkit_engine_popup_is_open() || !direction)
        return;

    const int count = active_popup_menu_client()->listSize();
    if (count <= 0)
        return;

    int candidate = active_popup_selected_index();
    if (candidate < 0 || candidate >= count)
        candidate = direction > 0 ? -1 : count;

    for (int visited = 0; visited < count; ++visited) {
        candidate += direction > 0 ? 1 : -1;
        if (candidate < 0)
            candidate = count - 1;
        else if (candidate >= count)
            candidate = 0;

        if (active_popup_menu_client()->itemIsEnabledRespectingGroup(candidate) &&
            !active_popup_menu_client()->itemIsSeparator(candidate) &&
            !active_popup_menu_client()->itemIsLabel(candidate)) {
            active_popup_selected_index() = candidate;
            if (active_webkit_page()) active_webkit_page()->dirty = true;
            return;
        }
    }
}

void webkit_engine_popup_accept(void)
{
    if (!webkit_engine_popup_is_open())
        return;

    const int selected = active_popup_selected_index();
    const int count = active_popup_menu_client()->listSize();
    if (selected < 0 || selected >= count ||
        !active_popup_menu_client()->itemIsEnabledRespectingGroup(selected) ||
        active_popup_menu_client()->itemIsSeparator(selected) ||
        active_popup_menu_client()->itemIsLabel(selected))
        return;

    WKC::PopupMenuClient* client = active_popup_menu_client();
    client->valueChanged(static_cast<unsigned>(selected), true);
    if (active_popup_menu_client() == client) {
        client->popupDidHide();
        active_popup_menu_client() = nullptr;
        active_popup_selected_index() = -1;
    }
    if (active_webkit_page()) active_webkit_page()->dirty = true;
}

void webkit_engine_popup_cancel(void)
{
    if (!webkit_engine_popup_is_open())
        return;

    WKC::PopupMenuClient* client = active_popup_menu_client();
    active_popup_menu_client() = nullptr;
    active_popup_selected_index() = -1;
    client->popupDidHide();
    if (active_webkit_page()) active_webkit_page()->dirty = true;
}
