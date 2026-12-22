# OrbitStream compatibility (R4)

All runs: Host and Client on the same PC (loopback 127.0.0.1), RTX 5070, Windows 11, 2560×1440. Stream 1920×1080@60, H.264 NVENC.
Games were only opened to their menus: no input sent, no online play, no saves changed.

## Games

| Game | Launch | Capture | Audio | Result | Evidence |
|------|--------|---------|-------|--------|----------|
| OrbitSampleGame (bundled) | direct | WGC, game window only | process loopback | ✅ streams, input verified end to end (see INPUT.md) | loopback |
| Muse Dash (Steam 774171, Unity) | direct exe, Steam running | WGC ~55 fps | game audio, 1 underrun / 2927 packets | ✅ menu streamed 45 s, 2398 frames, 0 dropped, 0 decode errors | loopback (R4) |
| PEAK (Steam 3527290, Unity) | Steam relaunch hand-off | WGC | game audio | ✅ 217 s, 0 dropped (R3 run) | loopback (R3) |
| Other games | — | — | — | not tested | — |

Not supported / not attempted by design: games with kernel anti-cheat in online modes (Deadlock,
Valorant/Vanguard, CS2), protected or elevated windows (UIPI blocks input; WGC may show black).

## Client hardware

| Hardware | Decoder | Status |
|----------|---------|--------|
| RTX 5070, DXVA | hardware | ✅ decode 0.2–0.26 ms/frame |
| RTX 5070 forced **software** (`--software-decode`) | Media Foundation CPU | ✅ 1218 frames, 0 errors, decode 2.47 ms/frame, client CPU 2.4 % |
| Older Intel iGPU (HD 4000) | expected: DXVA on HD 4000 (FL 11_0) or software fallback | ❌ **not validated** |

For older PCs: choose the **Compatibility** profile (720p, 30–60 fps, lower bitrate). Diagnostics
shows whether DXVA H.264 is available; if not, the client falls back to software decoding
automatically. Expect noticeably higher CPU use there than the numbers above.

## Network
- LAN access is off by default; enable "Allow devices on my network" in Host → Settings → Network.
- The invitation address list prefers Ethernet, then Wi-Fi; VPN (Tailscale/WireGuard/…) and
  virtual adapters (Hyper-V/WSL/VirtualBox) are listed last. Choose the address of the network the
  client PC is on.
- Windows Firewall: OrbitStream never creates rules. Windows may ask on first LAN start; allow
  **Private** networks only.
