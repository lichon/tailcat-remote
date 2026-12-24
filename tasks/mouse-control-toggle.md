# Web top menu "Show mouse" toggle

Add a top-menu toggle that enables/disables the host-rendered remote mouse
cursor (`showCursor` / baked into video). Default: disabled.

## Plan

- [x] Add `showMouse` pref (default `false`) and toolbar button `#showMouseButton`
      with i18n in all locales.
- [x] Send `showCursor: prefs.showMouse` in WebRTC offer, WS fallback offer, and
      display-switch requests; update the live session via `/api/sessions/:id/stream`.
- [x] Hide local CSS/touch cursor while host-baked cursor is shown.
- [x] Verify with headless smoke run / build check.

## Review

- New top-toolbar `Show mouse` button (`#showMouseButton`), default off
  (`prefs.showMouse = false`). Enabled state persists per display in localStorage.
- Wiring: `showCursor` now follows `prefs.showMouse` in the WebRTC offer, WS
  fallback offer, display-switch request, and live `/api/sessions/:id/stream`
  updates when toggled.
- While enabled, `#stage.cursor-baked` hides the local CSS cursor and touch
  cursor overlay so only the host-rendered cursor is shown.
- Verified:
  - `node --check` on all `web/*.js` modules -> OK.
  - Headless Chrome check with mock host: default button `aria-pressed=false`,
    offer `showCursor=false`; after click `aria-pressed=true`, pref persisted;
    reload sends offer with `showCursor=true`. No console errors.
  - `python tests/web_smoke.py` still fails at the pre-existing locale-dependent
    macOS fullscreen label assertion (expects English label, system is Chinese).
