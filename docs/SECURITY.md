# OrbitStream security model (R4)

Unchanged from R3 and still enforced:
- **Game-only capture** (WGC on the tracked game window). No desktop fallback; when the game
  window disappears the stream pauses. `--desktop-diagnostic` is a local, explicit CLI opt-in.
- **Game-only audio** (WASAPI process loopback on the game's process tree). If it cannot be
  captured the game streams silently — never system audio or microphones.
- **TLS** (Schannel) with a persistent CNG software key (no smart cards, no personal cert store).
  Clients **pin** the SHA-256 fingerprint from the invitation; an identity change is shown as a
  warning and is never accepted silently.
- **Pairing**: one-time code (default 10 min, hidden in the Host UI until "Show"), then a 256-bit
  per-device credential protected with **DPAPI** (`trusted_hosts.conf` on the client,
  and the host's `paired_devices.conf` both keep it DPAPI-protected). Devices can be revoked, restored or removed.
  Codes and credentials are never logged.
- **Network**: loopback by default; LAN is opt-in; no UPnP, no internet exposure, no firewall
  changes, no admin rights required.
- **Remote input**: off at every Host start; delivered only while the tracked game window is in the
  foreground and the input desktop is writable; OS escape shortcuts blocked; emergency stop.
  Logs contain counters and states only — never key contents.
- Remote clients see game id, title and cover only — never executable paths or launch arguments.

R4 additions:
- `ClientPreferences` can only **lower** resolution/fps/bitrate (validated on the host).
- `InputDiagnostics` reports state + counters; no keystroke data.
- Saved host settings (`host_settings.conf`) contain no secrets.

Known limitations:
- `SendInput` targets the interactive desktop, not a process: the foreground check is
  best-effort (race window between check and injection).
- Repeated failed authentications trigger the server's temporary lockout (`AuthGuard`); the UI only shows the failure count.
- Two-PC LAN path (firewall prompt, NAT-free LAN) untested in R4.
