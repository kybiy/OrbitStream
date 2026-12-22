# OrbitStream — Remote input (R3)

## What is sent

| Kind | Meaning | Since |
|------|---------|-------|
| 1 | Key by virtual-key code (fallback for synthetic keys without a scan code) | R1 |
| 2 | Relative mouse move (dx, dy) | R1 |
| 3 | Mouse button 1..5 down/up | R1 |
| 4 | Wheel delta | R1 |
| 5 | **Key by scan code** (`code = scan | 0x100 if extended`) | R3 (protocol v2) |

The R3 client sends physical keys as **scan codes** taken from the `WM_KEYDOWN`/`WM_KEYUP`
`lParam`. The host injects them with `KEYEVENTF_SCANCODE` (+ `KEYEVENTF_EXTENDEDKEY`).
This is what most games read (DirectInput / raw keyboard), and it is independent of the
keyboard layout on either computer: the key in the "W" position stays the "W" position
on ABNT2, AZERTY, etc.

## Mouse

* Without capture, the client forwards deltas of the cursor inside the video (works for
  menus, stops at the window edge).
* **Click the video while playing to capture the mouse**: the cursor is hidden and clipped
  to the video, and *raw* relative deltas (`WM_INPUT`, `RIM_TYPEMOUSE`) are forwarded,
  so camera control in 3D games is not limited by the window edge. The capturing click
  is not forwarded.
* **Ctrl+Alt+M** releases the mouse (never forwarded). Focus loss, Alt+Tab, pause, game
  end, disconnect or the host disabling input also release it automatically.

## Stuck keys

* The client tracks every key/button it pressed on the host and sends the releases on
  focus loss, mouse release and pause.
* The host independently tracks held keys and releases them when the game window loses
  foreground, the workstation locks, the session ends, input is disabled or the
  emergency stop is pressed.

## Security boundary (important)

`SendInput` injects into the **interactive desktop's input queue**, not into a specific
process. OrbitStream only delivers input while the selected game window of the tracked
game process is the foreground window and the input desktop is writable, rejects OS
escape shortcuts (Win, Alt+Tab, Alt+F4, Alt+Esc, Ctrl+Esc, Ctrl+Alt+Del, Apps, Sleep —
both as virtual keys and as scan codes) and is rate-limited. **This is a best-effort
guard, not process isolation**: if another window becomes foreground between the
check and the injection, the input lands there; UIPI prevents injection into
higher-integrity (elevated) windows. Remote input is disabled by default and only the
local host user can enable it; the emergency stop revokes it.

Consequence for testing: on a single computer the client window and the game cannot both
be foreground, so the host correctly refuses to inject while the client has focus. R3 and R4
did **not** weaken this check for same-computer tests.

## Virtual controllers (evaluation, nothing installed)

| Option | Status |
|--------|--------|
| ViGEmBus (virtual Xbox 360 / DS4) | Requires installing a kernel-mode driver; project is retired. **Not installed** (needs explicit approval). |
| `Windows.UI.Input.Preview.Injection` gamepad injection | Requires the restricted `inputInjectionBrokered` capability and an MSIX-packaged app; not usable by the current unpackaged executables. |
| `SendInput` | Keyboard/mouse only; no gamepad. |

The protocol already carries `GamepadState`; host-side gamepad output stays disabled until
one of the options above is approved.

## R4: input diagnostics and the same-PC investigation

The Host now reports an **input state** to its own window and to the client
(`InputDiagnostics`, protocol type 23), with counters only (never key contents):

| State | Meaning | What to do |
|-------|---------|------------|
| Disabled | Host has not allowed keyboard/mouse (default at every start) | Host → Dashboard → Keyboard & mouse toggle |
| WaitingForGame | No game window yet | wait for the game to open |
| Active | Input is being delivered | — |
| WaitingForFocus | Another window is in front on the host | click the game on the host / bring it to front |
| ClientForeground | The client window itself is in front on the host (same-PC test) | expected on one PC — see below |
| BlockedByWindows | `SendInput` was refused (UIPI: game runs as administrator, or secure desktop) | run the game without admin rights |
| EmergencyStop | Host pressed emergency stop | re-enable on the host |
| SecureDesktop | UAC / lock screen / Ctrl+Alt+Del screen is active | finish it on the host |

**Same-PC end-to-end test (loopback, sample game, host `--allow-input`)** — a test harness
posted 42 key events to the client window, first with the client in front, then with the
game in front (the harness, not the product, moved focus):

- Client: captured 42, sent 42.
- Host: received 43, accepted 20, injected 20, refused by Windows 0, rejected for focus 23
  (state `client-foreground` while the client was in front, `active` while the game was).
- Sample game window counted the keys while focused.

Root causes of "remote keyboard/mouse does nothing" reports, in order of likelihood:
1. Remote input is **off by default** on every Host start (security choice).
2. On one PC the client is the foreground window, so the host refuses to inject (by design).
3. Elevated games (UIPI) refuse `SendInput` from a non-elevated host → `BlockedByWindows`.
4. Mouse not captured in the client (click the video; Ctrl+Alt+M releases).

Two-PC input was **not** tested in R4 (no second computer).

## R4.3.2 host controls

The Host GUI owns the manual latch across client reconnects. The emergency chord only locks. A separate emergency stop revokes session authorization. The client sends input directly while enabled. On suspension it drops held state and releases mouse capture. The Host checks each event under the same mutex used to lock and clean up. After a lock or local suspension, input needs the generation published in the next active diagnostics message. Use matching R4.3.2 peers to resume after this transition.

Host activity uses device-backed Windows Raw Input, excluding missing device handles and OrbitStream's injection tag. Physical provenance is ambiguous for virtual HID drivers. Manual mode is available independently of that signal. Only aggregate counters enter the report. Windows foreground checks and input injection are separate OS operations.
