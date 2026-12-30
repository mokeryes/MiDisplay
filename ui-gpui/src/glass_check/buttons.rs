use super::*;
use crate::kit::Button;
use std::{cell::RefCell, collections::HashMap};

// These are ordinary GPUI buttons, not captured slider or drag targets.
thread_local! {
    static BUTTONS: RefCell<Option<HashMap<String, Bounds<Pixels>>>> = const { RefCell::new(None) };
}

pub(crate) fn observe(id: &str, b: Button) -> Button {
    if !(id.starts_with("hw-")
        || id.starts_with("peer-")
        || id.starts_with("tray-host-")
        || id == "tray-source-filter"
        || id.starts_with("layout_draft_")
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

pub(super) fn begin(enabled: bool) {
    BUTTONS.replace(enabled.then(HashMap::new));
}

pub(super) fn target(id: &str) -> Option<Bounds<Pixels>> {
    BUTTONS.with_borrow(|m| m.as_ref()?.get(id).copied())
}
