use super::*;
use model::{Action::*, Model};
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
}
#[derive(Debug, Clone, Default, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase", default)]
pub(crate) struct AudioSyncTelemetry {
    pub backend: String,        // "rustSyncV3" | "legacy"
    pub mode: String,           // "bypass" | "solo" | "sync"
    pub codec: String,          // "pcm16" | "opus" | "idle"
    pub secure: bool,           // Phase 3.5 mda2-aead-v1 AEAD 激活态
    pub clock_synced: bool,     // M2 凸包媒体时钟锁定态
    pub clock_offset_us: i64,   // 对端 - 本机时钟偏移 (us)
    pub sync_error_us: i32,     // worst_audio_sync_err_us / RenderResult.sync_error_us
    pub calibration: String,    // "idle" | "running" | "ok:+12.4ms" | "failed"
}
#[derive(Debug, Clone, Deserialize, PartialEq, Eq)]
pub(crate) struct Mixer {
    pub hosts: [Option<Track>; 2],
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
}
pub(crate) fn mixer() -> Option<Mixer> {
    with(|s| s.snapshot.audio.clone()).flatten()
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
        if !self.visible && m.tab == 2 {
            m.tab = 0
        }
        m.muted_tracks = 0;
        m.host_gain = [0; 2];
        m.routes = [[0; 30]; 2];
        m.gains = [[0; 30]; 2];
        let volume = |t: &Track| {
            s.pending
                .get(&t.id)
                .filter(|p| p.op == "audio.volume")
                .map_or(t.volume, |p| p.value)
        };
        for (i, t) in self.hosts.iter().enumerate() {
            m.host_gain[i] = t.as_ref().map_or(0, volume);
            if t.as_ref().is_none_or(|v| v.muted) {
                m.muted_tracks |= 1 << i
            }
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
        let active_id = active.map(|(_, e)| e.id);
        let active_changed = active_id != m.active_track[m.mic];
        m.active_track[m.mic] = active_id;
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
        m.first = m.first.min(max_first);
        if let Some((i, _, _)) = m.gain_drag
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
            self.track(m, i)
                .map(|t| Op::Setting(t.id, "audio.volume", m.raw(i)))
        };
        match a {
            BeginGain(i, _) => {
                m.drag_track = self.track(m, i).map(|t| t.id);
                None
            }
            EndGain => {
                m.drag_track = None;
                None
            }
            Dial => Some(Op::Setting(0, "audio.dial", m.dial as u32)),
            Mic(_) => {
                let active = list.iter().enumerate().find(|(_, t)| t.active);
                m.active_track[m.mic] = active.map(|(_, t)| t.id);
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
                Some(Op::Setting(
                    target.id,
                    if old.dial && old.cut(h) && old.mic == 0 {
                        "audio.enable"
                    } else {
                        "audio.route"
                    },
                    host.id,
                ))
            }
            ToggleGain(i) => Some(Op::Setting(self.track(m, i)?.id, "audio.mute", 0)),
            AdjustGain(i, _) => volume(i),
            DragGain(_) => volume(m.gain_drag?.0),
            Gain(_) => volume(m.endpoint + 2),
            Module(1) => Some(Op::Setting(0, "audio.show", u32::from(m.enabled(1)))),
            _ => None,
        }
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
        if op.is_none()
            && matches!(
                a,
                Route(..) | ToggleGain(_) | AdjustGain(..) | Gain(_) | DragGain(_)
            )
        {
            mix.restore(m, s)
        }
        op
    })
    .flatten()
}

#[cfg(test)]
mod tests {
    use super::{Action, AudioSyncTelemetry, Mixer, Model, Op, State, Track};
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
            };
            mix.outputs[0].active = true;
            let mut m = Model::default();
            let state = State::default();
            mix.restore(&mut m, &state);
            assert_eq!((m.endpoint, m.first, m.active_track[0]), (0, 0, Some(10)));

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
            })
        );
    }
}
