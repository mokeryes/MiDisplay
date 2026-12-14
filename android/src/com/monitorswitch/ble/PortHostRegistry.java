package com.monitorswitch.ble;

import android.content.Context;
import android.media.tv.TvInputInfo;
import android.media.tv.TvInputManager;
import android.os.SystemClock;
import android.provider.Settings;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Iterator;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Objects;
import java.util.Set;
import java.util.TreeMap;

/**
 * 端口到宿主 OS（mac/win）的共享租约注册表：
 * - 持久化于 Settings.Global "midisplay_port_hosts"，与无线 ADB 客户端共享同一份真源；
 * - 结合 TvInputManager 硬件线缆状态实时过滤已拔线端口（HDMI1/HDMI2/DP）；
 * - 仅在 BleControlService 的 worker 线程访问，无需额外加锁。
 */
final class PortHostRegistry {
    private static final String TAG = "MonitorSwitchBLE";
    static final String SETTINGS_KEY = "midisplay_port_hosts";
    private static final String EMPTY_VALUE = "none";
    private static final long LEASE_TTL_SEC = 45L;
    private static final long RENEW_PERSIST_INTERVAL_SEC = 5L;
    private static final long FALLBACK_GRACE_MS = 2_000L;

    private static final String HDMI1_SUFFIX = "/.hdmi.HDMIInputService/HW5";
    private static final String HDMI2_SUFFIX = "/.hdmi.HDMIInputService/HW6";
    private static final String DP_SUFFIX = "/.dp.DpInputService/HW9";
    private static final int[] HARDWARE_PORTS = {23, 24, 29};

    private final Context context;
    private final boolean supportsUsbC;
    private String preWriteRaw;
    private String pendingFallbackValue;
    private long pendingFallbackAtMs;

    PortHostRegistry(Context context) {
        this(context, false);
    }

    PortHostRegistry(Context context, boolean supportsUsbC) {
        this.context = context;
        this.supportsUsbC = supportsUsbC;
    }

    private boolean isSupportedSource(int source) {
        return source == 23 || source == 24 || source == 29 || (source == 30 && supportsUsbC);
    }

    static final class Entry {
        final int source;
        final String os;
        final String hostId;
        final long uptimeSec;

        Entry(int source, String os, String hostId, long uptimeSec) {
            this.source = source;
            this.os = os;
            this.hostId = hostId;
            this.uptimeSec = uptimeSec;
        }
    }

    private static final class HardwareState {
        final boolean available;
        final Set<Integer> unplugged;
        final List<Integer> plugged;

        HardwareState(boolean available, Set<Integer> unplugged, List<Integer> plugged) {
            this.available = available;
            this.unplugged = unplugged;
            this.plugged = plugged;
        }
    }

    private static final class ParsedState {
        final TreeMap<Integer, Entry> entries;
        final String rawFromSettings;
        final boolean needsRewrite;

        ParsedState(TreeMap<Integer, Entry> entries, String rawFromSettings, boolean needsRewrite) {
            this.entries = entries;
            this.rawFromSettings = rawFromSettings;
            this.needsRewrite = needsRewrite;
        }
    }

    /**
     * 声明或续期某端口的宿主 OS 租约。
     * @return 参数无效返回 null；成功返回 active {port -> os} 映射是否发生变化。
     */
    Boolean claim(int source, String osRaw, String hostIdRaw) {
        if (!isSupportedSource(source)) return null;
        String os = normalizeOs(osRaw);
        String hostId = normalizeHostId(hostIdRaw);
        if (os == null || hostId == null) return null;

        long nowSec = nowUptimeSec();
        HardwareState hw = queryHardwareState();
        ParsedState current = readAndPrune(hw, nowSec);
        Map<Integer, String> before = toPortHostMap(current.entries);

        boolean removedOther = false;
        Iterator<Map.Entry<Integer, Entry>> it = current.entries.entrySet().iterator();
        while (it.hasNext()) {
            Entry existing = it.next().getValue();
            if (existing.source != source && existing.hostId.equals(hostId)) {
                it.remove();
                removedOther = true;
            }
        }

        Entry prev = current.entries.get(source);
        current.entries.put(source, new Entry(source, os, hostId, nowSec));

        boolean shouldPersist = current.needsRewrite
                || removedOther
                || prev == null
                || !prev.os.equals(os)
                || !prev.hostId.equals(hostId)
                || (nowSec - prev.uptimeSec) >= RENEW_PERSIST_INTERVAL_SEC;
        if (shouldPersist) {
            persist(current.entries, current.rawFromSettings);
        }

        Map<Integer, String> after = toPortHostMap(current.entries);
        return !before.equals(after);
    }

    /**
     * 清除端口宿主租约。
     * @return 参数无效返回 null；成功返回 active {port -> os:hostId} 映射是否发生变化。
     */
    Boolean clear(int source, String hostIdRaw) {
        boolean wildcard = false;
        String hostId = null;
        if (source == 0) {
            hostId = normalizeHostId(hostIdRaw);
            if (hostId == null) return null;
        } else if (isSupportedSource(source)) {
            if ("*".equals(hostIdRaw)) {
                wildcard = true;
            } else {
                hostId = normalizeHostId(hostIdRaw);
                if (hostId == null) return null;
            }
        } else {
            return null;
        }

        long nowSec = nowUptimeSec();
        HardwareState hw = queryHardwareState();
        ParsedState current = readAndPrune(hw, nowSec);
        Map<Integer, String> before = toPortHostMap(current.entries);

        boolean removed = false;
        if (source == 0) {
            Iterator<Map.Entry<Integer, Entry>> it = current.entries.entrySet().iterator();
            while (it.hasNext()) {
                if (it.next().getValue().hostId.equals(hostId)) {
                    it.remove();
                    removed = true;
                }
            }
        } else {
            Entry existing = current.entries.get(source);
            if (existing != null && (wildcard || existing.hostId.equals(hostId))) {
                current.entries.remove(source);
                removed = true;
            }
        }

        if (removed || current.needsRewrite) {
            persist(current.entries, current.rawFromSettings);
        }

        Map<Integer, String> after = toPortHostMap(current.entries);
        return !before.equals(after);
    }

    /** 写入 "ports" 与 "portHosts" 字段（用于 PORT_HOST 回复）。 */
    void addPortHosts(JSONObject body) throws JSONException {
        long nowSec = nowUptimeSec();
        HardwareState hw = queryHardwareState();
        ParsedState current = readAndPrune(hw, nowSec);
        if (current.needsRewrite) {
            persist(current.entries, current.rawFromSettings);
        }
        body.put("ports", buildPortsJson(current.entries));
        body.put("portHosts", buildPortHostsJson(current.entries));
    }

    /** 写入 "ports"、"portHosts" 与可选 "plugged" 字段（用于 STATE 回复，单次硬件查询）。 */
    void addStatePorts(JSONObject body) throws JSONException {
        long nowSec = nowUptimeSec();
        HardwareState hw = queryHardwareState();
        ParsedState current = readAndPrune(hw, nowSec);
        if (current.needsRewrite) {
            persist(current.entries, current.rawFromSettings);
        }
        body.put("ports", buildPortsJson(current.entries));
        body.put("portHosts", buildPortHostsJson(current.entries));
        if (hw.available) {
            JSONArray plugged = new JSONArray();
            for (int port : hw.plugged) {
                plugged.put(port);
            }
            body.put("plugged", plugged);
        }
    }

    private ParsedState readAndPrune(HardwareState hw, long nowSec) {
        String rawFromSettings = getGlobalString(SETTINGS_KEY);
        String effectiveRaw = rawFromSettings;
        if (pendingFallbackValue != null) {
            long nowMs = SystemClock.elapsedRealtime();
            if (Objects.equals(rawFromSettings, pendingFallbackValue)
                    || nowMs - pendingFallbackAtMs > FALLBACK_GRACE_MS
                    || !Objects.equals(rawFromSettings, preWriteRaw)) {
                pendingFallbackValue = null;
                preWriteRaw = null;
            } else {
                effectiveRaw = pendingFallbackValue;
            }
        }

        TreeMap<Integer, Entry> entries = new TreeMap<>();
        boolean needsRewrite = false;
        if (effectiveRaw != null) {
            String trimmed = effectiveRaw.trim();
            if (!trimmed.isEmpty()
                    && !EMPTY_VALUE.equalsIgnoreCase(trimmed)
                    && !"null".equalsIgnoreCase(trimmed)) {
                String[] parts = trimmed.split(",");
                for (String part : parts) {
                    Entry parsed = parseEntry(part);
                    if (parsed == null) {
                        needsRewrite = true;
                        continue;
                    }
                    if (nowSec < parsed.uptimeSec || (nowSec - parsed.uptimeSec) > LEASE_TTL_SEC) {
                        needsRewrite = true;
                        continue;
                    }
                    if (hw.unplugged.contains(parsed.source)) {
                        needsRewrite = true;
                        continue;
                    }
                    Entry existing = entries.get(parsed.source);
                    if (existing != null) {
                        needsRewrite = true;
                        if (parsed.uptimeSec > existing.uptimeSec) {
                            entries.put(parsed.source, parsed);
                        }
                    } else {
                        entries.put(parsed.source, parsed);
                    }
                }
            }
        }
        return new ParsedState(entries, rawFromSettings, needsRewrite);
    }

    private void persist(TreeMap<Integer, Entry> entries, String rawFromSettings) {
        String serialized = formatEntries(entries);
        if (serialized.equals(rawFromSettings) && pendingFallbackValue == null) {
            return;
        }
        if (putGlobalString(SETTINGS_KEY, serialized)) {
            pendingFallbackValue = null;
            preWriteRaw = null;
            return;
        }
        Log.w(TAG, "Settings.Global 端口租约写入失败，改经 TvService 兜底");
        preWriteRaw = rawFromSettings;
        pendingFallbackValue = serialized;
        pendingFallbackAtMs = SystemClock.elapsedRealtime();
        if (!TvServiceBridge.runArgs("settings", "put", "global", SETTINGS_KEY, serialized)) {
            Log.w(TAG, "端口租约兜底写入同样失败");
        }
    }

    private HardwareState queryHardwareState() {
        Set<Integer> unplugged = new HashSet<>();
        Set<Integer> pluggedSet = new HashSet<>();
        boolean matchedAny = false;
        try {
            TvInputManager tv = context.getSystemService(TvInputManager.class);
            if (tv == null) {
                return new HardwareState(false, unplugged, List.of());
            }
            List<TvInputInfo> inputs = tv.getTvInputList();
            if (inputs == null) {
                return new HardwareState(false, unplugged, List.of());
            }
            for (TvInputInfo info : inputs) {
                if (info == null) continue;
                String id = info.getId();
                if (id == null) continue;
                int source = matchHardwareSource(id);
                if (source == 0) continue;
                matchedAny = true;
                int state = tv.getInputState(id);
                if (source == 23 || source == 24) {
                    if (state == TvInputManager.INPUT_STATE_CONNECTED) {
                        pluggedSet.add(source);
                    } else {
                        unplugged.add(source);
                    }
                } else if (source == 29) {
                    if (state == TvInputManager.INPUT_STATE_CONNECTED) {
                        pluggedSet.add(source);
                    } else if (state == TvInputManager.INPUT_STATE_DISCONNECTED) {
                        unplugged.add(source);
                    }
                }
            }
        } catch (RuntimeException error) {
            Log.w(TAG, "查询 TvInputManager 硬件端口状态失败", error);
            return new HardwareState(false, new HashSet<>(), List.of());
        }
        List<Integer> plugged = new ArrayList<>(HARDWARE_PORTS.length);
        for (int port : HARDWARE_PORTS) {
            if (pluggedSet.contains(port)) plugged.add(port);
        }
        return new HardwareState(matchedAny, unplugged, plugged);
    }

    private static int matchHardwareSource(String inputId) {
        if (inputId.endsWith(HDMI1_SUFFIX)) return 23;
        if (inputId.endsWith(HDMI2_SUFFIX)) return 24;
        if (inputId.endsWith(DP_SUFFIX)) return 29;
        return 0;
    }

    private Entry parseEntry(String raw) {
        if (raw == null) return null;
        String trimmed = raw.trim();
        if (trimmed.isEmpty()) return null;
        String[] fields = trimmed.split(":", -1);
        if (fields.length != 4) return null;

        int source;
        try {
            source = Integer.parseInt(fields[0]);
        } catch (NumberFormatException error) {
            return null;
        }
        if (!isSupportedSource(source)) return null;

        String os = normalizeOs(fields[1]);
        String hostId = normalizeHostId(fields[2]);
        if (os == null || hostId == null) return null;

        long uptimeSec;
        try {
            uptimeSec = Long.parseLong(fields[3]);
        } catch (NumberFormatException error) {
            return null;
        }
        if (uptimeSec < 0L) return null;

        return new Entry(source, os, hostId, uptimeSec);
    }

    private static String formatEntries(TreeMap<Integer, Entry> entries) {
        if (entries.isEmpty()) return EMPTY_VALUE;
        StringBuilder sb = new StringBuilder(entries.size() * 24);
        boolean first = true;
        for (Entry entry : entries.values()) {
            if (!first) sb.append(',');
            first = false;
            sb.append(entry.source)
                    .append(':')
                    .append(entry.os)
                    .append(':')
                    .append(entry.hostId)
                    .append(':')
                    .append(entry.uptimeSec);
        }
        return sb.toString();
    }

    private static JSONObject buildPortsJson(TreeMap<Integer, Entry> entries) throws JSONException {
        JSONObject ports = new JSONObject();
        for (Entry entry : entries.values()) {
            ports.put(Integer.toString(entry.source), entry.os);
        }
        return ports;
    }

    private static JSONObject buildPortHostsJson(TreeMap<Integer, Entry> entries) throws JSONException {
        JSONObject portHosts = new JSONObject();
        for (Entry entry : entries.values()) {
            String value = (entry.hostId != null && !entry.hostId.isEmpty())
                    ? (entry.os + ":" + entry.hostId)
                    : entry.os;
            portHosts.put(Integer.toString(entry.source), value);
        }
        return portHosts;
    }

    private static Map<Integer, String> toPortHostMap(TreeMap<Integer, Entry> entries) {
        Map<Integer, String> map = new HashMap<>(entries.size());
        for (Entry entry : entries.values()) {
            String value = (entry.hostId != null && !entry.hostId.isEmpty())
                    ? (entry.os + ":" + entry.hostId)
                    : entry.os;
            map.put(entry.source, value);
        }
        return map;
    }

    static String normalizeOs(String raw) {
        if (raw == null) return null;
        String lower = raw.trim().toLowerCase(Locale.ROOT);
        if ("mac".equals(lower) || "win".equals(lower)) return lower;
        return null;
    }

    static String normalizeHostId(String raw) {
        if (raw == null) return null;
        String normalized = raw.trim().toUpperCase(Locale.ROOT);
        int len = normalized.length();
        if (len < 4 || len > 16) return null;
        for (int i = 0; i < len; i++) {
            char c = normalized.charAt(i);
            boolean valid = (c >= '0' && c <= '9')
                    || (c >= 'A' && c <= 'Z')
                    || c == '_'
                    || c == '-';
            if (!valid) return null;
        }
        return normalized;
    }

    private static long nowUptimeSec() {
        return SystemClock.elapsedRealtime() / 1000L;
    }

    private String getGlobalString(String key) {
        try {
            return Settings.Global.getString(context.getContentResolver(), key);
        } catch (RuntimeException error) {
            Log.w(TAG, "读取 Settings.Global 失败：" + key, error);
            return null;
        }
    }

    private boolean putGlobalString(String key, String value) {
        try {
            return Settings.Global.putString(context.getContentResolver(), key, value);
        } catch (RuntimeException error) {
            Log.w(TAG, "写入 Settings.Global 失败：" + key, error);
            return false;
        }
    }
}
