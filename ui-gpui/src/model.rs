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
    pub name: &'static str,
    pub res: &'static str,
    pub hz: u16,
    pub ports: [Option<&'static str>; 2],
    pub host: usize,
    pub light: u32,
    pub off: bool,
}
impl Screen {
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
pub const NAV: [(&str, &str); 12] = [
    ("grid", "桌面概览"),
    ("monitor", "屏幕管理"),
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
];
pub const TABS: [(&str, &str); 3] = [("monitor", "屏幕"), ("link", "协同"), ("wave", "音频")];
pub const HOSTS: [&str; 2] = ["Windows", "Mac"];
pub const DEV: [&str; 2] = ["设计主机", "办公笔记本"];
pub const MODULES: [&str; 4] = ["画面与控光", "音频路由", "屏幕开关", "显示拓扑"];
pub const STATUS: [&str; 5] = ["在线", "传输中", "已暂停", "跨屏控制", "已锁定"];
#[derive(Copy, Clone, Debug, PartialEq, Eq)]
pub struct Model {
    pub tab: usize,
    pub page: usize,
    pub selected: Id,
    pub host: usize,
    pub screens: [Screen; 5],
    pub soft: bool,
    pub dark: bool,
    pub depth: u32,
    pub modules: u32,
    pub status: usize,
    pub peer: Option<usize>,
    pub mic: usize,
    pub dial: bool,
    pub endpoint: usize,
    pub routes: [[u32; 5]; 2],
    pub gains: [[u32; 5]; 2],
    pub generation: u64,
}
impl Default for Model {
    fn default() -> Self {
        use Id::*;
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
                63,
            ),
            (Qhd, "2K 显示器", "2560 × 1440", 144, hd, 0, 58),
            (
                Laptop,
                "Windows 内置屏",
                "2560 × 1600",
                120,
                [Some("Windows"), None],
                0,
                80,
            ),
            (
                Book,
                "Mac 内置屏",
                "2560 × 1600",
                60,
                [None, Some("Mac")],
                1,
                85,
            ),
        ]
        .map(|(id, name, res, hz, ports, host, light)| Screen {
            id,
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
            selected: Main,
            host: 0,
            screens,
            soft: false,
            dark: false,
            depth: 60,
            modules: 15,
            status: 1,
            peer: None,
            mic: 0,
            dial: false,
            endpoint: 0,
            routes: [[2, 1, 0, 0, 0], [1, 0, 2, 0, 0]],
            gains: [[70, 50, 35, 40, 60], [75, 64, 55, 80, 45]],
            generation: 0,
        }
    }
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Action {
    Window(u32),
    Page(usize),
    Tab(usize),
    Select(Id),
    Host(usize),
    Input(usize),
    Power,
    Light(u32),
    Soft(bool),
    Dark(bool),
    Depth(u32),
    Module(usize),
    Status(usize),
    Peer(usize),
    Mic(usize),
    Dial,
    Endpoint(usize),
    Route(usize, usize),
    Gain(u32),
    Restore(u32),
    Reset,
}
impl Model {
    pub fn current(&self) -> Screen {
        *self.screens.iter().find(|s| s.id == self.selected).unwrap()
    }
    pub fn enabled(self, i: usize) -> bool {
        self.modules & (1 << i) != 0
    }
    pub fn prefs(self) -> u32 {
        self.depth | (self.soft as u32) << 7 | (self.dark as u32) << 8 | self.modules << 9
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
    pub fn apply(&mut self, a: Action) {
        let can_off = self.screens.iter().filter(|s| !s.off).count() > 1;
        use Action::*;
        let m = self
            .screens
            .iter_mut()
            .find(|s| s.id == self.selected)
            .unwrap();
        match a {
            Page(n) if n < NAV.len() => self.page = n,
            Tab(n) if n < TABS.len() && (n != 2 || self.modules & 2 != 0) => self.tab = n,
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
            Input(h) if !m.off && h < 2 && m.ports[h].is_some() => {
                m.host = h;
                self.host = h
            }
            Power if m.off || can_off => m.off = !m.off,
            Light(v) if !m.off => m.light = v.min(100),
            Soft(v) => self.soft = v,
            Dark(v) => self.dark = v,
            Depth(v) => self.depth = v.min(100),
            Module(i) if i < MODULES.len() => self.modules ^= 1 << i,
            Restore(v) if v < 8192 => {
                self.depth = (v & 127).min(100);
                self.soft = v & 128 != 0;
                self.dark = v & 256 != 0;
                self.modules = v >> 9
            }
            Status(i) if i < STATUS.len() => self.status = i,
            Peer(i) if i < 2 => self.peer = if self.peer == Some(i) { None } else { Some(i) },
            Mic(i) if i < 2 => self.mic = i,
            Dial => self.dial = !self.dial,
            Endpoint(i) if i < 5 => self.endpoint = i,
            Route(i, h) if i < 5 && h < 2 => self.routes[self.mic][i] ^= 1 << h,
            Gain(v) => self.gains[self.mic][self.endpoint] = v.min(100),
            Reset => {
                let old = *self;
                *self = Self {
                    page: old.page,
                    generation: old.generation,
                    ..Self::default()
                }
            }
            _ => return,
        }
        if !self.enabled(1) && self.tab == 2 {
            self.tab = 0
        }
        self.generation += 1;
    }
}
#[cfg(test)]
mod tests {
    use super::{Action::*, Id::*, Model};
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
        m.apply(Input(1));
        assert_eq!(m.current().port(), "HDMI 1");
        m.apply(Light(81));
        m.apply(Select(Aux));
        m.apply(Input(0));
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
        assert_eq!(m.routes[1][0], 1);
        m.apply(Endpoint(9));
        assert_eq!(m.endpoint, 0);
    }
}
