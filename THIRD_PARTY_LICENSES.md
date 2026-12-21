# Third-Party and Upstream Licenses

MiDisplay's original code, documentation, and derivative modifications are licensed under the **MIT + NO CLAUDE License (`MITNC-1.0`, `LicenseRef-MITNC-1.0`)** in the root [LICENSE](LICENSE) file.

Third-party components and upstream open-source contributions listed below remain subject to their respective original licenses and copyright notices.

---

## 1. Upstream Open-Source Projects

MiDisplay evolved from and incorporates ideas and foundational work from the following MIT-licensed upstream projects:

- **MonitorSwitch** — [HanHan666666/redmi-g-pro-27u-monitorswitch](https://github.com/HanHan666666/redmi-g-pro-27u-monitorswitch) (MIT License)
- **Mimonitor_Toolbox** — [YiHoooong/Mimonitor_Toolbox](https://github.com/YiHoooong/Mimonitor_Toolbox) (MIT License)

Original upstream MIT license notice preserved from the initial MonitorSwitch codebase:

```text
MIT License

Copyright (c) 2026 MonitorSwitch Contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

---

## 2. Bundled Third-Party Components

### Android SDK Platform-Tools (`adb`)

- **Component**: `adb` (and Windows runtime DLLs `AdbWinApi.dll`, `AdbWinUsbApi.dll`)
- **Copyright**: Copyright (c) Google LLC / The Android Open Source Project
- **Source**: <https://developer.android.com/tools/releases/platform-tools>
- **License**: Apache License, Version 2.0

```text
Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
```

### Acoustic Echo Cancellation Core (`third_party/webrtc_aec3`)

- **Component**: `third_party/webrtc_aec3` (`MiDisplayAEC3`, clean-room C++17 acoustic echo cancellation static core)
- **Copyright**: Copyright (c) 2026 MiDisplay Contributors
- **License**: BSD 3-Clause License (`BSD-3-Clause`)
- **License File**: [third_party/webrtc_aec3/LICENSE](third_party/webrtc_aec3/LICENSE)

```text
BSD 3-Clause License
SPDX-License-Identifier: BSD-3-Clause

Copyright (c) 2026 MiDisplay Contributors. All rights reserved.

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the conditions in
third_party/webrtc_aec3/LICENSE are met.
```

### Opus Low-Latency Audio Codec Subset (`third_party/libopus`)

- **Component**: `third_party/libopus` (trimmed from upstream Opus `v1.5.2`, commit `ddbe48383984d56acd9e1ab6a090c54ca6b735a6`, pure C99 48kHz 5ms CELT-only subset)
- **Copyright**: Copyright 2001-2023 Xiph.Org, Skype Limited, Octasic, Jean-Marc Valin, Timothy B. Terriberry, CSIRO, Gregory Maxwell, Mark Borgerding, Erik de Castro Lopo, Mozilla, Amazon
- **Source**: <https://github.com/xiph/opus.git>
- **License**: BSD 3-Clause License (`BSD-3-Clause`)
- **License File**: [third_party/libopus/LICENSE](third_party/libopus/LICENSE)
- **Upstream Manifest**: [third_party/libopus/UPSTREAM_VERSION.md](third_party/libopus/UPSTREAM_VERSION.md)

```text
Copyright 2001-2023 Xiph.Org, Skype Limited, Octasic,
                    Jean-Marc Valin, Timothy B. Terriberry,
                    CSIRO, Gregory Maxwell, Mark Borgerding,
                    Erik de Castro Lopo, Mozilla, Amazon

Redistribution and use in source and binary forms, with or without
modification, are permitted provided that the following conditions
are met:

- Redistributions of source code must retain the above copyright
notice, this list of conditions and the following disclaimer.

- Redistributions in binary form must reproduce the above copyright
notice, this list of conditions and the following disclaimer in the
documentation and/or other materials provided with the distribution.

- Neither the name of Internet Society, IETF or IETF Trust, nor the
names of specific contributors, may be used to endorse or promote
products derived from this software without specific prior written
permission.

THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER
OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF
LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING
NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS
SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

Opus is subject to the royalty-free patent licenses which are
specified at:

Xiph.Org Foundation:
https://datatracker.ietf.org/ipr/1524/

Microsoft Corporation:
https://datatracker.ietf.org/ipr/1914/

Broadcom Corporation:
https://datatracker.ietf.org/ipr/1526/
```

### Zed GPUI Framework (`gpui`, `gpui_platform`)

- **Component**: `gpui = "=0.3.0"`, `gpui_platform = "=0.3.0"` (and companion platform/renderer crates such as `gpui_platform_apple`, `gpui_platform_macos`, `gpui_platform_windows`, `gpui_renderer_d3d11`)
- **Copyright**: Copyright (c) Zed Industries, Inc.
- **Source**: <https://github.com/zed-industries/gpui>
- **License**: Apache License, Version 2.0 (`Apache-2.0`)

```text
Licensed under the Apache License, Version 2.0 (the "License");
you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS,
WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
See the License for the specific language governing permissions and
limitations under the License.
```

### Noto Sans SC / Source Han Sans SC Font (`ui-gpui/assets/fonts/NotoSansSC-*.ttf`)

- **Component**: Bundled CJK UI font files (`NotoSansSC-400.ttf`, `NotoSansSC-500.ttf`, `NotoSansSC-600.ttf`) derived from Source Han Sans / Google Noto Sans SC
- **Copyright**: `Copyright 2014-2021 Adobe (http://www.adobe.com/), with Reserved Font Name 'Source'` (Adobe / Google Noto)
- **License**: SIL Open Font License, Version 1.1 (`OFL-1.1`)
- **License File**: [ui-gpui/assets/fonts/OFL.txt](ui-gpui/assets/fonts/OFL.txt) (FAQ: <https://scripts.sil.org/OFL>)
- **Platform Packaging**:
  - **Windows**: The installer (`Setup.exe`) and portable `.zip` package bundle the complete license text as `NotoSansSC-OFL.txt` alongside the runtime files.
  - **macOS**: Production builds use native system fonts and do **not** bundle `.ttf` font files.

### Rust Static Crate Dependencies (`core-rs` & `ui-gpui`)

- **Components**:
  - `core-rs`: Open-source crate dependencies statically linked into `libmidisplay_core.a` / `midisplay_core.lib` (and on macOS combined into `libmidisplay_mac.a`), locked in [core-rs/Cargo.lock](core-rs/Cargo.lock) and governed by [core-rs/deny.toml](core-rs/deny.toml) (126 external packages across `aarch64-apple-darwin`, `x86_64-apple-darwin`, and `x86_64-pc-windows-msvc`).
  - `ui-gpui`: Open-source crate dependencies statically linked into `libmidisplay_gpui.a` / `midisplay_gpui.lib` (and on macOS combined into `libmidisplay_mac.a`), locked in [ui-gpui/Cargo.lock](ui-gpui/Cargo.lock) and cataloged by `python3 ui-gpui/dependencies.py` in [docs/gpui/dependencies.csv](docs/gpui/dependencies.csv) (439 unique `(name, version, license)` rows across `aarch64-apple-darwin` and `x86_64-pc-windows-msvc`).
- **Strong Copyleft Audit**: **Zero** `GPL`, `LGPL`, or `AGPL` dependencies exist in `docs/gpui/dependencies.csv` or in the platform-filtered `core-rs` dependency graph (`aarch64-apple-darwin`, `x86_64-apple-darwin`, `x86_64-pc-windows-msvc`). *(Note: `r-efi 7.2.0` carries the disjunctive expression `MIT OR Apache-2.0 OR LGPL-2.1-or-later` and appears in the unfiltered `core-rs/Cargo.lock` solely as a UEFI-target transitive dependency of `getrandom 0.4.4` → `tempfile 3.27.0` → build-time tool `cbindgen 0.28.0`; it is not resolved or linked on macOS or Windows targets.)*
- **License Clusters (actual scan results)**:
  - **`core-rs` (`core-rs/deny.toml` allowlist)**: `MIT`, `Apache-2.0`, `BSD-3-Clause`, `BSD-2-Clause`, `ISC`, `CC0-1.0`, `Unicode-DFS-2016`.
  - **`core-rs` (platform-filtered `Cargo.lock` scan)**: `MIT`, `Apache-2.0` (including `Apache-2.0 WITH LLVM-exception`), `BSD-3-Clause`, `CC0-1.0`, `MIT-0`, `Unlicense`, `Unicode-3.0`, `MPL-2.0` (build-time only, see below).
  - **`ui-gpui` (`docs/gpui/dependencies.csv` scan)**: `MIT`, `Apache-2.0` (including `Apache-2.0 WITH LLVM-exception`), `BSD-3-Clause`, `BSD-2-Clause`, `Zlib`, `CC0-1.0`, `0BSD`, `MIT-0`, `Unlicense`, `Unicode-3.0`, `BSL-1.0`, `MPL-2.0` (see below).
- **MPL-2.0 Unmodified Dependency Disclosures (MPL-2.0 §3.1 / §3.2)**:
  All `MPL-2.0` crates below are used **strictly unmodified** directly from crates.io. Complete source code is available at the respective upstream URLs:

  | Crate | Version | Role & Targets | Dependency Path | Upstream Source (MPL-2.0 §3.2) |
  | :--- | :--- | :--- | :--- | :--- |
  | `option-ext` | `0.2.0` | Static library dependency (macOS only: `aarch64-apple-darwin`, `x86_64-apple-darwin`) | `ui-gpui` → `gpui_platform` → `gpui_platform_macos` → `gpui_platform_apple` → `zed-font-kit` → `dirs` → `dirs-sys` → `option-ext` | <https://crates.io/crates/option-ext/0.2.0> |
  | `cbindgen` | `0.28.0` | Build-time code generator only (`ui-gpui`: `aarch64-apple-darwin`, `x86_64-apple-darwin`; `core-rs`: `aarch64-apple-darwin`, `x86_64-apple-darwin`, `x86_64-pc-windows-msvc`) | `ui-gpui` → `gpui_platform_apple` (`[build-dependencies]`); `core-rs` → `midisplay-ffi-c` (`[build-dependencies]`) | <https://crates.io/crates/cbindgen/0.28.0> |

  *No modifications have been made to the MPL-2.0 Covered Software listed above.*
