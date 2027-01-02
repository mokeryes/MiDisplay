//! Bidirectional `ui.directive` routing and `ui.report_state` encoding (§3.3, §6.2).

use crate::{CENTER, HUD, NOTICE, PANEL, RULERS};
use midisplay_control::snapshot::{HudLevelSnapshot, NoticeBannerSnapshot, UiDirective};

const CLEAR: u32 = 5;
const QUIT: u32 = 6;
const HIDE_PANEL: u32 = 7;
const SET_PAGE: u32 = 12;

/// Canonical page names corresponding to `ui-gpui/src/model.rs::NAV` (`0..=11`).
pub const PAGE_NAMES: [&str; 12] = [
    "workbench",
    "inspector",
    "layout",
    "synergy",
    "kvm",
    "clipboard",
    "transfer",
    "audio",
    "appearance",
    "notifications",
    "preferences",
    "about",
];

/// Converts a GPUI control-center page index (`0..=11`) into a canonical `ui.report_state` page name.
pub fn page_index_to_name(page: u32) -> Option<&'static str> {
    PAGE_NAMES.get(page as usize).copied()
}

/// Converts a canonical UI surface name into the target control-center page index, if applicable.
pub fn surface_to_page_index(surface: &str) -> Option<u32> {
    match surface {
        "synergy" => Some(3),
        "audio" => Some(7),
        "preferences" => Some(10),
        _ => None,
    }
}

/// Converts a GPUI open-window role bitmask (`1 << PANEL`, `1 << CENTER`, etc.) into
/// canonical `ui.report_state` `open_windows` surface names.
pub fn open_windows_mask_to_names(mask: u32) -> Vec<String> {
    let mut out = Vec::new();
    for (bit, name) in [
        (PANEL, "panel"),
        (CENTER, "center"),
        (HUD, "hud"),
        (RULERS, "rulers"),
        (NOTICE, "notice"),
    ] {
        if (mask & (1u32 << bit)) != 0 {
            out.push(name.to_owned());
        }
    }
    out
}

/// Action planned from an incoming `ServerPush::UiDirective`.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum UiDirectiveEffect {
    /// Dispatch a sequence of `md_request(code, arg)` window commands.
    Requests(Vec<(u32, u32)>),
    /// Inject preview HUD level into the projected snapshot and show the HUD window (`md_request(3, 0)`).
    PreviewHud { level: HudLevelSnapshot },
    /// Inject optional test notice banner into the projected snapshot and show the Notice window (`md_request(16, 0)`).
    TestNotice { banner: Option<NoticeBannerSnapshot> },
    /// Unrecognized or no-op directive.
    Noop,
}

/// Translates an engine-to-GUI `UiDirective` into concrete GPUI `md_request` / preview actions.
pub fn plan_directive(
    directive: &UiDirective,
    open_windows_mask: u32,
    active_page: Option<u32>,
) -> UiDirectiveEffect {
    let surface = directive
        .surface
        .as_deref()
        .map(str::trim)
        .filter(|s| !s.is_empty());
    let panel_open = (open_windows_mask & (1u32 << PANEL)) != 0;
    let center_open = (open_windows_mask & (1u32 << CENTER)) != 0;

    match directive.action.as_str() {
        "ui.open" => match surface {
            Some("panel") => UiDirectiveEffect::Requests(vec![(PANEL, 0)]),
            Some(s) if surface_to_page_index(s).is_some() => {
                let page = surface_to_page_index(s).unwrap();
                UiDirectiveEffect::Requests(vec![(SET_PAGE, page), (CENTER, 0)])
            }
            None | Some("center") => UiDirectiveEffect::Requests(vec![(CENTER, 0)]),
            _ => UiDirectiveEffect::Noop,
        },
        "ui.close" => match surface {
            Some("panel") => UiDirectiveEffect::Requests(vec![(HIDE_PANEL, 0)]),
            None | Some("center") | Some("synergy") | Some("audio") | Some("preferences") => {
                UiDirectiveEffect::Requests(vec![(CLEAR, 0)])
            }
            _ => UiDirectiveEffect::Noop,
        },
        "ui.toggle" => match surface {
            Some("panel") => {
                let cmd = if panel_open { HIDE_PANEL } else { PANEL };
                UiDirectiveEffect::Requests(vec![(cmd, 0)])
            }
            Some(s) if surface_to_page_index(s).is_some() => {
                let page = surface_to_page_index(s).unwrap();
                if center_open && active_page == Some(page) {
                    UiDirectiveEffect::Requests(vec![(CLEAR, 0)])
                } else {
                    UiDirectiveEffect::Requests(vec![(SET_PAGE, page), (CENTER, 0)])
                }
            }
            None | Some("center") => {
                let cmd = if center_open { CLEAR } else { CENTER };
                UiDirectiveEffect::Requests(vec![(cmd, 0)])
            }
            _ => UiDirectiveEffect::Noop,
        },
        "ui.quit" => UiDirectiveEffect::Requests(vec![(QUIT, 0)]),
        "ui.preview_hud" => {
            let label = directive
                .params
                .get("label")
                .and_then(|v| v.as_str())
                .filter(|s| !s.trim().is_empty())
                .unwrap_or("亮度预览")
                .to_owned();
            let value = directive
                .params
                .get("value")
                .and_then(|v| v.as_u64())
                .map(|v| v.min(100) as u32)
                .unwrap_or(72);
            let is_volume = directive
                .params
                .get("is_volume")
                .or_else(|| directive.params.get("volume"))
                .and_then(|v| v.as_bool())
                .unwrap_or(false);
            let muted = directive
                .params
                .get("muted")
                .and_then(|v| v.as_bool())
                .unwrap_or(false);
            let detail = directive
                .params
                .get("detail")
                .and_then(|v| v.as_str())
                .filter(|s| !s.is_empty())
                .map(ToOwned::to_owned);
            UiDirectiveEffect::PreviewHud {
                level: HudLevelSnapshot {
                    label,
                    value,
                    is_volume,
                    muted,
                    detail,
                },
            }
        }
        "ui.test_notice" => {
            let title = directive
                .params
                .get("title")
                .and_then(|v| v.as_str())
                .map(str::trim)
                .filter(|s| !s.is_empty())
                .map(ToOwned::to_owned);
            let detail = directive
                .params
                .get("detail")
                .and_then(|v| v.as_str())
                .map(str::trim)
                .unwrap_or("")
                .to_owned();
            let kind = directive
                .params
                .get("kind")
                .and_then(|v| v.as_u64())
                .map(|k| k.min(2) as u32)
                .unwrap_or(1);
            let page = directive
                .params
                .get("page")
                .and_then(|v| v.as_u64())
                .map(|p| p.min(11) as u32)
                .unwrap_or(9);
            let banner = title.map(|t| NoticeBannerSnapshot {
                kind,
                title: t,
                detail,
                page,
                display_id: None,
            });
            UiDirectiveEffect::TestNotice { banner }
        }
        _ => UiDirectiveEffect::Noop,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn directive(action: &str, surface: Option<&str>, params: serde_json::Value) -> UiDirective {
        UiDirective {
            request_id: 1,
            ts_utc_ms: 0,
            action: action.to_owned(),
            surface: surface.map(ToOwned::to_owned),
            params,
        }
    }

    #[test]
    fn directive_routing_covers_all_six_actions_and_five_surfaces() {
        assert_eq!(
            plan_directive(&directive("ui.open", Some("panel"), json!({})), 0, None),
            UiDirectiveEffect::Requests(vec![(PANEL, 0)])
        );
        assert_eq!(
            plan_directive(&directive("ui.open", Some("center"), json!({})), 0, None),
            UiDirectiveEffect::Requests(vec![(CENTER, 0)])
        );
        assert_eq!(
            plan_directive(&directive("ui.open", Some("synergy"), json!({})), 0, None),
            UiDirectiveEffect::Requests(vec![(SET_PAGE, 3), (CENTER, 0)])
        );
        assert_eq!(
            plan_directive(&directive("ui.open", Some("audio"), json!({})), 0, None),
            UiDirectiveEffect::Requests(vec![(SET_PAGE, 7), (CENTER, 0)])
        );
        assert_eq!(
            plan_directive(&directive("ui.open", Some("preferences"), json!({})), 0, None),
            UiDirectiveEffect::Requests(vec![(SET_PAGE, 10), (CENTER, 0)])
        );

        assert_eq!(
            plan_directive(&directive("ui.close", Some("panel"), json!({})), 1 << PANEL, None),
            UiDirectiveEffect::Requests(vec![(HIDE_PANEL, 0)])
        );
        assert_eq!(
            plan_directive(&directive("ui.close", Some("center"), json!({})), 1 << CENTER, Some(0)),
            UiDirectiveEffect::Requests(vec![(CLEAR, 0)])
        );

        // Toggle panel: closed -> open, open -> hide
        assert_eq!(
            plan_directive(&directive("ui.toggle", Some("panel"), json!({})), 0, None),
            UiDirectiveEffect::Requests(vec![(PANEL, 0)])
        );
        assert_eq!(
            plan_directive(&directive("ui.toggle", Some("panel"), json!({})), 1 << PANEL, None),
            UiDirectiveEffect::Requests(vec![(HIDE_PANEL, 0)])
        );

        // Toggle audio page: closed -> open audio; open on workbench -> switch to audio; open on audio -> close
        assert_eq!(
            plan_directive(&directive("ui.toggle", Some("audio"), json!({})), 0, None),
            UiDirectiveEffect::Requests(vec![(SET_PAGE, 7), (CENTER, 0)])
        );
        assert_eq!(
            plan_directive(&directive("ui.toggle", Some("audio"), json!({})), 1 << CENTER, Some(0)),
            UiDirectiveEffect::Requests(vec![(SET_PAGE, 7), (CENTER, 0)])
        );
        assert_eq!(
            plan_directive(&directive("ui.toggle", Some("audio"), json!({})), 1 << CENTER, Some(7)),
            UiDirectiveEffect::Requests(vec![(CLEAR, 0)])
        );

        // Quit
        assert_eq!(
            plan_directive(&directive("ui.quit", None, json!({})), 1 << CENTER, Some(0)),
            UiDirectiveEffect::Requests(vec![(QUIT, 0)])
        );

        // Preview HUD
        assert_eq!(
            plan_directive(&directive("ui.preview_hud", None, json!({})), 0, None),
            UiDirectiveEffect::PreviewHud {
                level: HudLevelSnapshot {
                    label: "亮度预览".into(),
                    value: 72,
                    is_volume: false,
                    muted: false,
                    detail: None,
                }
            }
        );

        // Test notice with and without custom title
        assert_eq!(
            plan_directive(&directive("ui.test_notice", None, json!({})), 0, None),
            UiDirectiveEffect::TestNotice { banner: None }
        );
        assert_eq!(
            plan_directive(
                &directive("ui.test_notice", None, json!({ "title": "测试", "detail": "详情" })),
                0,
                None
            ),
            UiDirectiveEffect::TestNotice {
                banner: Some(NoticeBannerSnapshot {
                    kind: 1,
                    title: "测试".into(),
                    detail: "详情".into(),
                    page: 9,
                    display_id: None,
                })
            }
        );
    }

    #[test]
    fn open_windows_mask_and_page_names_match_contract() {
        let mask = (1u32 << PANEL) | (1u32 << CENTER) | (1u32 << NOTICE);
        assert_eq!(
            open_windows_mask_to_names(mask),
            vec!["panel".to_owned(), "center".to_owned(), "notice".to_owned()]
        );
        assert_eq!(page_index_to_name(0), Some("workbench"));
        assert_eq!(page_index_to_name(3), Some("synergy"));
        assert_eq!(page_index_to_name(7), Some("audio"));
        assert_eq!(page_index_to_name(10), Some("preferences"));
        assert_eq!(page_index_to_name(12), None);
    }
}
