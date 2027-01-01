# Third-Party Notices

PicoWisp 1.0.1 is distributed under the MIT License in [LICENSE](./LICENSE).
Its release binaries include the components listed below. The full license
texts are in [`licenses/`](./licenses) and are included in the release archive.

## Firmware

| Component | Copyright and license | License text |
|---|---|---|
| Pico SDK | Copyright (c) Raspberry Pi (Trading) Ltd. and contributors. BSD-3-Clause. | [`Pico-SDK.txt`](./licenses/Pico-SDK.txt) |
| `pico_printf` (part of the Pico SDK) | Copyright (c) 2014 Marco Paland. MIT. | [`Pico-printf.txt`](./licenses/Pico-printf.txt) |
| TinyUSB | Copyright (c) 2018 hathach (tinyusb.org) and contributors, including Ha Thach, Reinhard Panhuber and Raspberry Pi (Trading) Ltd. MIT. | [`TinyUSB.txt`](./licenses/TinyUSB.txt) |
| lwIP | Copyright (c) Swedish Institute of Computer Science and other contributors listed in the license text. BSD-3-Clause. | [`lwIP.txt`](./licenses/lwIP.txt) |
| cyw43-driver, including the embedded CYW43 firmware and NVRAM tables | Copyright (C) 2019-2022 George Robotics Pty Ltd. Raspberry Pi Ltd. grants a license for use with its semiconductor devices (including RP2350); the driver's other license text is also reproduced. The NVRAM table carries a Broadcom Corporation copyright notice. | [`cyw43-driver-LICENSE.RP.txt`](./licenses/cyw43-driver-LICENSE.RP.txt), [`cyw43-driver-LICENSE.txt`](./licenses/cyw43-driver-LICENSE.txt) |
| Newlib runtime library | Copyright notices and BSD-style licenses for the newlib contributors are collected in `COPYING.NEWLIB`. | [`newlib-COPYING.NEWLIB.txt`](./licenses/newlib-COPYING.NEWLIB.txt) |
| GCC runtime library (libgcc) | Copyright (C) Free Software Foundation, Inc. GPL-3.0-or-later with the GCC Runtime Library Exception. | [`GCC-COPYING3.txt`](./licenses/GCC-COPYING3.txt), [`GCC-COPYING.RUNTIME.txt`](./licenses/GCC-COPYING.RUNTIME.txt) |

`pico_rand` also contains public-domain `xoroshiro128**` and `splitmix64` code
dedicated to the public domain by David Blackman and Sebastiano Vigna.

## Windows client

The client statically links the Microsoft Edge WebView2 SDK loader. The SDK
license and its third-party notice are in
[`WebView2-LICENSE.txt`](./client/native/third_party/webview2/LICENSE.txt) and
[`WebView2-NOTICE.txt`](./client/native/third_party/webview2/NOTICE.txt).
The Microsoft Edge WebView2 Runtime is separate Microsoft software and is not
included in the PicoWisp release archive.
