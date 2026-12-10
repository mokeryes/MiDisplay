package com.monitorswitch.ble;

import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.media.AudioManager;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Log;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.charset.StandardCharsets;

/**
 * 显示器本机控制执行器：与 macOS 端 AppState.swift / Device.swift 的设备命令完全一致。
 *
 * 所有方法都只在 BleControlService 的 worker 线程调用，因此这里的字段无需加锁；
 * 任何耗时操作（资产释放、Binder transact、轮询等待）都不会碰主线程。
 */
final class MonitorController {
    private static final String TAG = "MonitorSwitchBLE";
    private static final int MUSIC = AudioManager.STREAM_MUSIC;
    private static final String LAST_SOURCE = "mitv.tvplayer.hdmi.last.source";
    private static final String TV_PLAYER = "com.xiaomi.mitv.tvplayer";
    private static final String CACHE_DIR = "/data/data/mitv.service/cache";
    private static final String MTK_JAR = CACHE_DIR + "/MtkDirectTool.jar";
    private static final String VOL_JAR = CACHE_DIR + "/VolDirectTool.jar";
    private static final String MTK_ASSET = "MtkDirectTool.jar";
    private static final String VOL_ASSET = "VolDirectTool.jar";
    private static final String PIC_MODE_ACTION = "com.xiaomi.mitv.action.PIC_MODE_CHANGED";
    private static final String BACKLIGHT_KEY = "g_disp__disp_back_light";
    private static final String LOCAL_DIMMING_KEY = "g_video__vid_local_dimming";
    private static final String PICTURE_MODE_SETTING = "picture_mode";
    private static final String LOCAL_DIMMING_SETTING = "picture_local_dimming";
    private static final String TV_LOCAL_DIMMING_SETTING = "tv_picture_video_local_dimming";
    private static final String STANDBY_MASK = "persist.appcontrol_w_mask";
    private static final String STANDBY_MASK_VALUE = "-134250497";
    private static final long STANDBY_INTERVAL_MS = 10 * 60_000L;
    private static final int SOURCE_POLLS = 12;
    private static final String DAEMON_HOST = "127.0.0.1";
    private static final int DAEMON_PORT = 27891;
    private static final int DAEMON_CONNECT_TIMEOUT_MS = 120;
    private static final int DAEMON_READ_TIMEOUT_MS = 600;
    private static final int DAEMON_QUIT_READ_TIMEOUT_MS = 200;
    private static final int DAEMON_READY_POLL_MS = 40;
    private static final int DAEMON_READY_WAIT_MS = 350;
    private static final long SETTINGS_BOOKKEEPING_DELAY_MS = 300L;
    private static final long LOCAL_DIMMING_HOLD_MS = 1_000L;

    private final Context context;
    private final AudioManager audio;
    private int backlight = -1; // 最近一次成功写入/校准的背光值，0..100 有效（0 表示键盘长按熄屏态）
    private int localDimming = -1; // 最近一次成功写入的精密控光档位，0..3 有效
    private long localDimmingHoldUntil;
    private boolean mtkDeployed;
    private boolean volDeployed;
    private long standbyAt;
    private HandlerThread settingsThread;
    private Handler settingsHandler;
    private Runnable pendingBacklightBookkeeping;
    private Runnable pendingLocalDimmingBookkeeping;

    MonitorController(Context context) {
        this.context = context;
        audio = context.getSystemService(AudioManager.class);
    }

    // MARK: 内置工具部署

    /** 从 APK assets 释放两个 JAR，并经 TvService 拷进 mitv.service 私有目录；成功一次后不再重复。 */
    boolean predeployJars() {
        boolean mtk = ensureMtkJar();
        boolean vol = ensureVolJar();
        if (mtk && !isDaemonListening()) {
            TvServiceBridge.startMtkDaemon(MTK_JAR, CACHE_DIR, DAEMON_PORT);
        }
        if (!mtk || !vol) Log.w(TAG, "内置工具部署未全部成功：Mtk=" + mtk + " Vol=" + vol);
        return mtk && vol;
    }

    private boolean ensureMtkJar() {
        if (mtkDeployed) return true;
        long expectedLength = assetLength(MTK_ASSET);
        File deployed = new File(MTK_JAR);
        if (expectedLength > 0 && deployed.isFile() && deployed.length() == expectedLength) {
            mtkDeployed = true;
            return true;
        }
        // 目标 jar 不存在、不可读取长度或长度与新包不一致时，先尝试优雅停止旧守护进程再重新部署。
        stopMtkDaemon();
        mtkDeployed = deployJar(MTK_ASSET, MTK_JAR);
        return mtkDeployed;
    }

    private long assetLength(String asset) {
        try (InputStream input = context.getAssets().open(asset)) {
            byte[] buffer = new byte[8 * 1024];
            long total = 0;
            int read;
            while ((read = input.read(buffer)) != -1) {
                total += read;
            }
            return total;
        } catch (IOException | RuntimeException error) {
            Log.w(TAG, "无法读取内置资产长度 " + asset, error);
            return -1;
        }
    }

    private void stopMtkDaemon() {
        try (Socket socket = new Socket()) {
            socket.connect(new InetSocketAddress(DAEMON_HOST, DAEMON_PORT), DAEMON_CONNECT_TIMEOUT_MS);
            socket.setSoTimeout(DAEMON_QUIT_READ_TIMEOUT_MS);
            socket.setTcpNoDelay(true);
            OutputStream out = socket.getOutputStream();
            out.write("QUIT\n".getBytes(StandardCharsets.UTF_8));
            out.flush();
            BufferedReader reader = new BufferedReader(
                    new InputStreamReader(socket.getInputStream(), StandardCharsets.UTF_8));
            reader.readLine();
        } catch (IOException | RuntimeException ignored) {
            // 守护进程未运行或已退出，忽略连接异常
        }
    }

    private boolean isDaemonListening() {
        try (Socket socket = openDaemonSocket()) {
            if (socket == null) return false;
            OutputStream out = socket.getOutputStream();
            out.write("PING\n".getBytes(StandardCharsets.UTF_8));
            out.flush();
            BufferedReader reader = new BufferedReader(
                    new InputStreamReader(socket.getInputStream(), StandardCharsets.UTF_8));
            String line = reader.readLine();
            return line != null && line.startsWith("OK ");
        } catch (IOException | RuntimeException ignored) {
            return false;
        }
    }

    private Socket openDaemonSocket() {
        Socket socket = new Socket();
        try {
            socket.connect(new InetSocketAddress(DAEMON_HOST, DAEMON_PORT), DAEMON_CONNECT_TIMEOUT_MS);
            socket.setSoTimeout(DAEMON_READ_TIMEOUT_MS);
            socket.setTcpNoDelay(true);
            return socket;
        } catch (IOException | RuntimeException ignored) {
            try {
                socket.close();
            } catch (IOException ignoredClose) {
            }
            return null;
        }
    }

    private boolean runDaemonBatch(String... batchLines) {
        if (batchLines == null || batchLines.length == 0) return false;
        Socket socket = openDaemonSocket();
        if (socket == null) {
            if (!ensureMtkJar()) return false;
            if (!TvServiceBridge.startMtkDaemon(MTK_JAR, CACHE_DIR, DAEMON_PORT)) {
                return false;
            }
            long deadline = SystemClock.elapsedRealtime() + DAEMON_READY_WAIT_MS;
            while (socket == null && SystemClock.elapsedRealtime() < deadline) {
                SystemClock.sleep(DAEMON_READY_POLL_MS);
                socket = openDaemonSocket();
            }
            if (socket == null) {
                Log.w(TAG, "MTK 热守护进程启动超时，回退单次直写");
                return false;
            }
        }
        try (Socket active = socket) {
            return executeDaemonBatch(active, batchLines);
        } catch (IOException | RuntimeException error) {
            Log.w(TAG, "MTK 热守护进程批量执行失败，回退单次直写", error);
            return false;
        }
    }

    private boolean executeDaemonBatch(Socket socket, String[] batchLines) throws IOException {
        OutputStream out = socket.getOutputStream();
        StringBuilder payload = new StringBuilder("BATCH\n");
        for (String line : batchLines) {
            payload.append(line).append('\n');
        }
        payload.append("END\n");
        out.write(payload.toString().getBytes(StandardCharsets.UTF_8));
        out.flush();

        BufferedReader reader = new BufferedReader(
                new InputStreamReader(socket.getInputStream(), StandardCharsets.UTF_8));
        boolean hasOk = false;
        boolean hasErr = false;
        boolean sawEnd = false;
        String responseLine;
        while ((responseLine = reader.readLine()) != null) {
            if ("END".equals(responseLine)) {
                sawEnd = true;
                break;
            }
            if (responseLine.contains("OK ")) {
                hasOk = true;
            }
            if (responseLine.contains("ERR")) {
                hasErr = true;
            }
        }
        return sawEnd && hasOk && !hasErr;
    }

    private Handler ensureSettingsHandler() {
        if (settingsHandler == null) {
            settingsThread = new HandlerThread("MonitorSwitch Settings");
            settingsThread.setDaemon(true);
            settingsThread.start();
            settingsHandler = new Handler(settingsThread.getLooper());
        }
        return settingsHandler;
    }

    private void scheduleBacklightBookkeeping(int value) {
        Handler handler = ensureSettingsHandler();
        if (pendingBacklightBookkeeping != null) {
            handler.removeCallbacks(pendingBacklightBookkeeping);
        }
        Runnable task = () -> writeBacklightSettings(value);
        pendingBacklightBookkeeping = task;
        handler.postDelayed(task, SETTINGS_BOOKKEEPING_DELAY_MS);
    }

    private void scheduleLocalDimmingBookkeeping(int value) {
        Handler handler = ensureSettingsHandler();
        if (pendingLocalDimmingBookkeeping != null) {
            handler.removeCallbacks(pendingLocalDimmingBookkeeping);
        }
        Runnable task = () -> writeLocalDimmingSettings(value);
        pendingLocalDimmingBookkeeping = task;
        handler.postDelayed(task, SETTINGS_BOOKKEEPING_DELAY_MS);
    }

    private boolean ensureVolJar() {
        if (volDeployed) return true;
        volDeployed = deployJar(VOL_ASSET, VOL_JAR);
        return volDeployed;
    }

    private boolean deployJar(String asset, String remotePath) {
        if (!TvServiceBridge.isAvailable()) return false;
        File staged = stageAsset(asset);
        if (staged == null) return false;
        boolean copied = TvServiceBridge.runArgs("cp", staged.getAbsolutePath(), remotePath);
        if (!copied) Log.w(TAG, "无法部署 " + asset + " 到 " + remotePath);
        return copied;
    }

    private File stageAsset(String asset) {
        try {
            File dir = context.getExternalCacheDir();
            if (dir == null) dir = context.getCacheDir();
            File target = new File(dir, asset);
            try (InputStream input = context.getAssets().open(asset);
                 OutputStream output = new FileOutputStream(target)) {
                byte[] buffer = new byte[8 * 1024];
                int read;
                while ((read = input.read(buffer)) != -1) output.write(buffer, 0, read);
            }
            // cp 由 mitv.service 以特权身份执行，尽量放开其它用户的读权限。
            if (!target.setReadable(true, false)) Log.w(TAG, "无法设置 " + asset + " 的读权限");
            return target;
        } catch (IOException | RuntimeException error) {
            // 直接启动（用户未解锁）阶段外部缓存可能不可用，交给 prepareMonitor 稍后重试。
            Log.w(TAG, "无法释放内置资产 " + asset, error);
            return null;
        }
    }

    // MARK: 小米电视待机保护位

    /** 幂等节流：服务启动与每次亮屏/唤醒检查时最多每 10 分钟写一次。 */
    void ensureStandbyProtection() {
        long now = SystemClock.elapsedRealtime();
        if (standbyAt != 0 && now - standbyAt < STANDBY_INTERVAL_MS) return;
        standbyAt = now;
        if (!TvServiceBridge.runArgs("setprop", STANDBY_MASK, STANDBY_MASK_VALUE)) {
            Log.w(TAG, "待机保护位 " + STANDBY_MASK + " 写入失败");
        }
    }

    // MARK: 切源

    String switchSource(int id) {
        if (!isSource(id)) return "invalid_argument";
        if (setting(LAST_SOURCE) == id) return null;
        if (!launchSource(id)) return "unsupported";
        // 与 AppState.swift 一致：等系统把 hdmi.last.source 写完（最多约 1.2s）。
        for (int attempt = 0; attempt < SOURCE_POLLS; attempt++) {
            if (setting(LAST_SOURCE) == id) return null;
            SystemClock.sleep(100);
        }
        return "not_applied";
    }

    private boolean launchSource(int id) {
        if (TvServiceBridge.isAvailable()) {
            // 与 Toolbox 相同的顺序：先停播放器再拉起目标源，避免停在原 Activity 上。
            TvServiceBridge.runArgs("am", "force-stop", TV_PLAYER);
            if (TvServiceBridge.runArgs("am", "start",
                    "-a", TV_PLAYER + ".EXTSRC_PLAY",
                    "-n", TV_PLAYER + "/.ExternalSourceActivity",
                    "--ei", "input", Integer.toString(id),
                    "-f", "0x10000000")) {
                return true;
            }
        }
        Intent intent = new Intent(TV_PLAYER + ".EXTSRC_PLAY")
                .setClassName(TV_PLAYER, TV_PLAYER + ".ExternalSourceActivity")
                .putExtra("input", id)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        try {
            context.startActivity(intent);
            return true;
        } catch (ActivityNotFoundException | SecurityException error) {
            Log.w(TAG, "无法拉起切源 Activity", error);
            return false;
        }
    }

    // MARK: 背光（优先常驻热 JNI 守护通道直写 + 画质刷新，失败无缝回退 app_process；记账异步合并）

    String setBacklight(int level) {
        int value = Math.max(0, Math.min(100, level));
        if (!TvServiceBridge.isAvailable()) return "unsupported";
        if (!ensureMtkJar()) return "unavailable";
        boolean written = runDaemonBatch(
                "JNI_SET " + BACKLIGHT_KEY + " " + value + " 3",
                "REFRESH_PQ");
        if (!written) {
            written = TvServiceBridge.runArgs(
                    "CLASSPATH=" + MTK_JAR, "/system/bin/app_process", CACHE_DIR,
                    "MtkDirectTool", "set", BACKLIGHT_KEY, Integer.toString(value), "3");
            if (!written) return "unavailable";
            refreshPictureMode();
        }
        backlight = value;
        if (value == 0) {
            // 防锁死保护：熄屏态 0 绝不写入 Settings.Global，同时取消尚未落盘的旧记账
            if (settingsHandler != null && pendingBacklightBookkeeping != null) {
                settingsHandler.removeCallbacks(pendingBacklightBookkeeping);
                pendingBacklightBookkeeping = null;
            }
        } else {
            scheduleBacklightBookkeeping(value);
        }
        return null;
    }

    private void refreshPictureMode() {
        // 与 ADB 通道完全一致的 am broadcast（已验证生效）；TvService 不可用时退回本进程广播。
        if (TvServiceBridge.runArgs("am", "broadcast", "-a", PIC_MODE_ACTION, "--ei", "picmode", "7")) return;
        try {
            context.sendBroadcast(new Intent(PIC_MODE_ACTION).putExtra("picmode", 7));
        } catch (RuntimeException error) {
            Log.w(TAG, "画质刷新广播失败", error);
        }
    }

    private void writeBacklightSettings(int value) {
        boolean saved = putGlobal("picture_backlight", value) & putGlobal("xiaomi_picture_backlight", value);
        if (saved) return;
        Log.w(TAG, "Settings.Global 背光记账失败，改经 TvService 兜底");
        boolean first = TvServiceBridge.runArgs("settings", "put", "global", "picture_backlight", Integer.toString(value));
        boolean second = TvServiceBridge.runArgs("settings", "put", "global", "xiaomi_picture_backlight", Integer.toString(value));
        if (!first || !second) Log.w(TAG, "背光记账兜底同样失败");
    }

    // MARK: 画面模式与 MiniLED 精密控光（与 Device.swift 实测映射保持一致）

    String setPictureMode(int targetRaw) {
        if (!isValidTargetPictureMode(targetRaw)) return "invalid_argument";
        boolean written = putGlobal(PICTURE_MODE_SETTING, targetRaw);
        if (!written) {
            if (!TvServiceBridge.isAvailable()) return "unsupported";
            written = TvServiceBridge.runArgs("settings", "put", "global", PICTURE_MODE_SETTING, Integer.toString(targetRaw));
        }
        if (!written) return "unavailable";
        // 切换画面模式后显示器会加载该模式对应的背光与控光参数，清空缓存并取消待写入的旧记账
        if (settingsHandler != null) {
            if (pendingBacklightBookkeeping != null) {
                settingsHandler.removeCallbacks(pendingBacklightBookkeeping);
                pendingBacklightBookkeeping = null;
            }
            if (pendingLocalDimmingBookkeeping != null) {
                settingsHandler.removeCallbacks(pendingLocalDimmingBookkeeping);
                pendingLocalDimmingBookkeeping = null;
            }
        }
        backlight = -1;
        localDimming = -1;
        localDimmingHoldUntil = 0L;
        SystemClock.sleep(150);
        return null;
    }

    String setLocalDimming(int level) {
        if (level < 0 || level > 3) return "invalid_argument";
        if (!TvServiceBridge.isAvailable()) return "unsupported";
        if (!ensureMtkJar()) return "unavailable";
        boolean written = runDaemonBatch(
                "JNI_SET " + LOCAL_DIMMING_KEY + " " + level + " 3",
                "REFRESH_PQ");
        if (!written) {
            written = TvServiceBridge.runArgs(
                    "CLASSPATH=" + MTK_JAR, "/system/bin/app_process", CACHE_DIR,
                    "MtkDirectTool", "set", LOCAL_DIMMING_KEY, Integer.toString(level), "3");
            if (!written) return "unavailable";
            refreshPictureMode();
        }
        localDimming = level;
        localDimmingHoldUntil = SystemClock.elapsedRealtime() + LOCAL_DIMMING_HOLD_MS;
        scheduleLocalDimmingBookkeeping(level);
        return null;
    }

    private void writeLocalDimmingSettings(int value) {
        boolean saved = putGlobal(LOCAL_DIMMING_SETTING, value) & putGlobal(TV_LOCAL_DIMMING_SETTING, value);
        if (saved) return;
        Log.w(TAG, "Settings.Global 控光记账失败，改经 TvService 兜底");
        String text = Integer.toString(value);
        boolean first = TvServiceBridge.runArgs("settings", "put", "global", LOCAL_DIMMING_SETTING, text);
        boolean second = TvServiceBridge.runArgs("settings", "put", "global", TV_LOCAL_DIMMING_SETTING, text);
        if (!first || !second) Log.w(TAG, "控光记账兜底同样失败");
    }

    int resolveTargetPictureMode(String group) {
        boolean hdr = isHdrPictureMode(setting(PICTURE_MODE_SETTING));
        switch (group) {
            case "standard":
                return hdr ? 18 : 14;
            case "game":
                return hdr ? 16 : 10;
            case "movie":
                return hdr ? 17 : 9;
            default:
                return -1;
        }
    }

    static boolean isHdrPictureMode(int rawMode) {
        switch (rawMode) {
            case 4:
            case 5:
            case 6:
            case 13:
            case 15:
            case 16:
            case 17:
            case 18:
            case 19:
            case 22:
            case 25:
            case 26:
            case 27:
            case 28:
            case 29:
            case 30:
            case 31:
            case 32:
            case 33:
            case 34:
            case 35:
            case 55:
            case 59:
            case 61:
            case 76:
                return true;
            default:
                return false;
        }
    }

    static boolean isValidTargetPictureMode(int rawMode) {
        return rawMode == 14 || rawMode == 18
                || rawMode == 10 || rawMode == 16
                || rawMode == 9 || rawMode == 17;
    }

    private boolean putGlobal(String key, int value) {
        try {
            return Settings.Global.putInt(context.getContentResolver(), key, value);
        } catch (RuntimeException error) {
            Log.w(TAG, "写入 Settings.Global 失败：" + key, error);
            return false;
        }
    }

    // MARK: 音量与静音

    String setVolume(int percent) {
        return setVolume(percent, false);
    }

    String setVolume(int percent, boolean showUi) {
        int max = audio.getStreamMaxVolume(MUSIC);
        if (max <= 0) return "unsupported";
        int target = Math.round(percent * max / 100f);
        int flags = showUi ? AudioManager.FLAG_SHOW_UI : 0;
        audio.setStreamVolume(MUSIC, target, flags);
        if (target > 0 && audio.isStreamMute(MUSIC)) {
            audio.adjustStreamVolume(MUSIC, AudioManager.ADJUST_UNMUTE, flags);
        }
        if (isVolumeApplied(target)) return null;
        SystemClock.sleep(100);
        if (isVolumeApplied(target)) return null;
        // 优先走常驻 MtkDirectTool v2.2 热守护进程（毫秒级且支持静默无 OSD）。
        String showUiFlag = showUi ? "1" : "0";
        if (TvServiceBridge.isAvailable() && ensureMtkJar()
                && runDaemonBatch("VOL_SET " + target + " " + (target > 0 ? "1" : "0") + " " + showUiFlag)) {
            if (isVolumeApplied(target)) return null;
            SystemClock.sleep(60);
            if (isVolumeApplied(target)) return null;
        }
        // 守护进程未生效：回退 VolDirectTool（与小爱同学同一条生效路径）。
        if (!ensureVolJar()) return "not_applied";
        boolean invoked = TvServiceBridge.runArgs(
                "CLASSPATH=" + VOL_JAR, "/system/bin/app_process", CACHE_DIR,
                "VolDirectTool", "set", "3", Integer.toString(target), showUiFlag);
        if (!invoked) return "not_applied";
        SystemClock.sleep(100);
        return audio.getStreamVolume(MUSIC) == target ? null : "not_applied";
    }

    private boolean isVolumeApplied(int target) {
        return audio.getStreamVolume(MUSIC) == target && (target == 0 || !audio.isStreamMute(MUSIC));
    }

    String toggleMute() {
        return toggleMute(false);
    }

    String toggleMute(boolean showUi) {
        boolean before = audio.isStreamMute(MUSIC);
        int flags = showUi ? AudioManager.FLAG_SHOW_UI : 0;
        audio.adjustStreamVolume(MUSIC, AudioManager.ADJUST_TOGGLE_MUTE, flags);
        if (audio.isStreamMute(MUSIC) != before) return null;
        SystemClock.sleep(100);
        if (audio.isStreamMute(MUSIC) != before) return null;
        // 优先走常驻 MtkDirectTool v2.2 热守护进程静默切换静音。
        boolean targetMute = !before;
        String showUiFlag = showUi ? "1" : "0";
        if (TvServiceBridge.isAvailable() && ensureMtkJar()
                && runDaemonBatch("VOL_MUTE " + (targetMute ? "1" : "0") + " " + showUiFlag)) {
            if (audio.isStreamMute(MUSIC) != before) return null;
            SystemClock.sleep(60);
            if (audio.isStreamMute(MUSIC) != before) return null;
        }
        // 守护进程未生效：优先回退 VolDirectTool mute（支持静默无 OSD）。
        if (ensureVolJar()) {
            boolean invoked = TvServiceBridge.runArgs(
                    "CLASSPATH=" + VOL_JAR, "/system/bin/app_process", CACHE_DIR,
                    "VolDirectTool", "mute", showUiFlag);
            if (invoked) {
                SystemClock.sleep(100);
                if (audio.isStreamMute(MUSIC) != before) return null;
            }
        }
        // 最终兜底：系统 keyevent（与 AppState.swift 一致）。
        if (!TvServiceBridge.runArgs("input", "keyevent", "KEYCODE_VOLUME_MUTE")) return "not_applied";
        SystemClock.sleep(100);
        return audio.isStreamMute(MUSIC) != before ? null : "not_applied";
    }

    // MARK: 状态

    void addState(JSONObject body) throws JSONException {
        addSource(body);
        int value = backlight;
        if (value < 0 || value > 100) value = setting("picture_backlight");
        if (value < 0 || value > 100) value = setting("xiaomi_picture_backlight");
        if (value >= 0 && value <= 100) {
            backlight = value; // 用设备端持久值校准缓存，同时保留 0 熄屏态不被非零持久值覆盖
            body.put("backlight", value);
        }
        addAudio(body);
        addPicture(body);
    }

    void addPicture(JSONObject body) throws JSONException {
        int picMode = setting(PICTURE_MODE_SETTING);
        if (picMode >= 0 && picMode <= 999) {
            body.put("pictureMode", picMode);
        }
        int dimming = (localDimming >= 0 && localDimming <= 3
                && SystemClock.elapsedRealtime() < localDimmingHoldUntil)
                ? localDimming
                : setting(LOCAL_DIMMING_SETTING);
        if (dimming < 0 || dimming > 3) {
            dimming = setting(TV_LOCAL_DIMMING_SETTING);
        }
        if (dimming >= 0 && dimming <= 3) {
            body.put("localDimming", dimming);
        }
    }

    void addSource(JSONObject body) throws JSONException {
        int source = setting(LAST_SOURCE);
        if (isSource(source)) body.put("source", source);
    }

    void addAudio(JSONObject body) throws JSONException {
        int max = audio.getStreamMaxVolume(MUSIC);
        if (max > 0) {
            int volume = Math.round(100f * audio.getStreamVolume(MUSIC) / max);
            body.put("volume", Math.min(100, Math.max(0, volume)));
            body.put("volumeMax", 100);
        }
        body.put("muted", audio.isStreamMute(MUSIC));
    }

    private int setting(String key) {
        return Settings.Global.getInt(context.getContentResolver(), key, -1);
    }

    static boolean isSource(int id) {
        return id == 23 || id == 24 || id == 29 || id == 30;
    }
}
