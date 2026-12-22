# OrbitStream UI design (R4)

Native Direct2D/DirectWrite, no web runtime. Source: `src/ui` (orbit_ui), `src/client/ClientShell.*`,
`src/host/HostShell.*`.

## Tokens
- Surfaces: charcoal/navy ramp (`bg`, `surface`, `surfaceRaised`, `field`, `border`).
- Accent: **blue** for Host, **teal** for Client (user can change in Appearance).
- Spacing scale 4–48 DIP (4 px grid), radii 6/10/14/20, control heights 30/36/44 DIP (`src/ui/Theme.h`).
- Type: Segoe UI Variable Text/Display when installed, otherwise Segoe UI; monospace for fingerprints and codes.
- Motion: short ease-out transitions; the app's **Reduce motion** setting disables them (the Windows animation setting is not read yet).

## Layout
- Sidebar navigation (collapsible) + scrolling content column; cards reflow 4 → 2 → 1 columns.
- Verified headless at 1024×768, 1280×800, 1366×768, 1920×1080, 2560×1440 at 100/125/150/200 %
  in PT and EN: no visible element leaves the viewport and every interactive element has a name.
- States: empty (no games / no devices / no computers), loading (connecting, launching game),
  error (toast + inline message), disconnected / reconnecting banners.

## Client pages
Home (last host, continue playing), Library (covers, search), Computers (saved hosts, pairing by
invitation + code, identity change warning), Settings (stream profile, decoder, display, input,
appearance, language), Diagnostics (GPU, driver, feature level, DXVA support, CPU, OS, display,
recommended profile). Streaming view with in-game overlay (stats F2, menu, input state chip).

## Host pages
Dashboard (status hero, live stats, keyboard/mouse card with emergency stop, system card),
Library (add/edit dialog, Steam import, cover, availability toggle, remove with confirmation),
Devices (invitation with address choice, pairing code hidden by default with expiry bar,
certificate fingerprint, troubleshooting, paired devices revoke/restore/remove), Settings
(Video, Audio, Input, Network, Appearance, Advanced). Unsupported features are shown as
unavailable (controllers, other encoders, audio source choice), never as working toggles.

## Accessibility and input
Full keyboard navigation (Tab/Shift+Tab, Enter/Space, arrows in selects, Esc closes dialogs),
visible focus ring, MSAA tree (`WM_GETOBJECT`) for screen readers, per-monitor DPI v2.
Not done: Windows high-contrast theme, measured contrast audit, screen-reader testing with Narrator.
