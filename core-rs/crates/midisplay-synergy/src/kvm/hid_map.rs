//! Complete 123-key 4-OS Bidirectional Zero-Allocation USB HID Page `0x07` Lookup Table
//! (macOS `CGKeyCode`, Windows Set-1 Scancode+Ext+VK, Linux `evdev`, OpenHarmony `OH_Input`).
//!
//! All forward and reverse lookups execute in strict `O(1)` time via compile-time static tables
//! with zero heap allocation (RUST_CORE_SPEC §6.3.3, `HidKeyMap.swift`, `HidKeyMap.h`).

use crate::HidUsage;

/// Windows hardware Set-1 scancode, extended (`0xE0`) flag, and Win32 virtual key (`VK_*`).
#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub struct WindowsKeySpec {
    pub scancode: u16,
    pub extended: bool,
    pub vk: u16,
}

/// Complete 4-OS key mapping row for a USB HID Page `0x07` usage code.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct HidKeyMapping {
    pub hid_usage: u16,
    pub macos_keycode: Option<u16>,
    pub windows: WindowsKeySpec,
    pub linux_evdev: u16,
    pub ohos_keycode: i32,
    pub name: &'static str,
}

/// Base offset for OpenHarmony `OH_Input` keycodes (`2000..=2255`).
const OHOS_KEYCODE_BASE: i32 = 2000;

/// Primary static 4-OS USB HID Page `0x07` key table (123 keys: A-Z, 0-9, editing/symbols,
/// F1-F24, PrintScreen/ScrollLock/Pause, navigation cluster, arrows, full numpad, international,
/// Application/Menu, and all 8 left/right modifiers `0xE0..=0xE7`).
pub const HID_KEY_TABLE: &[HidKeyMapping] = &[
    // --- Letters A..Z (0x04..=0x1D) ---
    HidKeyMapping { hid_usage: 0x04, macos_keycode: Some(0x00), windows: WindowsKeySpec { scancode: 0x1E, extended: false, vk: 0x41 }, linux_evdev: 30,  ohos_keycode: 2017, name: "A" },
    HidKeyMapping { hid_usage: 0x05, macos_keycode: Some(0x0B), windows: WindowsKeySpec { scancode: 0x30, extended: false, vk: 0x42 }, linux_evdev: 48,  ohos_keycode: 2018, name: "B" },
    HidKeyMapping { hid_usage: 0x06, macos_keycode: Some(0x08), windows: WindowsKeySpec { scancode: 0x2E, extended: false, vk: 0x43 }, linux_evdev: 46,  ohos_keycode: 2019, name: "C" },
    HidKeyMapping { hid_usage: 0x07, macos_keycode: Some(0x02), windows: WindowsKeySpec { scancode: 0x20, extended: false, vk: 0x44 }, linux_evdev: 32,  ohos_keycode: 2020, name: "D" },
    HidKeyMapping { hid_usage: 0x08, macos_keycode: Some(0x0E), windows: WindowsKeySpec { scancode: 0x12, extended: false, vk: 0x45 }, linux_evdev: 18,  ohos_keycode: 2021, name: "E" },
    HidKeyMapping { hid_usage: 0x09, macos_keycode: Some(0x03), windows: WindowsKeySpec { scancode: 0x21, extended: false, vk: 0x46 }, linux_evdev: 33,  ohos_keycode: 2022, name: "F" },
    HidKeyMapping { hid_usage: 0x0A, macos_keycode: Some(0x05), windows: WindowsKeySpec { scancode: 0x22, extended: false, vk: 0x47 }, linux_evdev: 34,  ohos_keycode: 2023, name: "G" },
    HidKeyMapping { hid_usage: 0x0B, macos_keycode: Some(0x04), windows: WindowsKeySpec { scancode: 0x23, extended: false, vk: 0x48 }, linux_evdev: 35,  ohos_keycode: 2024, name: "H" },
    HidKeyMapping { hid_usage: 0x0C, macos_keycode: Some(0x22), windows: WindowsKeySpec { scancode: 0x17, extended: false, vk: 0x49 }, linux_evdev: 23,  ohos_keycode: 2025, name: "I" },
    HidKeyMapping { hid_usage: 0x0D, macos_keycode: Some(0x26), windows: WindowsKeySpec { scancode: 0x24, extended: false, vk: 0x4A }, linux_evdev: 36,  ohos_keycode: 2026, name: "J" },
    HidKeyMapping { hid_usage: 0x0E, macos_keycode: Some(0x28), windows: WindowsKeySpec { scancode: 0x25, extended: false, vk: 0x4B }, linux_evdev: 37,  ohos_keycode: 2027, name: "K" },
    HidKeyMapping { hid_usage: 0x0F, macos_keycode: Some(0x25), windows: WindowsKeySpec { scancode: 0x26, extended: false, vk: 0x4C }, linux_evdev: 38,  ohos_keycode: 2028, name: "L" },
    HidKeyMapping { hid_usage: 0x10, macos_keycode: Some(0x2E), windows: WindowsKeySpec { scancode: 0x32, extended: false, vk: 0x4D }, linux_evdev: 50,  ohos_keycode: 2029, name: "M" },
    HidKeyMapping { hid_usage: 0x11, macos_keycode: Some(0x2D), windows: WindowsKeySpec { scancode: 0x31, extended: false, vk: 0x4E }, linux_evdev: 49,  ohos_keycode: 2030, name: "N" },
    HidKeyMapping { hid_usage: 0x12, macos_keycode: Some(0x1F), windows: WindowsKeySpec { scancode: 0x18, extended: false, vk: 0x4F }, linux_evdev: 24,  ohos_keycode: 2031, name: "O" },
    HidKeyMapping { hid_usage: 0x13, macos_keycode: Some(0x23), windows: WindowsKeySpec { scancode: 0x19, extended: false, vk: 0x50 }, linux_evdev: 25,  ohos_keycode: 2032, name: "P" },
    HidKeyMapping { hid_usage: 0x14, macos_keycode: Some(0x0C), windows: WindowsKeySpec { scancode: 0x10, extended: false, vk: 0x51 }, linux_evdev: 16,  ohos_keycode: 2033, name: "Q" },
    HidKeyMapping { hid_usage: 0x15, macos_keycode: Some(0x0F), windows: WindowsKeySpec { scancode: 0x13, extended: false, vk: 0x52 }, linux_evdev: 19,  ohos_keycode: 2034, name: "R" },
    HidKeyMapping { hid_usage: 0x16, macos_keycode: Some(0x01), windows: WindowsKeySpec { scancode: 0x1F, extended: false, vk: 0x53 }, linux_evdev: 31,  ohos_keycode: 2035, name: "S" },
    HidKeyMapping { hid_usage: 0x17, macos_keycode: Some(0x11), windows: WindowsKeySpec { scancode: 0x14, extended: false, vk: 0x54 }, linux_evdev: 20,  ohos_keycode: 2036, name: "T" },
    HidKeyMapping { hid_usage: 0x18, macos_keycode: Some(0x20), windows: WindowsKeySpec { scancode: 0x16, extended: false, vk: 0x55 }, linux_evdev: 22,  ohos_keycode: 2037, name: "U" },
    HidKeyMapping { hid_usage: 0x19, macos_keycode: Some(0x09), windows: WindowsKeySpec { scancode: 0x2F, extended: false, vk: 0x56 }, linux_evdev: 47,  ohos_keycode: 2038, name: "V" },
    HidKeyMapping { hid_usage: 0x1A, macos_keycode: Some(0x0D), windows: WindowsKeySpec { scancode: 0x11, extended: false, vk: 0x57 }, linux_evdev: 17,  ohos_keycode: 2039, name: "W" },
    HidKeyMapping { hid_usage: 0x1B, macos_keycode: Some(0x07), windows: WindowsKeySpec { scancode: 0x2D, extended: false, vk: 0x58 }, linux_evdev: 45,  ohos_keycode: 2040, name: "X" },
    HidKeyMapping { hid_usage: 0x1C, macos_keycode: Some(0x10), windows: WindowsKeySpec { scancode: 0x15, extended: false, vk: 0x59 }, linux_evdev: 21,  ohos_keycode: 2041, name: "Y" },
    HidKeyMapping { hid_usage: 0x1D, macos_keycode: Some(0x06), windows: WindowsKeySpec { scancode: 0x2C, extended: false, vk: 0x5A }, linux_evdev: 44,  ohos_keycode: 2042, name: "Z" },

    // --- Digits 1..9, 0 (0x1E..=0x27) ---
    HidKeyMapping { hid_usage: 0x1E, macos_keycode: Some(0x12), windows: WindowsKeySpec { scancode: 0x02, extended: false, vk: 0x31 }, linux_evdev: 2,   ohos_keycode: 2001, name: "1" },
    HidKeyMapping { hid_usage: 0x1F, macos_keycode: Some(0x13), windows: WindowsKeySpec { scancode: 0x03, extended: false, vk: 0x32 }, linux_evdev: 3,   ohos_keycode: 2002, name: "2" },
    HidKeyMapping { hid_usage: 0x20, macos_keycode: Some(0x14), windows: WindowsKeySpec { scancode: 0x04, extended: false, vk: 0x33 }, linux_evdev: 4,   ohos_keycode: 2003, name: "3" },
    HidKeyMapping { hid_usage: 0x21, macos_keycode: Some(0x15), windows: WindowsKeySpec { scancode: 0x05, extended: false, vk: 0x34 }, linux_evdev: 5,   ohos_keycode: 2004, name: "4" },
    HidKeyMapping { hid_usage: 0x22, macos_keycode: Some(0x17), windows: WindowsKeySpec { scancode: 0x06, extended: false, vk: 0x35 }, linux_evdev: 6,   ohos_keycode: 2005, name: "5" },
    HidKeyMapping { hid_usage: 0x23, macos_keycode: Some(0x16), windows: WindowsKeySpec { scancode: 0x07, extended: false, vk: 0x36 }, linux_evdev: 7,   ohos_keycode: 2006, name: "6" },
    HidKeyMapping { hid_usage: 0x24, macos_keycode: Some(0x1A), windows: WindowsKeySpec { scancode: 0x08, extended: false, vk: 0x37 }, linux_evdev: 8,   ohos_keycode: 2007, name: "7" },
    HidKeyMapping { hid_usage: 0x25, macos_keycode: Some(0x1C), windows: WindowsKeySpec { scancode: 0x09, extended: false, vk: 0x38 }, linux_evdev: 9,   ohos_keycode: 2008, name: "8" },
    HidKeyMapping { hid_usage: 0x26, macos_keycode: Some(0x19), windows: WindowsKeySpec { scancode: 0x0A, extended: false, vk: 0x39 }, linux_evdev: 10,  ohos_keycode: 2009, name: "9" },
    HidKeyMapping { hid_usage: 0x27, macos_keycode: Some(0x1D), windows: WindowsKeySpec { scancode: 0x0B, extended: false, vk: 0x30 }, linux_evdev: 11,  ohos_keycode: 2000, name: "0" },

    // --- Core Editing & Whitespace (0x28..=0x2C) ---
    HidKeyMapping { hid_usage: 0x28, macos_keycode: Some(0x24), windows: WindowsKeySpec { scancode: 0x1C, extended: false, vk: 0x0D }, linux_evdev: 28,  ohos_keycode: 2054, name: "Return" },
    HidKeyMapping { hid_usage: 0x29, macos_keycode: Some(0x35), windows: WindowsKeySpec { scancode: 0x01, extended: false, vk: 0x1B }, linux_evdev: 1,   ohos_keycode: 2070, name: "Escape" },
    HidKeyMapping { hid_usage: 0x2A, macos_keycode: Some(0x33), windows: WindowsKeySpec { scancode: 0x0E, extended: false, vk: 0x08 }, linux_evdev: 14,  ohos_keycode: 2055, name: "Backspace" },
    HidKeyMapping { hid_usage: 0x2B, macos_keycode: Some(0x30), windows: WindowsKeySpec { scancode: 0x0F, extended: false, vk: 0x09 }, linux_evdev: 15,  ohos_keycode: 2049, name: "Tab" },
    HidKeyMapping { hid_usage: 0x2C, macos_keycode: Some(0x31), windows: WindowsKeySpec { scancode: 0x39, extended: false, vk: 0x20 }, linux_evdev: 57,  ohos_keycode: 2050, name: "Space" },

    // --- Punctuation & Symbols (0x2D..=0x38, excluding 0x32 Non-US # alias) ---
    HidKeyMapping { hid_usage: 0x2D, macos_keycode: Some(0x1B), windows: WindowsKeySpec { scancode: 0x0C, extended: false, vk: 0xBD }, linux_evdev: 12,  ohos_keycode: 2057, name: "Minus" },
    HidKeyMapping { hid_usage: 0x2E, macos_keycode: Some(0x18), windows: WindowsKeySpec { scancode: 0x0D, extended: false, vk: 0xBB }, linux_evdev: 13,  ohos_keycode: 2058, name: "Equal" },
    HidKeyMapping { hid_usage: 0x2F, macos_keycode: Some(0x21), windows: WindowsKeySpec { scancode: 0x1A, extended: false, vk: 0xDB }, linux_evdev: 26,  ohos_keycode: 2059, name: "LeftBracket" },
    HidKeyMapping { hid_usage: 0x30, macos_keycode: Some(0x1E), windows: WindowsKeySpec { scancode: 0x1B, extended: false, vk: 0xDD }, linux_evdev: 27,  ohos_keycode: 2060, name: "RightBracket" },
    HidKeyMapping { hid_usage: 0x31, macos_keycode: Some(0x2A), windows: WindowsKeySpec { scancode: 0x2B, extended: false, vk: 0xDC }, linux_evdev: 43,  ohos_keycode: 2061, name: "Backslash" },
    HidKeyMapping { hid_usage: 0x33, macos_keycode: Some(0x29), windows: WindowsKeySpec { scancode: 0x27, extended: false, vk: 0xBA }, linux_evdev: 39,  ohos_keycode: 2062, name: "Semicolon" },
    HidKeyMapping { hid_usage: 0x34, macos_keycode: Some(0x27), windows: WindowsKeySpec { scancode: 0x28, extended: false, vk: 0xDE }, linux_evdev: 40,  ohos_keycode: 2063, name: "Quote" },
    HidKeyMapping { hid_usage: 0x35, macos_keycode: Some(0x32), windows: WindowsKeySpec { scancode: 0x29, extended: false, vk: 0xC0 }, linux_evdev: 41,  ohos_keycode: 2056, name: "Grave" },
    HidKeyMapping { hid_usage: 0x36, macos_keycode: Some(0x2B), windows: WindowsKeySpec { scancode: 0x33, extended: false, vk: 0xBC }, linux_evdev: 51,  ohos_keycode: 2043, name: "Comma" },
    HidKeyMapping { hid_usage: 0x37, macos_keycode: Some(0x2F), windows: WindowsKeySpec { scancode: 0x34, extended: false, vk: 0xBE }, linux_evdev: 52,  ohos_keycode: 2044, name: "Period" },
    HidKeyMapping { hid_usage: 0x38, macos_keycode: Some(0x2C), windows: WindowsKeySpec { scancode: 0x35, extended: false, vk: 0xBF }, linux_evdev: 53,  ohos_keycode: 2064, name: "Slash" },

    // --- CapsLock (0x39) ---
    HidKeyMapping { hid_usage: 0x39, macos_keycode: Some(0x39), windows: WindowsKeySpec { scancode: 0x3A, extended: false, vk: 0x14 }, linux_evdev: 58,  ohos_keycode: 2074, name: "CapsLock" },

    // --- Function Keys F1..F12 (0x3A..=0x45) ---
    HidKeyMapping { hid_usage: 0x3A, macos_keycode: Some(0x7A), windows: WindowsKeySpec { scancode: 0x3B, extended: false, vk: 0x70 }, linux_evdev: 59,  ohos_keycode: 2090, name: "F1" },
    HidKeyMapping { hid_usage: 0x3B, macos_keycode: Some(0x78), windows: WindowsKeySpec { scancode: 0x3C, extended: false, vk: 0x71 }, linux_evdev: 60,  ohos_keycode: 2091, name: "F2" },
    HidKeyMapping { hid_usage: 0x3C, macos_keycode: Some(0x63), windows: WindowsKeySpec { scancode: 0x3D, extended: false, vk: 0x72 }, linux_evdev: 61,  ohos_keycode: 2092, name: "F3" },
    HidKeyMapping { hid_usage: 0x3D, macos_keycode: Some(0x76), windows: WindowsKeySpec { scancode: 0x3E, extended: false, vk: 0x73 }, linux_evdev: 62,  ohos_keycode: 2093, name: "F4" },
    HidKeyMapping { hid_usage: 0x3E, macos_keycode: Some(0x60), windows: WindowsKeySpec { scancode: 0x3F, extended: false, vk: 0x74 }, linux_evdev: 63,  ohos_keycode: 2094, name: "F5" },
    HidKeyMapping { hid_usage: 0x3F, macos_keycode: Some(0x61), windows: WindowsKeySpec { scancode: 0x40, extended: false, vk: 0x75 }, linux_evdev: 64,  ohos_keycode: 2095, name: "F6" },
    HidKeyMapping { hid_usage: 0x40, macos_keycode: Some(0x62), windows: WindowsKeySpec { scancode: 0x41, extended: false, vk: 0x76 }, linux_evdev: 65,  ohos_keycode: 2096, name: "F7" },
    HidKeyMapping { hid_usage: 0x41, macos_keycode: Some(0x64), windows: WindowsKeySpec { scancode: 0x42, extended: false, vk: 0x77 }, linux_evdev: 66,  ohos_keycode: 2097, name: "F8" },
    HidKeyMapping { hid_usage: 0x42, macos_keycode: Some(0x65), windows: WindowsKeySpec { scancode: 0x43, extended: false, vk: 0x78 }, linux_evdev: 67,  ohos_keycode: 2098, name: "F9" },
    HidKeyMapping { hid_usage: 0x43, macos_keycode: Some(0x6D), windows: WindowsKeySpec { scancode: 0x44, extended: false, vk: 0x79 }, linux_evdev: 68,  ohos_keycode: 2099, name: "F10" },
    HidKeyMapping { hid_usage: 0x44, macos_keycode: Some(0x67), windows: WindowsKeySpec { scancode: 0x57, extended: false, vk: 0x7A }, linux_evdev: 87,  ohos_keycode: 2100, name: "F11" },
    HidKeyMapping { hid_usage: 0x45, macos_keycode: Some(0x6F), windows: WindowsKeySpec { scancode: 0x58, extended: false, vk: 0x7B }, linux_evdev: 88,  ohos_keycode: 2101, name: "F12" },

    // --- System Control Keys (0x46..=0x48) ---
    HidKeyMapping { hid_usage: 0x46, macos_keycode: None,       windows: WindowsKeySpec { scancode: 0x37, extended: true,  vk: 0x2C }, linux_evdev: 99,  ohos_keycode: 2079, name: "PrintScreen" },
    HidKeyMapping { hid_usage: 0x47, macos_keycode: None,       windows: WindowsKeySpec { scancode: 0x46, extended: false, vk: 0x91 }, linux_evdev: 70,  ohos_keycode: 2075, name: "ScrollLock" },
    HidKeyMapping { hid_usage: 0x48, macos_keycode: None,       windows: WindowsKeySpec { scancode: 0x45, extended: false, vk: 0x13 }, linux_evdev: 119, ohos_keycode: 2080, name: "Pause" },

    // --- Navigation Cluster (0x49..=0x4E) ---
    HidKeyMapping { hid_usage: 0x49, macos_keycode: Some(0x72), windows: WindowsKeySpec { scancode: 0x52, extended: true,  vk: 0x2D }, linux_evdev: 110, ohos_keycode: 2083, name: "Insert" },
    HidKeyMapping { hid_usage: 0x4A, macos_keycode: Some(0x73), windows: WindowsKeySpec { scancode: 0x47, extended: true,  vk: 0x24 }, linux_evdev: 102, ohos_keycode: 2081, name: "Home" },
    HidKeyMapping { hid_usage: 0x4B, macos_keycode: Some(0x74), windows: WindowsKeySpec { scancode: 0x49, extended: true,  vk: 0x21 }, linux_evdev: 104, ohos_keycode: 2068, name: "PageUp" },
    HidKeyMapping { hid_usage: 0x4C, macos_keycode: Some(0x75), windows: WindowsKeySpec { scancode: 0x53, extended: true,  vk: 0x2E }, linux_evdev: 111, ohos_keycode: 2071, name: "DeleteForward" },
    HidKeyMapping { hid_usage: 0x4D, macos_keycode: Some(0x77), windows: WindowsKeySpec { scancode: 0x4F, extended: true,  vk: 0x23 }, linux_evdev: 107, ohos_keycode: 2082, name: "End" },
    HidKeyMapping { hid_usage: 0x4E, macos_keycode: Some(0x79), windows: WindowsKeySpec { scancode: 0x51, extended: true,  vk: 0x22 }, linux_evdev: 109, ohos_keycode: 2069, name: "PageDown" },

    // --- Arrow Keys (0x4F..=0x52) ---
    HidKeyMapping { hid_usage: 0x4F, macos_keycode: Some(0x7C), windows: WindowsKeySpec { scancode: 0x4D, extended: true,  vk: 0x27 }, linux_evdev: 106, ohos_keycode: 2015, name: "RightArrow" },
    HidKeyMapping { hid_usage: 0x50, macos_keycode: Some(0x7B), windows: WindowsKeySpec { scancode: 0x4B, extended: true,  vk: 0x25 }, linux_evdev: 105, ohos_keycode: 2014, name: "LeftArrow" },
    HidKeyMapping { hid_usage: 0x51, macos_keycode: Some(0x7D), windows: WindowsKeySpec { scancode: 0x50, extended: true,  vk: 0x28 }, linux_evdev: 108, ohos_keycode: 2013, name: "DownArrow" },
    HidKeyMapping { hid_usage: 0x52, macos_keycode: Some(0x7E), windows: WindowsKeySpec { scancode: 0x48, extended: true,  vk: 0x26 }, linux_evdev: 103, ohos_keycode: 2012, name: "UpArrow" },

    // --- Numpad (0x53..=0x63, 0x67, 0x85) ---
    HidKeyMapping { hid_usage: 0x53, macos_keycode: Some(0x47), windows: WindowsKeySpec { scancode: 0x45, extended: true,  vk: 0x90 }, linux_evdev: 69,  ohos_keycode: 2102, name: "NumLock" },
    HidKeyMapping { hid_usage: 0x54, macos_keycode: Some(0x4B), windows: WindowsKeySpec { scancode: 0x35, extended: true,  vk: 0x6F }, linux_evdev: 98,  ohos_keycode: 2113, name: "KeypadDivide" },
    HidKeyMapping { hid_usage: 0x55, macos_keycode: Some(0x43), windows: WindowsKeySpec { scancode: 0x37, extended: false, vk: 0x6A }, linux_evdev: 55,  ohos_keycode: 2114, name: "KeypadMultiply" },
    HidKeyMapping { hid_usage: 0x56, macos_keycode: Some(0x4E), windows: WindowsKeySpec { scancode: 0x4A, extended: false, vk: 0x6D }, linux_evdev: 74,  ohos_keycode: 2115, name: "KeypadSubtract" },
    HidKeyMapping { hid_usage: 0x57, macos_keycode: Some(0x45), windows: WindowsKeySpec { scancode: 0x4E, extended: false, vk: 0x6B }, linux_evdev: 78,  ohos_keycode: 2116, name: "KeypadAdd" },
    HidKeyMapping { hid_usage: 0x58, macos_keycode: Some(0x4C), windows: WindowsKeySpec { scancode: 0x1C, extended: true,  vk: 0x0D }, linux_evdev: 96,  ohos_keycode: 2119, name: "KeypadEnter" },
    HidKeyMapping { hid_usage: 0x59, macos_keycode: Some(0x53), windows: WindowsKeySpec { scancode: 0x4F, extended: false, vk: 0x61 }, linux_evdev: 79,  ohos_keycode: 2104, name: "Keypad1" },
    HidKeyMapping { hid_usage: 0x5A, macos_keycode: Some(0x54), windows: WindowsKeySpec { scancode: 0x50, extended: false, vk: 0x62 }, linux_evdev: 80,  ohos_keycode: 2105, name: "Keypad2" },
    HidKeyMapping { hid_usage: 0x5B, macos_keycode: Some(0x55), windows: WindowsKeySpec { scancode: 0x51, extended: false, vk: 0x63 }, linux_evdev: 81,  ohos_keycode: 2106, name: "Keypad3" },
    HidKeyMapping { hid_usage: 0x5C, macos_keycode: Some(0x56), windows: WindowsKeySpec { scancode: 0x4B, extended: false, vk: 0x64 }, linux_evdev: 75,  ohos_keycode: 2107, name: "Keypad4" },
    HidKeyMapping { hid_usage: 0x5D, macos_keycode: Some(0x57), windows: WindowsKeySpec { scancode: 0x4C, extended: false, vk: 0x65 }, linux_evdev: 76,  ohos_keycode: 2108, name: "Keypad5" },
    HidKeyMapping { hid_usage: 0x5E, macos_keycode: Some(0x58), windows: WindowsKeySpec { scancode: 0x4D, extended: false, vk: 0x66 }, linux_evdev: 77,  ohos_keycode: 2109, name: "Keypad6" },
    HidKeyMapping { hid_usage: 0x5F, macos_keycode: Some(0x59), windows: WindowsKeySpec { scancode: 0x47, extended: false, vk: 0x67 }, linux_evdev: 71,  ohos_keycode: 2110, name: "Keypad7" },
    HidKeyMapping { hid_usage: 0x60, macos_keycode: Some(0x5B), windows: WindowsKeySpec { scancode: 0x48, extended: false, vk: 0x68 }, linux_evdev: 72,  ohos_keycode: 2111, name: "Keypad8" },
    HidKeyMapping { hid_usage: 0x61, macos_keycode: Some(0x5C), windows: WindowsKeySpec { scancode: 0x49, extended: false, vk: 0x69 }, linux_evdev: 73,  ohos_keycode: 2112, name: "Keypad9" },
    HidKeyMapping { hid_usage: 0x62, macos_keycode: Some(0x52), windows: WindowsKeySpec { scancode: 0x52, extended: false, vk: 0x60 }, linux_evdev: 82,  ohos_keycode: 2103, name: "Keypad0" },
    HidKeyMapping { hid_usage: 0x63, macos_keycode: Some(0x41), windows: WindowsKeySpec { scancode: 0x53, extended: false, vk: 0x6E }, linux_evdev: 83,  ohos_keycode: 2117, name: "KeypadDecimal" },
    HidKeyMapping { hid_usage: 0x67, macos_keycode: Some(0x51), windows: WindowsKeySpec { scancode: 0x59, extended: false, vk: 0x92 }, linux_evdev: 117, ohos_keycode: 2120, name: "KeypadEqual" },
    HidKeyMapping { hid_usage: 0x85, macos_keycode: Some(0x5F), windows: WindowsKeySpec { scancode: 0x7E, extended: false, vk: 0xC2 }, linux_evdev: 121, ohos_keycode: 2118, name: "KeypadComma" },

    // --- International & Application/Menu (0x64, 0x65, 0x87, 0x89, 0x90, 0x91) ---
    HidKeyMapping { hid_usage: 0x64, macos_keycode: Some(0x0A), windows: WindowsKeySpec { scancode: 0x56, extended: false, vk: 0xE2 }, linux_evdev: 86,  ohos_keycode: 2123, name: "NonUsBackslash" },
    HidKeyMapping { hid_usage: 0x65, macos_keycode: Some(0x6E), windows: WindowsKeySpec { scancode: 0x5D, extended: true,  vk: 0x5D }, linux_evdev: 127, ohos_keycode: 2067, name: "Application" },
    HidKeyMapping { hid_usage: 0x87, macos_keycode: Some(0x5E), windows: WindowsKeySpec { scancode: 0x73, extended: false, vk: 0xC1 }, linux_evdev: 89,  ohos_keycode: 2124, name: "IntlRo" },
    HidKeyMapping { hid_usage: 0x89, macos_keycode: Some(0x5D), windows: WindowsKeySpec { scancode: 0x7D, extended: false, vk: 0xFF }, linux_evdev: 124, ohos_keycode: 2125, name: "IntlYen" },
    HidKeyMapping { hid_usage: 0x90, macos_keycode: Some(0x68), windows: WindowsKeySpec { scancode: 0x72, extended: false, vk: 0x15 }, linux_evdev: 122, ohos_keycode: 2126, name: "Lang1Kana" },
    HidKeyMapping { hid_usage: 0x91, macos_keycode: Some(0x66), windows: WindowsKeySpec { scancode: 0x71, extended: false, vk: 0x19 }, linux_evdev: 123, ohos_keycode: 2127, name: "Lang2Eisu" },

    // --- Extended Function Keys F13..F24 (0x68..=0x73) ---
    HidKeyMapping { hid_usage: 0x68, macos_keycode: Some(0x69), windows: WindowsKeySpec { scancode: 0x64, extended: false, vk: 0x7C }, linux_evdev: 183, ohos_keycode: 2150, name: "F13" },
    HidKeyMapping { hid_usage: 0x69, macos_keycode: Some(0x6B), windows: WindowsKeySpec { scancode: 0x65, extended: false, vk: 0x7D }, linux_evdev: 184, ohos_keycode: 2151, name: "F14" },
    HidKeyMapping { hid_usage: 0x6A, macos_keycode: Some(0x71), windows: WindowsKeySpec { scancode: 0x66, extended: false, vk: 0x7E }, linux_evdev: 185, ohos_keycode: 2152, name: "F15" },
    HidKeyMapping { hid_usage: 0x6B, macos_keycode: Some(0x6A), windows: WindowsKeySpec { scancode: 0x67, extended: false, vk: 0x7F }, linux_evdev: 186, ohos_keycode: 2153, name: "F16" },
    HidKeyMapping { hid_usage: 0x6C, macos_keycode: Some(0x40), windows: WindowsKeySpec { scancode: 0x68, extended: false, vk: 0x80 }, linux_evdev: 187, ohos_keycode: 2154, name: "F17" },
    HidKeyMapping { hid_usage: 0x6D, macos_keycode: Some(0x4F), windows: WindowsKeySpec { scancode: 0x69, extended: false, vk: 0x81 }, linux_evdev: 188, ohos_keycode: 2155, name: "F18" },
    HidKeyMapping { hid_usage: 0x6E, macos_keycode: Some(0x50), windows: WindowsKeySpec { scancode: 0x6A, extended: false, vk: 0x82 }, linux_evdev: 189, ohos_keycode: 2156, name: "F19" },
    HidKeyMapping { hid_usage: 0x6F, macos_keycode: Some(0x5A), windows: WindowsKeySpec { scancode: 0x6B, extended: false, vk: 0x83 }, linux_evdev: 190, ohos_keycode: 2157, name: "F20" },
    HidKeyMapping { hid_usage: 0x70, macos_keycode: None,       windows: WindowsKeySpec { scancode: 0x6C, extended: false, vk: 0x84 }, linux_evdev: 191, ohos_keycode: 2158, name: "F21" },
    HidKeyMapping { hid_usage: 0x71, macos_keycode: None,       windows: WindowsKeySpec { scancode: 0x6D, extended: false, vk: 0x85 }, linux_evdev: 192, ohos_keycode: 2159, name: "F22" },
    HidKeyMapping { hid_usage: 0x72, macos_keycode: None,       windows: WindowsKeySpec { scancode: 0x6E, extended: false, vk: 0x86 }, linux_evdev: 193, ohos_keycode: 2160, name: "F23" },
    HidKeyMapping { hid_usage: 0x73, macos_keycode: None,       windows: WindowsKeySpec { scancode: 0x76, extended: false, vk: 0x87 }, linux_evdev: 194, ohos_keycode: 2161, name: "F24" },

    // --- All 8 Left & Right Modifiers (0xE0..=0xE7) ---
    HidKeyMapping { hid_usage: 0xE0, macos_keycode: Some(0x3B), windows: WindowsKeySpec { scancode: 0x1D, extended: false, vk: 0xA2 }, linux_evdev: 29,  ohos_keycode: 2072, name: "LeftControl" },
    HidKeyMapping { hid_usage: 0xE1, macos_keycode: Some(0x38), windows: WindowsKeySpec { scancode: 0x2A, extended: false, vk: 0xA0 }, linux_evdev: 42,  ohos_keycode: 2047, name: "LeftShift" },
    HidKeyMapping { hid_usage: 0xE2, macos_keycode: Some(0x3A), windows: WindowsKeySpec { scancode: 0x38, extended: false, vk: 0xA4 }, linux_evdev: 56,  ohos_keycode: 2045, name: "LeftAlt" },
    HidKeyMapping { hid_usage: 0xE3, macos_keycode: Some(0x37), windows: WindowsKeySpec { scancode: 0x5B, extended: true,  vk: 0x5B }, linux_evdev: 125, ohos_keycode: 2076, name: "LeftGui" },
    HidKeyMapping { hid_usage: 0xE4, macos_keycode: Some(0x3E), windows: WindowsKeySpec { scancode: 0x1D, extended: true,  vk: 0xA3 }, linux_evdev: 97,  ohos_keycode: 2073, name: "RightControl" },
    HidKeyMapping { hid_usage: 0xE5, macos_keycode: Some(0x3C), windows: WindowsKeySpec { scancode: 0x36, extended: false, vk: 0xA1 }, linux_evdev: 54,  ohos_keycode: 2048, name: "RightShift" },
    HidKeyMapping { hid_usage: 0xE6, macos_keycode: Some(0x3D), windows: WindowsKeySpec { scancode: 0x38, extended: true,  vk: 0xA5 }, linux_evdev: 100, ohos_keycode: 2046, name: "RightAlt" },
    HidKeyMapping { hid_usage: 0xE7, macos_keycode: Some(0x36), windows: WindowsKeySpec { scancode: 0x5C, extended: true,  vk: 0x5C }, linux_evdev: 126, ohos_keycode: 2077, name: "RightGui" },
];

// ---------------------------------------------------------------------------
// Compile-Time O(1) Direct-Indexed Static Lookup Tables (0 heap allocation)
// ---------------------------------------------------------------------------

const HID_INDEX_TABLE: [Option<usize>; 256] = {
    let mut table = [None; 256];
    let mut i = 0;
    while i < HID_KEY_TABLE.len() {
        let hid = HID_KEY_TABLE[i].hid_usage as usize;
        if hid < 256 {
            table[hid] = Some(i);
        }
        i += 1;
    }
    table
};

const MACOS_TO_HID: [u16; 128] = {
    let mut table = [0u16; 128];
    let mut i = 0;
    while i < HID_KEY_TABLE.len() {
        if let Some(cg) = HID_KEY_TABLE[i].macos_keycode {
            let idx = cg as usize;
            if idx < 128 {
                table[idx] = HID_KEY_TABLE[i].hid_usage;
            }
        }
        i += 1;
    }
    table
};

const WIN_VK_TO_HID: [u16; 256] = {
    let mut table = [0u16; 256];
    let mut i = 0;
    while i < HID_KEY_TABLE.len() {
        let vk = HID_KEY_TABLE[i].windows.vk as usize;
        // Preserve first entry for shared VK (Return 0x28 before KeypadEnter 0x58 for VK_RETURN 0x0D).
        if vk < 256 && table[vk] == 0 {
            table[vk] = HID_KEY_TABLE[i].hid_usage;
        }
        i += 1;
    }
    table
};

const WIN_SCAN_STD_TO_HID: [u16; 128] = {
    let mut table = [0u16; 128];
    let mut i = 0;
    while i < HID_KEY_TABLE.len() {
        let w = HID_KEY_TABLE[i].windows;
        if !w.extended && (w.scancode as usize) < 128 {
            table[w.scancode as usize] = HID_KEY_TABLE[i].hid_usage;
        }
        i += 1;
    }
    table
};

const WIN_SCAN_EXT_TO_HID: [u16; 128] = {
    let mut table = [0u16; 128];
    let mut i = 0;
    while i < HID_KEY_TABLE.len() {
        let w = HID_KEY_TABLE[i].windows;
        if w.extended && (w.scancode as usize) < 128 {
            table[w.scancode as usize] = HID_KEY_TABLE[i].hid_usage;
        }
        i += 1;
    }
    table
};

const LINUX_EVDEV_TO_HID: [u16; 256] = {
    let mut table = [0u16; 256];
    let mut i = 0;
    while i < HID_KEY_TABLE.len() {
        let ev = HID_KEY_TABLE[i].linux_evdev as usize;
        if ev < 256 {
            table[ev] = HID_KEY_TABLE[i].hid_usage;
        }
        i += 1;
    }
    table
};

const OHOS_TO_HID: [u16; 256] = {
    let mut table = [0u16; 256];
    let mut i = 0;
    while i < HID_KEY_TABLE.len() {
        let rel = HID_KEY_TABLE[i].ohos_keycode - OHOS_KEYCODE_BASE;
        if rel >= 0 && (rel as usize) < 256 {
            table[rel as usize] = HID_KEY_TABLE[i].hid_usage;
        }
        i += 1;
    }
    table
};

// ---------------------------------------------------------------------------
// Public O(1) Bidirectional Lookup API
// ---------------------------------------------------------------------------

/// Looks up the full 4-OS mapping entry for a USB HID Page `0x07` usage code in `O(1)`.
#[inline]
pub const fn mapping_from_hid(usage: HidUsage) -> Option<&'static HidKeyMapping> {
    let idx = usage.0 as usize;
    if idx >= 256 {
        return None;
    }
    match HID_INDEX_TABLE[idx] {
        Some(row) => Some(&HID_KEY_TABLE[row]),
        None => None,
    }
}

/// Maps a macOS `CGKeyCode` to USB HID Page `0x07` usage in `O(1)`.
#[inline]
pub const fn hid_from_macos_keycode(cg_keycode: u16) -> Option<HidUsage> {
    let idx = cg_keycode as usize;
    if idx >= MACOS_TO_HID.len() {
        return None;
    }
    let hid = MACOS_TO_HID[idx];
    if hid == 0 {
        None
    } else {
        Some(HidUsage(hid))
    }
}

/// Maps a USB HID Page `0x07` usage to macOS `CGKeyCode` in `O(1)`.
/// Includes standard macOS one-way aliases (`NonUsHash 0x32 -> Backslash`,
/// `PrintScreen/ScrollLock/Pause 0x46..=0x48 -> F13/F14/F15`).
#[inline]
pub const fn macos_keycode_from_hid(usage: HidUsage) -> Option<u16> {
    if let Some(entry) = mapping_from_hid(usage) {
        if let Some(cg) = entry.macos_keycode {
            return Some(cg);
        }
    }
    match usage.0 {
        0x32 => Some(0x2A), // Non-US # -> Backslash
        0x46 => Some(0x69), // PrintScreen -> F13
        0x47 => Some(0x6B), // ScrollLock -> F14
        0x48 => Some(0x71), // Pause -> F15
        _ => None,
    }
}

/// Maps a Win32 Virtual Key (`VK_*`) to USB HID Page `0x07` usage in `O(1)`.
#[inline]
pub const fn hid_from_windows_vk(vk: u16) -> Option<HidUsage> {
    let idx = vk as usize;
    if idx >= WIN_VK_TO_HID.len() {
        return None;
    }
    let hid = WIN_VK_TO_HID[idx];
    if hid == 0 {
        None
    } else {
        Some(HidUsage(hid))
    }
}

/// Maps a Windows Set-1 hardware scancode + extended flag to USB HID Page `0x07` usage in `O(1)`.
#[inline]
pub const fn hid_from_windows_scancode(scancode: u16, extended: bool) -> Option<HidUsage> {
    // Some Windows drivers report RightShift (0x36) with LLKHF_EXTENDED set.
    if scancode == 0x36 {
        return Some(HidUsage(0x00E5));
    }
    let idx = scancode as usize;
    if idx >= 128 {
        return None;
    }
    let hid = if extended {
        WIN_SCAN_EXT_TO_HID[idx]
    } else {
        WIN_SCAN_STD_TO_HID[idx]
    };
    if hid == 0 {
        None
    } else {
        Some(HidUsage(hid))
    }
}

/// Maps a USB HID Page `0x07` usage to Windows Set-1 scancode + extended flag + VK in `O(1)`.
#[inline]
pub const fn windows_key_from_hid(usage: HidUsage) -> Option<WindowsKeySpec> {
    match mapping_from_hid(usage) {
        Some(entry) => Some(entry.windows),
        None => None,
    }
}

/// Maps a Linux `evdev` (`KEY_*`) keycode to USB HID Page `0x07` usage in `O(1)`.
#[inline]
pub const fn hid_from_linux_evdev(evdev_code: u16) -> Option<HidUsage> {
    let idx = evdev_code as usize;
    if idx >= LINUX_EVDEV_TO_HID.len() {
        return None;
    }
    let hid = LINUX_EVDEV_TO_HID[idx];
    if hid == 0 {
        None
    } else {
        Some(HidUsage(hid))
    }
}

/// Maps a USB HID Page `0x07` usage to Linux `evdev` (`KEY_*`) keycode in `O(1)`.
#[inline]
pub const fn linux_evdev_from_hid(usage: HidUsage) -> Option<u16> {
    match mapping_from_hid(usage) {
        Some(entry) => Some(entry.linux_evdev),
        None => None,
    }
}

/// Maps an OpenHarmony `OH_Input` keycode to USB HID Page `0x07` usage in `O(1)`.
#[inline]
pub const fn hid_from_ohos_keycode(ohos_code: i32) -> Option<HidUsage> {
    let rel = ohos_code - OHOS_KEYCODE_BASE;
    if rel < 0 || (rel as usize) >= OHOS_TO_HID.len() {
        return None;
    }
    let hid = OHOS_TO_HID[rel as usize];
    if hid == 0 {
        None
    } else {
        Some(HidUsage(hid))
    }
}

/// Maps a USB HID Page `0x07` usage to OpenHarmony `OH_Input` keycode in `O(1)`.
#[inline]
pub const fn ohos_keycode_from_hid(usage: HidUsage) -> Option<i32> {
    match mapping_from_hid(usage) {
        Some(entry) => Some(entry.ohos_keycode),
        None => None,
    }
}
