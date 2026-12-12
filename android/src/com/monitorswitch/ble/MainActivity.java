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
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.StateListDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.provider.Settings;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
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

    // DESIGN.md optical tokens
    private static final int COLOR_AIR = 0xFFF3F4F6;
    private static final int COLOR_AIR_ICE = 0xFFE4ECF4;
    private static final int COLOR_AIR_SILVER = 0xFFF1EEEA;
    private static final int COLOR_SURFACE = 0xEBFFFFFF;          // #FFFFFF @ 92%
    private static final int COLOR_TILE = 0xFFF4F4F6;
    private static final int COLOR_INK = 0xFF111114;
    private static final int COLOR_INK_CAPSULE = 0xEB111114;      // #111114 @ 92%
    private static final int COLOR_INK_PRESSED = 0xCC111114;
    private static final int COLOR_SECONDARY_CAPSULE = 0xDBFFFFFF; // #FFFFFF @ 86%
    private static final int COLOR_TITANIUM = 0xFF63636A;
    private static final int COLOR_TITANIUM_2 = 0xFF9C9CA3;
    private static final int COLOR_HAIRLINE = 0x12111114;         // #111114 @ 7%
    private static final int COLOR_RIM = 0x1F111114;
    private static final int COLOR_JADE = 0xFF1A9E6F;
    private static final int COLOR_JADE_WASH = 0x1C1A9E6F;        // #1A9E6F @ 11%
    private static final int COLOR_EMBER = 0xFFD9480F;
    private static final int COLOR_EMBER_WASH = 0x1AD9480F;       // #D9480F @ 10%
    private static final int COLOR_EMBER_STROKE = 0x33D9480F;

    private final Handler ui = new Handler(Looper.getMainLooper());
    private float density;
    private LinearLayout statusBadge;
    private View statusBadgeDot;
    private TextView statusBadgeText;
    private TextView deviceIdValue;
    private TextView tokenValue;
    private TextView legacyTokenBanner;
    private TextView btPermValue;
    private TextView accValue;
    private TextView batteryValue;
    private TextView hintView;
    private Button grantButton;
    private Button recheckButton;
    private boolean recheckIsPrimary;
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

        density = getResources().getDisplayMetrics().density;

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(36), dp(28), dp(36), dp(32));
        root.setBackgroundColor(Color.TRANSPARENT);

        // Header over Air (no opaque nav bar background)
        LinearLayout headerRow = new LinearLayout(this);
        headerRow.setOrientation(LinearLayout.HORIZONTAL);
        headerRow.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams headerParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
        );
        headerParams.bottomMargin = dp(20);
        headerRow.setLayoutParams(headerParams);

        LinearLayout titleColumn = new LinearLayout(this);
        titleColumn.setOrientation(LinearLayout.VERTICAL);
        titleColumn.setLayoutParams(new LinearLayout.LayoutParams(
                0,
                LinearLayout.LayoutParams.WRAP_CONTENT,
                1f
        ));

        TextView eyebrow = new TextView(this);
        eyebrow.setText("BLE 显示器伴侣");
        eyebrow.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        eyebrow.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        eyebrow.setTextColor(COLOR_TITANIUM);
        titleColumn.addView(eyebrow);

        TextView title = new TextView(this);
        title.setText("MiDisplay BLE");
        title.setTextSize(TypedValue.COMPLEX_UNIT_SP, 32);
        title.setTypeface(Typeface.create("sans-serif", Typeface.BOLD));
        title.setTextColor(COLOR_INK);
        title.setPadding(0, dp(2), 0, 0);
        titleColumn.addView(title);
        headerRow.addView(titleColumn);

        statusBadge = new LinearLayout(this);
        statusBadge.setOrientation(LinearLayout.HORIZONTAL);
        statusBadge.setGravity(Gravity.CENTER_VERTICAL);
        statusBadge.setPadding(dp(14), dp(8), dp(14), dp(8));

        statusBadgeDot = new View(this);
        LinearLayout.LayoutParams dotParams = new LinearLayout.LayoutParams(dp(8), dp(8));
        dotParams.rightMargin = dp(8);
        statusBadgeDot.setLayoutParams(dotParams);
        statusBadge.addView(statusBadgeDot);

        statusBadgeText = new TextView(this);
        statusBadgeText.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        statusBadgeText.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        statusBadge.addView(statusBadgeText);
        headerRow.addView(statusBadge);

        root.addView(headerRow);

        // Content Card (26dp radius, 14dp padding -> 12dp concentric inner tiles)
        LinearLayout statusCard = new LinearLayout(this);
        statusCard.setOrientation(LinearLayout.VERTICAL);
        statusCard.setPadding(dp(14), dp(14), dp(14), dp(14));
        statusCard.setBackground(makeRoundedRect(COLOR_SURFACE, dp(26), COLOR_HAIRLINE, 1));
        LinearLayout.LayoutParams cardParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
        );
        cardParams.bottomMargin = dp(24);
        statusCard.setLayoutParams(cardParams);

        // Concentric inner stat tiles (Device ID & Pairing Token)
        LinearLayout tilesRow = new LinearLayout(this);
        tilesRow.setOrientation(LinearLayout.HORIZONTAL);
        LinearLayout.LayoutParams tilesRowParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
        );
        tilesRowParams.bottomMargin = dp(12);
        tilesRow.setLayoutParams(tilesRowParams);

        deviceIdValue = makeStatValueView();
        LinearLayout deviceTile = makeStatTile("设备 ID", deviceIdValue);
        LinearLayout.LayoutParams leftTileParams = new LinearLayout.LayoutParams(
                0,
                LinearLayout.LayoutParams.WRAP_CONTENT,
                1f
        );
        leftTileParams.rightMargin = dp(10);
        deviceTile.setLayoutParams(leftTileParams);
        tilesRow.addView(deviceTile);

        tokenValue = makeStatValueView();
        LinearLayout tokenTile = makeStatTile("配对 Token", tokenValue);
        LinearLayout.LayoutParams rightTileParams = new LinearLayout.LayoutParams(
                0,
                LinearLayout.LayoutParams.WRAP_CONTENT,
                1f
        );
        tokenTile.setLayoutParams(rightTileParams);
        tilesRow.addView(tokenTile);

        statusCard.addView(tilesRow);

        // Legacy default token warning (Ember on Ember-wash, concentric 12dp)
        legacyTokenBanner = new TextView(this);
        legacyTokenBanner.setText("安全提示：当前为旧版公开的默认 Token，蓝牙范围内任何人都能控制本显示器，建议点击下方按钮生成随机 Token。");
        legacyTokenBanner.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        legacyTokenBanner.setTextColor(COLOR_EMBER);
        legacyTokenBanner.setLineSpacing(0f, 1.25f);
        legacyTokenBanner.setPadding(dp(14), dp(10), dp(14), dp(10));
        legacyTokenBanner.setBackground(makeRoundedRect(COLOR_EMBER_WASH, dp(12), COLOR_EMBER_STROKE, 1));
        LinearLayout.LayoutParams bannerParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT
        );
        bannerParams.bottomMargin = dp(12);
        legacyTokenBanner.setLayoutParams(bannerParams);
        legacyTokenBanner.setVisibility(View.GONE);
        statusCard.addView(legacyTokenBanner);

        statusCard.addView(makeHairlineDivider());

        btPermValue = makeStatusRowValue();
        statusCard.addView(makeStatusRow("蓝牙权限", btPermValue));
        statusCard.addView(makeHairlineDivider());

        accValue = makeStatusRowValue();
        statusCard.addView(makeStatusRow("无障碍保活", accValue));
        statusCard.addView(makeHairlineDivider());

        batteryValue = makeStatusRowValue();
        statusCard.addView(makeStatusRow("电池优化", batteryValue));
        statusCard.addView(makeHairlineDivider());

        hintView = new TextView(this);
        hintView.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        hintView.setTextColor(COLOR_TITANIUM);
        hintView.setLineSpacing(0f, 1.3f);
        hintView.setPadding(dp(6), dp(12), dp(6), dp(4));
        statusCard.addView(hintView);

        root.addView(statusCard);

        // Action section
        TextView actionHeader = new TextView(this);
        actionHeader.setText("控制与权限");
        actionHeader.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        actionHeader.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        actionHeader.setTextColor(COLOR_TITANIUM_2);
        actionHeader.setPadding(dp(4), 0, 0, dp(10));
        root.addView(actionHeader);

        int gap = dp(10);
        grantButton = makeButton("授权蓝牙与通知权限", gap, true, v -> requestMissingPermissions());
        root.addView(grantButton);

        recheckButton = makeButton("重新检测并启动蓝牙服务", gap, false, v -> {
            BleControlService.requestCheck(this);
            refreshUi();
        });
        root.addView(recheckButton);

        root.addView(makeButton("打开无障碍设置（可选，增强待机保活）", gap, false, v -> openAccessibilitySettings()));
        root.addView(makeButton("打开电池优化设置（可选，防止杀后台）", gap, false, v -> openBatterySettings()));
        root.addView(makeButton("生成新的随机配对 Token（已配对的电脑需重新填写）", dp(18), false, v -> confirmRegenerateToken()));

        TextView footer = new TextView(this);
        footer.setText("MiDisplay BLE · 使用遥控器方向键移动焦点，确认键执行操作");
        footer.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        footer.setTextColor(COLOR_TITANIUM_2);
        footer.setPadding(dp(4), 0, 0, 0);
        root.addView(footer);

        ScrollView scroll = new ScrollView(this);
        scroll.setFillViewport(true);
        GradientDrawable airCanvas = new GradientDrawable(
                GradientDrawable.Orientation.TL_BR,
                new int[]{ COLOR_AIR_ICE, COLOR_AIR, COLOR_AIR_SILVER }
        );
        scroll.setBackground(airCanvas);
        scroll.addView(root);
        setContentView(scroll);
    }

    private int dp(float value) {
        return Math.round(value * density);
    }

    private GradientDrawable makeRoundedRect(int fillColor, float radiusPx, int strokeColor, int strokePx) {
        GradientDrawable drawable = new GradientDrawable();
        drawable.setShape(GradientDrawable.RECTANGLE);
        drawable.setColor(fillColor);
        drawable.setCornerRadius(radiusPx);
        if (strokePx > 0) {
            drawable.setStroke(strokePx, strokeColor);
        }
        return drawable;
    }

    private GradientDrawable makeOval(int fillColor) {
        GradientDrawable drawable = new GradientDrawable();
        drawable.setShape(GradientDrawable.OVAL);
        drawable.setColor(fillColor);
        return drawable;
    }

    private StateListDrawable makeCapsuleBackground(boolean primary) {
        float pillRadius = dp(999);
        StateListDrawable states = new StateListDrawable();
        if (primary) {
            states.addState(new int[]{ android.R.attr.state_pressed },
                    makeRoundedRect(COLOR_INK_PRESSED, pillRadius, COLOR_INK, dp(2)));
            states.addState(new int[]{ android.R.attr.state_focused },
                    makeRoundedRect(COLOR_INK, pillRadius, COLOR_TITANIUM, dp(3)));
            states.addState(new int[]{},
                    makeRoundedRect(COLOR_INK_CAPSULE, pillRadius, 0x26FFFFFF, dp(1)));
        } else {
            states.addState(new int[]{ android.R.attr.state_pressed },
                    makeRoundedRect(COLOR_TILE, pillRadius, COLOR_TITANIUM, dp(2)));
            states.addState(new int[]{ android.R.attr.state_focused },
                    makeRoundedRect(Color.WHITE, pillRadius, COLOR_INK, dp(3)));
            states.addState(new int[]{},
                    makeRoundedRect(COLOR_SECONDARY_CAPSULE, pillRadius, COLOR_RIM, dp(1)));
        }
        return states;
    }

    private void applyCapsuleStyle(Button button, boolean primary) {
        button.setBackground(makeCapsuleBackground(primary));
        button.setTextColor(primary ? Color.WHITE : COLOR_INK);
        button.setTypeface(Typeface.create(primary ? "sans-serif-medium" : "sans-serif", Typeface.NORMAL));
    }

    private TextView makeStatValueView() {
        TextView value = new TextView(this);
        value.setTextSize(TypedValue.COMPLEX_UNIT_SP, 24);
        value.setTypeface(Typeface.create("sans-serif-medium", Typeface.BOLD));
        value.setTextColor(COLOR_INK);
        value.setFontFeatureSettings("tnum");
        value.setPadding(0, dp(4), 0, 0);
        return value;
    }

    private LinearLayout makeStatTile(String captionText, TextView valueView) {
        LinearLayout tile = new LinearLayout(this);
        tile.setOrientation(LinearLayout.VERTICAL);
        tile.setPadding(dp(14), dp(12), dp(14), dp(12));
        tile.setBackground(makeRoundedRect(COLOR_TILE, dp(12), COLOR_HAIRLINE, 1));

        TextView caption = new TextView(this);
        caption.setText(captionText);
        caption.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        caption.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        caption.setTextColor(COLOR_TITANIUM);
        tile.addView(caption);
        tile.addView(valueView);
        return tile;
    }

    private TextView makeStatusRowValue() {
        TextView value = new TextView(this);
        value.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        value.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        value.setTextColor(COLOR_INK);
        value.setGravity(Gravity.END);
        return value;
    }

    private LinearLayout makeStatusRow(String labelText, TextView valueView) {
        LinearLayout row = new LinearLayout(this);
        row.setOrientation(LinearLayout.HORIZONTAL);
        row.setGravity(Gravity.CENTER_VERTICAL);
        row.setPadding(dp(6), dp(10), dp(6), dp(10));

        TextView label = new TextView(this);
        label.setText(labelText);
        label.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        label.setTextColor(COLOR_TITANIUM);
        label.setLayoutParams(new LinearLayout.LayoutParams(
                0,
                LinearLayout.LayoutParams.WRAP_CONTENT,
                1f
        ));
        row.addView(label);
        row.addView(valueView);
        return row;
    }

    private View makeHairlineDivider() {
        View divider = new View(this);
        divider.setBackgroundColor(COLOR_HAIRLINE);
        divider.setLayoutParams(new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                Math.max(1, dp(0.5f))
        ));
        return divider;
    }

    private Button makeButton(String label, int bottomGap, boolean primary, View.OnClickListener listener) {
        Button button = new Button(this);
        button.setText(label);
        button.setAllCaps(false);
        button.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        button.setGravity(Gravity.CENTER_VERTICAL | Gravity.START);
        button.setPadding(dp(22), dp(13), dp(22), dp(13));
        button.setMinHeight(dp(48));
        button.setMinWidth(dp(260));
        button.setStateListAnimator(null);
        button.setFocusable(true);
        button.setFocusableInTouchMode(false);
        applyCapsuleStyle(button, primary);
        button.setOnClickListener(listener);
        LinearLayout.LayoutParams params = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT,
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

    private static boolean isHealthyStatus(String status) {
        return status != null && status.contains("运行中");
    }

    private static boolean isErrorStatus(String status) {
        if (status == null) return false;
        return status.contains("失败")
                || status.contains("缺少")
                || status.contains("不可用")
                || status.contains("无法")
                || status.contains("关闭");
    }

    private void refreshUi() {
        boolean btReady = BleControlService.hasBluetoothPermissions(this);
        boolean accEnabled = isAccessibilityEnabled();
        boolean batteryExempt = isBatteryOptimizationIgnored();
        String serviceStatus = BleControlService.status == null ? "未运行" : BleControlService.status;

        grantButton.setVisibility(btReady ? View.GONE : View.VISIBLE);
        if (recheckIsPrimary != btReady) {
            recheckIsPrimary = btReady;
            applyCapsuleStyle(recheckButton, btReady);
        }

        // Semantic status badge: Jade only when online/healthy, Ember only for error/missing permission
        int badgeFg;
        int badgeBg;
        if (btReady && isHealthyStatus(serviceStatus)) {
            badgeFg = COLOR_JADE;
            badgeBg = COLOR_JADE_WASH;
        } else if (!btReady || isErrorStatus(serviceStatus)) {
            badgeFg = COLOR_EMBER;
            badgeBg = COLOR_EMBER_WASH;
        } else {
            badgeFg = COLOR_TITANIUM;
            badgeBg = COLOR_TILE;
        }
        statusBadge.setBackground(makeRoundedRect(badgeBg, dp(999), 0, 0));
        statusBadgeDot.setBackground(makeOval(badgeFg));
        statusBadgeText.setTextColor(badgeFg);
        statusBadgeText.setText(serviceStatus);

        deviceIdValue.setText(formatDeviceId(deviceId(this)));
        String token = token(this);
        tokenValue.setText(token);
        legacyTokenBanner.setVisibility(LEGACY_DEFAULT_TOKEN.equals(token) ? View.VISIBLE : View.GONE);

        btPermValue.setText(btReady ? "已授权" : "未授权（请点击下方按钮允许）");
        btPermValue.setTextColor(btReady ? COLOR_INK : COLOR_EMBER);

        accValue.setText(accEnabled ? "已开启" : "未开启（可选）");
        accValue.setTextColor(accEnabled ? COLOR_INK : COLOR_TITANIUM);

        batteryValue.setText(batteryExempt ? "已忽略省电限制" : "默认（可选关闭）");
        batteryValue.setTextColor(batteryExempt ? COLOR_INK : COLOR_TITANIUM);

        if (btReady) {
            hintView.setText("蓝牙就绪后可直接切回电脑画面（可关闭显示器 Wi-Fi），在电脑端扫描添加此设备 ID 并核对上方 Token 即可自动连接。");
        } else {
            hintView.setText("请使用遥控器允许蓝牙权限，授权后会自动启动蓝牙服务。");
        }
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
            boolean preserveExisting = intent.getBooleanExtra("preserve_existing", false);
            if (preserveExisting) {
                String existing = preferences(context).getString(TOKEN_KEY, null);
                if (isValidToken(existing) && !LEGACY_DEFAULT_TOKEN.equals(existing)) {
                    BleControlService.requestCheck(context);
                    setResultCode(Activity.RESULT_OK);
                    setResultData(deviceId(context) + ":" + existing);
                    return;
                }
            }
            String token = decodeToken(intent.getStringExtra("token_hex"));
            if (token == null || !preferences(context).edit().putString(TOKEN_KEY, token).commit()) {
                setResultCode(Activity.RESULT_CANCELED);
                return;
            }
            BleControlService.requestCheck(context);
            setResultCode(Activity.RESULT_OK);
            // 把设备短 ID（启用 preserve_existing 时附带实际生效 Token）回传给调用方，供电脑端一键配置直接绑定
            setResultData(preserveExisting ? deviceId(context) + ":" + token : deviceId(context));
        }

        private static boolean isValidToken(String token) {
            if (token == null || token.isEmpty()) return false;
            byte[] bytes = token.getBytes(StandardCharsets.UTF_8);
            if (bytes.length == 0 || bytes.length > 113) return false;
            for (byte b : bytes) {
                int value = b & 0xff;
                if (value < 32 || value == 127) return false;
            }
            return true;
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
