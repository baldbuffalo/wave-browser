# Wave Browser accessibility implementation status

This tracker covers both repositories. A feature is not complete merely because a corresponding WebCore API exists; it must be connected to Wave Browser, exercised in a Wii U build, and verified on-device.

**Wave build source of truth:** the root `Makefile` compiles `wave_browser/main.cpp` and `wave_browser/webkit_engine.cpp`. The parallel `WiiU/wave_browser/` copies are not compiled by that Makefile; changes to those copies alone do not affect the released browser.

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
| GamePad webpage browse mode | Initial implementation in build path | R toggles browse mode; UP/DOWN traverses the real WebCore accessibility tree; LEFT/RIGHT traverses headings; A activates or opens the Wii U text keyboard; B exits. Build and hardware verification remain outstanding. |
| Visible webpage focus indicator | Initial implementation in build path | Draws a focus ring from the active tab's retained WebCore accessibility object bounds, transformed into the content viewport. Build and hardware verification remain outstanding. |
| Accessible role, name, description, value and state feedback | Initial implementation in build path | Reads real WebCore role/name/description/value/state data; secure field values are redacted. Build and hardware verification remain outstanding. |
| Text entry in focused form controls and editable web areas | Initial implementation in build path | Uses the Wii U on-screen keyboard, converts UTF-16 including surrogate pairs to UTF-8, and injects code points through WKC. Editing, selection replacement and hardware testing remain outstanding. |
| Dynamic focus and live-region updates | Initial implementation in build path | WKC focus/form callbacks refresh page-owned focused objects; non-secure `LiveRegionChanged` announcements are retained per page. End-to-end timing and hardware verification remain outstanding. |
| Links, buttons, headings, landmarks and form controls | Partial | The browse tree filters and navigates real semantic objects, and activation calls the WKC press action. Control-specific keyboard interaction and full role coverage still need work. |
| Native HTML select menus | Not implemented in built path | The more complete popup implementation exists only in the parallel `WiiU/wave_browser/` copy; root `wave_browser/webkit_engine.cpp` still has an empty `WaveDropDownListClient`. It must be ported before claiming native select support. |
| Other menus, file pickers, complex widgets and advanced rich text | Not complete | Context menus, file chooser dialogs and complex widget-specific interaction still need real UI integrations. |
| Browser chrome accessibility | Partial | The root browser uses directional UI focus for toolbar and tabs. Accessible names, focus announcements, settings/dialog semantics and consistent input-mode switching still need implementation. |
| Independent page and focus state per tab | Initial implementation in build path | The compiled engine owns one WKCWebView per tab; each `WebKitPage` now stores its own retained accessibility focus and live-region announcement. Tab-switch regression testing remains outstanding. |
| Accessibility regression tests and Wii U hardware verification | Not complete | A successful compile is not proof of accessible runtime behaviour. |

## Scope notes

- Braille translation and braille-display drivers are not browser-engine requirements. The browser's responsibility is to expose accurate accessible content and interaction semantics.
- Do not remove Wii U platform compatibility headers simply because they live under a directory named `stubs`; inspect each candidate and its build use first.
- Do not mark a row complete until the implementation is connected, built without unresolved errors or warnings, and verified with real webpages.
