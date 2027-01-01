# Privacy Notice

This notice covers PicoWisp 1.0.1: the Windows client (`PicoWisp.exe`) and the
Pico 2 W firmware (`PicoWisp-1.0.1.uf2`).

## Collection

PicoWisp has no accounts, analytics, telemetry, crash reporting or automatic
update checks, and operates no server that receives application data. The
project link in About opens GitHub in the system browser only when clicked, under
that browser's own settings. **Licenses & notices** displays a page embedded in
the client without a network request.

Proxy and built-in browser traffic goes to the destinations you request through
the Pico's Wi-Fi connection. Destinations, DNS resolvers and network operators
receive the information normal for such requests. PicoWisp is not an anonymity
service.

## On the Windows PC

Data is stored beside `PicoWisp.exe` when `config.ini` is placed there before
launch; otherwise it is under `%LOCALAPPDATA%\PicoWisp`.

- **`config.ini`** is written automatically and holds interface preferences, the
  proxy listen address and port, homepage, saved COM port, window state and
  cumulative traffic totals. It has no Wi-Fi credentials or site history.
- **Start with Windows** is optional. Enabling it writes the value `PicoWisp`
  (the EXE path) under `HKCU\Software\Microsoft\Windows\CurrentVersion\Run`;
  disabling removes that value.
- **Activity log.** Activity stays in memory unless **Save activity to disk** is
  enabled. Then `activity.log` is written in the data folder with one `.old` file,
  rotating above 2 MiB. Entries can contain timestamps, serial-port events,
  errors and proxy destinations (method, host/IP, port); Debug level can add
  Wi-Fi network names. Passwords, request headers, cookies and bodies are never
  logged. Logs remain until deleted.
- **Performance reports.** Counters stay in memory unless **Record performance
  CSV** is enabled. CSVs contain numeric measurements only — no hosts, IP
  addresses, URLs or requests — and remain under `Reports` until deleted.
  **Copy performance report** copies that numeric data only when clicked.
- **Pico settings backup.** **Back up** writes an unencrypted `PicoSettings.pws`
  on request. It contains device settings such as USB identity, IP and DNS, but
  no Wi-Fi names or passwords.
- **Address completion.** In a regular browser session, `AddressHistory.txt`
  stores up to 100 distinct recently loaded HTTP and HTTPS addresses in plain
  text across restarts. Paths can contain sensitive information. Query strings
  and fragments are omitted, and addresses with embedded credentials are skipped.
  Completion uses local data only. **Settings > Browser > Clear history**
  and **Clear all data** remove this file when the regular profile is open.
  **Clear cache** leaves address history and cookies intact. InPrivate and clear-on-close
  sessions neither read nor update the regular completion history.
- **WebView2 data.** The built-in browser profile is `WebView2`; it can contain
  cookies, cache, history and other site data. InPrivate and clear-on-close use
  temporary or separate sessions and do not erase the ordinary profile. The
  offline notices viewer uses `DocumentWebView2`, which can hold cache, settings
  and other WebView2 data. Close the relevant window before deleting either
  folder.

Microsoft Edge WebView2 Runtime is separate Microsoft software, not part of the
PicoWisp archive. Its connections, diagnostics and data practices are governed
by Microsoft and its settings; PicoWisp receives none of that data.

## On the Pico

- **Wi-Fi credentials.** Up to three network names and passwords are stored in
  plaintext in the last 8 KiB of flash, with a backup settings record. Flash is
  not encrypted. **Erase this slot** removes one saved network from the active
  configuration; reflashing or a full flash erase discards all device data.
- **Device settings.** USB identity, manufacturer, network address, power,
  timeout and related values share that flash area and are sent only as needed
  to operate the device.
- **Runtime data.** Passwords, network names, connection state and proxied
  traffic live in RAM while running. Proxy payload is relayed through RAM
  buffers, not written to flash. The Pico keeps no traffic history and exposes
  no inbound TCP service.

## Local trust and removal

The Windows proxy listens on `127.0.0.1:7890` by default; `0.0.0.0` exposes an
unauthenticated proxy to other IPv4 interfaces. The Pico's USB CDC control
protocol is also unauthenticated. Use trusted hosts only.

To remove local data, exit PicoWisp, delete its data folder (including
`activity.log`, `Reports`, `PicoSettings.pws`, `WebView2` and `DocumentWebView2`)
and disable **Start with Windows** if enabled. Clear saved Wi-Fi slots on the
Pico before passing the device on.
