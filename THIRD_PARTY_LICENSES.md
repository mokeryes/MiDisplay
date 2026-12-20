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
