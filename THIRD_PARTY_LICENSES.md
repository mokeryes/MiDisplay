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

Copyright 2022 - 2025 Zed Industries, Inc.

MiDisplay links GPUI 0.3.0 and its platform crates from [Zed GPUI](https://github.com/zed-industries/gpui). These components carry the [Apache License, Version 2.0](#3-apache-license-version-20). The complete license is reproduced below for offline reading in both packaged applications.

MiDisplay modifies two renderer crates from upstream revision `531fd5df2f7fb9c6f8406f885c5254dfa5755ba9`.

- [gpui_platform_apple 0.3.0](https://crates.io/crates/gpui_platform_apple/0.3.0) includes changes to Metal rendering, backdrop capture, shader compilation and GPUI source discovery. Its original license is preserved in [third_party/gpui_platform_apple/LICENSE-APACHE](third_party/gpui_platform_apple/LICENSE-APACHE).
- [gpui_renderer_d3d11 0.3.0](https://crates.io/crates/gpui_renderer_d3d11/0.3.0) includes changes to Direct3D 11 rendering, backdrop capture and shader compilation. Its original license is preserved in [third_party/gpui_renderer_d3d11/LICENSE-APACHE](third_party/gpui_renderer_d3d11/LICENSE-APACHE).

The [renderer notes](third_party/glass/README.md) document the shared MiDisplay materials and upstream package checksums. Each changed upstream source file identifies the MiDisplay modification.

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

---

## 3. Apache License, Version 2.0

```text
Copyright 2022 - 2025 Zed Industries, Inc.


   Licensed under the Apache License, Version 2.0 (the "License");
   you may not use this file except in compliance with the License.
   You may obtain a copy of the License at


       http://www.apache.org/licenses/LICENSE-2.0


   Unless required by applicable law or agreed to in writing, software
   distributed under the License is distributed on an "AS IS" BASIS,
   WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
   See the License for the specific language governing permissions and
   limitations under the License.




Apache License
                           Version 2.0, January 2004
                        http://www.apache.org/licenses/


   TERMS AND CONDITIONS FOR USE, REPRODUCTION, AND DISTRIBUTION


   1. Definitions.


      "License" shall mean the terms and conditions for use, reproduction,
      and distribution as defined by Sections 1 through 9 of this document.


      "Licensor" shall mean the copyright owner or entity authorized by
      the copyright owner that is granting the License.


      "Legal Entity" shall mean the union of the acting entity and all
      other entities that control, are controlled by, or are under common
      control with that entity. For the purposes of this definition,
      "control" means (i) the power, direct or indirect, to cause the
      direction or management of such entity, whether by contract or
      otherwise, or (ii) ownership of fifty percent (50%) or more of the
      outstanding shares, or (iii) beneficial ownership of such entity.


      "You" (or "Your") shall mean an individual or Legal Entity
      exercising permissions granted by this License.


      "Source" form shall mean the preferred form for making modifications,
      including but not limited to software source code, documentation
      source, and configuration files.


      "Object" form shall mean any form resulting from mechanical
      transformation or translation of a Source form, including but
      not limited to compiled object code, generated documentation,
      and conversions to other media types.


      "Work" shall mean the work of authorship, whether in Source or
      Object form, made available under the License, as indicated by a
      copyright notice that is included in or attached to the work
      (an example is provided in the Appendix below).


      "Derivative Works" shall mean any work, whether in Source or Object
      form, that is based on (or derived from) the Work and for which the
      editorial revisions, annotations, elaborations, or other modifications
      represent, as a whole, an original work of authorship. For the purposes
      of this License, Derivative Works shall not include works that remain
      separable from, or merely link (or bind by name) to the interfaces of,
      the Work and Derivative Works thereof.


      "Contribution" shall mean any work of authorship, including
      the original version of the Work and any modifications or additions
      to that Work or Derivative Works thereof, that is intentionally
      submitted to Licensor for inclusion in the Work by the copyright owner
      or by an individual or Legal Entity authorized to submit on behalf of
      the copyright owner. For the purposes of this definition, "submitted"
      means any form of electronic, verbal, or written communication sent
      to the Licensor or its representatives, including but not limited to
      communication on electronic mailing lists, source code control systems,
      and issue tracking systems that are managed by, or on behalf of, the
      Licensor for the purpose of discussing and improving the Work, but
      excluding communication that is conspicuously marked or otherwise
      designated in writing by the copyright owner as "Not a Contribution."


      "Contributor" shall mean Licensor and any individual or Legal Entity
      on behalf of whom a Contribution has been received by Licensor and
      subsequently incorporated within the Work.


   2. Grant of Copyright License. Subject to the terms and conditions of
      this License, each Contributor hereby grants to You a perpetual,
      worldwide, non-exclusive, no-charge, royalty-free, irrevocable
      copyright license to reproduce, prepare Derivative Works of,
      publicly display, publicly perform, sublicense, and distribute the
      Work and such Derivative Works in Source or Object form.


   3. Grant of Patent License. Subject to the terms and conditions of
      this License, each Contributor hereby grants to You a perpetual,
      worldwide, non-exclusive, no-charge, royalty-free, irrevocable
      (except as stated in this section) patent license to make, have made,
      use, offer to sell, sell, import, and otherwise transfer the Work,
      where such license applies only to those patent claims licensable
      by such Contributor that are necessarily infringed by their
      Contribution(s) alone or by combination of their Contribution(s)
      with the Work to which such Contribution(s) was submitted. If You
      institute patent litigation against any entity (including a
      cross-claim or counterclaim in a lawsuit) alleging that the Work
      or a Contribution incorporated within the Work constitutes direct
      or contributory patent infringement, then any patent licenses
      granted to You under this License for that Work shall terminate
      as of the date such litigation is filed.


   4. Redistribution. You may reproduce and distribute copies of the
      Work or Derivative Works thereof in any medium, with or without
      modifications, and in Source or Object form, provided that You
      meet the following conditions:


      (a) You must give any other recipients of the Work or
          Derivative Works a copy of this License; and


      (b) You must cause any modified files to carry prominent notices
          stating that You changed the files; and


      (c) You must retain, in the Source form of any Derivative Works
          that You distribute, all copyright, patent, trademark, and
          attribution notices from the Source form of the Work,
          excluding those notices that do not pertain to any part of
          the Derivative Works; and


      (d) If the Work includes a "NOTICE" text file as part of its
          distribution, then any Derivative Works that You distribute must
          include a readable copy of the attribution notices contained
          within such NOTICE file, excluding those notices that do not
          pertain to any part of the Derivative Works, in at least one
          of the following places: within a NOTICE text file distributed
          as part of the Derivative Works; within the Source form or
          documentation, if provided along with the Derivative Works; or,
          within a display generated by the Derivative Works, if and
          wherever such third-party notices normally appear. The contents
          of the NOTICE file are for informational purposes only and
          do not modify the License. You may add Your own attribution
          notices within Derivative Works that You distribute, alongside
          or as an addendum to the NOTICE text from the Work, provided
          that such additional attribution notices cannot be construed
          as modifying the License.


      You may add Your own copyright statement to Your modifications and
      may provide additional or different license terms and conditions
      for use, reproduction, or distribution of Your modifications, or
      for any such Derivative Works as a whole, provided Your use,
      reproduction, and distribution of the Work otherwise complies with
      the conditions stated in this License.


   5. Submission of Contributions. Unless You explicitly state otherwise,
      any Contribution intentionally submitted for inclusion in the Work
      by You to the Licensor shall be under the terms and conditions of
      this License, without any additional terms or conditions.
      Notwithstanding the above, nothing herein shall supersede or modify
      the terms of any separate license agreement you may have executed
      with Licensor regarding such Contributions.


   6. Trademarks. This License does not grant permission to use the trade
      names, trademarks, service marks, or product names of the Licensor,
      except as required for reasonable and customary use in describing the
      origin of the Work and reproducing the content of the NOTICE file.


   7. Disclaimer of Warranty. Unless required by applicable law or
      agreed to in writing, Licensor provides the Work (and each
      Contributor provides its Contributions) on an "AS IS" BASIS,
      WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or
      implied, including, without limitation, any warranties or conditions
      of TITLE, NON-INFRINGEMENT, MERCHANTABILITY, or FITNESS FOR A
      PARTICULAR PURPOSE. You are solely responsible for determining the
      appropriateness of using or redistributing the Work and assume any
      risks associated with Your exercise of permissions under this License.


   8. Limitation of Liability. In no event and under no legal theory,
      whether in tort (including negligence), contract, or otherwise,
      unless required by applicable law (such as deliberate and grossly
      negligent acts) or agreed to in writing, shall any Contributor be
      liable to You for damages, including any direct, indirect, special,
      incidental, or consequential damages of any character arising as a
      result of this License or out of the use or inability to use the
      Work (including but not limited to damages for loss of goodwill,
      work stoppage, computer failure or malfunction, or any and all
      other commercial damages or losses), even if such Contributor
      has been advised of the possibility of such damages.


   9. Accepting Warranty or Additional Liability. While redistributing
      the Work or Derivative Works thereof, You may choose to offer,
      and charge a fee for, acceptance of support, warranty, indemnity,
      or other liability obligations and/or rights consistent with this
      License. However, in accepting such obligations, You may act only
      on Your own behalf and on Your sole responsibility, not on behalf
      of any other Contributor, and only if You agree to indemnify,
      defend, and hold each Contributor harmless for any liability
      incurred by, or claims asserted against, such Contributor by reason
      of your accepting any such warranty or additional liability.


   END OF TERMS AND CONDITIONS
```

## UiUi and IPR

MiDisplay includes a native UiUi/IPR renderer for macOS and adaptations of the
material, lens and animation techniques for Metal and Direct3D. Pinned sources:
[UiUi](https://github.com/ktiays/UiUi/tree/cc7b613f82dde62bb85c1a22a30fcf6f7c1825db)
and [IPR](https://github.com/ktiays/IPR/tree/76ece46c9291313af4d88670a339e20ab226c6bd).
The following license texts and notices accompany the distributed software.

### UiUi

MIT License

Copyright (c) 2026 ktiays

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

# Third-Party Notices

UiUi uses or adapts the following third-party software components and assets.

---

## Respring

- **Location:** `include/UiUi/Animation/Spring.h`, `Source/Animation/Spring.cpp`
- **Upstream:** https://github.com/ktiays/Respring
- **License:** MIT License (`Documentation/Licenses/Respring.txt`)

```text
MIT License

Copyright (c) 2024 ktiays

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

## IPR

- **Location:** Fetched automatically into `External/IPR` during build
- **Upstream:** https://github.com/ktiays/IPR
- **License:** MIT License

IPR bundles Clipper2 (Boost Software License 1.0), RTree (Public Domain / MIT), and MaxRects (Public Domain). See IPR's `THIRD_PARTY_NOTICES.md` for full license texts.

---

## stb_image (Web backend)

- **Location:** Used by `Platform/Web/Images/ImageDecoder.cpp` via Emscripten's bundled `stb_image.h`
- **Upstream:** https://github.com/nothings/stb
- **Author:** Sean Barrett
- **License:** Dual-licensed under MIT License or Public Domain (Unlicense)

---

## Vector Symbols & Apple SF Symbols Notice

UiUi does not commit, bundle, or extract Apple SF Symbols artwork. `UIUI_BUILD_SYSTEM_RESOURCES` defaults to `OFF` so `Image::systemNamed` returns null and controls fall back to text labels unless you supply your own vector symbol outlines via `UIUI_SYSTEM_SYMBOLS_DIR`.

Apple's SF Symbols are subject to Apple's license terms, which prohibit redistribution and use on non-Apple platforms. Do not use Apple SF Symbols in commercial products, and avoid relying on extracted SF Symbols in formal or production projects. See [Documentation/SystemSymbols.md](Documentation/SystemSymbols.md) for details.

### IPR

MIT License

Copyright (c) 2025-2026 ktiays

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

# Third-Party Notices

IPR bundles the following third-party software components. Each component remains subject to its own license terms, reproduced below and preserved alongside its source directory.

---

## Clipper2

- **Location:** `Source/Clipper2`
- **Upstream:** https://github.com/AngusJohnson/Clipper2
- **Version:** 2.0.1 (commit `f9c5eb6e14a59f6f5d65fbfb3564519a561cf4fd`)
- **Copyright:** Copyright (c) 2010-2025 Angus Johnson
- **Modifications:** Added `#include <iterator>` to `Source/Clipper2/include/clipper2/clipper.core.h` for standard library compatibility.
- **License:** Boost Software License 1.0 (`Source/Clipper2/LICENSE`)

```text
Boost Software License - Version 1.0 - August 17th, 2003

Permission is hereby granted, free of charge, to any person or organization
obtaining a copy of the software and accompanying documentation covered by
this license (the "Software") to use, reproduce, display, distribute,
execute, and transmit the Software, and to prepare derivative works of the
Software, and to permit third-parties to whom the Software is furnished to
do so, all subject to the following:

The copyright notices in the Software and this entire statement, including
the above license grant, this restriction and the following disclaimer,
must be included in all copies of the Software, in whole or in part, and
all derivative works of the Software, unless such copies or derivative
works are solely in the form of machine-executable object code generated by
a source language processor.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE, TITLE AND NON-INFRINGEMENT. IN NO EVENT
SHALL THE COPYRIGHT HOLDERS OR ANYONE DISTRIBUTING THE SOFTWARE BE LIABLE
FOR ANY DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR
OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE
OR OTHER DEALINGS IN THE SOFTWARE.
```

---

## RTree

- **Location:** `Source/Core/RTree`
- **Upstream:** https://github.com/nushoin/RTree
- **Copyright:** Copyright (c) 2011-2024 Yariv Barkan (based on the C++ template adaptation by Greg Douglas at Auran)
- **License:** Public Domain / MIT License (`Source/Core/RTree/LICENSE`)

```text
The RTree library's source code, including accompanying documentation,
tests and demonstration applications, are licensed under the following
conditions:

The author (Yariv Barkan) explicitly disclaims copyright in all
jurisdictions which recognize such a disclaimer. In such jurisdictions,
this software is released into the Public Domain.

In jurisdictions which do not recognize Public Domain property (e.g. Germany as of
2024), this software is Copyright (c) 2011-2024 by Yariv Barkan, and is
released under the terms of the MIT License (see below).

In jurisdictions which recognize Public Domain property, the user of this
software may choose to accept it either as 1) Public Domain, 2) under the
conditions of the MIT License (see below), or 3) under the terms of dual
Public Domain/MIT License conditions described here, as they choose.

Copyright (c) 2024 Yariv Barkan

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

## MaxRects Bin Packing

- **Location:** `Source/Core/MaxRects`
- **Upstream:** https://github.com/juj/RectangleBinPack
- **Author:** Jukka Jylänki
- **License:** Public Domain (`Source/Core/MaxRects/LICENSE`)

```text
MaxRects bin packing by Jukka Jylänki.

This work is released to Public Domain, do whatever you want with it.
```
