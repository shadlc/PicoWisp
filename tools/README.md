# Project tools

Run commands from the repository root; scripts locate sources and outputs themselves.

| Path | Purpose |
| --- | --- |
| `tools/release.ps1` | Build the configured firmware directory, run host firmware/client/UI checks, and package a 1.0.1 release |
| `tools/client/build.cmd` | Build the client and sync `client/dist` |
| `tools/client/test.cmd` | Build and run protocol, local-proxy and window-message checks |
| `tools/client/ui_test.ps1` | Run isolated UI automation (helpers in `tools/client/ui_helpers.ps1`) |
| `tools/firmware/*.ps1` | Host simulations for flash storage, Wi-Fi join/retry, watchdog, TCP flow control, DNS cancellation, receive pool, link transmit and USB IN sync; `-Build` selects where test binaries are written |
| `tools/diagnostics/*.ps1`, `*.py` | Optional throughput, latency, idle-tunnel and physical replug checks, plus HTTP test peers |
| `tools/assets/make_logo.py` | Regenerate the client icon PNG and ICO (needs Pillow) |
| `tools/assets/build_notices.py` | Regenerate the embedded notices page after changing `THIRD_PARTY_NOTICES.md` or `licenses/` (needs Python 3) |

Requirements: PowerShell 7 for `tools/release.ps1`, `tools/client/ui_test.ps1` and scripts marked `#requires -Version 7.0`; Python 3.9+ for peer scripts and regenerating notices; a host GCC for firmware host checks and releases; CMake, Ninja, `arm-none-eabi-gcc` and Pico SDK 2.3.1 for firmware; Visual Studio 2022 with C++ x64 tools and the Windows SDK for the client; `curl.exe` for the idle-tunnel check; Pillow only for the icon. Normal builds do not run Python because `client/native/notices.html` is generated ahead of time.

The firmware has one final profile; `tools/release.ps1` requires client and firmware versions to be exactly `1.0.1` and never configures the build. Prepare `firmware/build-release` first as described in the root README. Diagnostics cover `summary.ps1` (summarises opt-in client performance CSVs), `upload.ps1`, `peer.py`, `test_peer.py`, `idle.ps1` and `recovery.ps1`. Use them only with trusted networks and your own test hosts; never expose the test peer to the Internet.
