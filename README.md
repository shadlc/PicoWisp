# PicoWisp

PicoWisp lets a Windows PC use a Pico 2 W's Wi-Fi over USB, without a network adapter driver or a separate web panel. The Pico joins a 2.4 GHz router and carries TCP tunnels; the native Windows client provides an HTTP/HTTPS proxy and a small built-in browser.

Current release: client **1.0.1** and firmware **1.0.1**, Windows 10/11 x64. The client supports English, Simplified Chinese and Traditional Chinese. The default USB ID is `0xCAFE:0x0001` and the product name is `PicoWisp`.

## Quick start

1. **Flash the firmware.** Use `PicoWisp-1.0.1.uf2` from the release archive or `firmware/build/picowisp.uf2`. For a first install or recovery, hold BOOTSEL while plugging in the Pico 2 W, then copy the UF2 file to the `RP2350` drive. On a running Pico, choose **Enter BOOTSEL mode...** from the top-right or tray menu and confirm, then copy the file to `RP2350`. Settings and backups from older firmware are not migrated; reconfigure the device after flashing.
2. **Connect.** Run `PicoWisp.exe` from the extracted archive, or `client/dist/PicoWisp-win-x64/PicoWisp.exe` from a local build. The client connects to the `PicoWisp` serial port automatically; use **Refresh** / **Connect** on **Home** to choose it manually.
3. **Join Wi-Fi.** On **Home**, click **Scan**, pick a network and enter its password, or leave it blank for an open network. **Other network** accepts hidden SSIDs. **Save to** selects one of three saved-network slots; a blank password reuses the stored key for the same SSID. Credentials are saved only after a successful connection. Auto-connect at startup is on by default, and **Disconnect** does not erase saved credentials.
4. **Go online.** Use **Open browser** / **Close browser** from the top-right or tray menu. The built-in browser starts at `about:blank`; set **Homepage** under **Settings > Browser** to choose another start page. Web popups use the same toolbar, WebView2 profile and loopback proxy as their opener. Closing a browser window also closes its popups. Type a hostname or URL prefix for inline completion. Continue typing to replace the selected suffix or press Enter to navigate. Under **Settings > Browser**, **Clear history** removes browsing history and address suggestions for the open profile. **Clear cache** removes cached files and website caches. Both keep cookies. **Clear all data** also removes cookies and other profile data. The browser reaches the network through a temporary loopback proxy and the Pico. Other applications can use the local HTTP proxy, which defaults to `127.0.0.1:7890`; stop it before changing its address or port in **Settings > Proxy**.

```powershell
curl.exe -x http://127.0.0.1:7890 http://example.com/
curl.exe -x http://127.0.0.1:7890 https://example.com/
```

## 3D-printed enclosure

Download [PicoWisp-enclosure.stl](https://github.com/shadlc/PicoWisp/releases/download/v1.0.0/PicoWisp-enclosure.stl) from the release assets. The shell measures approximately **55 × 24 × 7.8 mm** when imported into a slicer in millimetres. Printing and fit have not been verified.

## Client behaviour

- **Home and tray.** The main window opens in portrait; closing hides it to the tray by default, and the tray menu can exit. The top-right menu and tray toggle the proxy and built-in browser. **Home** shows only USB, Wi-Fi connection and proxy traffic statistics, with **Proxy running** beside the USB state in the title bar. The mini window shows live speeds and active connections; it is always on top, has no taskbar button and restores on double-click.
- **Traffic and scanning.** Click the request summary (for example `8 requests · 0 active`) on **Home** to open **Connection details**, or the download/upload summary to open **Network details**. **Home** shows current-session traffic; cumulative traffic is saved across restarts and shown only in **Network details**. **Settings > Traffic > Show graphs** controls the live 30/60/120-second speed graphs whether or not Wi-Fi scan results are open. **Scan** lists nearby networks and becomes **Hide list**; clicking it again collapses the list and the next click starts a new scan. A successful connection also collapses the list.
- **Connection details.** The **Active** and **Closed** tabs list host, target address (`IP:port`), protocol, process, local address, start time, download and upload. **Closed** keeps the 200 most recent ended connections from the run. Left-click a row on either tab to highlight it. Sorting keeps the selected connection in view. Right-click an Active row to close that connection or all connections listed when the menu opened. Both listeners keep accepting new connections. Columns fill the window without a horizontal scrollbar. Click a header to sort, then again to reverse; default order is newest start time first, and target address sorts by IPv4 address then port. Protocol is inferred only from the port and up to the first 64 bytes of stream data: HTTP, HTTPS, TLS, SSH, DNS, SMTP, FTP, POP3, IMAP, MQTT, or TCP when unknown. It is not deep packet inspection. Click a process filename with a path to locate it in Explorer. Cells show a text cursor; drag across cells or rows to select text, or drag inside one cell for part of it. `Ctrl+C` or `Ctrl+Insert` copies rows as tab-separated text. Connections from the built-in browser's own loopback listener belong to the current `PicoWisp.exe`; other connections keep their real process attribution.
- **Other windows.** **Network details** shows Wi-Fi, IPv4 address, signal, proxy, active clients, session and accumulated traffic, device health and uptime. **About** keeps inline GitHub and **Licenses & notices** links: GitHub opens in the system default browser, while **Licenses & notices** opens an offline page embedded in the EXE. Network details, Connection details and About are independent top-level windows that remain visible when the main window is hidden or minimized.

## Settings and data

- **Pico 2 W.** Settings are device-wide except Wi-Fi credentials, which are saved per slot (three slots). USB VID/PID (four hex digits, `0001-FFFE`) and the manufacturer string (1-32 UTF-16 code units) default to `CAFE:0001` and `PicoWisp`; use IDs you are entitled to use and keep the product name `PicoWisp`. Other options control tunnels (1-128), power, LED, region, startup join, reconnect, timeouts and DHCP or static IPv4/DNS. USB ID, manufacturer string, region and address changes take effect after restart; changing the USB ID may change the COM port. **Erase this slot** removes only the selected saved network.
- **Backup and upgrade.** Flash the matching firmware using BOOTSEL, then start the new client. **Back up** writes an unencrypted `PicoSettings.pws` containing device settings such as USB ID, manufacturer string, IP and DNS, but not Wi-Fi names or passwords. Keep backups private; older backups are not accepted.
- **Windows client.** Preferences are saved to `%LOCALAPPDATA%\PicoWisp\config.ini`. Placing a `config.ini` beside the EXE before first launch enables portable mode and keeps all client data in that folder. **Language** defaults to **Auto**, which follows the Windows display language and uses English for unsupported languages. Language, theme and **Start with Windows** changes apply immediately. The **System** theme follows the Windows app color mode. Activity log, performance CSV, browser data and document-viewer data are described in [PRIVACY.md](./PRIVACY.md).

## Limitations

- **Firmware.** 2.4 GHz, IPv4, open and WPA2-PSK networks only; WPA3 and enterprise authentication are not supported. Wi-Fi passwords and device settings are stored in plaintext in the last 8 KB of Pico flash; clear saved slots before handing the device on. After a DHCP disconnect the Pico can try other saved networks; a static IP does not roam between networks. Idle TCP connections start probing after about 120 seconds and lwIP reclaims them after repeated silence; client-side timeouts apply independently.
- **Proxy.** HTTP forwarding and `CONNECT` tunneling only. TLS is not terminated, UDP is not proxied, and SOCKS and IPv6 targets are unsupported. Up to 128 tunnels are allowed, but concurrency is bounded by static memory and USB Full-Speed bandwidth; concurrent uploads, especially during downloads, can be slow enough to hit client timeouts. Three shared buffers hold uploads during temporary lwIP memory pressure. A further stalled upload can close with a memory error. The proxy listens on loopback by default; `0.0.0.0` exposes it to every IPv4 interface without authentication, so use it only on trusted networks.
- **Serial, updates and browser.** The USB CDC protocol is unauthenticated and can control the Pico; use it and flashing only from a trusted host. A serial disconnect, Wi-Fi disconnect or network switch stops the proxy and closes the built-in browser. The client is one EXE with no .NET or Visual C++ runtime dependency. The built-in browser and About notices viewer require Microsoft Edge WebView2 Runtime; without it, serial, proxy, native windows and the system-browser GitHub link still work, but embedded notices cannot display. The GitHub repository must be published and reachable. Per-Monitor V2 DPI is supported; mixed-DPI multi-monitor behaviour has not been verified.
- **Compatibility.** Use client 1.0.1 with firmware 1.0.1. USB protocol v2 adds upload FIN and a 32 KiB download window per tunnel. The client returns download credit as the relay consumes data. Older firmware cannot communicate with this client. Use the matching old client to enter BOOTSEL before switching versions, or use the hardware button.

## Build and validation

Run commands from the repository root. Project scripts and prerequisites are documented in [`tools/README.md`](./tools/README.md); build outputs are not tracked.

**Firmware.** Requires CMake, Ninja, `arm-none-eabi-gcc` and Pico SDK 2.3.1 (cyw43, lwIP, TinyUSB). The project was developed with Arduino-Pico 6.5.0's SDK and GCC 16.1.0; adjust paths for your installation. If Ninja is not on `PATH`, add `-DCMAKE_MAKE_PROGRAM=<path-to-ninja.exe>`. The build has one final dual-core profile and produces `firmware/build/picowisp.uf2`.

```powershell
$sdk = "$env:LOCALAPPDATA\Arduino15\packages\rp2040\hardware\rp2040\6.5.0\pico-sdk"
$gcc = "$env:LOCALAPPDATA\Arduino15\packages\rp2040\tools\pqt-gcc\5.0.0-9576866"
cmake -S firmware -B firmware/build -G Ninja -DCMAKE_BUILD_TYPE=Release `
  -DPICO_SDK_PATH="$sdk" -DPICO_TOOLCHAIN_PATH="$gcc"
cmake --build firmware/build
```

**Windows client.** Requires Visual Studio 2022 with C++ x64 tools and the Windows SDK. The build uses static runtime and syncs the EXE to `client/dist/PicoWisp-win-x64/PicoWisp.exe`.

```powershell
cmd /d /c tools\client\build.cmd
cmd /d /c tools\client\test.cmd
.\tools\client\ui_test.ps1
```

`test.cmd` covers protocol, local proxy and window-message checks; UI automation runs against an isolated portable copy with PowerShell 7. The notices page is generated from `THIRD_PARTY_NOTICES.md` and `licenses/` by `python tools/assets/build_notices.py` (Python 3) and committed as `client/native/notices.html`; normal builds do not need Python. Regenerate the icon only when changing it: `python tools/assets/make_logo.py` needs Pillow.

**Release.** Configure `firmware/build-release` like `firmware/build` and run `.\tools\release.ps1 -Destination <existing-directory> [-Build firmware/build-release]` in PowerShell 7. It builds and tests both components, refuses to overwrite an existing 1.0.1 release, and writes a verified archive with the client, firmware, licences, privacy notice, third-party notices, `Usage.txt` and `SHA256SUMS.txt`.

Validation includes firmware host checks, client tests, isolated UI automation and a short Pico 2 W test through the Windows proxy to a LAN HomeBox server. The client and device both reported 1.0.1. Using `tools/diagnostics/upload.ps1`, three 8 MiB transfers per direction averaged 7.62 Mbps down and 6.88 Mbps up. Sixty 1 KiB POST requests had a median response time of 16.51 ms and a 95th percentile of 22.49 ms, with no failures.

Simultaneous downloads and uploads averaged 8.52 Mbps combined with one flow each way (4 MiB per flow, three runs) and 8.63 Mbps with four each way (1 MiB per flow, three runs). One run with eight flows each way transferred 32 MiB in 31.15 seconds. Rates use total payload bytes over elapsed time. Downloads were checked byte for byte and uploads by the length reported by HomeBox. These results depend on USB, host and Wi-Fi conditions. Long-run stability and mixed-DPI multi-monitor behavior remain unverified.

## Project layout and licence

```text
firmware/src/       USB CDC, Wi-Fi, TCP tunnels, protocol and flash settings
firmware/tests/     firmware host-simulation C tests and stubs
client/native/      Win32 client source, resources, generated notices and WebView2 SDK
client/dist/        generated client output (not tracked)
shared/             structures shared by firmware and client
tools/              release, build, test, diagnostics and asset scripts
licenses/           third-party licence texts shipped with releases
```

PicoWisp is released under the [MIT License](./LICENSE). Shipped binaries include third-party components listed with full texts in [THIRD_PARTY_NOTICES.md](./THIRD_PARTY_NOTICES.md) and [`licenses/`](./licenses). See [PRIVACY.md](./PRIVACY.md) for local data, logging and runtime details.
