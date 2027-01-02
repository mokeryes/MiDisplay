// Preview-only data. Stable IDs are independent of screen order or label.
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum Id {
    Main,
    Aux,
    Qhd,
    Laptop,
    Book,
}
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct Screen {
    pub id: Id,
    pub alias: [u8; 64],
    pub name: &'static str,
    pub res: &'static str,
    pub hz: u16,
    pub ports: [Option<&'static str>; 2],
    pub host: usize,
    pub light: u32,
    pub off: bool,
}
impl Screen {
    pub fn label(&self) -> String {
        if self.alias[0] == 0 {
            return self.name.to_owned();
        }
        String::from_utf8_lossy(&self.alias)
            .trim_end_matches(char::from(0))
            .to_owned()
    }

    pub fn internal(self) -> bool {
        matches!(self.id, Id::Laptop | Id::Book)
    }
    pub fn port(self) -> &'static str {
        self.ports[self.host].unwrap_or_default()
    }
    pub fn spec(self) -> String {
        format!(
            "{} · {} Hz",
            match self.id {
                Id::Main | Id::Aux => "4K",
                Id::Qhd => "2K",
                _ => self.res,
            },
            self.hz
        )
    }
}
// Append destinations so existing native page requests keep their IDs.
pub const MOUSE_TRACKPAD: usize = 12;
pub const NAV: [(&str, &str); 13] = [
    ("grid", "工作台"),
    ("monitor", "单屏检查器"),
    ("layout", "排列与校准"),
    ("link", "设备与连接"),
    ("mouse", "键鼠共享"),
    ("copy", "剪贴板"),
    ("folder", "文件传输"),
    ("wave", "音频路由"),
    ("palette", "外观与主题"),
    ("bell", "通知与浮层"),
    ("settings", "通用设置"),
    ("info", "关于"),
    ("mouse", "鼠标与触控板"),
];
// Host commands 14/108 exchange stable panel IDs, not visual positions.
pub const MIXER_PANEL: usize = 2;
pub const TABS: [(usize, &str, &str); 3] = [
    (0, "monitor", "屏幕"),
    (MIXER_PANEL, "wave", "音频路由"),
    (1, "copy", "剪贴板"),
];
pub const HOSTS: [&str; 2] = ["Windows", "Mac"];
pub const DEV: [&str; 2] = ["设计主机", "办公笔记本"];
pub const MODULES: [&str; 4] = ["画面与控光", "音频路由", "屏幕开关", "显示拓扑"];
pub const GAIN_DRAG_DEADZONE_PX: i32 = 5;

fn write_utf8_buf<const N: usize>(buf: &mut [u8; N], text: &str) {
    buf.fill(0);
    let mut end = text.len().min(N);
    while end > 0 && !text.is_char_boundary(end) {
        end -= 1;
    }
    buf[..end].copy_from_slice(&text.as_bytes()[..end]);
}

fn read_utf8_buf<const N: usize>(buf: &[u8; N]) -> String {
    let len = buf.iter().position(|&b| b == 0).unwrap_or(N);
    String::from_utf8_lossy(&buf[..len]).into_owned()
}
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub enum HistoryFilter {
    All,
    Text,
    Media,
    Files,
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum TopoMenu {
    Monitor(u32, i32, i32),
    Port(u32, i32, i32),
}
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct QuickCard {
    pub name: &'static str,
    pub spec: &'static str,
    pub portrait: bool,
    pub builtin: bool,
    pub host_badge: &'static str,
    pub ports: [Option<(&'static str, &'static str)>; 2],
    pub active: usize,
    pub light: u32,
    pub off: bool,
}
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct Model {
    pub tab: usize,
    pub page: usize,
    pub sidebar_hidden: bool,
    pub desk_extras: bool,
    pub settings_tab: usize,
    pub layout_tab: usize,
    pub topo_menu: Option<TopoMenu>,
    pub quick_cards: [QuickCard; 3],
    pub quick_confirm: Option<usize>,
    pub selected: Id,
    pub host: usize,
    pub screens: [Screen; 5],
    pub soft: bool,
    pub dark: bool,
    pub depth: u32,
    pub modules: u32,
    pub history_filter: HistoryFilter,
    pub audio_settings: bool,
    pub audio_diagnostics: bool,
    pub audio_menu: Option<u32>,
    pub mic: usize,
    pub dial: bool,
    /// The routing diagram and the matrix share the host's non-dial mode.
    pub audio_matrix: bool,
    pub endpoint: usize,
    pub active_track: [Option<(u32, usize)>; 2],
    pub muted_tracks: u64,
    pub audio_count: [usize; 2],
    pub drag_track: Option<u32>,
    pub gain_drag: Option<(usize, i32, u32, bool)>,
    pub mic_level: crate::live::audio::UnitLevel,
    pub mic_hint: [u8; 192],
    pub sync_hint: [u8; 192],
    pub routes: [[u32; 30]; 2],
    pub gains: [[u32; 30]; 2],
    pub generation: u64,
    pub shortcuts: [[u8; 40]; 3],
    pub host_gain: [u32; 2],
    pub first: usize,
    pub flags: u32,
    pub modal: usize,
    pub latency: usize,
    pub notice: usize,
    pub volume: u32,
    pub volume_hud: bool,
    pub muted: bool,
    pub cal: super::calibration::Session,
    pub offsets: [(i32, i32); 5],
    pub undo: Option<[(i32, i32); 5]>,
    pub zoom: i32,
    pub focus_screen: usize,
    pub pending: [Option<usize>; 5],
    pub drag: Option<(usize, i32, i32)>,
    pub dismissed: bool,
    pub toast: &'static str,
    pub reversed: [bool; 5],
}
impl Default for Model {
    fn default() -> Self {
        use Id::*;
        let audio = |data: [u32; 5]| {
            let mut a = [0; 30];
            a[..5].copy_from_slice(&data);
            a
        };
        let hd = [Some("HDMI 2"), Some("HDMI 1")];
        let screens = [
            (Main, "4K 主屏", "3840 × 2160", 144, hd, 0, 72),
            (
                Aux,
                "4K 副屏",
                "3840 × 2160",
                144,
                [None, Some("DP")],
                1,
                80,
            ),
            (Qhd, "2K 显示器", "2560 × 1440", 144, hd, 1, 55),
            (
                Laptop,
                "Windows 内置屏",
                "2560 × 1600",
                120,
                [Some("Windows"), None],
                0,
                68,
            ),
            (
                Book,
                "Mac 内置屏",
                "2560 × 1600",
                60,
                [None, Some("Mac")],
                1,
                62,
            ),
        ]
        .map(|(id, name, res, hz, ports, host, light)| Screen {
            id,
            alias: [0; 64],
            name,
            res,
            hz,
            ports,
            host,
            light,
            off: false,
        });
        Self {
            tab: 0,
            page: 0,
            sidebar_hidden: false,
            desk_extras: false,
            settings_tab: 0,
            layout_tab: 0,
            topo_menu: None,
            quick_cards: [
                QuickCard {
                    name: "Mi Monitor (1)",
                    spec: "2880 × 5120 · 120 Hz",
                    portrait: true,
                    builtin: false,
                    host_badge: "",
                    ports: [Some(("Mac", "USB-C")), Some(("Windows", "DP 1"))],
                    active: 0,
                    light: 72,
                    off: false,
                },
                QuickCard {
                    name: "Mi Monitor (2)",
                    spec: "3840 × 2160 · 144 Hz",
                    portrait: false,
                    builtin: false,
                    host_badge: "",
                    ports: [Some(("Mac", "HDMI 1")), Some(("Windows", "DP 1"))],
                    active: 1,
                    light: 48,
                    off: false,
                },
                QuickCard {
                    name: "内置显示器",
                    spec: "3024 × 1964 · 120 Hz",
                    portrait: false,
                    builtin: true,
                    host_badge: "Mac",
                    ports: [Some(("Mac", "内置")), None],
                    active: 0,
                    light: 60,
                    off: false,
                },
            ],
            quick_confirm: None,
            selected: Main,
            host: 0,
            screens,
            soft: false,
            dark: false,
            depth: 60,
            modules: 15,
            history_filter: HistoryFilter::All,
            audio_settings: false,
            audio_diagnostics: false,
            audio_menu: None,
            mic: 0,
            dial: false,
            audio_matrix: false,
            endpoint: 0,
            active_track: [None; 2],
            muted_tracks: 0,
            gain_drag: None,
            mic_level: crate::live::audio::UnitLevel(0.0),
            mic_hint: [0; 192],
            sync_hint: [0; 192],
            audio_count: [5, 3],
            drag_track: None,
            routes: [audio([2, 1, 0, 0, 0]), audio([2, 0, 0, 0, 0])],
            gains: [audio([70, 50, 35, 40, 60]), audio([75, 60, 85, 0, 0])],
            generation: 0,
            shortcuts: [[0; 40]; 3],
            host_gain: [80, 65],
            first: 0,
            flags: 0b111111010111,
            modal: 0,
            latency: 0,
            notice: 0,
            volume: 70,
            volume_hud: false,
            muted: false,
            cal: Default::default(),
            offsets: [(0, 0); 5],
            undo: None,
            zoom: 100,
            focus_screen: 0,
            pending: [None; 5],
            drag: None,
            dismissed: false,
            toast: "",
            reversed: [false; 5],
        }
    }
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Action {
    Device(super::live::Op),
    Cal(super::calibration::Op),
    DismissNotice,
    Identify(usize),
    SaveName,
    Window(u32),
    Sidebar,
    ToggleInspector,
    ToggleDeskExtras,
    SettingsTab(usize),
    Page(usize),
    LayoutTab(usize),
    TopoMenu(Option<TopoMenu>),
    Tab(usize),
    Select(Id),
    Host(usize),
    Rename(usize, [u8; 64]),
    Shortcut(usize, [u8; 40]),
    BeginGain(usize, i32),
    DragGain(i32),
    ReleaseGain(usize, i32),
    EndGain,
    ToggleGain(usize),
    AdjustGain(usize, i32),
    First(usize),
    #[allow(dead_code)]
    Power,
    Light(u32),
    Soft(bool),
    Dark(bool),
    Depth(u32),
    Module(usize),
    AudioSettings,
    AudioDiagnostics,
    AudioMenu(Option<u32>),
    Mic(usize),
    Dial,
    AudioMatrix(bool),
    Endpoint(usize),
    Route(usize, usize),
    Gain(u32),
    Restore(u32),
    Switch(usize),
    Modal(usize),
    Latency(usize),
    Notice(usize),
    Volume(u32),
    Mute,
    Step(i32),
    ScreenLight(usize, u32),
    ScreenInput(usize, usize),
    ScreenPower(usize),
    QuickRoute(usize, usize),
    QuickLight(usize, u32),
    QuickPower(usize),
    QuickConfirmOff,
    QuickCancelOff,
    Map(usize),
    BeginInput(usize, usize, bool),
    Toast(&'static str),
    Start(usize, i32, i32),
    End,
    Move(usize, i32, i32),
    Undo,
    Zoom(i32),
    Filter(HistoryFilter),
}
impl Model {
    pub fn on(&self, i: usize) -> bool {
        self.flags & (1 << i) != 0
    }
    pub fn key_name(&self, i: usize) -> String {
        if self.shortcuts[i][0] == 0 {
            return ["⌥ Space", "⌥ D", "⌥ K"][i].to_owned();
        }
        String::from_utf8_lossy(&self.shortcuts[i])
            .trim_end_matches(char::from(0))
            .to_owned()
    }
    pub fn current(&self) -> Screen {
        *self.screens.iter().find(|s| s.id == self.selected).unwrap()
    }
    pub fn enabled(self, i: usize) -> bool {
        self.modules & (1 << i) != 0
    }
    pub fn prefs(self) -> u32 {
        self.depth
            | (self.soft as u32) << 7
            | (self.dark as u32) << 8
            | self.modules << 9
            | (self.flags & (1 << 12)) << 1
    }
    pub fn power_label(&self) -> &'static str {
        if self.current().off {
            "唤醒屏幕"
        } else if self.screens.iter().filter(|s| !s.off).count() <= 1 {
            "保留最后一块屏幕"
        } else {
            "软关闭屏幕"
        }
    }
    pub fn audio_page_size(&self) -> usize {
        if self.dial { 4 } else { 5 }
    }
    pub fn max_audio_first(&self, count: usize) -> usize {
        count.saturating_sub(self.audio_page_size())
    }
    pub fn mic_hint(&self) -> String {
        read_utf8_buf(&self.mic_hint)
    }
    pub fn set_mic_hint(&mut self, text: &str) {
        write_utf8_buf(&mut self.mic_hint, text);
    }
    pub fn sync_hint(&self) -> String {
        read_utf8_buf(&self.sync_hint)
    }
    pub fn set_sync_hint(&mut self, text: &str) {
        write_utf8_buf(&mut self.sync_hint, text);
    }
    pub fn raw(&self, i: usize) -> u32 {
        if i < 2 {
            self.host_gain[i]
        } else {
            self.gains[self.mic][i - 2]
        }
    }
    pub fn cut(&self, i: usize) -> bool {
        self.muted_tracks & (1 << self.track(i)) != 0
    }
    fn track(&self, i: usize) -> usize {
        if i < 2 { i } else { i + self.mic * 30 }
    }
    fn gain(&mut self, i: usize, v: u32) {
        if i < 2 {
            self.muted_tracks &= !(1 << i);
            self.host_gain[i] = v.clamp(1, 100);
        } else {
            self.muted_tracks &= !(1 << self.track(i));
            self.gains[self.mic][i - 2] = v.min(100);
        }
    }
    pub fn apply(&mut self, a: Action) {
        if let Action::Cal(op) = a {
            self.calibrate(op);
            return;
        }
        if matches!(a, Action::Page(_) | Action::Modal(90)) {
            self.dismissed = false;
        }
        let audio_enabled = self.enabled(1);
        let screens = self.screens;
        let can_off = self.screens.iter().filter(|s| !s.off).count() > 1;
        use Action::*;
        let m = self
            .screens
            .iter_mut()
            .find(|s| s.id == self.selected)
            .unwrap();
        match a {
            AudioSettings if self.page == 7 => {
                self.audio_settings = !self.audio_settings;
                self.audio_diagnostics = false;
                self.audio_menu = None;
            }
            AudioDiagnostics if self.page == 7 && self.audio_settings => {
                self.audio_diagnostics = !self.audio_diagnostics;
            }
            Device(super::live::Op::Setting(_, "audio.disconnect" | "audio.mute", _)) => {
                self.audio_menu = None
            }
            AudioMenu(id) if self.page == 7 && self.mic == 0 => self.audio_menu = id,
            DismissNotice => self.dismissed = true,
            Sidebar => self.sidebar_hidden = !self.sidebar_hidden,
            // Page 1 is still the native manage destination. It now means the
            // same desk with details open, including tray and failure links.
            ToggleInspector if self.page <= 1 && self.modal == 0 => {
                self.page = 1 - self.page;
                self.topo_menu = None;
            }
            ToggleDeskExtras if self.page <= 1 => self.desk_extras = !self.desk_extras,
            SettingsTab(index) if index <= 2 => {
                self.page = 10;
                self.settings_tab = index;
                self.modal = 0;
                self.topo_menu = None;
            }
            Page(n) if n < NAV.len() => {
                if matches!(n, 5 | 6) {
                    self.history_filter = HistoryFilter::All;
                }
                if n == 2 {
                    // Direct page requests from the host mean spatial arrangement.
                    self.layout_tab = 0;
                } else if n == 10 {
                    self.settings_tab = 0;
                }
                if self.page != n {
                    self.page = n
                };
                self.modal = 0;
                self.topo_menu = None;
            }
            LayoutTab(n) if n <= 1 => {
                self.page = 2;
                self.layout_tab = n;
                self.topo_menu = None;
            }
            TopoMenu(menu) => self.topo_menu = menu,
            Device(super::live::Op::Setting(_, op, _)) if op.starts_with("layout.topo.") => {
                self.topo_menu = None;
            }
            Switch(i) if i < 13 => self.flags ^= 1 << i,
            Modal(9) => {
                self.focus_screen = if self.current().off {
                    screens.iter().position(|s| !s.off).unwrap_or(0)
                } else {
                    self.selected as usize
                };
                self.modal = 9;
            }
            Modal(0) => {
                self.modal = 0;
                self.topo_menu = None;
                self.quick_confirm = None;
            }
            Identify(i) if i < 5 && !screens[i].off => self.focus_screen = i,
            Modal(i) => self.modal = i,
            Latency(i) => {
                self.latency = i;
                self.modal = 0
            }
            Notice(i) => {
                self.dismissed = false;
                self.notice = i
            }
            Volume(v) => {
                self.volume = v.min(100);
                self.volume_hud = true;
                self.muted = false
            }
            Step(d) => {
                if self.volume_hud {
                    self.volume = (self.volume as i32 + d).clamp(0, 100) as u32;
                    self.muted = false
                } else if !m.off {
                    m.light = (m.light as i32 + d).clamp(0, 100) as u32
                }
            }
            Mute => {
                self.muted = !self.muted;
                self.volume_hud = true
            }
            ScreenLight(i, v) if i < 5 && !screens[i].off => {
                self.screens[i].light = v.min(100);
                self.volume_hud = false
            }
            ScreenPower(i) if i < 5 => {
                if self.screens[i].off {
                    self.screens[i].off = false
                } else if !can_off {
                    self.toast = "请保留至少一块开启的屏幕"
                } else if self.modal == 50 + i {
                    self.screens[i].off = true;
                    self.modal = 0
                } else {
                    self.modal = 50 + i
                }
            }
            ScreenInput(i, h) if i < 5 && h < 2 => {
                self.pending[i] = None;
                if !self.screens[i].off && screens[i].ports[h].is_some() {
                    self.screens[i].host = h
                }
            }
            QuickRoute(i, j) if i < 3 && j < 2 => {
                if !self.quick_cards[i].off
                    && !self.quick_cards[i].builtin
                    && self.quick_cards[i].ports[j].is_some()
                {
                    self.quick_cards[i].active = j;
                }
            }
            QuickLight(i, v) if i < 3 => {
                if !self.quick_cards[i].off {
                    self.quick_cards[i].light = v.min(100);
                    self.volume_hud = false;
                }
            }
            QuickPower(i) if i < 3 => {
                if self.quick_cards[i].off {
                    self.quick_cards[i].off = false;
                    self.quick_confirm = None;
                } else if self.quick_cards.iter().filter(|c| !c.off).count() <= 1 {
                    self.toast = "请保留至少一块开启的屏幕";
                } else {
                    self.quick_confirm = Some(i);
                }
            }
            QuickConfirmOff => {
                if let Some(i) = self.quick_confirm.take()
                    && i < 3
                    && self.quick_cards.iter().filter(|c| !c.off).count() > 1
                {
                    self.quick_cards[i].off = true;
                }
            }
            QuickCancelOff => self.quick_confirm = None,
            Map(h) if h < 2 => {
                let i = m.id as usize;
                if m.ports[h].is_none() {
                    m.ports.swap(0, 1);
                    m.host = h;
                } else if m.ports.iter().all(Option::is_some) {
                    m.ports.swap(0, 1);
                    m.host = 1 - m.host;
                    self.reversed[i] = !self.reversed[i]
                };
                self.host = m.host;
                self.modal = 0
            }
            Toast(t) => self.toast = t,
            BeginInput(i, h, _)
                if i < 5
                    && h < 2
                    && screens[i].host != h
                    && !screens[i].off
                    && screens[i].ports[h].is_some()
                    && self.pending[i].is_none() =>
            {
                self.pending[i] = Some(h)
            }
            End => {
                if let Some((i, _, _)) = self.drag.take() {
                    let rects = [
                        (0, 0, 258, 145),
                        (258, 0, 258, 145),
                        (516, 0, 232, 131),
                        (52, 145, 153, 95),
                        (320, 145, 133, 83),
                    ];
                    let (x, y, w, h) = rects[i];
                    let (dx, dy) = self.offsets[i];
                    let (mut a, mut b) = (x + dx, y + dy);
                    for (j, (l, t, r, u)) in rects.iter().copied().enumerate() {
                        if i == j || screens[j].off {
                            continue;
                        }
                        let (left, top) = (l + self.offsets[j].0, t + self.offsets[j].1);
                        for x in [left - w, left, left + r, left + (r - w) / 2, left + r - w] {
                            if (a - x).abs() < 7 {
                                a = x
                            }
                        }
                        for y in [top - h, top, top + u, top + (u - h) / 2, top + u - h] {
                            if (b - y).abs() < 7 {
                                b = y
                            }
                        }
                    }
                    let clashes = rects.iter().enumerate().any(|(j, &(l, t, r, u))| {
                        let (l, t) = (l + self.offsets[j].0, t + self.offsets[j].1);
                        i != j
                            && !screens[j].off
                            && a < l + r
                            && a + w > l
                            && b < t + u
                            && b + h > t
                    });
                    self.offsets[i] = if clashes {
                        self.undo.unwrap_or(self.offsets)[i]
                    } else {
                        (a - x, b - y)
                    };
                }
            }
            Start(i, x, y) if i < 5 => {
                self.drag = Some((i, x, y));
                self.focus_screen = i;
                self.undo = Some(self.offsets)
            }
            Move(i, x, y) if i < 5 => self.offsets[i] = (x.clamp(-640, 640), y.clamp(-350, 350)),
            Undo => {
                if let Some(pos) = self.undo.take() {
                    self.offsets = pos
                }
            }
            Zoom(v) => self.zoom = v.clamp(65, 160),

            Filter(kind) => self.history_filter = kind,
            Tab(n) if matches!(n, 0 | 1) || (n == MIXER_PANEL && audio_enabled) => {
                self.tab = n;
                self.quick_confirm = None;
            }
            Select(id) => {
                self.selected = id;
                if self.current().ports[self.host].is_none() {
                    self.host = self.current().host
                }
            }
            Host(h) if h < 2 => {
                self.host = h;
                if m.ports[h].is_none() {
                    self.selected = self
                        .screens
                        .iter()
                        .find(|s| s.ports[h].is_some())
                        .unwrap()
                        .id
                }
            }
            Rename(i, name) if i < 5 => {
                let val = String::from_utf8_lossy(&name);
                let value = val.trim_end_matches(char::from(0)).trim();
                if value.is_empty()
                    || value.chars().count() > 16
                    || value.contains(['<', '>', '&', '"', '\''])
                    || screens
                        .iter()
                        .any(|s| s.id as usize != i && s.label() == value)
                {
                    self.toast = "请使用唯一名称，避免特殊符号"
                } else {
                    self.screens[i].alias = name;
                    self.modal = 0;
                }
            }
            Shortcut(i, k) if i < 3 => {
                self.shortcuts[i] = k;
                self.modal = 0
            }
            BeginGain(i, x) if i < 2 + self.audio_count[self.mic] => {
                self.gain_drag = Some((i, x, self.raw(i), false))
            }
            ToggleGain(i) if self.mic == 1 && i >= 2 && i < 2 + self.audio_count[1] => {
                self.muted_tracks ^= 1 << self.track(i)
            }
            DragGain(x) => {
                if let Some((i, start, v, dragging)) = self.gain_drag
                    && (dragging || (x - start).abs() >= GAIN_DRAG_DEADZONE_PX)
                {
                    self.gain_drag = Some((i, start, v, true));
                    let min = if i < 2 { 1 } else { 0 };
                    self.gain(i, (v as i32 + x - start).clamp(min, 100) as u32)
                }
            }
            ReleaseGain(i, x) => {
                let clicked = matches!(
                    self.gain_drag,
                    Some((di, start, _, dragging))
                        if di == i && !dragging && (x - start).abs() < GAIN_DRAG_DEADZONE_PX
                );
                self.gain_drag = None;
                if clicked {
                    if i < 2 && self.dial {
                        self.apply(Route(self.endpoint, i));
                    } else if i >= 2 && self.mic == 0 {
                        self.apply(Endpoint(i - 2));
                    } else if i >= 2 && self.mic == 1 {
                        self.apply(ToggleGain(i));
                    }
                }
            }
            EndGain => self.gain_drag = None,
            AdjustGain(i, d) if i < 2 + self.audio_count[self.mic] => {
                let min = if i < 2 { 1 } else { 0 };
                self.gain(i, (self.raw(i) as i32 + d).clamp(min, 100) as u32)
            }
            First(i) => self.first = i.min(self.max_audio_first(self.audio_count[self.mic])),
            Power if m.off || can_off => m.off = !m.off,
            Light(v) if !m.off => m.light = v.min(100),
            Soft(v) => self.soft = v,
            Dark(v) => self.dark = v,
            Depth(v) => self.depth = v.min(100),
            Module(i) if i < MODULES.len() => self.modules ^= 1 << i,
            Restore(v) if v < 16384 => {
                self.depth = (v & 127).min(100);
                self.soft = v & 128 != 0;
                self.dark = v & 256 != 0;
                self.modules = (v >> 9) & 15;
                self.flags = self.flags & !(1 << 12) | ((v >> 1) & (1 << 12))
            }
            Mic(i) if i < 2 => {
                self.mic = i;
                self.first = 0;
                self.endpoint = 0
            }
            Dial => {
                self.dial = !self.dial;
                self.first = self
                    .first
                    .min(self.max_audio_first(self.audio_count[self.mic]));
            }
            AudioMatrix(matrix) => {
                self.audio_matrix = matrix;
                self.dial = false;
                let last = self.max_audio_first(self.audio_count[self.mic]);
                self.first = self.first.min(last);
                if self.endpoint < self.first
                    || self.endpoint >= self.first + self.audio_page_size()
                {
                    self.first = self.endpoint.min(last);
                }
            }
            Endpoint(i) if i < self.audio_count[self.mic] => self.endpoint = i,
            Route(i, h) if i < self.audio_count[self.mic] && h < 2 => {
                if self.mic == 1 {
                    for j in 0..30 {
                        if j != i {
                            self.routes[1][j] = 0;
                        }
                    }
                }
                self.endpoint = i;
                let turning_on = self.routes[self.mic][i] & (1 << h) == 0;
                self.routes[self.mic][i] ^= 1 << h;
                if self.mic == 0 && turning_on {
                    self.muted_tracks &= !(1 << self.track(i + 2));
                    if self.gains[0][i] == 0 {
                        self.gains[0][i] = 40;
                    }
                }
            }
            Gain(v) => self.gain(2 + self.endpoint, v),
            _ => return,
        }
        if self.page != 7 {
            self.audio_settings = false;
            self.audio_diagnostics = false;
            self.audio_menu = None;
        } else if matches!(
            a,
            Mic(_) | Dial | AudioMatrix(_) | Endpoint(_) | First(_) | Route(..) | Modal(_)
        ) {
            self.audio_menu = None;
        }
        if !self.enabled(1) && self.tab == MIXER_PANEL {
            self.tab = 0
        }
        self.generation += 1;
    }
}
#[cfg(test)]
mod tests {
    use super::{Action::*, Id::*, Model};
    #[test]
    fn preview_actions() {
        let mut m = Model::default();
        m.apply(ScreenLight(1, 17));
        assert_eq!(m.current().light, 72);
        assert_eq!(m.screens[1].light, 17);
        m.apply(BeginInput(0, 1, false));
        assert_eq!(m.screens[0].host, 0);
        assert_eq!(m.pending[0], Some(1));
        m.apply(ScreenInput(0, 1));
        assert_eq!(m.screens[0].host, 1);
        m.apply(ScreenPower(0));
        assert_eq!(m.modal, 50);
        assert!(!m.screens[0].off);
        m.apply(ScreenPower(0));
        assert!(m.screens[0].off);
        m.apply(ScreenPower(0));
        assert!(!m.screens[0].off);
        m.apply(Switch(12));
        let mut n = Model::default();
        n.apply(Restore(m.prefs()));
        assert!(n.on(12));
        m.apply(BeginGain(0, 100));
        m.apply(DragGain(115));
        m.apply(EndGain);
        assert_eq!(m.host_gain[0], 95);
        m.apply(ToggleGain(0));
        assert!(!m.cut(0));
        m.apply(AdjustGain(0, -20));
        assert_eq!(m.raw(0), 75);
        assert!(!m.cut(0));
        m.apply(AdjustGain(0, -200));
        assert_eq!(m.raw(0), 1);
        assert!(!m.cut(0));
        m.apply(Start(2, 0, 0));
        m.apply(Move(2, 0, -80));
        m.apply(End);
        assert_eq!(m.offsets[2], (0, -80));
        m.apply(Undo);
        assert_eq!(m.offsets[2], (0, 0));
    }
    #[test]
    fn protect_last() {
        let mut m = Model::default();
        for s in m.screens {
            m.apply(Select(s.id));
            m.apply(Power)
        }
        assert!(!m.current().off);
        m.apply(Select(Main));
        m.apply(Light(99));
        assert_eq!(m.current().light, 72);
        m.apply(Power);
        assert!(!m.current().off)
    }
    #[test]
    fn connections() {
        let mut m = Model::default();
        assert_eq!(m.screens.iter().flat_map(|s| s.ports).flatten().count(), 7);
        m.apply(Host(1));
        assert_eq!(m.current().port(), "HDMI 2");
        m.apply(ScreenInput(0, 1));
        assert_eq!(m.current().port(), "HDMI 1");
        m.apply(Light(81));
        m.apply(Select(Aux));
        m.apply(ScreenInput(1, 0));
        assert_eq!(m.current().port(), "DP");
        m.apply(Host(0));
        assert_eq!(m.current().light, 81);
    }
    #[test]
    fn settings() {
        let mut m = Model::default();
        for a in [Tab(2), Module(1), Depth(137), Dark(true), Soft(true)] {
            m.apply(a)
        }
        assert_eq!(m.tab, 0);
        assert_eq!(m.depth, 100);
        let mut n = Model::default();
        n.apply(Restore(m.prefs()));
        assert_eq!(n.prefs(), m.prefs());
    }
    #[test]
    fn routes() {
        let mut m = Model::default();
        m.apply(Route(0, 0));
        m.apply(Dial);
        assert_eq!(m.routes[0][0], 3);
        m.apply(Mic(1));
        assert_eq!(m.routes[1][0], 2);
        m.apply(Endpoint(9));
        assert_eq!(m.endpoint, 0);
    }
    #[test]
    fn audio_pagination_bounds() {
        let mut m = Model {
            audio_count: [8, 3],
            dial: false,
            ..Default::default()
        };
        assert_eq!(m.audio_page_size(), 5);
        assert_eq!(m.max_audio_first(8), 3);
        m.apply(First(9));
        assert_eq!(m.first, 3);
        m.apply(Dial);
        assert_eq!(m.audio_page_size(), 4);
        assert_eq!(m.max_audio_first(8), 4);
        m.apply(First(9));
        assert_eq!(m.first, 4);
        m.apply(Dial);
        assert_eq!(m.first, 3);
        m.audio_count[0] = 2;
        m.apply(First(5));
        assert_eq!(m.first, 0);
    }
    #[test]
    fn topology_ui_state_transitions_and_clears() {
        use super::TopoMenu;
        let mut m = Model::default();
        assert_eq!(m.layout_tab, 0);
        assert_eq!(m.topo_menu, None);

        m.apply(LayoutTab(1));
        assert_eq!(m.layout_tab, 1);
        m.apply(LayoutTab(2)); // out of bounds ignored
        assert_eq!(m.layout_tab, 1);

        m.apply(TopoMenu(Some(TopoMenu::Monitor(1, 100, 200))));
        assert_eq!(m.topo_menu, Some(TopoMenu::Monitor(1, 100, 200)));

        // Completing a topology command clears open menu
        m.apply(TopoMenu(Some(TopoMenu::Port(101, 50, 60))));
        m.apply(Device(crate::live::Op::Setting(101, "layout.topo.wire", 0)));
        assert_eq!(m.topo_menu, None);

        // Switching layout tab, page, or closing modal clears open menu
        m.apply(TopoMenu(Some(TopoMenu::Monitor(2, 10, 20))));
        m.apply(LayoutTab(0));
        assert_eq!(m.topo_menu, None);

        m.apply(TopoMenu(Some(TopoMenu::Port(102, 10, 20))));
        m.apply(Page(1));
        assert_eq!(m.topo_menu, None);

        m.apply(TopoMenu(Some(TopoMenu::Monitor(1, 10, 20))));
        m.apply(Modal(0));
        assert_eq!(m.topo_menu, None);
    }
    #[test]
    fn host_tracks_never_mute_or_drop_to_zero() {
        let mut m = Model::default();
        for h in 0..2 {
            m.apply(ToggleGain(h));
            assert!(!m.cut(h));
            m.apply(BeginGain(h, 200));
            m.apply(DragGain(0));
            m.apply(ReleaseGain(h, 0));
            assert_eq!(m.raw(h), 1);
            assert!(!m.cut(h));
            m.apply(AdjustGain(h, -50));
            assert_eq!(m.raw(h), 1);
            assert!(!m.cut(h));
            m.apply(AdjustGain(h, 500));
            assert_eq!(m.raw(h), 100);
            assert!(!m.cut(h));
        }
        // Output track cannot be muted via ToggleGain either (mic == 0).
        m.apply(ToggleGain(2));
        assert!(!m.cut(2));
    }
    #[test]
    fn release_gain_fast_click_and_drag_paths() {
        // 1. i < 2 && !dial -> click is no-op (never mutes host)
        let mut m = Model::default();
        let before_routes = m.routes;
        m.apply(BeginGain(0, 100));
        m.apply(ReleaseGain(0, 101));
        assert!(m.gain_drag.is_none());
        assert!(!m.cut(0));
        assert_eq!(m.routes, before_routes);

        // 2. i < 2 && dial -> click toggles route for current endpoint
        m.apply(Dial);
        m.endpoint = 1;
        let prev = m.routes[0][1];
        m.apply(BeginGain(0, 80));
        m.apply(ReleaseGain(0, 82));
        assert!(m.gain_drag.is_none());
        assert_eq!(m.routes[0][1], prev ^ 1);
        assert!(!m.cut(0));

        // 3. i >= 2 && mic == 0 -> click focuses output card, never mutes
        m.apply(Dial); // back to matrix
        m.endpoint = 0;
        m.apply(BeginGain(4, 60)); // output index 2
        m.apply(ReleaseGain(4, 60));
        assert_eq!(m.endpoint, 2);
        assert!(!m.cut(4));

        // 4. i >= 2 && mic == 1 -> click toggles mic mute
        m.apply(Mic(1));
        assert!(!m.cut(2));
        m.apply(BeginGain(2, 40));
        m.apply(ReleaseGain(2, 40));
        assert!(m.cut(2));
        m.apply(BeginGain(2, 40));
        m.apply(ReleaseGain(2, 41));
        assert!(!m.cut(2));

        // 5. Drag >= 3px does not trigger click action
        m.apply(BeginGain(2, 40));
        m.apply(DragGain(50));
        m.apply(ReleaseGain(2, 50));
        assert!(m.gain_drag.is_none());
        assert!(!m.cut(2));
        assert_eq!(m.raw(2), 85);
    }
    #[test]
    fn output_route_unmutes_only_when_turning_on() {
        let mut m = Model::default();
        // Simulate physical keyboard mute on output 0 (already routed to host 1: bits = 2)
        // and output 2 (unrouted, volume = 0).
        m.muted_tracks = (1 << 2) | (1 << 4);
        m.gains[0][0] = 55;
        m.gains[0][2] = 0;
        assert_eq!(m.routes[0][0], 2);
        assert_eq!(m.routes[0][2], 0);

        // Disconnecting an existing route (output 0, host 1) must NOT unmute.
        m.apply(Route(0, 1));
        assert_eq!(m.routes[0][0], 0);
        assert!(m.cut(2));
        assert_eq!(m.gains[0][0], 55);

        // Turning on a route for a muted output with volume > 0 unmutes and preserves volume.
        m.apply(Route(0, 0));
        assert_eq!(m.routes[0][0], 1);
        assert!(!m.cut(2));
        assert_eq!(m.gains[0][0], 55);

        // Turning on a route for a muted output with volume == 0 unmutes and restores 40%.
        m.apply(Route(2, 1));
        assert_eq!(m.routes[0][2], 2);
        assert!(!m.cut(4));
        assert_eq!(m.gains[0][2], 40);
    }
}
