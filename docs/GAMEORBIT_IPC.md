# OrbitStream <-> GameOrbit IPC Integration Specification (`orbitstream.ipc.v1`)

## Design Goals
1. **Strict Process & Storage Isolation**: OrbitStream never reads or writes GameOrbit's SQLite database (`games.db`). GameOrbit never invokes OrbitStream internal APIs directly.
2. **Explicit Local Authorization**: Only locally authenticated processes on the same Windows user session may connect to the named pipe `\\.\pipe\OrbitStream.Library.v1` (restricted via Windows ACL / DACL to the current user SID).
3. **Host-Controlled Allowlist**: Even when GameOrbit exports game metadata into OrbitStream, OrbitStream stores the entries in its own `games.conf`, validates every `.exe` path (`ValidateGameEntry`), and keeps `remote_enabled = false` until explicitly authorized by the local user on the Host.

## Named Pipe Endpoint
- Pipe path: `\\.\pipe\OrbitStream.Library.v1`
- Framing: 4-byte little-endian `uint32` length prefix (`<= 262144` bytes) followed by UTF-8 JSON payload.
- C++ contract header: `src/ipc/LibraryIpc.h`.

## Request / Response Messages (JSON v1)
1. `{"version":1,"command":"ping"}` -> `{"version":1,"ok":true,"app":"OrbitStreamHost"}`
2. `{"version":1,"command":"get_host_status"}` -> `{"version":1,"ok":true,"state":"listening","gameCount":3}`
3. `{"version":1,"command":"sync_authorised_games","games":[...]}` -> OrbitStream validates each entry (`externalId`, `title`, absolute `.exe` path without `..`, optional artwork `.png`) and merges metadata without elevating `remote_enabled` automatically.

## Status (Dev R2 → R4)
- Contract header and specification are prepared.
- No Java files in GameOrbit were modified, and GameOrbit's SQLite database is untouched.
- R4: unchanged. The pipe server is not started by the Host yet; the contract stays `orbitstream.ipc.v1`. GameOrbit was not modified and its database was not accessed in R4.
