# Wave Browser accessibility implementation status

This tracker covers both repositories. A feature is not complete merely because a corresponding WebCore API exists; it must be connected to Wave Browser, exercised in a Wii U build, and verified on-device.

## Engine: `baldbuffalo/webkit-wiiu`

| Area | Status | Notes |
| --- | --- | --- |
| WebCore accessibility tree and retained WKC object handles | Partial | The WKC bridge exposes the tree and a growing set of object semantics. |
| Accessible names, descriptions, roles, values, ARIA relations and states | Partial | The API surface still needs a full audit of relevant AXCoreObject capabilities. Secure field contents must remain redacted. |
| Focus, selection, activation and scrolling APIs | Partial | WKC methods exist; embedder behaviour and event lifecycle still need verification. |
| Dynamic accessibility notifications | Partial | Live-region announcements and focus callbacks exist, but end-to-end delivery is not fully verified. |
| Browser-engine accessibility regression tests | Not complete | Add automated coverage for real documents and dynamic changes. |

## Browser: `baldbuffalo/wave-browser`

| Area | Status | Notes |
| --- | --- | --- |
| GamePad webpage browse mode | Initial implementation | R toggles browse mode; UP/DOWN moves between semantic elements; LEFT/RIGHT moves between headings; A activates or opens text entry; B exits. |
| Visible webpage focus indicator | Initial implementation | Draws a focus ring using the real WebCore accessibility object's viewport bounds. |
| Accessible role, name, description, value and state feedback | Initial implementation | Displays WebCore descriptions, non-secret values, placeholders and checked/selected/expanded/required/busy/position states. Secure field values remain hidden. |
| Text entry in focused form controls and editable web areas | Initial implementation | Uses the Wii U on-screen keyboard and forwards UTF-8 code points to WebKit for text controls and contenteditable/editable web areas. |
| Dynamic focus and live-region updates | Initial implementation | Uses WKC focus callbacks displays text from non-Cocoa WebCore `LiveRegionChanged` notifications, and refreshes the focused object's value/state details; timing and page-level behaviour still need testing. |
| Links, buttons, headings, landmarks and form controls | Partial | Semantic browse navigation and press actions are connected; control-specific interactions still need work. |
| Native HTML select menus | Initial implementation | Renders actual WKC PopupMenuClient options and supports GamePad/Wii Remote movement, disabled/separator handling, selection and cancellation. Hardware testing remains. |
| Other menus, file pickers, complex widgets and advanced rich text | Not complete | Context menus, file chooser dialogs and complex widget-specific interaction still need real UI integrations. |
| Browser chrome accessibility | Initial implementation | GamePad focus remains visible and now displays the focused toolbar/tab control name; Back, Forward and Reload can be activated. Settings and dialog controls still need accessible focus/name/state handling. |
| Independent page and focus state per tab | Not complete | Wave currently owns one shared WKCWebView, not one page/view per tab. |
| Accessibility regression tests and Wii U hardware verification | Not complete | A successful compile is not proof of accessible runtime behaviour. |

## Scope notes

- Braille translation and braille-display drivers are not browser-engine requirements. The browser's responsibility is to expose accurate accessible content and interaction semantics.
- Do not remove Wii U platform compatibility headers simply because they live under a directory named `stubs`; inspect each candidate and its build use first.
- Do not mark a row complete until the implementation is connected, built without unresolved errors or warnings, and verified with real webpages.
