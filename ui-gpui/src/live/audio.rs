use super::*;
use model::{Action::*, Model};

mod output_icon;

#[derive(Clone, Copy, Debug, Default, Deserialize)]
#[serde(transparent)]
pub struct UnitLevel(pub f32);

impl UnitLevel {
    pub fn get(self) -> f32 {
        if self.0.is_finite() {
            self.0.clamp(0.0, 1.0)
        } else {
            0.0
        }
    }

    pub fn permille(self) -> u16 {
        (self.get() * 1000.0).round() as u16
    }
}

impl PartialEq for UnitLevel {
    fn eq(&self, other: &Self) -> bool {
        self.permille() == other.permille()
    }
}

impl Eq for UnitLevel {}

#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
pub(crate) struct Track {
    pub id: u32,
    pub name: String,
    pub icon: String,
    pub volume: u32,
    pub muted: bool,
    pub bits: u32,
    pub active: bool,
    pub effective: Vec<u32>,
    pub hint: String,
    // Only output tracks from hosts providing ownership metadata set this.
    #[serde(default)]
    pub local: Option<bool>,
}
#[derive(Debug, Clone, Default, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase", default)]
pub(crate) struct AudioSyncTelemetry {
    pub backend: String,      // "rustSyncV3" | "legacy"
    pub mode: String,         // "bypass" | "solo" | "sync"
    pub codec: String,        // "pcm16" | "opus" | "idle"
    pub secure: bool,         // Phase 3.5 mda2-aead-v1 AEAD 激活态
    pub clock_synced: bool,   // M2 凸包媒体时钟锁定态
    pub clock_offset_us: i64, // 对端 - 本机时钟偏移 (us)
    pub sync_error_us: i32,   // worst_audio_sync_err_us / RenderResult.sync_error_us
    pub calibration: String,  // "idle" | "running" | "ok:+12.4ms" | "failed"
    #[serde(default)]
    pub hint: String,
}
#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
pub(crate) struct Mixer {
    pub hosts: [Option<Track>; 2],
    #[serde(deserialize_with = "output_icon::deserialize")]
    pub outputs: Vec<Track>,
    pub inputs: Vec<Track>,
    pub dial: bool,
    pub visible: bool,
    pub aec: bool,
    pub processing: bool,
    pub keys: bool,
    pub tap: bool,
    pub bridge: String,
    pub master: Track,
    #[serde(default)]
    pub sync: Option<AudioSyncTelemetry>,
    #[serde(default, rename = "micLevel")]
    pub mic_level: UnitLevel,
    #[serde(default, rename = "micHint")]
    pub mic_hint: String,
}
pub(crate) fn mixer() -> Option<Mixer> {
    with(|s| s.snapshot.audio.clone()).flatten()
}
// Absolute matrix sliders send the same coalesced writes as the workbench.
// Keep the displayed value and the next arrow key in sync until the host replies.
pub(crate) fn pending_volume(id: u32) -> Option<u32> {
    with(|s| s.pending_for(id, "audio.volume").map(|r| r.value)).flatten()
}

pub(crate) fn pending(op: &str) -> bool {
    with(|s| s.pending.values().any(|r| r.op == op)).unwrap_or(false)
}
impl Mixer {
    pub fn list(&self, mic: usize) -> &[Track] {
        if mic == 0 {
            &self.outputs
        } else {
            &self.inputs
        }
    }
    pub fn valid(&self) -> bool {
        let mut ids = HashSet::new();
        self.outputs.len() <= 30
            && self.inputs.len() <= 30
            && self
                .hosts
                .iter()
                .flatten()
                .chain(&self.outputs)
                .chain(&self.inputs)
                .all(|t| t.id != 0 && ids.insert(t.id) && t.bits <= 3 && t.volume <= 100)
    }
    fn restore(&self, m: &mut Model, s: &State) {
        m.dial = self.dial;
        m.modules = (m.modules & !2) | ((self.visible as u32) << 1);
        if !self.visible && m.tab == model::MIXER_PANEL {
            m.tab = 0
        }
        m.muted_tracks = 0;
        m.host_gain = [0; 2];
        m.routes = [[0; 30]; 2];
        m.gains = [[0; 30]; 2];
        let volume = |t: &Track| {
            s.pending_for(t.id, "audio.volume")
                .map_or(t.volume, |p| p.value)
        };
        for (i, t) in self.hosts.iter().enumerate() {
            m.host_gain[i] = t.as_ref().map_or(0, |v| volume(v).clamp(1, 100));
        }
        for j in 0..2 {
            let list = self.list(j);
            m.audio_count[j] = list.len();
            for (i, t) in list.iter().enumerate() {
                m.gains[j][i] = volume(t);
                m.routes[j][i] = t.bits;
                if t.muted {
                    m.muted_tracks |= 1 << (2 + j * 30 + i)
                }
            }
        }
        let list = self.list(m.mic);
        let active = list.iter().enumerate().find(|(_, e)| e.active);
        // A hotplug can move the selected ID without changing it. Compare against
        // the previous host snapshot, not the optimistic selection in m.endpoint:
        // a late echo must not undo a user's page or route change.
        let focus = active.map(|(i, t)| (t.id, i));
        let active_changed = focus != m.active_track[m.mic];
        m.active_track[m.mic] = focus;
        let window = m.audio_page_size();
        let max_first = m.max_audio_first(list.len());
        if let Some((id, _)) = active {
            if active_changed {
                m.endpoint = id;
                if id < m.first {
                    m.first = id;
                } else if id >= m.first + window {
                    m.first = id.saturating_sub(window - 1);
                }
            } else if m.endpoint >= list.len() {
                m.endpoint = id;
            }
        } else if m.endpoint >= list.len() {
            m.endpoint = 0;
        }
        let has_active_unmuted_mic = self.inputs.iter().any(|t| t.bits != 0 && !t.muted);
        m.mic_level = if has_active_unmuted_mic {
            UnitLevel(self.mic_level.get())
        } else {
            UnitLevel(0.0)
        };
        m.set_mic_hint(&self.mic_hint);
        m.set_sync_hint(self.sync.as_ref().map_or("", |sync| sync.hint.as_str()));
        m.first = m.first.min(max_first);
        if let Some(id) = m.audio_menu
            && (m.mic != 0
                || if m.dial || !m.audio_matrix {
                    self.outputs.get(m.endpoint).map(|t| t.id) != Some(id)
                } else {
                    !self
                        .outputs
                        .iter()
                        .skip(m.first)
                        .take(window)
                        .any(|t| t.id == id)
                })
        {
            m.audio_menu = None;
        }
        if let Some((i, _, _, _)) = m.gain_drag
            && self.track(m, i).map(|t| t.id) != m.drag_track
        {
            m.gain_drag = None;
            m.drag_track = None;
        }
    }
    fn track(&self, m: &Model, i: usize) -> Option<&Track> {
        if i < 2 {
            self.hosts[i].as_ref()
        } else {
            self.list(m.mic).get(i - 2)
        }
    }
    fn event(&self, a: Action, old: &Model, m: &mut Model) -> Option<Op> {
        let list = self.list(m.mic);
        let volume = |i| {
            let value = if i < 2 {
                m.raw(i).clamp(1, 100)
            } else {
                m.raw(i).min(100)
            };
            self.track(m, i)
                .map(|t| Op::Setting(t.id, "audio.volume", value))
        };
        match a {
            BeginGain(i, _) => {
                m.drag_track = self.track(m, i).map(|t| t.id);
                None
            }
            ReleaseGain(i, x) => {
                m.drag_track = None;
                let clicked = matches!(
                    old.gain_drag,
                    Some((di, start, _, dragging))
                        if di == i && !dragging && (x - start).abs() < model::GAIN_DRAG_DEADZONE_PX
                );
                if !clicked {
                    return None;
                }
                if i < 2 && old.dial {
                    self.event(Route(old.endpoint, i), old, m)
                } else if i >= 2 && old.mic == 0 {
                    self.event(Endpoint(i - 2), old, m)
                } else if i >= 2 && old.mic == 1 {
                    self.event(ToggleGain(i), old, m)
                } else {
                    None
                }
            }
            EndGain => {
                m.drag_track = None;
                None
            }
            Dial => Some(Op::Setting(0, "audio.dial", m.dial as u32)),
            AudioMatrix(_) if old.dial => Some(Op::Setting(0, "audio.dial", 0)),
            Mic(_) => {
                let active = list.iter().enumerate().find(|(_, t)| t.active);
                m.active_track[m.mic] = active.map(|(i, t)| (t.id, i));
                m.endpoint = active.map_or(0, |(idx, _)| idx);
                let window = m.audio_page_size();
                m.first = m
                    .endpoint
                    .saturating_sub(window - 1)
                    .min(m.max_audio_first(list.len()));
                None
            }
            Endpoint(i) => Some(Op::Setting(list.get(i)?.id, "audio.focus", 0)),
            Route(i, h) => {
                let target = list.get(i)?;
                let host = self.hosts.get(h)?.as_ref()?;
                if m.mic == 0 && !target.active {
                    dispatch(Device(Op::Setting(target.id, "audio.focus", 0)));
                }
                Some(Op::Setting(target.id, "audio.route", host.id))
            }
            ToggleGain(i) => (m.mic == 1 && i >= 2)
                .then(|| self.track(m, i).map(|t| Op::Setting(t.id, "audio.mute", 0)))
                .flatten(),
            AdjustGain(i, _) => volume(i),
            DragGain(_) => {
                let (i, _, _, dragging) = m.gain_drag?;
                dragging.then(|| volume(i)).flatten()
            }
            Gain(_) => volume(m.endpoint + 2),
            Module(1) => Some(Op::Setting(0, "audio.show", u32::from(m.enabled(1)))),
            _ => None,
        }
    }
}
fn should_rollback_on_none(a: Action, old: &Model, m: &Model) -> bool {
    match a {
        Route(..) | ToggleGain(_) | AdjustGain(..) | Gain(_) => true,
        DragGain(_) => matches!(m.gain_drag, Some((_, _, _, true))),
        ReleaseGain(i, x) => {
            let clicked = matches!(
                old.gain_drag,
                Some((di, start, _, dragging))
                    if di == i && !dragging && (x - start).abs() < model::GAIN_DRAG_DEADZONE_PX
            );
            clicked && ((i < 2 && old.dial) || (i >= 2 && old.mic == 1))
        }
        _ => false,
    }
}
pub(crate) fn update(a: Action, old: &Model, m: &mut Model) -> Option<Op> {
    with(|s| {
        let mix = s.snapshot.audio.as_ref()?;
        if matches!(a, Device(Op::Sync)) {
            mix.restore(m, s);
            return None;
        }
        let op = mix.event(a, old, m);
        if op.is_none() && should_rollback_on_none(a, old, m) {
            mix.restore(m, s)
        }
        op
    })
    .flatten()
}

#[cfg(test)]
mod tests {
    use super::{Action, AudioSyncTelemetry, Mixer, Model, Op, State, Track, UnitLevel};
    fn track(id: u32) -> Track {
        Track {
            id,
            name: "同名".into(),
            icon: "mic".into(),
            volume: 55,
            muted: false,
            bits: 0,
            active: false,
            effective: vec![],
            hint: String::new(),
            local: None,
        }
    }
    fn mixer() -> Mixer {
        Mixer {
            hosts: [None, Some(track(1))],
            outputs: vec![track(2)],
            inputs: (3..11).map(track).collect(),
            dial: true,
            visible: true,
            aec: false,
            processing: false,
            keys: false,
            tap: false,
            bridge: String::new(),
            master: track(0),
            sync: None,
            mic_level: UnitLevel::default(),
            mic_hint: String::new(),
        }
    }
    #[test]
    fn audio_hotplug_cancels_drag() {
        let mut mix = mixer();
        let mut m = Model::default();
        let state = State::default();
        mix.restore(&mut m, &state);
        let a = Action::BeginGain(2, 50);
        let old = m;
        m.apply(a);
        mix.event(a, &old, &mut m);
        assert_eq!(m.drag_track, Some(2));
        mix.outputs[0] = track(20);
        mix.restore(&mut m, &state);
        assert!(m.gain_drag.is_none());
    }
    #[test]
    fn output_menu_tracks_visible_identity_in_matrix_and_dial() {
        let mut mix = mixer();
        mix.dial = false;
        mix.outputs = (20..27).map(track).collect();
        let mut m = Model {
            audio_menu: Some(21),
            audio_matrix: true,
            ..Model::default()
        };
        let state = State::default();
        mix.restore(&mut m, &state);
        assert_eq!(m.audio_menu, Some(21));
        m.first = 2;
        mix.restore(&mut m, &state);
        assert_eq!(m.audio_menu, None);
        m.audio_menu = Some(22);
        mix.outputs[2] = track(42);
        mix.restore(&mut m, &state);
        assert_eq!(m.audio_menu, None);
        mix.dial = true;
        m.audio_menu = Some(23);
        m.endpoint = 3;
        mix.restore(&mut m, &state);
        assert_eq!(m.audio_menu, Some(23));
        m.endpoint = 4;
        mix.restore(&mut m, &state);
        assert_eq!(m.audio_menu, None);
        m.audio_menu = Some(24);
        m.mic = 1;
        mix.restore(&mut m, &state);
        assert_eq!(m.audio_menu, None);
    }
    #[test]
    fn diagram_and_matrix_preserve_routes_and_only_leave_the_dial_once() {
        use Action::{AudioMatrix, First};
        let mut mix = mixer();
        mix.outputs = (20..28).map(track).collect();
        mix.outputs[6].active = true;
        mix.outputs[6].bits = 2;
        let mut m = Model {
            page: 7,
            ..Model::default()
        };
        let state = State::default();
        mix.restore(&mut m, &state);
        assert_eq!(m.endpoint, 6);
        let old = m;
        m.apply(AudioMatrix(false));
        assert_eq!(
            mix.event(AudioMatrix(false), &old, &mut m),
            Some(Op::Setting(0, "audio.dial", 0))
        );
        mix.dial = false;
        m.audio_menu = Some(25);
        mix.restore(&mut m, &state);
        assert!(m.audio_menu.is_none());
        assert!(!m.dial && !m.audio_matrix);
        let old = m;
        m.apply(AudioMatrix(true));
        assert_eq!(mix.event(AudioMatrix(true), &old, &mut m), None);
        assert_eq!(m.routes, old.routes);
        assert_eq!(m.endpoint, 6);
        assert!(!m.dial && m.audio_matrix);
        m.apply(First(0));
        m.apply(AudioMatrix(false));
        assert!((m.first..m.first + m.audio_page_size()).contains(&m.endpoint));
    }

    #[test]
    fn removing_a_preceding_device_keeps_the_dial_on_the_same_output() {
        let mut mix = mixer();
        mix.outputs = (20..23).map(track).collect();
        mix.outputs[1].active = true;
        let mut m = Model::default();
        mix.restore(&mut m, &State::default());
        assert_eq!(m.endpoint, 1);
        mix.outputs.remove(0);
        mix.restore(&mut m, &State::default());
        assert_eq!(m.endpoint, 0);
        let old = m;
        m.apply(Action::Gain(47));
        assert_eq!(
            mix.event(Action::Gain(47), &old, &mut m),
            Some(Op::Setting(21, "audio.volume", 47))
        );
    }

    #[test]
    fn audio_late_microphone_routes_by_id() {
        let mut mix = mixer();
        let mut m = Model {
            mic: 1,
            ..Default::default()
        };
        mix.inputs[7].active = true;
        mix.restore(&mut m, &State::default());
        assert_eq!((m.endpoint, m.first), (7, 4));
        let old = m;
        assert_eq!(
            mix.event(Action::Route(7, 1), &old, &mut m),
            Some(Op::Setting(10, "audio.route", 1))
        );
        assert_eq!(mix.event(Action::Route(7, 0), &old, &mut m), None);
        assert!(mix.valid());
        mix.inputs.push(track(2));
        assert!(!mix.valid());
    }
    #[test]
    fn route_on_page_two_does_not_snap_back_on_stale_or_missing_focus() {
        for dial in [false, true] {
            let mut mix = Mixer {
                hosts: [Some(track(1)), Some(track(2))],
                outputs: (10..18).map(track).collect(),
                inputs: vec![],
                dial,
                visible: true,
                aec: false,
                processing: false,
                keys: false,
                tap: false,
                bridge: String::new(),
                master: track(0),
                sync: None,
                mic_level: UnitLevel::default(),
                mic_hint: String::new(),
            };
            mix.outputs[0].active = true;
            let mut m = Model::default();
            let state = State::default();
            mix.restore(&mut m, &state);
            assert_eq!(
                (m.endpoint, m.first, m.active_track[0]),
                (0, 0, Some((10, 0)))
            );

            let page_two = if dial { 4 } else { 3 };
            m.apply(Action::First(page_two));
            assert_eq!(m.first, page_two);

            let old = m;
            m.apply(Action::Route(5, 0));
            assert_eq!(
                mix.event(Action::Route(5, 0), &old, &mut m),
                Some(Op::Setting(15, "audio.route", 1))
            );
            assert_eq!(m.endpoint, 5);

            // Stale backend snapshot still reports output 0 as active.
            mix.outputs[5].bits = 1;
            mix.restore(&mut m, &state);
            assert_eq!(m.first, page_two);
            assert_eq!(m.endpoint, 5);

            // Snapshot with no active focus also preserves user's page.
            mix.outputs[0].active = false;
            mix.restore(&mut m, &state);
            assert_eq!(m.first, page_two);
            assert_eq!(m.endpoint, 5);

            // Real backend focus change to an off-page output scrolls minimally.
            mix.outputs[0].active = true;
            mix.restore(&mut m, &state);
            assert_eq!(m.endpoint, 0);
            assert_eq!(m.first, 0);

            // Shrinking the output list clamps pagination and endpoint safely.
            m.apply(Action::First(page_two));
            assert_eq!(m.first, page_two);
            mix.outputs.truncate(6);
            mix.outputs[0].active = false;
            m.endpoint = 7;
            mix.restore(&mut m, &state);
            assert_eq!(m.first, if dial { 2 } else { 1 });
            assert_eq!(m.endpoint, 0);

            mix.outputs.truncate(3);
            mix.restore(&mut m, &state);
            assert_eq!(m.first, 0);
            assert_eq!(m.endpoint, 0);
        }
    }
    #[test]
    fn mixer_sync_telemetry_is_backward_compatible() {
        let legacy: Mixer = serde_json::from_str(
            r#"{"hosts":[null,null],"outputs":[],"inputs":[],"dial":false,"visible":true,"aec":false,"processing":false,"keys":false,"tap":false,"bridge":"","master":{"id":0,"name":"主音量","icon":"speaker","volume":50,"muted":false,"bits":0,"active":false,"effective":[],"hint":""}}"#,
        )
        .unwrap();
        assert!(legacy.sync.is_none());

        let with_sync: Mixer = serde_json::from_str(
            r#"{"hosts":[null,null],"outputs":[],"inputs":[],"dial":false,"visible":true,"aec":true,"processing":true,"keys":false,"tap":false,"bridge":"","master":{"id":0,"name":"主音量","icon":"speaker","volume":50,"muted":false,"bits":0,"active":false,"effective":[],"hint":""},"sync":{"backend":"rustSyncV3","mode":"sync","codec":"opus","secure":true,"clockSynced":true,"clockOffsetUs":-12400,"syncErrorUs":350,"calibration":"ok:+12.4ms"}}"#,
        )
        .unwrap();
        assert_eq!(
            with_sync.sync,
            Some(AudioSyncTelemetry {
                backend: "rustSyncV3".into(),
                mode: "sync".into(),
                codec: "opus".into(),
                secure: true,
                clock_synced: true,
                clock_offset_us: -12_400,
                sync_error_us: 350,
                calibration: "ok:+12.4ms".into(),
                hint: String::new(),
            })
        );
    }

    fn set_live_mixer(mix: Mixer) {
        super::LIVE.with(|l| {
            let mut state = State::default();
            state.snapshot.audio = Some(mix);
            *l.borrow_mut() = Some(state);
        });
    }

    fn clear_live() {
        super::LIVE.with(|l| {
            *l.borrow_mut() = None;
        });
    }

    #[test]
    fn restore_never_mutes_hosts_and_clamps_online_host_volume() {
        let mut h0 = track(1);
        h0.muted = true;
        h0.volume = 0;
        let mut out0 = track(10);
        out0.muted = true;
        out0.volume = 0;
        let mix = Mixer {
            hosts: [Some(h0), None],
            outputs: vec![out0],
            inputs: vec![track(20)],
            dial: false,
            visible: true,
            aec: false,
            processing: false,
            keys: false,
            tap: false,
            bridge: String::new(),
            master: track(0),
            sync: None,
            mic_level: UnitLevel::default(),
            mic_hint: String::new(),
        };
        let mut m = Model::default();
        mix.restore(&mut m, &State::default());
        assert_eq!(m.host_gain[0], 1);
        assert_eq!(m.host_gain[1], 0);
        assert!(!m.cut(0));
        assert!(!m.cut(1));
        assert!(m.cut(2));
        assert_eq!(m.gains[0][0], 0);
    }

    #[test]
    fn update_release_gain_fast_click_paths_and_ops() {
        let mut mix = Mixer {
            hosts: [Some(track(1)), Some(track(2))],
            outputs: vec![track(10), track(11)],
            inputs: vec![track(20), track(21)],
            dial: false,
            visible: true,
            aec: false,
            processing: false,
            keys: false,
            tap: false,
            bridge: String::new(),
            master: track(0),
            sync: None,
            mic_level: UnitLevel::default(),
            mic_hint: String::new(),
        };
        mix.outputs[0].active = true;
        mix.inputs[0].active = true;
        set_live_mixer(mix);

        let mut m = Model::default();
        assert_eq!(
            super::update(Action::Device(Op::Sync), &m.clone(), &mut m),
            None
        );

        let step = |m: &mut Model, a: Action| -> Option<Op> {
            let old = *m;
            m.apply(a);
            super::update(a, &old, m)
        };

        // 1. i < 2 && !dial: fast click on host header emits no Op and does not mute.
        assert_eq!(step(&mut m, Action::BeginGain(0, 50)), None);
        assert_eq!(step(&mut m, Action::ReleaseGain(0, 51)), None);
        assert!(!m.cut(0));
        assert!(m.drag_track.is_none());

        // 2. i < 2 && dial: fast click on dial host toggles route and emits audio.route.
        assert_eq!(
            step(&mut m, Action::Dial),
            Some(Op::Setting(0, "audio.dial", 1))
        );
        assert_eq!(step(&mut m, Action::BeginGain(1, 50)), None);
        assert_eq!(
            step(&mut m, Action::ReleaseGain(1, 50)),
            Some(Op::Setting(10, "audio.route", 2))
        );
        assert_eq!(m.routes[0][0], 2);

        // 3. i >= 2 && mic == 0: fast click on output card focuses (audio.focus), never mutes.
        assert_eq!(
            step(&mut m, Action::Dial),
            Some(Op::Setting(0, "audio.dial", 0))
        );
        assert_eq!(step(&mut m, Action::BeginGain(3, 40)), None);
        assert_eq!(
            step(&mut m, Action::ReleaseGain(3, 41)),
            Some(Op::Setting(11, "audio.focus", 0))
        );
        assert_eq!(m.endpoint, 1);
        assert!(!m.cut(3));

        // 4. i >= 2 && mic == 1: fast click on mic card toggles mute and emits audio.mute.
        assert_eq!(step(&mut m, Action::Mic(1)), None);
        assert_eq!(step(&mut m, Action::BeginGain(2, 40)), None);
        assert_eq!(
            step(&mut m, Action::ReleaseGain(2, 40)),
            Some(Op::Setting(20, "audio.mute", 0))
        );
        assert!(m.cut(2));

        // Direct ToggleGain on host or output is ignored (None).
        assert_eq!(step(&mut m, Action::Mic(0)), None);
        assert_eq!(step(&mut m, Action::ToggleGain(0)), None);
        assert_eq!(step(&mut m, Action::ToggleGain(2)), None);

        clear_live();
    }

    #[test]
    fn drag_release_does_not_rollback_throttled_volume_and_clamps_host() {
        let mut h0 = track(1);
        h0.volume = 55;
        let mix = Mixer {
            hosts: [Some(h0), None],
            outputs: vec![track(10)],
            inputs: vec![],
            dial: false,
            visible: true,
            aec: false,
            processing: false,
            keys: false,
            tap: false,
            bridge: String::new(),
            master: track(0),
            sync: None,
            mic_level: UnitLevel::default(),
            mic_hint: String::new(),
        };
        set_live_mixer(mix);

        let mut m = Model::default();
        assert_eq!(
            super::update(Action::Device(Op::Sync), &m.clone(), &mut m),
            None
        );
        assert_eq!(m.host_gain[0], 55);

        let step = |m: &mut Model, a: Action| -> Option<Op> {
            let old = *m;
            m.apply(a);
            super::update(a, &old, m)
        };

        // Drag host 0 from 55 -> 75 without updating snapshot (simulating 45ms throttle).
        assert_eq!(step(&mut m, Action::BeginGain(0, 100)), None);
        assert_eq!(
            step(&mut m, Action::DragGain(120)),
            Some(Op::Setting(1, "audio.volume", 75))
        );
        assert_eq!(m.host_gain[0], 75);
        // ReleaseGain after drag must NOT roll back to snapshot's 55.
        assert_eq!(step(&mut m, Action::ReleaseGain(0, 120)), None);
        assert_eq!(m.host_gain[0], 75);
        assert!(m.drag_track.is_none());

        // Host click in !dial also must NOT roll back throttled volume.
        assert_eq!(step(&mut m, Action::BeginGain(0, 100)), None);
        assert_eq!(step(&mut m, Action::ReleaseGain(0, 100)), None);
        assert_eq!(m.host_gain[0], 75);

        // Host volume drag/adjust clamps to >= 1 in emitted Op.
        assert_eq!(
            step(&mut m, Action::AdjustGain(0, -100)),
            Some(Op::Setting(1, "audio.volume", 1))
        );
        assert_eq!(m.host_gain[0], 1);

        // Dial click on offline host (host 1 is None) returns None and rolls back route.
        assert_eq!(
            step(&mut m, Action::Dial),
            Some(Op::Setting(0, "audio.dial", 1))
        );
        assert_eq!(step(&mut m, Action::BeginGain(1, 50)), None);
        assert_eq!(step(&mut m, Action::ReleaseGain(1, 50)), None);
        assert_eq!(m.routes[0][0], 0);

        clear_live();
    }

    #[test]
    fn route_always_emits_audio_route_and_unmutes_on_connect() {
        let mut out0 = track(10);
        out0.muted = true;
        out0.volume = 0;
        out0.active = true;
        let mix = Mixer {
            hosts: [Some(track(1)), Some(track(2))],
            outputs: vec![out0],
            inputs: vec![],
            dial: true,
            visible: true,
            aec: false,
            processing: false,
            keys: false,
            tap: false,
            bridge: String::new(),
            master: track(0),
            sync: None,
            mic_level: UnitLevel::default(),
            mic_hint: String::new(),
        };
        set_live_mixer(mix);

        let mut m = Model::default();
        assert_eq!(
            super::update(Action::Device(Op::Sync), &m.clone(), &mut m),
            None
        );
        assert!(m.cut(2));
        assert_eq!(m.gains[0][0], 0);

        let old = m;
        m.apply(Action::Route(0, 0));
        let op = super::update(Action::Route(0, 0), &old, &mut m);
        assert_eq!(op, Some(Op::Setting(10, "audio.route", 1)));
        assert!(!m.cut(2));
        assert_eq!(m.gains[0][0], 40);

        clear_live();
    }

    #[test]
    fn test_gain_drag_5px_deadzone_preserves_click_mute() {
        let mut mic0 = track(20);
        mic0.volume = 60;
        mic0.active = true;
        let mix = Mixer {
            hosts: [Some(track(1)), Some(track(2))],
            outputs: vec![track(10)],
            inputs: vec![mic0, track(21)],
            dial: false,
            visible: true,
            aec: false,
            processing: false,
            keys: false,
            tap: false,
            bridge: String::new(),
            master: track(0),
            sync: None,
            mic_level: UnitLevel::default(),
            mic_hint: String::new(),
        };
        set_live_mixer(mix);

        let mut m = Model {
            mic: 1,
            ..Default::default()
        };
        assert_eq!(
            super::update(Action::Device(Op::Sync), &m.clone(), &mut m),
            None
        );
        assert_eq!(m.raw(2), 60);
        assert!(!m.cut(2));

        let step = |m: &mut Model, a: Action| -> Option<Op> {
            let old = *m;
            m.apply(a);
            super::update(a, &old, m)
        };

        // Press and jitter +4px / -4px: stays inside 5px deadzone, 0 volume changes, 0 ops.
        assert_eq!(step(&mut m, Action::BeginGain(2, 100)), None);
        assert_eq!(step(&mut m, Action::DragGain(104)), None);
        assert_eq!(m.raw(2), 60);
        assert_eq!(step(&mut m, Action::DragGain(96)), None);
        assert_eq!(m.raw(2), 60);
        // Release within +-4px triggers pure click -> ToggleGain -> audio.mute.
        assert_eq!(
            step(&mut m, Action::ReleaseGain(2, 104)),
            Some(Op::Setting(20, "audio.mute", 0))
        );
        assert!(m.cut(2));
        assert_eq!(m.raw(2), 60);

        // Press and move >= 5px enters drag, updates volume, emits audio.volume; release does NOT toggle mute.
        assert_eq!(step(&mut m, Action::BeginGain(2, 100)), None);
        assert_eq!(
            step(&mut m, Action::DragGain(105)),
            Some(Op::Setting(20, "audio.volume", 65))
        );
        assert_eq!(m.raw(2), 65);
        assert!(!m.cut(2));
        // Even if dragged back to start_x before release, dragging=true suppresses click mute.
        assert_eq!(
            step(&mut m, Action::DragGain(100)),
            Some(Op::Setting(20, "audio.volume", 60))
        );
        assert_eq!(step(&mut m, Action::ReleaseGain(2, 100)), None);
        assert!(!m.cut(2));

        clear_live();
    }

    #[test]
    fn test_dial_mic_switch_preserves_active_routes_and_knob_center_toggles_mute() {
        let mut mic0 = track(20);
        mic0.active = true;
        mic0.bits = 2; // Mac receiving mic0
        mic0.volume = 70;
        let mut mic1 = track(21);
        mic1.volume = 55;
        let mix = Mixer {
            hosts: [Some(track(1)), Some(track(2))],
            outputs: vec![track(10), track(11)],
            inputs: vec![mic0, mic1],
            dial: true,
            visible: true,
            aec: false,
            processing: false,
            keys: false,
            tap: false,
            bridge: String::new(),
            master: track(0),
            sync: None,
            mic_level: UnitLevel(0.45),
            mic_hint: String::new(),
        };
        set_live_mixer(mix);

        let mut m = Model {
            mic: 1,
            dial: true,
            ..Default::default()
        };
        assert_eq!(
            super::update(Action::Device(Op::Sync), &m.clone(), &mut m),
            None
        );
        assert_eq!(m.routes[1][0], 2);
        assert_eq!(m.endpoint, 0);

        let step = |m: &mut Model, a: Action| -> Option<Op> {
            let old = *m;
            m.apply(a);
            super::update(a, &old, m)
        };

        // Switching Dial tab to mic1 preserves mic0's active route and sends audio.focus(21).
        assert_eq!(
            step(&mut m, Action::Endpoint(1)),
            Some(Op::Setting(21, "audio.focus", 0))
        );
        assert_eq!(m.endpoint, 1);
        assert_eq!(m.routes[1][0], 2);

        // ToggleGain(2 + i) when mic == 1 targets inputs[i], NOT outputs[i].
        assert_eq!(
            step(&mut m, Action::ToggleGain(2 + 1)),
            Some(Op::Setting(21, "audio.mute", 0))
        );
        assert!(m.cut(3));
        assert_eq!(
            step(&mut m, Action::ToggleGain(2 + 0)),
            Some(Op::Setting(20, "audio.mute", 0))
        );
        assert!(m.cut(2));

        // Knob center circle hit (< 16px without ring drag) toggles mute; ring drag or outer release does not.
        assert!(crate::kit::dial_center_click_toggles_mute(
            true, false, 0.0, 0.0
        ));
        assert!(crate::kit::dial_center_click_toggles_mute(
            true, false, 11.0, 11.0
        ));
        assert!(!crate::kit::dial_center_click_toggles_mute(
            true, true, 0.0, 0.0
        ));
        assert!(!crate::kit::dial_center_click_toggles_mute(
            false, false, 0.0, 0.0
        ));
        assert!(!crate::kit::dial_center_click_toggles_mute(
            true, false, 16.0, 0.0
        ));

        clear_live();
    }

    #[test]
    fn test_unit_level_eq_and_audio_json_defaults() {
        // Non-finite and out-of-range clamping.
        assert_eq!(UnitLevel(f32::NAN).get(), 0.0);
        assert_eq!(UnitLevel(f32::INFINITY).get(), 0.0);
        assert_eq!(UnitLevel(f32::NEG_INFINITY).get(), 0.0);
        assert_eq!(UnitLevel(-0.25).get(), 0.0);
        assert_eq!(UnitLevel(1.75).get(), 1.0);
        assert_eq!(UnitLevel(0.642).permille(), 642);
        // 0.1% Eq stability (including NaN == 0.0).
        assert_eq!(UnitLevel(f32::NAN), UnitLevel(0.0));
        assert_eq!(UnitLevel(0.4564), UnitLevel(0.4561));
        assert_ne!(UnitLevel(0.456), UnitLevel(0.457));

        // Legacy JSON missing micLevel / micHint / sync.hint defaults cleanly to 0.0 / "".
        let legacy: Mixer = serde_json::from_str(
            r#"{"hosts":[null,null],"outputs":[],"inputs":[],"dial":false,"visible":true,"aec":false,"processing":false,"keys":false,"tap":false,"bridge":"","master":{"id":0,"name":"主音量","icon":"speaker","volume":50,"muted":false,"bits":0,"active":false,"effective":[],"hint":""},"sync":{"backend":"rustSyncV3","mode":"sync","codec":"opus","secure":true,"clockSynced":true,"clockOffsetUs":0,"syncErrorUs":0,"calibration":"idle"}}"#,
        )
        .unwrap();
        assert_eq!(legacy.mic_level, UnitLevel(0.0));
        assert_eq!(legacy.master.local, None);
        assert!(legacy.mic_hint.is_empty());
        assert!(legacy.sync.as_ref().unwrap().hint.is_empty());

        // Extended JSON parses micLevel / micHint / sync.hint and restore suppresses level when unrouted or muted.
        let extended: Mixer = serde_json::from_str(
            r#"{"hosts":[null,{"id":1,"name":"Mac","icon":"mac","volume":80,"muted":false,"bits":0,"active":false,"effective":[],"hint":""}],"outputs":[],"inputs":[{"id":20,"name":"USB Mic","icon":"mic","volume":75,"muted":false,"bits":2,"active":true,"effective":[],"hint":"Win"}],"dial":false,"visible":true,"aec":false,"processing":false,"keys":false,"tap":false,"bridge":"","master":{"id":0,"name":"主音量","icon":"speaker","volume":50,"muted":false,"bits":0,"active":false,"effective":[],"hint":""},"micLevel":0.642,"micHint":"需安装 BlackHole 虚拟声卡","sync":{"backend":"rustSyncV3","mode":"sync","codec":"opus","secure":true,"clockSynced":true,"clockOffsetUs":0,"syncErrorUs":0,"calibration":"idle","hint":"多设备含默认输出需虚拟声卡对齐"}}"#,
        )
        .unwrap();
        assert_eq!(extended.mic_level.permille(), 642);
        assert_eq!(extended.mic_hint, "需安装 BlackHole 虚拟声卡");
        assert_eq!(
            extended.sync.as_ref().unwrap().hint,
            "多设备含默认输出需虚拟声卡对齐"
        );

        let mut m = Model::default();
        extended.restore(&mut m, &State::default());
        assert_eq!(m.mic_level.permille(), 642);
        assert_eq!(m.mic_hint(), "需安装 BlackHole 虚拟声卡");
        assert_eq!(m.sync_hint(), "多设备含默认输出需虚拟声卡对齐");

        let mut muted_mix = extended.clone();
        muted_mix.inputs[0].muted = true;
        muted_mix.restore(&mut m, &State::default());
        assert_eq!(m.mic_level.permille(), 0);

        let mut unrouted_mix = extended;
        unrouted_mix.inputs[0].bits = 0;
        unrouted_mix.restore(&mut m, &State::default());
        assert_eq!(m.mic_level.permille(), 0);
    }
}
