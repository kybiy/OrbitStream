# OrbitStream performance (R4)

PC: RTX 5070, Windows 11. Host and Client on the same PC
(loopback). Stream 1920×1080@60, NVENC H.264, TLS on. Host in `--cli` mode (no window) unless
noted. `captureToPresent` uses one clock on one PC: it excludes monitor scan-out, physical input
and real network latency, so it is **not** an end-to-end latency figure.

## R3 vs R4, same scenario, back to back
OrbitSampleGame `--audio`, client 60 s, process working set sampled every 5 s after 15 s.

| Metric | R3 package | R4 build |
|---|---|---|
| Host working set mean / max | 77.7 / 78.5 MiB | 78.3 / 79.0 MiB |
| Client working set mean / max | 90.4 / 90.6 MiB | 87.4 / 88.7 MiB |
| Host CPU (whole-machine %) | 0.47 % | 0.57 % |
| Client CPU mean | 0.625 % | 0.435 % |
| Frames rendered / dropped / decode errors | 3178 / 0 / 0 | 3162 / 0 / 0 |
| Decode / render mean | 0.203 / 0.660 ms | 0.263 / 0.542 ms |
| captureToPresent mean / max | 11.635 / 44.757 ms | 11.867 / 63.950 ms |

Result: equivalent within run-to-run noise. No quality settings were reduced for the comparison.
The R3 checkpoint figures (Host 85.1 MiB, Client 96.6 MiB, 0.657 % CPU, 13.209 ms) came from a
3.6-minute PEAK session and are not directly comparable to a sample-game run.

The **Host window** (GUI mode, R4 orbit_ui) used 96 MiB while streaming vs 68 MiB idle (CPU 0.4 %);
the extra is the Direct2D/D3D11 UI device. It renders only on change and not while minimized.

## Long-duration (R4)
Sample game, 600 s client session: 32 865 frames rendered, 0 dropped, 0 decode errors, 0
keyframe requests; 54.8 fps mean; captureToPresent 11.69 ms mean / 57.39 ms max; client CPU
0.50 %. Working set flat over 117 samples: Host 79.6 mean / 80.7 max MiB, Client 89.0 mean /
89.6 max MiB (no growth trend).

## Other R4 measurements
| Scenario | Frames / dropped / errors | Decode mean | Client CPU | captureToPresent mean |
|---|---|---|---|---|
| Host GUI started from its window, sample game 25 s | 1214 / 0 / 0 | 0.247 ms | 0.37 % | 10.57 ms |
| Software decoding forced, 25 s | 1218 / 0 / 0 | 2.474 ms | 2.38 % | 11.71 ms |
| Muse Dash menu, 45 s | 2398 / 0 / 0 | 0.207 ms | 0.29 % | 10.82 ms |

Software-decode CPU figures are from a fast desktop CPU; older PCs use considerably more.
