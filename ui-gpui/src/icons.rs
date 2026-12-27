// V25 / V2 vector paths.
pub fn path(name: &str) -> &'static str {
    match name {
        "inspector" => "M3 6q0-2 2-2h14q2 0 2 2v12q0 2-2 2H5q-2 0-2-2zM14 4v16",
        "sidebar" => "M3 6q0-2 2-2h14q2 0 2 2v12q0 2-2 2H5q-2 0-2-2zM10 4v16",
        "topology" => "M3 4h11v8H3zM17 8h4v8H10v-1M8 12v4H3l2-2M3 16l2 2M16 16v4m-3 0h6",
        "ear" => "M3 16v-5a9 9 0 0 1 18 0v5M3 12h4v9H5q-2 0-2-2zM21 12h-4v9h2q2 0 2-2z",
        "speaker" => {
            "M6 2h12q2 0 2 2v16q0 2-2 2H6q-2 0-2-2V4q0-2 2-2M13 7a1 1 0 1 1-2 0a1 1 0 1 1 2 0M16 15a4 4 0 1 1-8 0a4 4 0 1 1 8 0"
        }
        "pencil" => "M4 16L16 4q2-2 4 0t0 4L8 20l-5 1zM14 6l4 4",
        "moon" => "M20 14A9 9 0 1 1 10 3a8 8 0 0 0 10 11Z",
        "transfer" => "M2 8h19l-4-4M22 16H3l4 4",

        "bell" => "M4 17h16l-2-3V9a6 6 0 0 0-12 0v5zM10 20q2 2 4 0M12 2v1",
        "expand" => "M4 10V4h6m4 0h6v6m0 4v6h-6m-4 0H4v-6",
        "quiet" => "M3 9h4l5-4v14l-5-4H3zM16 8a6 6 0 0 1 0 8",
        "alert" => "M12 4v10m0 5v.5",
        "microphone" => {
            "M9 5a3 3 0 0 1 6 0v6a3 3 0 0 1-6 0zM5 10v1a7 7 0 0 0 14 0v-1M12 18v4M9 22h6"
        }
        "center" => "M4 4h16q2 0 2 2v12q0 2-2 2H4q-2 0-2-2V6q0-2 2-2M9 4v16M5 8h1m-1 4h1",
        "settings" => {
            "M3 7h4m5 0h9M3 17h10m5 0h3M12 7a2.5 2.5 0 1 1-5 0 2.5 2.5 0 1 1 5 0M18 17a2.5 2.5 0 1 1-5 0 2.5 2.5 0 1 1 5 0"
        }
        "copy" => {
            "M9 8h10q2 0 2 2v10q0 2-2 2H9q-2 0-2-2V10q0-2 2-2M16 5V4q0-2-2-2H5q-2 0-2 2v10q0 2 2 2"
        }
        "folder" => "M2 7V5q0-1 2-1h6l2 3h8q2 0 2 2v9q0 2-2 2H4q-2 0-2-2V7M2 10h20",
        "exit" => "M10 4H5a2 2 0 0 0-2 2v12a2 2 0 0 0 2 2h5M10 12h11m-5-5 5 5-5 5",
        "ethernet" => "M3 5h18v12h-5v3H8v-3H3zM7 5v5m3-5v5m4-5v5m3-5v5",
        "wifi" => "M2 8a16 16 0 0 1 20 0M5.5 12a11 11 0 0 1 13 0M9 16a5 5 0 0 1 6 0M12 20h.01",
        "monitor" => "M4 4h16q2 0 2 2v9q0 2-2 2H4q-2 0-2-2V6q0-2 2-2M12 17v4m-5 0h10",
        "laptop" => "M4 17V5h16v12M2 18h20l-2 2H4z",
        "link" => {
            "M10 13a5 5 0 0 0 7 0l4-4a5 5 0 0 0-7-7l-2 2M14 11a5 5 0 0 0-7 0l-4 4a5 5 0 0 0 7 7l2-2"
        }
        "wave" => "M3 10v4M7.5 6v12M12 2v20M16.5 8v8M21 5v14",
        "mic" => "M9 5a3 3 0 0 1 6 0v7a3 3 0 0 1-6 0zM5 11a7 7 0 0 0 14 0M12 18v4m-4 0h8",
        "text" => "M5 6h14M5 12h14M5 18h8",
        "right" => "M10 7l5 5-5 5",
        "up" => "M12 17V3m-6 6 6-6 6 6M4 20h16",
        "chevron-down" => "M6 9l6 6 6-6",
        "down" => "M12 3v14m-6-6 6 6 6-6M4 20h16",
        "pause" => "M9 5v14m6-14v14",
        "play" => "M7 4l12 8-12 8z",
        "logo" => {
            "M3 4h14a1 1 0 0 1 1 1v3M6 16H3a1 1 0 0 1-1-1V5a1 1 0 0 1 1-1M9 9h12a1 1 0 0 1 1 1v8a1 1 0 0 1-1 1H9a1 1 0 0 1-1-1v-8a1 1 0 0 1 1-1M12 22h6m-3-3v3"
        }
        "power" => "M12 2v10M6.5 5.2a9 9 0 1 0 11 0",
        "more" => "M5 12h.1M12 12h.1M19 12h.1",
        "swap" => "M7 9l5-5 5 5M7 15l5 5 5-5",
        "sun" => {
            "M17 12a5 5 0 1 1-10 0 5 5 0 0 1 10 0M12 1v2m0 18v2M1 12h2m18 0h2M4 4l1.6 1.6m12.8 12.8L20 20M4 20l1.6-1.6M18.4 5.6L20 4"
        }
        "sound" => "M3 9h4l5-4v14l-5-4H3zM16 8a6 6 0 0 1 0 8m3-11a10 10 0 0 1 0 14",
        "silent" => "M3 9h4l5-4v14l-5-4H3zM16 10l5 5m0-5-5 5",
        "x" => "M6 6l12 12M18 6 6 18",
        "check" => "M4 12l5 5L20 6",
        "reset" => "M3 4v6h6M3 10a9 9 0 1 1 1 7",
        "grid" => "M3 3h7v7H3zM14 3h7v7h-7zM3 14h7v7H3zM14 14h7v7h-7z",
        "layout" => "M3 3h18v18H3zM12 3v18M3 12h18",
        "info" => "M21 12a9 9 0 1 1-18 0a9 9 0 1 1 18 0M12 11v6M12 7v1",
        "mouse" => "M6 8a6 6 0 0 1 12 0v8a6 6 0 0 1-12 0zM12 5v5",
        "palette" => "M12 3a9 9 0 0 0 0 18q3 0 2-3t3-3q5 0 4-5T12 3M7 10h1M11 7h1M16 9h1",
        "dial" => "M4 19a10 10 0 1 1 16 0M12 13l5-6M13 13a1 1 0 1 1-2 0a1 1 0 1 1 2 0",
        "plus" => "M5 12h14M12 5v14",
        "win-max" => "M5 5h14v14H5z",
        "win-restore" => "M4 8h12v12H4zM8 8V4h12v12h-4",
        "win-close" => "M5 5l14 14M19 5L5 19",
        "minus" => "M5 12h14",
        _ => "",
    }
}
