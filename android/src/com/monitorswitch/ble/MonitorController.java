package com.monitorswitch.ble;

import android.content.ActivityNotFoundException;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.media.AudioManager;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;
import java.util.Locale;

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
    private static final String HPD_JAR = CACHE_DIR + "/HpdDirectTool.jar";
    private static final String MTK_ASSET = "MtkDirectTool.jar";
    private static final String VOL_ASSET = "VolDirectTool.jar";
    private static final String HPD_ASSET = "HpdDirectTool.jar";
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
    private static final long LOCAL_DIMMING_HOLD_MS = 1_000L;
    private static final long JAR_DEPLOY_SETTLE_MS = 150L;
    private static final String MITV_CONFIG_PATH = "/vendor/odm/etc/mitv.config.xml";
    private static final int MAX_MITV_CONFIG_CHARS = 256 * 1024;
    private static final int[] SOURCES_WITHOUT_USB_C = {29, 23, 24};
    private static final int[] SOURCES_WITH_USB_C = {29, 23, 24, 30};

    private final Context context;
    private final AudioManager audio;
    private final boolean usbCSupported;
    private final PortHostRegistry portHosts;
    private int backlight = -1; // 最近一次成功写入/校准的背光值，0..100 有效
    private boolean softScreenOff; // true 表示当前处于 setBacklight(0) 软熄屏态
    private int localDimming = -1; // 最近一次成功写入的精密控光档位，0..3 有效
    private long localDimmingHoldUntil;
    private boolean mtkDeployed;
    private boolean volDeployed;
    private boolean hpdDeployed;
    private long standbyAt;

    MonitorController(Context context) {
        this.context = context;
        audio = context.getSystemService(AudioManager.class);
        usbCSupported = detectUsbCSupport();
        portHosts = new PortHostRegistry(context, usbCSupported);
    }

    boolean supportsUsbC() {
        return usbCSupported;
    }

    int[] supportedSources() {
        return usbCSupported ? SOURCES_WITH_USB_C.clone() : SOURCES_WITHOUT_USB_C.clone();
    }

    boolean isSupportedSource(int id) {
        return id == 23 || id == 24 || id == 29 || (id == 30 && usbCSupported);
    }

    private static boolean detectUsbCSupport() {
        String unique = getSystemProperty("ro.product.unique", "");
        if (unique.contains("1380") || unique.contains("+OM2+")) {
            return false;
        }
        Boolean fromConfig = readUsbCSupportFromConfig(unique);
        if (fromConfig != null) {
            return fromConfig;
        }
        return unique.contains("+PM2+")
                || unique.contains("1523")
                || unique.contains("1524")
                || unique.contains("1525");
    }

    private static String getSystemProperty(String key, String fallback) {
        try {
            Class<?> props = Class.forName("android.os.SystemProperties");
            Method get = props.getMethod("get", String.class, String.class);
            Object value = get.invoke(null, key, fallback);
            return value instanceof String ? (String) value : fallback;
        } catch (Throwable error) {
            Log.w(TAG, "无法读取系统属性 " + key, error);
            return fallback;
        }
    }

    private static Boolean readUsbCSupportFromConfig(String unique) {
        File file = new File(MITV_CONFIG_PATH);
        if (!file.isFile() || !file.canRead()) {
            return null;
        }
        StringBuilder content = new StringBuilder();
        try (BufferedReader reader = new BufferedReader(
                new InputStreamReader(new FileInputStream(file), StandardCharsets.UTF_8))) {
            char[] buffer = new char[4096];
            int read;
            while ((read = reader.read(buffer)) != -1) {
                int remaining = MAX_MITV_CONFIG_CHARS - content.length();
                if (remaining <= 0) break;
                content.append(buffer, 0, Math.min(read, remaining));
            }
        } catch (IOException | RuntimeException error) {
            Log.w(TAG, "无法读取 " + MITV_CONFIG_PATH, error);
            return null;
        }

        String xml = content.toString();
        boolean sawPlatformScoped = false;
        boolean globalYes = false;
        boolean globalNo = false;
        String activePlatformId = null;
        String activePlatformTag = null;

        int pos = 0;
        while (pos < xml.length()) {
            int start = xml.indexOf('<', pos);
            if (start < 0) break;
            if (xml.startsWith("<!--", start)) {
                int commentEnd = xml.indexOf("-->", start + 4);
                if (commentEnd < 0) break;
                pos = commentEnd + 3;
                continue;
            }
            int end = xml.indexOf('>', start + 1);
            if (end < 0) break;
            pos = end + 1;

            String tag = xml.substring(start, end + 1);
            String lower = tag.toLowerCase(Locale.ROOT);
            if (lower.startsWith("<?") || lower.startsWith("<!")) continue;

            if (lower.startsWith("</")) {
                if (activePlatformTag != null && lower.startsWith("</" + activePlatformTag)) {
                    activePlatformId = null;
                    activePlatformTag = null;
                }
                continue;
            }

            boolean selfClosing = tag.endsWith("/>");
            String tagName = extractXmlTagName(lower);
            String tagPlatformId = extractXmlAttr(tag, lower, "platformid");
            if (tagPlatformId != null && !tagPlatformId.isEmpty() && !selfClosing && tagName != null) {
                activePlatformId = tagPlatformId;
                activePlatformTag = tagName;
            }

            if (lower.indexOf("support_port_usb_c") < 0) continue;

            String usbVal = extractXmlAttr(tag, lower, "support_port_usb_c");
            if (usbVal == null) continue;
            boolean isYes = "yes".equalsIgnoreCase(usbVal);
            boolean isNo = "no".equalsIgnoreCase(usbVal);
            if (!isYes && !isNo) continue;

            String effectivePlatformId = (tagPlatformId != null && !tagPlatformId.isEmpty())
                    ? tagPlatformId
                    : activePlatformId;
            if (effectivePlatformId != null && !effectivePlatformId.isEmpty()) {
                sawPlatformScoped = true;
                if (!unique.isEmpty() && unique.contains(effectivePlatformId)) {
                    return isYes;
                }
            } else {
                if (isYes) globalYes = true;
                if (isNo) globalNo = true;
            }
        }

        if (!sawPlatformScoped) {
            if (globalYes) return Boolean.TRUE;
            if (globalNo) return Boolean.FALSE;
        }
        return null;
    }

    private static String extractXmlTagName(String lowerTag) {
        int i = 1;
        int len = lowerTag.length();
        while (i < len && Character.isWhitespace(lowerTag.charAt(i))) i++;
        int start = i;
        while (i < len) {
            char c = lowerTag.charAt(i);
            if (Character.isWhitespace(c) || c == '/' || c == '>') break;
            i++;
        }
        return i > start ? lowerTag.substring(start, i) : null;
    }

    private static String extractXmlAttr(String rawTag, String lowerTag, String attrName) {
        int idx = lowerTag.indexOf(attrName);
        while (idx >= 0) {
            boolean boundaryBefore = idx == 0 || !isXmlIdentChar(lowerTag.charAt(idx - 1));
            int after = idx + attrName.length();
            if (boundaryBefore) {
                int eq = after;
                while (eq < lowerTag.length() && Character.isWhitespace(lowerTag.charAt(eq))) eq++;
                if (eq < lowerTag.length() && lowerTag.charAt(eq) == '=') {
                    int qStart = eq + 1;
                    while (qStart < rawTag.length() && Character.isWhitespace(rawTag.charAt(qStart))) {
                        qStart++;
                    }
                    if (qStart < rawTag.length()) {
                        char quote = rawTag.charAt(qStart);
                        if (quote == '"' || quote == '\'') {
                            int qEnd = rawTag.indexOf(quote, qStart + 1);
                            if (qEnd > qStart) {
                                return rawTag.substring(qStart + 1, qEnd).trim();
                            }
                        }
                    }
                }
            }
            idx = lowerTag.indexOf(attrName, after);
        }
        return null;
    }

    private static boolean isXmlIdentChar(char c) {
        return (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    }

    // MARK: 内置工具部署

    /** 优先直接从已安装 APK 解压内置 JAR 到 mitv.service 私有缓存目录，失败再回退本地释放 + cp；成功一次后不再重复。 */
    boolean predeployJars() {
        boolean newlyDeployed = false;
        if (!mtkDeployed) {
            mtkDeployed = deployJar(MTK_ASSET, MTK_JAR);
            newlyDeployed |= mtkDeployed;
        }
        if (!volDeployed) {
            volDeployed = deployJar(VOL_ASSET, VOL_JAR);
            newlyDeployed |= volDeployed;
        }
        if (!hpdDeployed) {
            hpdDeployed = deployJar(HPD_ASSET, HPD_JAR);
            newlyDeployed |= hpdDeployed;
        }
        if (newlyDeployed) {
            // TvService.runSystemCommand 异步派生子进程，稍候确保 unzip/cp 落盘完成后再启动 app_process。
            SystemClock.sleep(JAR_DEPLOY_SETTLE_MS);
        }
        if (!mtkDeployed || !volDeployed || !hpdDeployed) {
            Log.w(TAG, "内置工具部署未全部成功：Mtk=" + mtkDeployed + " Vol=" + volDeployed + " Hpd=" + hpdDeployed);
        }
        return mtkDeployed && volDeployed && hpdDeployed;
    }

    private boolean ensureMtkJar() {
        if (mtkDeployed) return true;
        mtkDeployed = deployJar(MTK_ASSET, MTK_JAR);
        if (mtkDeployed) SystemClock.sleep(JAR_DEPLOY_SETTLE_MS);
        return mtkDeployed;
    }

    private boolean ensureVolJar() {
        if (volDeployed) return true;
        volDeployed = deployJar(VOL_ASSET, VOL_JAR);
        if (volDeployed) SystemClock.sleep(JAR_DEPLOY_SETTLE_MS);
        return volDeployed;
    }

    private boolean ensureHpdJar() {
        if (hpdDeployed) return true;
        hpdDeployed = deployJar(HPD_ASSET, HPD_JAR);
        if (hpdDeployed) SystemClock.sleep(JAR_DEPLOY_SETTLE_MS);
        return hpdDeployed;
    }

    private boolean deployJar(String asset, String remotePath) {
        if (!TvServiceBridge.isAvailable()) return false;
        ApplicationInfo appInfo = context.getApplicationInfo();
        String sourceDir = appInfo != null ? appInfo.sourceDir : null;
        if (sourceDir != null && !sourceDir.isEmpty()) {
            if (TvServiceBridge.runArgs("/system/bin/unzip", "-oqj", sourceDir, "assets/" + asset, "-d", CACHE_DIR)) {
                return true;
            }
            Log.w(TAG, "从 APK 直接解压 " + asset + " 失败，回退本地缓存复制");
        }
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
        if (!isSupportedSource(id)) return "invalid_argument";
        if (setting(LAST_SOURCE) == id) {
            // 若显示器刚被遥控器唤醒停在电视主页，LAST_SOURCE 仍为旧值；不带 force-stop 的 start 可零闪烁拉回外部信号源页。
            ensureSourceActivityForeground(id);
            clearSoftScreenOff();
            return null;
        }
        if (!launchSource(id)) return "unsupported";
        // 与 AppState.swift 一致：等系统把 hdmi.last.source 写完（最多约 1.2s）。
        for (int attempt = 0; attempt < SOURCE_POLLS; attempt++) {
            if (setting(LAST_SOURCE) == id) {
                clearSoftScreenOff();
                return null;
            }
            SystemClock.sleep(100);
        }
        return "not_applied";
    }

    private void clearSoftScreenOff() {
        softScreenOff = false;
        if (backlight == 0) {
            backlight = -1;
        }
    }

    private void ensureSourceActivityForeground(int id) {
        if (TvServiceBridge.isAvailable() && TvServiceBridge.runArgs("am", "start",
                "-a", TV_PLAYER + ".EXTSRC_PLAY",
                "-n", TV_PLAYER + "/.ExternalSourceActivity",
                "--ei", "input", Integer.toString(id),
                "-f", "0x10000000")) {
            return;
        }
        Intent intent = new Intent(TV_PLAYER + ".EXTSRC_PLAY")
                .setClassName(TV_PLAYER, TV_PLAYER + ".ExternalSourceActivity")
                .putExtra("input", id)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
        try {
            context.startActivity(intent);
        } catch (ActivityNotFoundException | SecurityException error) {
            Log.w(TAG, "无法唤起外部信号源前台页", error);
        }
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

    // MARK: 背光（单次同步直写 + 画质刷新；0 熄屏态不写入 Settings.Global 防锁死）

    String setBacklight(int level) {
        int value = Math.max(0, Math.min(100, level));
        if (!TvServiceBridge.isAvailable()) return "unsupported";
        if (!ensureMtkJar()) return "unavailable";
        boolean written = TvServiceBridge.runArgs(
                "CLASSPATH=" + MTK_JAR, "/system/bin/app_process", CACHE_DIR,
                "MtkDirectTool", "set", BACKLIGHT_KEY, Integer.toString(value), "3");
        if (!written) return "unavailable";
        refreshPictureMode();
        backlight = value;
        softScreenOff = (value == 0);
        if (value >= 1) {
            writeBacklightSettings(value);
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
        // 切换画面模式后显示器会加载该模式对应的背光与控光参数，清空缓存并稍候以便回读最新值
        softScreenOff = false;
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
        boolean written = TvServiceBridge.runArgs(
                "CLASSPATH=" + MTK_JAR, "/system/bin/app_process", CACHE_DIR,
                "MtkDirectTool", "set", LOCAL_DIMMING_KEY, Integer.toString(level), "3");
        if (!written) return "unavailable";
        refreshPictureMode();
        localDimming = level;
        localDimmingHoldUntil = SystemClock.elapsedRealtime() + LOCAL_DIMMING_HOLD_MS;
        writeLocalDimmingSettings(level);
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
        // 本进程 AudioManager 未生效时，回退 VolDirectTool（与小爱同学同一条生效路径，支持静默无 OSD）。
        String showUiFlag = showUi ? "1" : "0";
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
        // 本进程 AudioManager 未生效时，优先回退 VolDirectTool mute（支持静默无 OSD）。
        String showUiFlag = showUi ? "1" : "0";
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

    // MARK: HPD 原子租约与脉冲

    private String resolveHpdMode(int sourceId) {
        int resolved = sourceId == 0 ? setting(LAST_SOURCE) : sourceId;
        if (resolved == 23 || resolved == 24) return "hdmi";
        if (resolved == 29 || (resolved == 30 && usbCSupported)) return "dp";
        return null;
    }

    String hpdHold(int sourceId, int leaseMs) {
        if ((sourceId != 0 && !isSupportedSource(sourceId)) || leaseMs < 500 || leaseMs > 15000) {
            return "invalid_argument";
        }
        String mode = resolveHpdMode(sourceId);
        if (mode == null) return "invalid_argument";
        if (!TvServiceBridge.isAvailable()) return "unsupported";
        if (!ensureHpdJar()) return "unavailable";
        Thread thread = new Thread(() -> {
            if (!TvServiceBridge.runArgs(
                    "CLASSPATH=" + HPD_JAR, "/system/bin/app_process", CACHE_DIR,
                    "HpdDirectTool", "hold", mode, Integer.toString(leaseMs))) {
                Log.w(TAG, "HpdDirectTool hold 执行失败：mode=" + mode + " leaseMs=" + leaseMs);
            }
        }, "MiDisplay-HPD-Hold");
        thread.setDaemon(true);
        thread.start();
        return null;
    }

    String hpdRelease(int sourceId) {
        if (sourceId != 0 && !isSupportedSource(sourceId)) return "invalid_argument";
        if (!TvServiceBridge.isAvailable()) return "unsupported";
        if (!ensureHpdJar()) return "unavailable";
        String mode = resolveHpdMode(sourceId);
        if (mode != null) {
            boolean ok = TvServiceBridge.runArgs(
                    "CLASSPATH=" + HPD_JAR, "/system/bin/app_process", CACHE_DIR,
                    "HpdDirectTool", "release", mode);
            return ok ? null : "unavailable";
        }
        // sourceId == 0 且 LAST_SOURCE 未读到已知源时，依次对 hdmi 与 dp 执行一次幂等 release。
        boolean hdmiOk = TvServiceBridge.runArgs(
                "CLASSPATH=" + HPD_JAR, "/system/bin/app_process", CACHE_DIR,
                "HpdDirectTool", "release", "hdmi");
        boolean dpOk = TvServiceBridge.runArgs(
                "CLASSPATH=" + HPD_JAR, "/system/bin/app_process", CACHE_DIR,
                "HpdDirectTool", "release", "dp");
        return (hdmiOk && dpOk) ? null : "unavailable";
    }

    String hpdPulse(int sourceId, int holdMs) {
        if ((sourceId != 0 && !isSupportedSource(sourceId)) || holdMs < 300 || holdMs > 5000) {
            return "invalid_argument";
        }
        String mode = resolveHpdMode(sourceId);
        if (mode == null) return "invalid_argument";
        if (!TvServiceBridge.isAvailable()) return "unsupported";
        if (!ensureHpdJar()) return "unavailable";
        Thread thread = new Thread(() -> {
            if (!TvServiceBridge.runArgs(
                    "CLASSPATH=" + HPD_JAR, "/system/bin/app_process", CACHE_DIR,
                    "HpdDirectTool", "pulse", mode, Integer.toString(holdMs))) {
                Log.w(TAG, "HpdDirectTool pulse 执行失败：mode=" + mode + " holdMs=" + holdMs);
            }
        }, "MiDisplay-HPD-Pulse");
        thread.setDaemon(true);
        thread.start();
        return null;
    }

    // MARK: 端口宿主 OS 租约

    Boolean claimPortHost(int source, String os, String hostId) {
        return portHosts.claim(source, os, hostId);
    }

    Boolean clearPortHost(int source, String hostId) {
        return portHosts.clear(source, hostId);
    }

    void addPortHosts(JSONObject body) throws JSONException {
        portHosts.addPortHosts(body);
    }

    int currentSource() {
        int source = setting(LAST_SOURCE);
        return isSupportedSource(source) ? source : -1;
    }

    // MARK: 状态

    void addState(JSONObject body) throws JSONException {
        addSource(body);
        JSONArray inputs = new JSONArray();
        for (int src : supportedSources()) {
            inputs.put(src);
        }
        body.put("inputs", inputs);
        if (softScreenOff) {
            body.put("backlight", 0);
        } else {
            int live = setting("picture_backlight");
            if (live < 1 || live > 100) live = setting("xiaomi_picture_backlight");
            if (live >= 1 && live <= 100) {
                backlight = live;
                body.put("backlight", live);
            } else if (backlight >= 0 && backlight <= 100) {
                body.put("backlight", backlight);
            }
        }
        addAudio(body);
        addPicture(body);
        portHosts.addStatePorts(body);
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
        if (isSupportedSource(source)) body.put("source", source);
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
