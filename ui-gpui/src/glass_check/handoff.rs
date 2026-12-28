//! MIDISPLAY_HANDOFF_CHECK=1 uses a disconnected host and synthetic snapshots.
//! A controller remains available even while the OS reports no desktop at all.
use super::*;
use crate::{kit::Button, live::Op};
use std::{cell::RefCell, collections::HashMap};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) enum Scene {
    Quick,
    Empty,
    Confirm,
    Recover,
    Retry,
    RebuildEntry,
    RebuildSelect,
    RebuildConfirm,
    RebuildBusy,
    RebuildUnavailable,
}

pub(super) const SCENES: [Scene; 10] = [
    Scene::Quick,
    Scene::Empty,
    Scene::Confirm,
    Scene::Recover,
    Scene::Retry,
    Scene::RebuildEntry,
    Scene::RebuildSelect,
    Scene::RebuildConfirm,
    Scene::RebuildBusy,
    Scene::RebuildUnavailable,
];

// These are ordinary GPUI buttons, not captured slider or drag targets.
thread_local! {
    static BUTTONS: RefCell<Option<HashMap<String, Bounds<Pixels>>>> = const { RefCell::new(None) };
}

pub(crate) fn observe(id: &str, b: Button) -> Button {
    if !(id.starts_with("hw-")
        || matches!(
            id,
            "quick-hardware" | "硬件切源" | "切源进度" | "重建显示拓扑"
        ))
        || BUTTONS.with_borrow(Option::is_none)
    {
        return b;
    }
    let id = id.to_owned();
    b.relative().child(
        canvas(
            |_, _, _| (),
            move |bounds, _, w, _| {
                BUTTONS.with_borrow_mut(|m| {
                    m.as_mut()
                        .unwrap()
                        .insert(id.clone(), bounds.intersect(&w.content_mask().bounds));
                });
            },
        )
        .absolute()
        .inset_0()
        .size_full(),
    )
}

impl Scene {
    pub(super) fn role(self) -> u32 {
        if self == Self::Quick { PANEL } else { CENTER }
    }

    pub(super) fn size(self) -> Size<Pixels> {
        match self {
            Self::Quick => size(px(392.), px(616.)),
            Self::Confirm | Self::Recover | Self::RebuildEntry | Self::RebuildConfirm => {
                size(px(962.), px(570.))
            }
            _ => size(px(1216.), px(802.)),
        }
    }

    pub(super) fn configure(
        self,
        index: usize,
        model: &mut Model,
        rx: &async_channel::Receiver<Message>,
        cx: &mut AsyncApp,
    ) {
        extern "C" fn disconnected(_: u32, _: usize, _: u32) {}
        BUTTONS.replace(Some(HashMap::new()));
        live::command(Op::Cancel, disconnected, cx, model);
        let busy = matches!(self, Self::Recover | Self::RebuildBusy);
        let rebuild = matches!(
            self,
            Self::RebuildEntry
                | Self::RebuildSelect
                | Self::RebuildConfirm
                | Self::RebuildBusy
                | Self::RebuildUnavailable
        );
        let status = if busy {
            "正在等待 Mac 重建显示拓扑…"
        } else {
            ""
        };
        let generation = 2 + index * 4 + usize::from(model.dark) * 2 + usize::from(model.soft);
        let input = if busy || self == Self::Retry { 29 } else { 23 };
        let mut sample: serde_json::Value = serde_json::from_slice(&fixture()).unwrap();
        sample["generation"] = json!(generation);
        if rebuild {
            model.page = 2;
            model.layout_tab = 1;
            // A confirmed horizontal panel and a Windows-only portrait
            // endpoint. No local OS display key or Mac DP wire for the latter.
            sample["displays"].as_array_mut().unwrap().remove(1);
            let monitors = &mut sample["layout"]["topology"]["monitors"];
            monitors[0]["merged"] = json!(true);
            monitors[0]["name"] = json!("横屏");
            monitors[1]["name"] = json!("竖屏");
            monitors[1]["displayKey"] = json!(0);
            monitors[1]["ports"] = json!([{"id":4, "label":"HDMI 1", "kind":"hdmi",
                "host":0, "confirmed":true, "detected":true, "active":true}]);
            monitors[2]["ports"] = json!([{"id":6, "label":"内置", "kind":"builtin",
                "host":1, "confirmed":true, "detected":true, "active":true}]);
        } else {
            sample["layout"] = serde_json::Value::Null;
            sample["displays"] = json!([]);
        }
        sample["hardware"] = json!({
            "panels":[
                {"id":18, "name":"竖屏 · 显示器名称很长时也要能够选择并操作这台显示器", "online":true, "ports":[23,24,29,30], "input":input},
                {"id":6, "name":"横屏", "online":false, "ports":[23,29], "input":0}
            ],
            "busy":busy, "cancelId":if busy {303} else {0}, "status":status
        });
        if rebuild {
            let hw = &mut sample["hardware"];
            if self == Self::RebuildUnavailable {
                hw["panels"] = json!([]);
                hw["rebuildHint"] = json!("请更新 Windows 上的 MiDisplay 并重新连接。");
            } else {
                hw["rebuildSupported"] = json!(true);
                hw["panels"][0]["rebuildPorts"] = json!([29, 30]);
                hw["panels"][1]["online"] = json!(true);
                hw["panels"][1]["input"] = json!(23);
            }
        }
        load_fixture(sample, rx);
        if rebuild {
            if self != Self::RebuildEntry {
                live::command(Op::ProxyRebuild, disconnected, cx, model);
            }
            if self == Self::RebuildConfirm {
                live::command(Op::Setting(18, "hw.rebuild", 29), disconnected, cx, model);
            }
        } else if !matches!(self, Self::Quick | Self::Empty) {
            live::command(Op::Hardware, disconnected, cx, model);
        }
        if self == Self::Confirm {
            live::command(Op::Setting(18, "hw.input", 29), disconnected, cx, model);
        }
    }

    pub(super) fn verify(
        self,
        w: &mut Window,
        cx: &mut App,
        rx: &async_channel::Receiver<Message>,
    ) {
        let target = |id: &str| BUTTONS.with_borrow(|m| m.as_ref().unwrap().get(id).copied());
        let click = |w: &mut Window, cx: &mut App, id: &str, op| {
            let b = target(id).unwrap_or_else(|| panic!("missing {id}"));
            assert!(
                b.size.width > px(24.) && b.size.height > px(24.),
                "{id} clipped: {b:?}"
            );
            while rx.try_recv().is_ok() {}
            drag(w, cx, b.center(), b.center());
            assert_eq!(
                rx.try_recv().unwrap(),
                Message::Ui(Action::Device(op)),
                "{id}"
            );
        };
        assert!(
            target("hw-6-29").is_none(),
            "offline controller must not be active"
        );
        match self {
            Self::Quick => {
                click(w, cx, "quick-hardware", Op::Hardware);
                assert_eq!(rx.try_recv().unwrap(), Message::Host(CENTER, 0));
            }
            Self::Empty => click(w, cx, "硬件切源", Op::Hardware),
            Self::Confirm => {
                click(
                    w,
                    cx,
                    "hw-confirm-18-29",
                    Op::HardwareCommit(18, "hw.input", 29),
                );
            }
            Self::Recover => {
                assert!(target("hw-18-23").is_none());
                click(w, cx, "hw-revert", Op::Setting(303, "hw.cancel", 0));
            }
            Self::RebuildEntry => {
                if cfg!(target_os = "macos") {
                    click(w, cx, "重建显示拓扑", Op::ProxyRebuild);
                } else {
                    assert!(target("重建显示拓扑").is_none());
                }
            }
            Self::RebuildSelect => {
                assert!(target("hw-rebuild-6-29").is_none());
                assert!(target("hw-rebuild-18-23").is_none());
                for code in [29, 30] {
                    click(
                        w,
                        cx,
                        &format!("hw-rebuild-18-{code}"),
                        Op::Setting(18, "hw.rebuild", code),
                    );
                }
            }
            Self::RebuildConfirm => click(
                w,
                cx,
                "hw-confirm-18-29",
                Op::HardwareCommit(18, "hw.rebuild", 29),
            ),
            Self::RebuildBusy => {
                assert!(target("hw-rebuild-18-29").is_none());
                click(w, cx, "hw-revert", Op::Setting(303, "hw.cancel", 0));
            }
            Self::RebuildUnavailable => {
                assert!(target("hw-rebuild-18-29").is_none());
                click(w, cx, "hw-close", Op::Cancel);
            }
            Self::Retry => {
                for code in [23, 24, 29, 30] {
                    click(
                        w,
                        cx,
                        &format!("hw-18-{code}"),
                        Op::Setting(18, "hw.input", code),
                    );
                }
                click(w, cx, "hw-close", Op::Cancel);
            }
        }
        assert!(rx.try_recv().is_err(), "unexpected command");
    }
}
