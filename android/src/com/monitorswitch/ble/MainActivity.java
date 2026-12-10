package com.monitorswitch.ble;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.provider.Settings;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.nio.charset.StandardCharsets;
import java.security.SecureRandom;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;

public final class MainActivity extends Activity {
    static final String SET_TOKEN = "com.monitorswitch.ble.ACTION_SET_TOKEN";
    /** 旧版固定默认 Token：仅为已安装用户升级后保持配对而保留，全新安装一律生成随机 Token。 */
    private static final String LEGACY_DEFAULT_TOKEN = "MonitorSwitchBLE";
    private static final int RANDOM_TOKEN_DIGITS = 8;
    private static final String TOKEN_KEY = "token";
    private static final String DEVICE_ID_KEY = "device_id";
    private static final int REQUEST_PERMISSIONS = 1001;
    private static final String[] RUNTIME_PERMISSIONS = {
            Manifest.permission.BLUETOOTH_ADVERTISE,
            Manifest.permission.BLUETOOTH_CONNECT,
            Manifest.permission.BLUETOOTH_SCAN,
            Manifest.permission.POST_NOTIFICATIONS,
    };

    private final Handler ui = new Handler(Looper.getMainLooper());
    private TextView statusView;
    private Button grantButton;
    private boolean promptedPermissions;
    private final Runnable update = new Runnable() {
        @Override
        public void run() {
            refreshUi();
            ui.postDelayed(this, 1_000);
        }
    };

    @Override
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_SECURE);

        float density = getResources().getDisplayMetrics().density;
        int pad = Math.round(28 * density);
        int gap = Math.round(12 * density);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(pad, pad, pad, pad);
        root.setBackgroundColor(Color.parseColor("#14161A"));

        TextView title = new TextView(this);
        title.setText("MonitorSwitch BLE");
        title.setTextSize(26);
        title.setTextColor(Color.WHITE);
        root.addView(title);

        statusView = new TextView(this);
        statusView.setTextSize(18);
        statusView.setTextColor(Color.parseColor("#D8DEE9"));
        statusView.setPadding(0, gap, 0, gap * 2);
        root.addView(statusView);

        grantButton = makeButton("授权蓝牙与通知权限", gap, v -> requestMissingPermissions());
        root.addView(grantButton);

        root.addView(makeButton("打开无障碍设置（可选，增强待机保活）", gap, v -> openAccessibilitySettings()));
        root.addView(makeButton("打开电池优化设置（可选，防止杀后台）", gap, v -> openBatterySettings()));
        root.addView(makeButton("重新检测并启动蓝牙服务", gap, v -> {
            BleControlService.requestCheck(this);
            refreshUi();
        }));
        root.addView(makeButton("生成新的随机配对 Token（已配对的电脑需重新填写）", gap, v -> confirmRegenerateToken()));

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        scroll.addView(root);
        setContentView(scroll);
    }

    private Button makeButton(String label, int bottomGap, android.view.View.OnClickListener listener) {
        Button button = new Button(this);
        button.setText(label);
        button.setAllCaps(false);
        button.setTextSize(16);
        button.setFocusable(true);
        button.setFocusableInTouchMode(false);
        button.setOnClickListener(listener);
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
        );
        params.bottomMargin = bottomGap;
        button.setLayoutParams(params);
        return button;
    }

    @Override
    protected void onStart() {
        super.onStart();
        if (!BleControlService.hasBluetoothPermissions(this)) {
            if (!promptedPermissions) {
                promptedPermissions = true;
                requestMissingPermissions();
            }
        } else {
            BleControlService.requestCheck(this);
        }
        refreshUi();
        ui.post(update);
    }

    @Override
    protected void onStop() {
        ui.removeCallbacks(update);
        super.onStop();
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode != REQUEST_PERMISSIONS) return;
        if (BleControlService.hasBluetoothPermissions(this)) {
            BleControlService.requestCheck(this);
        } else {
            Toast.makeText(this, "请允许蓝牙权限以开启显示器蓝牙控制", Toast.LENGTH_LONG).show();
        }
        refreshUi();
    }

    private void requestMissingPermissions() {
        List<String> missing = new ArrayList<>();
        for (String permission : RUNTIME_PERMISSIONS) {
            if (checkSelfPermission(permission) != PackageManager.PERMISSION_GRANTED) {
                missing.add(permission);
            }
        }
        if (missing.isEmpty()) {
            BleControlService.requestCheck(this);
            refreshUi();
            return;
        }
        requestPermissions(missing.toArray(new String[0]), REQUEST_PERMISSIONS);
    }

    private void openAccessibilitySettings() {
        if (!tryStartActivity(new Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS))) {
            Toast.makeText(this, "当前系统未提供无障碍设置入口，可选用 install-apk.sh 启用", Toast.LENGTH_LONG).show();
        }
    }

    private void openBatterySettings() {
        Intent direct = new Intent(Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS,
                Uri.parse("package:" + getPackageName()));
        if (tryStartActivity(direct)) return;
        if (!tryStartActivity(new Intent(Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS))) {
            Toast.makeText(this, "当前系统未提供电池优化设置入口", Toast.LENGTH_LONG).show();
        }
    }

    private void confirmRegenerateToken() {
        new AlertDialog.Builder(this)
                .setTitle("生成新的配对 Token？")
                .setMessage("生成后旧 Token 立即失效，已配对的电脑会断开，需在电脑端填写新 Token 后重连。")
                .setNegativeButton("取消", null)
                .setPositiveButton("生成", (dialog, which) -> {
                    if (regenerateToken(this)) {
                        BleControlService.requestCheck(this);
                    } else {
                        Toast.makeText(this, "无法保存新的 Token", Toast.LENGTH_LONG).show();
                    }
                    refreshUi();
                })
                .show();
    }

    private boolean tryStartActivity(Intent intent) {
        try {
            startActivity(intent);
            return true;
        } catch (RuntimeException error) {
            return false;
        }
    }

    private void refreshUi() {
        boolean btReady = BleControlService.hasBluetoothPermissions(this);
        boolean accEnabled = isAccessibilityEnabled();
        boolean batteryExempt = isBatteryOptimizationIgnored();
        grantButton.setVisibility(btReady ? android.view.View.GONE : android.view.View.VISIBLE);

        StringBuilder sb = new StringBuilder();
        sb.append("蓝牙服务：").append(BleControlService.status).append('\n');
        sb.append("设备 ID：").append(formatDeviceId(deviceId(this))).append('\n');
        String token = token(this);
        sb.append("配对 Token：").append(token).append('\n');
        if (LEGACY_DEFAULT_TOKEN.equals(token)) {
            sb.append("⚠ 当前为旧版公开的默认 Token，蓝牙范围内任何人都能控制本显示器，建议点击下方按钮生成随机 Token。\n");
        }
        sb.append("蓝牙权限：").append(btReady ? "已授权" : "未授权（请点击下方按钮允许）").append('\n');
        sb.append("无障碍保活：").append(accEnabled ? "已开启" : "未开启（可选）").append('\n');
        sb.append("电池优化：").append(batteryExempt ? "已忽略省电限制" : "默认（可选关闭）").append("\n\n");
        if (btReady) {
            sb.append("蓝牙就绪后可直接切回电脑画面（可关闭显示器 Wi-Fi），在 Mac 端扫描添加此设备 ID 并核对上方 Token 即可自动连接。");
        } else {
            sb.append("请使用遥控器允许蓝牙权限，授权后会自动启动蓝牙服务。");
        }
        statusView.setText(sb.toString());
    }

    private boolean isAccessibilityEnabled() {
        String enabled = Settings.Secure.getString(getContentResolver(), Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES);
        if (enabled == null || enabled.isEmpty()) return false;
        String pkg = getPackageName();
        String shortName = pkg + "/.KeepAliveAccessibilityService";
        String fullName = pkg + "/" + pkg + ".KeepAliveAccessibilityService";
        for (String item : enabled.split(":")) {
            if (shortName.equals(item) || fullName.equals(item)) return true;
        }
        return false;
    }

    private boolean isBatteryOptimizationIgnored() {
        PowerManager pm = getSystemService(PowerManager.class);
        return pm != null && pm.isIgnoringBatteryOptimizations(getPackageName());
    }

    /**
     * 配对 Token。首次读取时落盘：全新安装生成随机 Token；
     * 从旧版升级（旧版从未落盘、一直使用公开默认值）则沿用旧默认值，避免升级后已配对的电脑失联。
     */
    static synchronized String token(Context context) {
        SharedPreferences prefs = preferences(context);
        String existing = prefs.getString(TOKEN_KEY, null);
        if (existing != null && !existing.isEmpty()) return existing;
        String initial = isFreshInstall(context) ? randomToken() : LEGACY_DEFAULT_TOKEN;
        prefs.edit().putString(TOKEN_KEY, initial).commit();
        return initial;
    }

    static synchronized boolean regenerateToken(Context context) {
        return preferences(context).edit().putString(TOKEN_KEY, randomToken()).commit();
    }

    private static String randomToken() {
        SecureRandom random = new SecureRandom();
        StringBuilder digits = new StringBuilder(RANDOM_TOKEN_DIGITS);
        for (int i = 0; i < RANDOM_TOKEN_DIGITS; i++) {
            digits.append((char) ('0' + random.nextInt(10)));
        }
        return digits.toString();
    }

    private static boolean isFreshInstall(Context context) {
        try {
            PackageInfo info = context.getPackageManager().getPackageInfo(context.getPackageName(), 0);
            return info.firstInstallTime == info.lastUpdateTime;
        } catch (PackageManager.NameNotFoundException | RuntimeException error) {
            return true;
        }
    }

    static synchronized String deviceId(Context context) {
        SharedPreferences prefs = preferences(context);
        String existing = prefs.getString(DEVICE_ID_KEY, null);
        if (existing != null && existing.matches("[0-9A-F]{8}")) {
            return existing;
        }
        byte[] raw = new byte[4];
        new SecureRandom().nextBytes(raw);
        StringBuilder hex = new StringBuilder(8);
        for (byte b : raw) {
            hex.append(String.format(Locale.US, "%02X", b & 0xff));
        }
        String generated = hex.toString();
        prefs.edit().putString(DEVICE_ID_KEY, generated).apply();
        return generated;
    }

    static byte[] deviceIdBytes(Context context) {
        String id = deviceId(context);
        byte[] bytes = new byte[4];
        for (int i = 0; i < 4; i++) {
            int high = Character.digit(id.charAt(i * 2), 16);
            int low = Character.digit(id.charAt(i * 2 + 1), 16);
            bytes[i] = (byte) ((high << 4) | low);
        }
        return bytes;
    }

    static String formatDeviceId(String id) {
        if (id == null || id.length() != 8) return id == null ? "" : id;
        return id.substring(0, 4) + "-" + id.substring(4);
    }

    private static SharedPreferences preferences(Context context) {
        return context.createDeviceProtectedStorageContext()
                .getSharedPreferences("ble_control", Context.MODE_PRIVATE);
    }

    public static final class TokenReceiver extends BroadcastReceiver {
        @Override
        public void onReceive(Context context, Intent intent) {
            if (!SET_TOKEN.equals(intent.getAction())) return;
            String token = decodeToken(intent.getStringExtra("token_hex"));
            if (token == null || !preferences(context).edit().putString(TOKEN_KEY, token).commit()) {
                setResultCode(Activity.RESULT_CANCELED);
                return;
            }
            BleControlService.requestCheck(context);
            setResultCode(Activity.RESULT_OK);
            // 把设备短 ID 回传给调用方（am broadcast 会打印 data="XXXXXXXX"），供电脑端一键配置直接绑定
            setResultData(deviceId(context));
        }

        private static String decodeToken(String hex) {
            if (hex == null || hex.length() < 2 || hex.length() > 226 || hex.length() % 2 != 0) return null;
            byte[] bytes = new byte[hex.length() / 2];
            for (int i = 0; i < bytes.length; i++) {
                int high = Character.digit(hex.charAt(i * 2), 16);
                int low = Character.digit(hex.charAt(i * 2 + 1), 16);
                if (high < 0 || low < 0) return null;
                int value = (high << 4) | low;
                if (value < 32 || value == 127) return null;
                bytes[i] = (byte) value;
            }
            String token = new String(bytes, StandardCharsets.UTF_8);
            return Arrays.equals(bytes, token.getBytes(StandardCharsets.UTF_8)) ? token : null;
        }
    }
}
