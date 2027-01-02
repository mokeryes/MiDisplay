//! Complete 16-domain `clap` CLI definition (§5.1, §5.2).
//!
//! Security invariants:
//! - `display ble pair` NEVER defines `--token` or a positional secret argument (§4.3).
//! - `agent request-elevation` and `agent request-resume` NEVER accept or synthesize
//!   user confirmation from `--yes` (§4.2).

use clap::{Arg, ArgAction, Command};
use std::path::PathBuf;

pub fn build_cli() -> Command {
    Command::new("midisplay")
        .version(env!("CARGO_PKG_VERSION"))
        .about("MiDisplay headless engine & 16-domain control CLI")
        .subcommand_required(true)
        .arg_required_else_help(true)
        // Global options (§5.1)
        .arg(
            Arg::new("json")
                .long("json")
                .global(true)
                .action(ArgAction::SetTrue)
                .help("Emit machine-readable JSON envelope"),
        )
        .arg(
            Arg::new("format")
                .long("format")
                .global(true)
                .value_name("FMT")
                .help("Output format: table|json|jsonl|plain"),
        )
        .arg(
            Arg::new("config-dir")
                .long("config-dir")
                .global(true)
                .value_parser(clap::value_parser!(PathBuf))
                .value_name("DIR")
                .help("Override config & isolation directory (equivalent to MIDISPLAY_CONFIG_DIR)"),
        )
        .arg(
            Arg::new("endpoint")
                .long("endpoint")
                .global(true)
                .value_name("PATH")
                .help("Explicit Unix domain socket path or Windows Named Pipe"),
        )
        .arg(
            Arg::new("timeout")
                .long("timeout")
                .global(true)
                .value_parser(clap::value_parser!(u64))
                .default_value("10000")
                .value_name("MS")
                .help("Per-RPC timeout in milliseconds"),
        )
        .arg(
            Arg::new("no-autostart")
                .long("no-autostart")
                .global(true)
                .action(ArgAction::SetTrue)
                .help("Do not auto-start engine when stopped (exit 3 ENGINE_NOT_RUNNING)"),
        )
        .arg(
            Arg::new("launch-ui")
                .long("launch-ui")
                .global(true)
                .action(ArgAction::SetTrue)
                .help("Launch MiDisplayUI on demand for GUI-dependent commands"),
        )
        .arg(
            Arg::new("yes")
                .short('y')
                .long("yes")
                .global(true)
                .action(ArgAction::SetTrue)
                .help("Confirm destructive non-privilege operations (never elevates AgentGate)"),
        )
        .arg(
            Arg::new("dry-run")
                .long("dry-run")
                .global(true)
                .action(ArgAction::SetTrue)
                .help("Validate parameters and targets without mutating state"),
        )
        .arg(
            Arg::new("actor")
                .long("actor")
                .global(true)
                .value_name("ROLE")
                .help("Declare caller actor role: human|agent"),
        )
        .arg(
            Arg::new("quiet")
                .short('q')
                .long("quiet")
                .global(true)
                .action(ArgAction::SetTrue)
                .help("Suppress non-essential human output"),
        )
        .arg(
            Arg::new("verbose")
                .short('v')
                .long("verbose")
                .global(true)
                .action(ArgAction::SetTrue)
                .help("Emit IPC diagnostic logs to stderr"),
        )
        // All 16 domains (§5.2)
        .subcommand(cmd_daemon())
        .subcommand(cmd_ui())
        .subcommand(cmd_config())
        .subcommand(cmd_display())
        .subcommand(cmd_layout())
        .subcommand(cmd_topology())
        .subcommand(cmd_peer())
        .subcommand(cmd_kvm())
        .subcommand(cmd_clipboard())
        .subcommand(cmd_transfer())
        .subcommand(cmd_audio())
        .subcommand(cmd_hotkey())
        .subcommand(cmd_diag())
        .subcommand(cmd_update())
        .subcommand(cmd_agent())
        .subcommand(cmd_watch())
}

// 1. daemon
fn cmd_daemon() -> Command {
    Command::new("daemon")
        .about("Manage the MiDisplay background engine")
        .subcommand_required(true)
        .subcommand(Command::new("status").about("Show engine runtime status"))
        .subcommand(
            Command::new("start")
                .about("Start the background engine safely")
                .arg(
                    Arg::new("headless")
                        .long("headless")
                        .action(ArgAction::SetTrue)
                        .help("Start pure headless engine (--daemon)"),
                )
                .arg(
                    Arg::new("with-tray")
                        .long("with-tray")
                        .action(ArgAction::SetTrue)
                        .conflicts_with("headless")
                        .help("Start engine with desktop tray"),
                )
                .arg(
                    Arg::new("no-lan-bind")
                        .long("no-lan-bind")
                        .action(ArgAction::SetTrue)
                        .help("Skip binding LAN discovery/peer sockets (for isolated tests)"),
                ),
        )
        .subcommand(
            Command::new("stop")
                .about("Gracefully stop the running engine")
                .arg(
                    Arg::new("no-restore")
                        .long("no-restore")
                        .action(ArgAction::SetTrue)
                        .help("Do not restore soft-disabled displays on exit"),
                ),
        )
        .subcommand(
            Command::new("restart")
                .about("Restart the background engine")
                .arg(
                    Arg::new("headless")
                        .long("headless")
                        .action(ArgAction::SetTrue),
                )
                .arg(
                    Arg::new("with-tray")
                        .long("with-tray")
                        .action(ArgAction::SetTrue)
                        .conflicts_with("headless"),
                )
                .arg(
                    Arg::new("no-lan-bind")
                        .long("no-lan-bind")
                        .action(ArgAction::SetTrue),
                ),
        )
        .subcommand(
            Command::new("permissions")
                .about("Inspect OS permissions (macOS TCC / Windows InputService)")
                .arg(
                    Arg::new("refresh")
                        .long("refresh")
                        .action(ArgAction::SetTrue),
                ),
        )
        .subcommand(
            Command::new("open-settings")
                .about("Open OS permission settings pane")
                .arg(
                    Arg::new("kind")
                        .required(true)
                        .value_name("accessibility|bluetooth|network|login_approval|input_service"),
                ),
        )
        .subcommand(
            Command::new("install-cli")
                .about("Install `midisplay` CLI symlink into PATH (§1.2.1)")
                .arg(
                    Arg::new("target-dir")
                        .long("target-dir")
                        .value_parser(clap::value_parser!(PathBuf))
                        .value_name("DIR")
                        .conflicts_with("target")
                        .help("Install `midisplay` symlink inside an explicit target directory"),
                )
                .arg(
                    Arg::new("target")
                        .long("target")
                        .value_parser(clap::value_parser!(PathBuf))
                        .value_name("PATH")
                        .conflicts_with("target-dir")
                        .help("Install CLI symlink at an explicit full file path"),
                ),
        )
}

// 2. ui
fn cmd_ui() -> Command {
    Command::new("ui")
        .about("Control the optional MiDisplayUI graphical client")
        .subcommand_required(true)
        .subcommand(Command::new("status").about("Show connected GUI clients and active windows"))
        .subcommand(
            Command::new("open")
                .about("Open a MiDisplayUI surface (pass --launch-ui if GUI is stopped)")
                .arg(
                    Arg::new("surface")
                        .value_name("panel|center|synergy|audio|preferences")
                        .help("Target UI surface"),
                ),
        )
        .subcommand(
            Command::new("close")
                .about("Close a MiDisplayUI surface or all windows")
                .arg(
                    Arg::new("surface")
                        .value_name("panel|center|synergy|audio|preferences")
                        .help("Target UI surface"),
                ),
        )
        .subcommand(
            Command::new("toggle")
                .about("Toggle a MiDisplayUI surface")
                .arg(
                    Arg::new("surface")
                        .value_name("panel|center|synergy|audio|preferences")
                        .help("Target UI surface"),
                ),
        )
        .subcommand(Command::new("quit").about("Quit MiDisplayUI while keeping the engine running"))
        .subcommand(
            Command::new("preview-hud")
                .about("Preview the on-screen brightness/volume HUD in MiDisplayUI"),
        )
        .subcommand(
            Command::new("test-notice")
                .about("Display a test notice banner in MiDisplayUI")
                .arg(Arg::new("title").long("title").value_name("TEXT"))
                .arg(Arg::new("detail").long("detail").value_name("TEXT")),
        )
}

// 3. config
fn cmd_config() -> Command {
    Command::new("config")
        .about("Inspect, edit, validate, and migrate Schema v1 configuration")
        .subcommand_required(true)
        .subcommand(Command::new("path").about("Show resolved 3-tier storage & IPC paths"))
        .subcommand(
            Command::new("get")
                .about("Get full configuration or a specific dotted key")
                .arg(Arg::new("key").value_name("KEY")),
        )
        .subcommand(
            Command::new("set")
                .about("Set one or more config keys (<key> <val> or <key>=<val>)")
                .arg(
                    Arg::new("entries")
                        .required(true)
                        .num_args(1..)
                        .allow_hyphen_values(true),
                ),
        )
        .subcommand(
            Command::new("unset")
                .about("Reset keys to default or delete dynamic map entries")
                .arg(Arg::new("keys").required(true).num_args(1..)),
        )
        .subcommand(
            Command::new("validate")
                .about("Validate config.toml (or a specified file)")
                .arg(Arg::new("file").value_parser(clap::value_parser!(PathBuf))),
        )
        .subcommand(Command::new("reload").about("Force engine to reload config.toml from disk"))
        .subcommand(
            Command::new("export")
                .about("Export redacted config.toml as TOML or JSON")
                .arg(
                    Arg::new("export-format")
                        .long("export-format")
                        .short('t')
                        .value_name("toml|json"),
                ),
        )
        .subcommand(
            Command::new("import")
                .about("Import TOML or JSON configuration file")
                .arg(
                    Arg::new("file")
                        .required(true)
                        .value_parser(clap::value_parser!(PathBuf)),
                )
                .arg(
                    Arg::new("replace")
                        .long("replace")
                        .action(ArgAction::SetTrue)
                        .help("Replace entire config instead of merging (requires --yes)"),
                )
                .arg(
                    Arg::new("import-format")
                        .long("import-format")
                        .value_name("toml|json"),
                ),
        )
        .subcommand(
            Command::new("migrate")
                .about("Check or execute idempotent §2.5 legacy config migration")
                .arg(
                    Arg::new("check")
                        .long("check")
                        .action(ArgAction::SetTrue)
                        .help("Dry-check migration without writing files"),
                )
                .arg(
                    Arg::new("from-legacy")
                        .long("from-legacy")
                        .num_args(0..=1)
                        .value_parser(clap::value_parser!(PathBuf))
                        .value_name("JSON_FILE")
                        .help("Migrate from live legacy store (bare --from-legacy) or exported legacy JSON file"),
                )
                .arg(
                    Arg::new("source")
                        .long("source")
                        .value_name("macos_defaults|windows_registry"),
                )
                .arg(
                    Arg::new("force")
                        .long("force")
                        .action(ArgAction::SetTrue)
                        .help("Re-run migration even if state.json.migration exists"),
                ),
        )
}

// 4. display (incl. ddc / adb / ble / forget / handoff-cancel)
fn cmd_display() -> Command {
    Command::new("display")
        .about("Inspect and control physical, smart, DDC, ADB, and BLE displays")
        .subcommand_required(true)
        .subcommand(Command::new("list").about("List all displays"))
        .subcommand(
            Command::new("get")
                .about("Inspect a single display by ID, alias, prefix, or @selector")
                .arg(Arg::new("target").required(true)),
        )
        .subcommand(Command::new("refresh").about("Refresh display hardware state"))
        .subcommand(
            Command::new("select")
                .about("Select active display")
                .arg(Arg::new("target").required(true)),
        )
        .subcommand(
            Command::new("brightness")
                .about("Set display brightness (0..100 or relative +N/-N)")
                .arg(Arg::new("target").required(true))
                .arg(
                    Arg::new("value")
                        .required(true)
                        .allow_hyphen_values(true),
                ),
        )
        .subcommand(
            Command::new("power")
                .about("Turn display power on or off")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("state").required(true).value_name("on|off")),
        )
        .subcommand(Command::new("wake-all").about("Wake all soft-disabled displays"))
        .subcommand(
            Command::new("input")
                .about("Switch display input source (dp|hdmi1|hdmi2|usbc|vcp_code)")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("input").required(true))
                .arg(
                    Arg::new("sync")
                        .long("sync")
                        .action(ArgAction::SetTrue)
                        .help("Synchronize input switch across linked displays"),
                ),
        )
        .subcommand(
            Command::new("picture")
                .about("Set smart display picture mode (standard|game|movie)")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("mode").required(true)),
        )
        .subcommand(
            Command::new("dimming")
                .about("Set local dimming level (off|low|medium|high)")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("level").required(true)),
        )
        .subcommand(
            Command::new("contrast")
                .about("Set display contrast (0..100)")
                .arg(Arg::new("target").required(true))
                .arg(
                    Arg::new("value")
                        .required(true)
                        .value_parser(clap::value_parser!(u32)),
                ),
        )
        .subcommand(
            Command::new("rotation")
                .about("Set display rotation (0|90|180|270)")
                .arg(Arg::new("target").required(true))
                .arg(
                    Arg::new("degrees")
                        .required(true)
                        .value_parser(clap::value_parser!(u16)),
                ),
        )
        .subcommand(
            Command::new("mode")
                .about("Set display resolution/mode (mode_id or WxH[@hidpi])")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("spec").required(true)),
        )
        .subcommand(
            Command::new("hz")
                .about("Set display refresh rate in Hz")
                .arg(Arg::new("target").required(true))
                .arg(
                    Arg::new("rate")
                        .required(true)
                        .value_parser(clap::value_parser!(f64)),
                ),
        )
        .subcommand(
            Command::new("identify")
                .about("Show physical display identification overlay")
                .arg(Arg::new("target")),
        )
        .subcommand(
            Command::new("rename")
                .about("Assign a local display alias (1..16 chars)")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("name").required(true)),
        )
        .subcommand(
            Command::new("port-host")
                .about("Map a display port to mac|win|auto")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("port").required(true))
                .arg(Arg::new("host").required(true)),
        )
        .subcommand(
            Command::new("swap")
                .about("Swap bindings between two displays")
                .arg(Arg::new("target_a").required(true))
                .arg(Arg::new("target_b").required(true)),
        )
        .subcommand(
            Command::new("rebuild")
                .about("Rebuild display topology")
                .arg(Arg::new("target"))
                .arg(
                    Arg::new("proxy")
                        .long("proxy")
                        .action(ArgAction::SetTrue)
                        .help("Proxy rebuild via connected peer"),
                ),
        )
        .subcommand(
            Command::new("handoff-cancel")
                .about("Cancel and revert an in-progress hardware handoff/rebuild")
                .arg(Arg::new("cancel_id").value_name("CANCEL_ID")),
        )
        .subcommand(
            Command::new("forget")
                .about("Forget a paired smart display profile and its BLE token (requires --yes)")
                .arg(Arg::new("target").required(true)),
        )
        .subcommand(cmd_display_ddc())
        .subcommand(cmd_display_adb())
        .subcommand(cmd_display_ble())
}

fn cmd_display_ddc() -> Command {
    Command::new("ddc")
        .about("DDC/CI probing, dimming backend, diagonal override, and custom input ports")
        .subcommand_required(true)
        .subcommand(
            Command::new("probe")
                .about("Re-probe DDC/CI capabilities for a display")
                .arg(Arg::new("target").required(true)),
        )
        .subcommand(
            Command::new("backend")
                .about("Set display dimming backend (auto|gamma|alpha)")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("backend").required(true).value_name("auto|gamma|alpha")),
        )
        .subcommand(
            Command::new("inches")
                .about("Set manual diagonal inches (5.0..200.0) or 'auto' to clear")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("inches").required(true).value_name("AUTO|INCHES")),
        )
        .subcommand(
            Command::new("port-add")
                .about("Add a custom DDC input port")
                .arg(Arg::new("target").required(true))
                .arg(
                    Arg::new("opcode")
                        .long("opcode")
                        .value_parser(clap::value_parser!(u8))
                        .default_value("96")
                        .help("VCP opcode (default 96 / 0x60)"),
                )
                .arg(
                    Arg::new("code")
                        .long("code")
                        .required(true)
                        .value_parser(clap::value_parser!(u16))
                        .help("VCP input value code"),
                )
                .arg(
                    Arg::new("label")
                        .long("label")
                        .required(true)
                        .help("Port display label"),
                ),
        )
        .subcommand(
            Command::new("port-edit")
                .about("Edit an existing custom DDC input port")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("port").required(true).value_name("PORT_ID_OR_CODE"))
                .arg(
                    Arg::new("opcode")
                        .long("opcode")
                        .value_parser(clap::value_parser!(u8)),
                )
                .arg(
                    Arg::new("code")
                        .long("code")
                        .value_parser(clap::value_parser!(u16)),
                )
                .arg(Arg::new("label").long("label")),
        )
        .subcommand(
            Command::new("port-remove")
                .about("Remove a custom DDC input port")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("port").required(true).value_name("PORT_ID_OR_CODE")),
        )
        .subcommand(
            Command::new("port-reset")
                .about("Reset DDC input ports to defaults")
                .arg(Arg::new("target").required(true)),
        )
        .subcommand(
            Command::new("learn")
                .about("Trial-switch a candidate VCP input code")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("candidate").required(true).value_name("CANDIDATE_OR_CODE"))
                .arg(
                    Arg::new("opcode")
                        .long("opcode")
                        .value_parser(clap::value_parser!(u8)),
                ),
        )
        .subcommand(
            Command::new("save-port")
                .about("Save a learned DDC port candidate")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("candidate").required(true).value_name("CANDIDATE_OR_CODE"))
                .arg(
                    Arg::new("opcode")
                        .long("opcode")
                        .value_parser(clap::value_parser!(u8)),
                )
                .arg(Arg::new("label").long("label")),
        )
        .subcommand(
            Command::new("pull")
                .about("Pull a DDC display back to this host via connected peer")
                .arg(Arg::new("target").required(true)),
        )
}

fn cmd_display_adb() -> Command {
    Command::new("adb")
        .about("Smart display wireless ADB discovery, binding, and control")
        .subcommand_required(true)
        .subcommand(
            Command::new("scan")
                .about("Scan LAN for wireless ADB smart monitors")
                .arg(Arg::new("target")),
        )
        .subcommand(
            Command::new("address")
                .about("Set smart display wireless ADB address (IP[:port])")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("address").required(true)),
        )
        .subcommand(
            Command::new("test")
                .about("Test wireless ADB connectivity")
                .arg(Arg::new("target").required(true)),
        )
        .subcommand(
            Command::new("bind")
                .about("Bind a discovered wireless ADB address to a display")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("address").required(true)),
        )
        .subcommand(
            Command::new("move")
                .about("Move wireless ADB binding from one display to another")
                .arg(Arg::new("from_target").required(true))
                .arg(Arg::new("to_target").required(true)),
        )
        .subcommand(
            Command::new("unbind")
                .about("Unbind wireless ADB from a display (requires --yes)")
                .arg(Arg::new("target").required(true)),
        )
        .subcommand(
            Command::new("enable")
                .about("Enable wireless ADB control channel for a display")
                .arg(Arg::new("target").required(true)),
        )
        .subcommand(
            Command::new("disable")
                .about("Disable wireless ADB control channel for a display")
                .arg(Arg::new("target").required(true)),
        )
        .subcommand(
            Command::new("restart")
                .about("Restart ADB daemon / helper on smart display")
                .arg(Arg::new("target").required(true)),
        )
}

fn cmd_display_ble() -> Command {
    Command::new("ble")
        .about("Smart display BLE discovery, pairing (secret-hygiene enforced), and deployment")
        .subcommand_required(true)
        .subcommand(
            Command::new("discover")
                .about("Start scanning for nearby BLE smart displays")
                .arg(Arg::new("target")),
        )
        .subcommand(
            Command::new("stop-discover")
                .about("Stop active BLE discovery scan")
                .arg(Arg::new("target")),
        )
        .subcommand(
            Command::new("pair")
                .about(
                    "Pair a BLE smart display using --token-stdin, --token-file, or MIDISPLAY_BLE_TOKEN (bare --token is forbidden)",
                )
                .arg(Arg::new("target").required(true))
                .arg(
                    Arg::new("device-id")
                        .long("device-id")
                        .required(true)
                        .value_name("8HEX")
                        .help("8-hex-char smart display BLE device ID"),
                )
                .arg(
                    Arg::new("token-stdin")
                        .long("token-stdin")
                        .action(ArgAction::SetTrue)
                        .conflicts_with("token-file")
                        .help("Read BLE auth token from piped stdin"),
                )
                .arg(
                    Arg::new("token-file")
                        .long("token-file")
                        .value_parser(clap::value_parser!(PathBuf))
                        .value_name("PATH")
                        .conflicts_with("token-stdin")
                        .help("Read BLE auth token from a protected file"),
                ),
        )
        .subcommand(
            Command::new("deploy")
                .about("Deploy MiDisplayBLE helper APK via wireless ADB")
                .arg(Arg::new("target").required(true)),
        )
        .subcommand(
            Command::new("repair")
                .about("Repair/re-provision BLE pairing via ADB")
                .arg(Arg::new("target").required(true)),
        )
        .subcommand(
            Command::new("enable")
                .about("Enable BLE control channel for a smart display")
                .arg(Arg::new("target").required(true)),
        )
        .subcommand(
            Command::new("disable")
                .about("Disable BLE control channel for a smart display")
                .arg(Arg::new("target").required(true)),
        )
}

// 5. layout
fn cmd_layout() -> Command {
    Command::new("layout")
        .about("Inspect and edit unified millimetre workspace layout and optical calibration")
        .subcommand_required(true)
        .subcommand(Command::new("get").about("Get unified layout tiles, seam-warp, and calibration state"))
        .subcommand(
            Command::new("move")
                .about("Move a display tile by relative millimetre offsets")
                .arg(Arg::new("target").required(true))
                .arg(
                    Arg::new("dx")
                        .required(true)
                        .allow_hyphen_values(true)
                        .value_parser(clap::value_parser!(i32)),
                )
                .arg(
                    Arg::new("dy")
                        .required(true)
                        .allow_hyphen_values(true)
                        .value_parser(clap::value_parser!(i32)),
                ),
        )
        .subcommand(
            Command::new("commit")
                .about("Commit absolute millimetre tile positions (--pos <target>=<x>,<y>)")
                .arg(
                    Arg::new("pos")
                        .long("pos")
                        .required(true)
                        .action(ArgAction::Append)
                        .allow_hyphen_values(true)
                        .value_name("TARGET=X,Y"),
                )
                .arg(
                    Arg::new("extra_pos")
                        .num_args(0..)
                        .value_name("TARGET=X,Y"),
                ),
        )
        .subcommand(Command::new("undo").about("Undo the last committed layout change"))
        .subcommand(
            Command::new("seam-warp")
                .about("Enable or disable heterogeneous-PPI local seam warp")
                .arg(Arg::new("state").required(true).value_name("on|off")),
        )
        .subcommand(
            Command::new("calibrate")
                .about("Control dual-host optical screen calibration")
                .subcommand_required(true)
                .subcommand(Command::new("start").about("Start optical calibration"))
                .subcommand(Command::new("finish").about("Finish and apply optical calibration"))
                .subcommand(Command::new("cancel").about("Cancel active optical calibration")),
        )
}

// 6. topology
fn cmd_topology() -> Command {
    Command::new("topology")
        .about("Inspect and edit multi-host physical monitor topology & port wiring")
        .subcommand_required(true)
        .subcommand(Command::new("get").about("Get physical monitor topology graph"))
        .subcommand(
            Command::new("merge")
                .about("Merge two physical endpoints into one shared monitor")
                .arg(Arg::new("id1").required(true))
                .arg(Arg::new("id2").required(true)),
        )
        .subcommand(
            Command::new("separate")
                .about("Dismiss a suspect merge group as separate physical monitors")
                .arg(Arg::new("suspect_id").required(true)),
        )
        .subcommand(
            Command::new("split")
                .about("Split a merged physical monitor back into separate endpoints")
                .arg(Arg::new("monitor_id").required(true)),
        )
        .subcommand(
            Command::new("wire")
                .about("Wire a topology monitor port to mac|win|none")
                .arg(Arg::new("monitor_id").required(true))
                .arg(Arg::new("port_id").required(true))
                .arg(Arg::new("host").required(true).value_name("mac|win|none")),
        )
        .subcommand(
            Command::new("activate")
                .about("Activate a topology port (hardware switch or mark-only)")
                .arg(Arg::new("monitor_id").required(true))
                .arg(Arg::new("port_id").required(true))
                .arg(
                    Arg::new("hardware")
                        .long("hardware")
                        .action(ArgAction::SetTrue)
                        .conflicts_with("mark-only")
                        .help("Perform hardware input switch"),
                )
                .arg(
                    Arg::new("mark-only")
                        .long("mark-only")
                        .action(ArgAction::SetTrue)
                        .conflicts_with("hardware")
                        .help("Mark port active without hardware input switch"),
                ),
        )
        .subcommand(
            Command::new("brightness")
                .about("Set brightness (0..100) on a topology monitor")
                .arg(Arg::new("monitor_id").required(true))
                .arg(
                    Arg::new("value")
                        .required(true)
                        .value_parser(clap::value_parser!(u32)),
                ),
        )
        .subcommand(
            Command::new("port-add")
                .about("Add a port node to a topology monitor")
                .arg(Arg::new("monitor_id").required(true))
                .arg(
                    Arg::new("kind")
                        .long("kind")
                        .value_name("hdmi|dp|usbc|other")
                        .default_value("hdmi"),
                )
                .arg(Arg::new("label").long("label")),
        )
        .subcommand(
            Command::new("port-label")
                .about("Relabel a topology monitor port")
                .arg(Arg::new("monitor_id").required(true))
                .arg(Arg::new("port_id").required(true))
                .arg(Arg::new("label").required(true)),
        )
        .subcommand(
            Command::new("port-remove")
                .about("Remove a port node from a topology monitor")
                .arg(Arg::new("monitor_id").required(true))
                .arg(Arg::new("port_id").required(true)),
        )
}

// 7. peer
fn cmd_peer() -> Command {
    Command::new("peer")
        .about("Discover, pair, connect, and relay displays with peer hosts")
        .subcommand_required(true)
        .subcommand(Command::new("status").about("Show local/connected/trusted/nearby peers"))
        .subcommand(Command::new("scan").about("Trigger LAN peer discovery scan"))
        .subcommand(
            Command::new("connect")
                .about("Connect to a peer by host ID or IP[:port]")
                .arg(Arg::new("target").required(true)),
        )
        .subcommand(
            Command::new("approve")
                .about("Approve an incoming peer pairing request")
                .arg(Arg::new("host_id").required(true)),
        )
        .subcommand(
            Command::new("reject")
                .about("Reject an incoming peer pairing request")
                .arg(Arg::new("host_id").required(true)),
        )
        .subcommand(
            Command::new("disconnect")
                .about("Disconnect from active peer")
                .arg(Arg::new("host_id")),
        )
        .subcommand(
            Command::new("reconnect")
                .about("Reconnect to peer")
                .arg(Arg::new("host_id")),
        )
        .subcommand(
            Command::new("resume")
                .about("Resume connection to a trusted peer slot")
                .arg(Arg::new("slot").required(true)),
        )
        .subcommand(
            Command::new("forget")
                .about("Forget a trusted peer and revoke its paired key (requires --yes)")
                .arg(Arg::new("host_id").required(true)),
        )
        .subcommand(
            Command::new("pull")
                .about("Pull a shared display from peer to local host via DDC relay")
                .arg(Arg::new("display").required(true)),
        )
        .subcommand(
            Command::new("push")
                .about("Push a shared display from local host to peer via DDC relay")
                .arg(Arg::new("display").required(true))
                .arg(Arg::new("input").long("input")),
        )
}

// 8. kvm
fn cmd_kvm() -> Command {
    Command::new("kvm")
        .about("Control software KVM crossing, cursor lock, focus, and speed")
        .subcommand_required(true)
        .subcommand(Command::new("status").about("Show software KVM status"))
        .subcommand(
            Command::new("crossing")
                .about("Enable or disable cross-screen pointer/keyboard sharing")
                .arg(Arg::new("state").required(true).value_name("on|off")),
        )
        .subcommand(
            Command::new("lock")
                .about("Lock or unlock pointer on the current host")
                .arg(Arg::new("state").required(true).value_name("on|off")),
        )
        .subcommand(Command::new("reclaim").about("Immediately reclaim pointer focus to this host"))
        .subcommand(
            Command::new("focus-follow")
                .about("Toggle automatic focus follow on input source switch")
                .arg(Arg::new("state").required(true).value_name("on|off")),
        )
        .subcommand(
            Command::new("mouse-speed")
                .about("Set cross-host mouse speed multiplier percent (25..200)")
                .arg(Arg::new("peer").required(true))
                .arg(
                    Arg::new("percent")
                        .required(true)
                        .value_parser(clap::value_parser!(u32)),
                ),
        )
        .subcommand(
            Command::new("focus")
                .about("Explicitly switch KVM focus to a host ID")
                .arg(Arg::new("host_id").required(true)),
        )
}

// 9. clipboard
fn cmd_clipboard() -> Command {
    Command::new("clipboard")
        .about("Manage cross-host clipboard sync, armed offers, and engine-owned history")
        .subcommand_required(true)
        .subcommand(Command::new("status").about("Show clipboard sync status and armed offer"))
        .subcommand(
            Command::new("sync")
                .about("Enable or disable clipboard synchronization")
                .arg(Arg::new("state").required(true).value_name("on|off")),
        )
        .subcommand(
            Command::new("paste-dir")
                .about("Get or set default cross-host file paste directory")
                .arg(Arg::new("path").value_parser(clap::value_parser!(PathBuf))),
        )
        .subcommand(
            Command::new("paste")
                .about("Paste the currently armed cross-host file/clipboard offer")
                .arg(
                    Arg::new("dest")
                        .long("dest")
                        .value_parser(clap::value_parser!(PathBuf))
                        .value_name("DIR"),
                ),
        )
        .subcommand(Command::new("discard").about("Discard the currently armed cross-host offer"))
        .subcommand(
            Command::new("history")
                .about("List engine-owned clipboard history entries (up to 10)")
                .arg(
                    Arg::new("limit")
                        .long("limit")
                        .value_parser(clap::value_parser!(u32)),
                ),
        )
        .subcommand(
            Command::new("copy")
                .about("Copy a clipboard history item back to the local clipboard")
                .arg(Arg::new("entry_id").required(true)),
        )
        .subcommand(
            Command::new("clear")
                .about("Clear engine-owned clipboard history (requires --yes)"),
        )
}

// 10. transfer
fn cmd_transfer() -> Command {
    Command::new("transfer")
        .about("Inspect and control active and archived cross-host file transfers")
        .subcommand_required(true)
        .subcommand(
            Command::new("list")
                .about("List active transfers (pass --all to include up to 20 finished items)")
                .arg(
                    Arg::new("all")
                        .long("all")
                        .action(ArgAction::SetTrue)
                        .help("Include completed/archived transfers"),
                ),
        )
        .subcommand(
            Command::new("pause")
                .about("Pause an active file transfer")
                .arg(Arg::new("id").required(true)),
        )
        .subcommand(
            Command::new("resume")
                .about("Resume a paused file transfer")
                .arg(Arg::new("id").required(true)),
        )
        .subcommand(
            Command::new("cancel")
                .about("Cancel an active or paused file transfer")
                .arg(Arg::new("id").required(true)),
        )
        .subcommand(
            Command::new("dismiss")
                .about("Dismiss a finished transfer entry from archive")
                .arg(Arg::new("id").required(true)),
        )
        .subcommand(
            Command::new("reveal")
                .about("Reveal a received transfer in Finder / Explorer")
                .arg(Arg::new("id").required(true)),
        )
}

// 11. audio
fn cmd_audio() -> Command {
    Command::new("audio")
        .about("Control cross-device audio routing, volumes, AEC, and latency calibration")
        .subcommand_required(true)
        .subcommand(Command::new("status").about("Show audio hosts, outputs, mics, routes, and sync telemetry"))
        .subcommand(Command::new("rescan").about("Rescan local and remote audio endpoints"))
        .subcommand(
            Command::new("calibrate")
                .about("Run acoustic latency calibration")
                .arg(Arg::new("audio_endpoint").value_name("ENDPOINT")),
        )
        .subcommand(
            Command::new("route")
                .about("Enable or disable an audio route between source and destination")
                .arg(Arg::new("src").required(true))
                .arg(Arg::new("dst").required(true))
                .arg(Arg::new("state").required(true).value_name("on|off")),
        )
        .subcommand(
            Command::new("volume")
                .about("Set audio volume (0..100) for a host, output, input, or master")
                .arg(Arg::new("target").required(true))
                .arg(
                    Arg::new("value")
                        .required(true)
                        .value_parser(clap::value_parser!(u32)),
                ),
        )
        .subcommand(
            Command::new("mute")
                .about("Mute or unmute an audio endpoint")
                .arg(Arg::new("target").required(true))
                .arg(Arg::new("state").required(true).value_name("on|off")),
        )
        .subcommand(
            Command::new("focus")
                .about("Focus an audio output endpoint")
                .arg(
                    Arg::new("audio_endpoint")
                        .required(true)
                        .value_name("ENDPOINT"),
                ),
        )
        .subcommand(
            Command::new("disconnect")
                .about("Disconnect routes from an audio output endpoint")
                .arg(Arg::new("output").required(true)),
        )
        .subcommand(
            Command::new("aec")
                .about("Enable or disable automatic speaker WebRTC AEC3")
                .arg(Arg::new("state").required(true).value_name("on|off")),
        )
        .subcommand(
            Command::new("keys")
                .about("Enable or disable keyboard volume key capture")
                .arg(Arg::new("state").required(true).value_name("on|off")),
        )
        .subcommand(
            Command::new("routing-mode")
                .about("Set volume key routing mode (follow_active_output|always_cursor_monitor)")
                .arg(
                    Arg::new("mode")
                        .required(true)
                        .value_name("follow_active_output|always_cursor_monitor"),
                ),
        )
        .subcommand(
            Command::new("offset")
                .about("Set custom acoustic latency offset in milliseconds (-5000..5000)")
                .arg(
                    Arg::new("audio_endpoint")
                        .required(true)
                        .value_name("ENDPOINT"),
                )
                .arg(
                    Arg::new("ms")
                        .required(true)
                        .allow_hyphen_values(true)
                        .value_parser(clap::value_parser!(f64)),
                ),
        )
}

// 12. hotkey
fn cmd_hotkey() -> Command {
    Command::new("hotkey")
        .about("Inspect and configure global shortcuts")
        .subcommand_required(true)
        .subcommand(Command::new("list").about("List all global hotkey bindings"))
        .subcommand(
            Command::new("set")
                .about("Bind a hotkey slot to a canonical key combo (e.g. Ctrl+Cmd+K)")
                .arg(Arg::new("slot").required(true))
                .arg(Arg::new("combo").required(true))
                .arg(Arg::new("target").long("target")),
        )
        .subcommand(
            Command::new("clear")
                .about("Clear a hotkey binding")
                .arg(Arg::new("slot").required(true)),
        )
        .subcommand(
            Command::new("reset")
                .about("Reset one hotkey slot (or all slots) to defaults")
                .arg(Arg::new("slot")),
        )
}

// 13. diag
fn cmd_diag() -> Command {
    Command::new("diag")
        .about("Inspect engine diagnostics and export/manage logs")
        .subcommand_required(true)
        .subcommand(
            Command::new("report")
                .about("Generate redacted diagnostic report")
                .arg(
                    Arg::new("display-compat")
                        .long("display-compat")
                        .action(ArgAction::SetTrue)
                        .help("Include redacted display compatibility report"),
                ),
        )
        .subcommand(
            Command::new("export")
                .about("Export redacted diagnostic archive/log bundle")
                .arg(
                    Arg::new("out")
                        .long("out")
                        .value_parser(clap::value_parser!(PathBuf))
                        .value_name("FILE"),
                ),
        )
        .subcommand(
            Command::new("clear-logs")
                .about("Clear engine diagnostic logs (requires --yes)"),
        )
        .subcommand(Command::new("open-logs").about("Open the engine log directory"))
}

// 14. update
fn cmd_update() -> Command {
    Command::new("update")
        .about("Check, inspect, and apply headless/GUI-aware software updates")
        .subcommand_required(true)
        .subcommand(Command::new("check").about("Check for software updates"))
        .subcommand(Command::new("status").about("Show current updater state"))
        .subcommand(
            Command::new("install")
                .about("Download, verify SHA-256 & signature, and install update (requires --yes)")
                .arg(
                    Arg::new("allow-cert-change")
                        .long("allow-cert-change")
                        .action(ArgAction::SetTrue)
                        .help("Explicitly allow a verified signing-identity transition"),
                ),
        )
        .subcommand(Command::new("cancel").about("Cancel an in-progress update download"))
}

// 15. agent
fn cmd_agent() -> Command {
    Command::new("agent")
        .about("Inspect and control zero-trust AI AgentGate & BLAKE3 audit chain (§4.2)")
        .subcommand_required(true)
        .subcommand(Command::new("status").about("Show AgentGate auth level, lease, and audit tail"))
        .subcommand(
            Command::new("off")
                .about("Immediately downgrade AgentGate authorization to Off")
                .arg(Arg::new("reason").long("reason")),
        )
        .subcommand(
            Command::new("pause")
                .about("Pause active AI Agent lease immediately")
                .arg(Arg::new("reason").long("reason")),
        )
        .subcommand(
            Command::new("revoke")
                .about("Revoke active AI Agent lease immediately")
                .arg(Arg::new("reason").long("reason")),
        )
        .subcommand(
            Command::new("request-elevation")
                .about(
                    "Request out-of-band human confirmation to elevate AgentGate (--yes NEVER bypasses physical confirmation)",
                )
                .arg(
                    Arg::new("level")
                        .required(true)
                        .value_name("observe|interactive"),
                )
                .arg(Arg::new("reason").long("reason")),
        )
        .subcommand(
            Command::new("request-resume")
                .about(
                    "Request out-of-band human confirmation to resume a paused AgentGate lease (--yes NEVER bypasses physical confirmation)",
                )
                .arg(Arg::new("reason").long("reason")),
        )
        .subcommand(
            Command::new("audit")
                .about("Export or verify the Keyed-BLAKE3 AgentGate audit log")
                .subcommand_required(true)
                .subcommand(
                    Command::new("export")
                        .about("Export audit JSONL")
                        .arg(
                            Arg::new("out")
                                .long("out")
                                .value_parser(clap::value_parser!(PathBuf))
                                .value_name("FILE"),
                        ),
                )
                .subcommand(
                    Command::new("verify")
                        .about("Verify Keyed-BLAKE3 audit hash chain")
                        .arg(Arg::new("file").value_parser(clap::value_parser!(PathBuf))),
                ),
        )
}

// 16. watch
fn cmd_watch() -> Command {
    Command::new("watch")
        .about("Stream real-time engine events (NDJSON under --json)")
        .arg(
            Arg::new("topics")
                .long("topics")
                .value_name("CSV")
                .help("Comma-separated topic filter (default: all)"),
        )
        .arg(
            Arg::new("snapshot")
                .long("snapshot")
                .action(ArgAction::SetTrue)
                .help("Emit initial state.snapshot before streaming deltas"),
        )
}
