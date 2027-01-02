//! Keep the native headphone kind (including its disconnect protection) intact.
//! Only refine the glyph shared by the desk, panel and router on snapshot import.
use super::Track;
use serde::{Deserialize, Deserializer};

pub(super) fn deserialize<'de, D: Deserializer<'de>>(d: D) -> Result<Vec<Track>, D::Error> {
    let mut outputs = Vec::<Track>::deserialize(d)?;
    for track in &mut outputs {
        let symbol = playback_icon(&track.icon, &track.name);
        if symbol != track.icon {
            symbol.clone_into(&mut track.icon);
        }
    }
    Ok(outputs)
}

fn playback_icon(icon: &str, name: &str) -> &'static str {
    // Respect known hardware endpoints. Both native bridges currently group
    // earbuds with headphones, and some Bluetooth drivers report a speaker.
    match icon {
        "monitor" => return "monitor",
        "earbuds" => return "earbuds",
        _ => {}
    }
    let lower = name.to_ascii_lowercase();
    let compact: String = lower.chars().filter(|c| c.is_alphanumeric()).collect();
    if compact.contains("airpodsmax") {
        return "ear";
    }
    if ["airpods", "buds", "earbud", "真无线", "耳塞", "入耳式"]
        .iter()
        .any(|s| compact.contains(s))
        || lower.contains("in-ear")
        || lower.contains("wf-")
        || lower
            .split(|c: char| !c.is_ascii_alphabetic())
            .any(|s| s == "tws")
    {
        return "earbuds";
    }
    match icon {
        "ear" => "ear",
        "laptop" => "laptop",
        _ => "speaker",
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn distinguishes_earbuds_from_over_ear_devices_and_speakers() {
        for (icon, name, expected) in [
            ("ear", "AirPods", "earbuds"),
            ("ear", "耳机 (小林的 AirPods Pro 2 Stereo)", "earbuds"),
            ("ear", "AIRPODS 4", "earbuds"),
            ("ear", "Headphones (AirPods Max Hands-Free)", "ear"),
            ("ear", "AirPods-Max 2", "ear"),
            ("ear", "WH-1000XM6", "ear"),
            ("ear", "WF-1000XM5", "earbuds"),
            ("ear", "Galaxy Buds3 Pro", "earbuds"),
            ("speaker", "FreeBuds 6", "earbuds"),
            ("ear", "TWS-01", "earbuds"),
            ("ear", "我的耳塞", "earbuds"),
            ("earbuds", "自定义", "earbuds"),
            ("monitor", "Mi Monitor", "monitor"),
            ("laptop", "本机扬声器", "laptop"),
            ("speaker", "USB Audio", "speaker"),
            ("unknown", "DAC", "speaker"),
        ] {
            assert_eq!(playback_icon(icon, name), expected, "{name}");
            assert!(!crate::icons::path(expected).is_empty());
        }
    }

    #[test]
    fn only_output_icons_are_refined_when_loading_a_mixer() {
        let track = serde_json::json!({
            "id":7,"name":"我的 AirPods Pro","icon":"ear","volume":46,
            "muted":false,"bits":2,"active":true,"effective":[0,46],"hint":"Mac"
        });
        let mut input = track.clone();
        input["id"] = 8.into();
        input["icon"] = "mic".into();
        let mixer: super::super::Mixer = serde_json::from_value(serde_json::json!({
            "hosts":[null,null],"outputs":[track],"inputs":[input],
            "dial":false,"visible":true,"aec":false,"processing":false,
            "keys":false,"tap":false,"bridge":"","master":track
        }))
        .unwrap();
        let mut expected = mixer.master.clone();
        assert_eq!(expected.icon, "ear");
        expected.icon = "earbuds".into();
        assert_eq!(mixer.outputs, vec![expected]);
        assert_eq!(mixer.inputs[0].icon, "mic");
    }
}
