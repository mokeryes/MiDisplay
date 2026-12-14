package com.monitorswitch.ble;

import android.Manifest;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattDescriptor;
import android.bluetooth.BluetoothGattServer;
import android.bluetooth.BluetoothGattServerCallback;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.BluetoothStatusCodes;
import android.bluetooth.le.AdvertiseData;
import android.bluetooth.le.AdvertisingSet;
import android.bluetooth.le.AdvertisingSetCallback;
import android.bluetooth.le.AdvertisingSetParameters;
import android.bluetooth.le.BluetoothLeAdvertiser;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.content.pm.ServiceInfo;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.ParcelUuid;
import android.os.SystemClock;
import android.util.Log;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.HashMap;
import java.util.List;
import java.util.Map;
import java.util.UUID;

public final class BleControlService extends Service {
    private static final String TAG = "MonitorSwitchBLE";
    private static final String CHANNEL = "ble_control";
    private static final UUID SERVICE = UUID.fromString("7E3A0001-9B4C-4F12-A8D5-6C1E2B3A4D00");
    private static final UUID COMMAND = UUID.fromString("7E3A0002-9B4C-4F12-A8D5-6C1E2B3A4D00");
    private static final UUID RESPONSE = UUID.fromString("7E3A0003-9B4C-4F12-A8D5-6C1E2B3A4D00");
    private static final UUID CCCD = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb");
    private static final int MAX_COMMAND_BYTES = 119;
    private static final int MAX_PENDING_REPLIES = 64;
    private static final int MAX_BLE_SESSIONS = 4;
    private static final long RESUME_ADV_DELAY_MS = 350;
    private static final long START_TIMEOUT_MS = 8_000;
    private static final long JAR_RETRY_MS = 60_000;
    /** AUTH 防爆破：全局累计失败达到上限后整体锁定一段时间（BLE 地址可随意伪造，按设备计数无意义）。 */
    private static final int AUTH_FAILURE_LIMIT = 5;
    private static final long AUTH_LOCKOUT_MS = 30_000;
    private static final long AUTH_KICK_DELAY_MS = 500;
    private static final AdvertiseData SERVICE_DATA = new AdvertiseData.Builder()
            .addServiceUuid(new ParcelUuid(SERVICE)).build();
    private static final byte[] UNAUTHORIZED = reply("AUTH", "unauthorized", null);

    static volatile String status = "未运行";
    private volatile boolean destroyed;
    private boolean foreground;
    private HandlerThread thread;
    private Handler worker;
    private BluetoothManager bluetooth;
    private MonitorController monitor;
    private boolean jarsReady;
    private long jarsAttemptAt;
    private byte[] token;
    private int authFailures;
    private long authLockedUntil;
    private String deviceId;
    private byte[] deviceIdBytes;
    private BluetoothGattServer gatt;
    private GattEvents gattEvents;
    private BluetoothGattCharacteristic response;
    private boolean serviceReady;
    private BluetoothLeAdvertiser advertiser;
    private AdvertisingEvents advertisingEvents;
    private AdvertisingSet advertisingSet;
    private boolean omitScanResponse;

    private final Map<BluetoothDevice, Session> sessions = new HashMap<>();
    private final ArrayDeque<Reply> replies = new ArrayDeque<>();
    private boolean notifying;
    private boolean advertisingResumePending;
    private final Runnable resumeAdvertising = () -> {
        advertisingResumePending = false;
        if (!destroyed && gatt != null && serviceReady
                && advertisingEvents == null && sessions.size() < MAX_BLE_SESSIONS) {
            checkHealth(false);
        }
    };

    private static final class Session {
        final BluetoothDevice device;
        final ByteArrayOutputStream input = new ByteArrayOutputStream(MAX_COMMAND_BYTES);
        int mtu = 23;
        boolean authorized;
        /** 本连接已有一次 AUTH 失败，等待被断开；期间不再受理任何 AUTH。 */
        boolean authRejected;
        boolean subscribed;
        byte[] lastReply = UNAUTHORIZED;

        Session(BluetoothDevice device) {
            this.device = device;
        }
    }

    private static final class Reply {
        final Session session;
        final byte[] bytes;
        final Runnable timeout;
        int sent;
        int retries;

        Reply(Session session, byte[] bytes, Runnable timeout) {
            this.session = session;
            this.bytes = bytes;
            this.timeout = timeout;
        }
    }

    static boolean hasBluetoothPermissions(Context context) {
        return context.checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED
                && context.checkSelfPermission(Manifest.permission.BLUETOOTH_ADVERTISE) == PackageManager.PERMISSION_GRANTED;
    }

    static void requestCheck(Context context) {
        if (!hasBluetoothPermissions(context)) {
            status = "缺少蓝牙权限";
            return;
        }
        try {
            context.startForegroundService(new Intent(context, BleControlService.class));
        } catch (IllegalStateException | SecurityException error) {
            Log.w(TAG, "Android 未允许启动蓝牙前台服务", error);
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        bluetooth = getSystemService(BluetoothManager.class);
        monitor = new MonitorController(this);
        thread = new HandlerThread("MiDisplay BLE");
        thread.start();
        worker = new Handler(thread.getLooper());

        IntentFilter wake = new IntentFilter(Intent.ACTION_SCREEN_ON);
        wake.addAction(Intent.ACTION_USER_PRESENT);
        wake.addAction(Intent.ACTION_DREAMING_STOPPED);
        wake.addAction("android.intent.action.DOCK_IDLE_EXIT");
        wake.addAction(BluetoothAdapter.ACTION_STATE_CHANGED);
        registerReceiver(wakeReceiver, wake, Context.RECEIVER_EXPORTED);
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (!hasBluetoothPermissions(this)) {
            status = "缺少蓝牙权限";
            stopSelf();
            return START_NOT_STICKY;
        }
        if (!foreground) {
            NotificationManager notifications = getSystemService(NotificationManager.class);
            notifications.createNotificationChannel(new NotificationChannel(
                    CHANNEL, "MiDisplay BLE", NotificationManager.IMPORTANCE_LOW));
            Notification notification = new Notification.Builder(this, CHANNEL)
                    .setSmallIcon(android.R.drawable.stat_sys_data_bluetooth)
                    .setContentTitle("MiDisplay BLE")
                    .setContentText("显示器蓝牙控制服务")
                    .setOngoing(true)
                    .build();
            try {
                startForeground(1, notification, ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE);
            } catch (SecurityException | IllegalStateException error) {
                status = "蓝牙前台服务无法启动";
                stopSelf();
                return START_NOT_STICKY;
            }
            foreground = true;
            BootReceiver.scheduleCheck(this);
        }
        worker.post(() -> checkHealth(true));
        return START_STICKY;
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public void onDestroy() {
        destroyed = true;
        unregisterReceiver(wakeReceiver);
        worker.post(() -> {
            closeGatt();
            worker.removeCallbacksAndMessages(null);
            if (foreground) status = "未运行";
            thread.quitSafely();
        });
        super.onDestroy();
    }

    private final class WakeReceiver extends BroadcastReceiver {
        @Override
        public void onReceive(Context context, Intent intent) {
            if (foreground) worker.post(() -> checkHealth(true));
        }
    }

    private final WakeReceiver wakeReceiver = new WakeReceiver();

    /** worker 线程初始化：一次性部署内置 JAR（失败时按分钟重试），并在启动/唤醒时写入待机保护位。 */
    private void prepareMonitor() {
        long now = SystemClock.elapsedRealtime();
        if (!jarsReady && (jarsAttemptAt == 0 || now - jarsAttemptAt >= JAR_RETRY_MS)) {
            jarsAttemptAt = now;
            try {
                jarsReady = monitor.predeployJars();
            } catch (RuntimeException error) {
                jarsReady = false;
                Log.w(TAG, "预部署内置工具失败", error);
            }
            if (!jarsReady) Log.w(TAG, "内置 MtkDirectTool/VolDirectTool/HpdDirectTool 部署失败，硬件直写可能不可用");
        }
        monitor.ensureStandbyProtection();
    }

    private void checkHealth(boolean probeAdvertising) {
        if (destroyed) return;
        prepareMonitor();
        try {
            deviceId = MainActivity.deviceId(this);
            deviceIdBytes = MainActivity.deviceIdBytes(this);
            byte[] updated = MainActivity.token(this).getBytes(StandardCharsets.UTF_8);
            if (!Arrays.equals(token, updated)) {
                token = updated;
                if (!sessions.isEmpty()) closeGatt();
            }
            BluetoothAdapter adapter = bluetooth.getAdapter();
            if (adapter == null || !adapter.isEnabled()) {
                closeGatt();
                status = adapter == null ? "蓝牙不可用" : "蓝牙已关闭";
                return;
            }
            if (serviceReady && gatt.getService(SERVICE) == null) closeGatt();
            if (gatt == null) {
                openGatt();
            } else if (serviceReady && advertisingEvents == null) {
                startAdvertising(adapter);
            } else if (probeAdvertising && advertisingSet != null) {
                advertisingEvents.probe();
            }
        } catch (IllegalStateException | SecurityException error) {
            closeGatt();
            status = "蓝牙不可用";
            Log.w(TAG, "BLE 检查失败", error);
        }
    }

    private void openGatt() {
        status = "正在启动 GATT";
        GattEvents events = new GattEvents();
        gattEvents = events;
        gatt = bluetooth.openGattServer(this, events);
        if (gatt == null) {
            handleGattFailure();
            return;
        }
        BluetoothGattService service = new BluetoothGattService(SERVICE, BluetoothGattService.SERVICE_TYPE_PRIMARY);
        service.addCharacteristic(new BluetoothGattCharacteristic(COMMAND,
                BluetoothGattCharacteristic.PROPERTY_WRITE | BluetoothGattCharacteristic.PROPERTY_WRITE_NO_RESPONSE,
                BluetoothGattCharacteristic.PERMISSION_WRITE));
        response = new BluetoothGattCharacteristic(RESPONSE,
                BluetoothGattCharacteristic.PROPERTY_READ | BluetoothGattCharacteristic.PROPERTY_NOTIFY,
                BluetoothGattCharacteristic.PERMISSION_READ);
        response.addDescriptor(new BluetoothGattDescriptor(CCCD,
                BluetoothGattDescriptor.PERMISSION_READ | BluetoothGattDescriptor.PERMISSION_WRITE));
        service.addCharacteristic(response);
        if (!gatt.addService(service)) {
            handleGattFailure();
            return;
        }
        worker.postDelayed(() -> {
            if (gattEvents == events && !serviceReady) handleGattFailure();
        }, START_TIMEOUT_MS);
    }

    private void handleGattFailure() {
        closeGatt();
        status = "GATT 启动失败";
    }

    private void startAdvertising(BluetoothAdapter adapter) {
        worker.removeCallbacks(resumeAdvertising);
        advertisingResumePending = false;
        advertiser = adapter.getBluetoothLeAdvertiser();
        if (advertiser == null) {
            status = "BLE 广播不可用";
            return;
        }
        status = "正在启动广播";
        AdvertisingEvents events = new AdvertisingEvents();
        advertisingEvents = events;
        AdvertisingSetParameters parameters = new AdvertisingSetParameters.Builder()
                .setLegacyMode(true)
                .setConnectable(true)
                .setScannable(true)
                .setInterval(AdvertisingSetParameters.INTERVAL_MEDIUM)
                .build();
        AdvertiseData scanResponse = (omitScanResponse || deviceIdBytes == null) ? null
                : new AdvertiseData.Builder()
                        .addServiceData(new ParcelUuid(SERVICE), deviceIdBytes)
                        .build();
        advertiser.startAdvertisingSet(parameters, SERVICE_DATA, scanResponse, null, null, 0, 0, events, worker);
        worker.postDelayed(() -> {
            if (advertisingEvents == events && advertisingSet == null) advertisingLost("BLE 广播启动超时");
        }, START_TIMEOUT_MS);
    }

    private void advertisingLost(String message) {
        stopAdvertising();
        status = message;
    }

    private void scheduleAdvertisingResume() {
        if (destroyed || gatt == null || !serviceReady
                || advertisingEvents != null || sessions.size() >= MAX_BLE_SESSIONS
                || advertisingResumePending) {
            return;
        }
        advertisingResumePending = true;
        worker.postDelayed(resumeAdvertising, RESUME_ADV_DELAY_MS);
    }

    private void stopAdvertising() {
        AdvertisingEvents previous = advertisingEvents;
        advertisingEvents = null;
        advertisingSet = null;
        BluetoothLeAdvertiser previousAdvertiser = advertiser;
        advertiser = null;
        if (previous != null) {
            try {
                previousAdvertiser.stopAdvertisingSet(previous);
            } catch (IllegalStateException | SecurityException ignored) {}
        }
    }

    private void closeGatt() {
        worker.removeCallbacks(resumeAdvertising);
        advertisingResumePending = false;
        stopAdvertising();
        BluetoothGattServer previous = gatt;
        gatt = null;
        gattEvents = null;
        response = null;
        serviceReady = false;
        sessions.clear();
        replies.clear();
        notifying = false;
        if (previous != null) {
            try {
                previous.close();
            } catch (IllegalStateException | SecurityException ignored) {}
        }
    }

    private final class AdvertisingEvents extends AdvertisingSetCallback {
        private boolean awaitingDataResult;
        private long lastProbe;

        void probe() {
            long now = SystemClock.elapsedRealtime();
            if (awaitingDataResult || (lastProbe != 0 && now - lastProbe < 5_000)) return;
            lastProbe = now;
            awaitingDataResult = true;
            // Confirm the controller still accepts updates without stopping an active advertisement.
            advertisingSet.setAdvertisingData(SERVICE_DATA);
            worker.postDelayed(() -> {
                if (advertisingEvents == this && awaitingDataResult && lastProbe == now) recoverAdvertising();
            }, START_TIMEOUT_MS);
        }

        private void recoverAdvertising() {
            advertisingLost("BLE 广播检查失败");
            checkHealth(false);
        }

        @Override
        public void onAdvertisingSetStarted(AdvertisingSet set, int txPower, int result) {
            if (advertisingEvents != this || destroyed) return;
            if (result == ADVERTISE_SUCCESS && set != null) {
                advertisingSet = set;
                status = "蓝牙广播运行中";
            } else if (result == ADVERTISE_FAILED_DATA_TOO_LARGE && !omitScanResponse) {
                omitScanResponse = true;
                advertisingLost("BLE 广播回退兼容模式");
                checkHealth(false);
            } else {
                advertisingLost("BLE 广播启动失败 (" + result + ")");
            }
        }

        @Override
        public void onAdvertisingDataSet(AdvertisingSet set, int result) {
            if (advertisingEvents != this || !awaitingDataResult || destroyed) return;
            awaitingDataResult = false;
            if (result != ADVERTISE_SUCCESS) recoverAdvertising();
        }

        @Override
        public void onAdvertisingEnabled(AdvertisingSet set, boolean enable, int result) {
            if (advertisingEvents == this && (!enable || result != ADVERTISE_SUCCESS)) {
                advertisingLost("BLE 广播已停止");
                scheduleAdvertisingResume();
            }
        }

        @Override
        public void onAdvertisingSetStopped(AdvertisingSet set) {
            if (advertisingEvents == this) {
                advertisingLost("BLE 广播已停止");
                scheduleAdvertisingResume();
            }
        }
    }

    private final class GattEvents extends BluetoothGattServerCallback {
        private void dispatch(Runnable action) {
            worker.post(() -> {
                if (gattEvents != this || destroyed) return;
                try {
                    action.run();
                } catch (IllegalStateException | SecurityException error) {
                    handleGattFailure();
                    Log.w(TAG, "GATT 不可用", error);
                }
            });
        }

        @Override
        public void onServiceAdded(int result, BluetoothGattService service) {
            dispatch(() -> {
                if (!SERVICE.equals(service.getUuid()) || result != BluetoothGatt.GATT_SUCCESS) {
                    handleGattFailure();
                    return;
                }
                // The platform returns the registered characteristics with their ATT instance IDs.
                response = service.getCharacteristic(RESPONSE);
                serviceReady = response != null;
                checkHealth(false);
            });
        }

        @Override
        public void onConnectionStateChange(BluetoothDevice device, int result, int state) {
            dispatch(() -> {
                if (result == BluetoothGatt.GATT_SUCCESS && state == BluetoothProfile.STATE_CONNECTED) {
                    sessions.putIfAbsent(device, new Session(device));
                    if (advertisingEvents == null && sessions.size() < MAX_BLE_SESSIONS) {
                        scheduleAdvertisingResume();
                    }
                } else if (state == BluetoothProfile.STATE_DISCONNECTED || result != BluetoothGatt.GATT_SUCCESS) {
                    removeSession(device);
                    if (advertisingEvents == null && sessions.size() < MAX_BLE_SESSIONS) {
                        scheduleAdvertisingResume();
                    }
                }
            });
        }

        @Override
        public void onMtuChanged(BluetoothDevice device, int mtu) {
            dispatch(() -> {
                Session session = sessions.get(device);
                if (session != null) session.mtu = Math.max(23, mtu);
            });
        }

        @Override
        public void onCharacteristicReadRequest(BluetoothDevice device, int id, int offset,
                                                BluetoothGattCharacteristic characteristic) {
            dispatch(() -> {
                Session session = sessions.get(device);
                if (!RESPONSE.equals(characteristic.getUuid()) || session == null) {
                    gatt.sendResponse(device, id, BluetoothGatt.GATT_READ_NOT_PERMITTED, offset, null);
                    return;
                }
                respondToRead(session, id, offset, session.authorized ? session.lastReply : UNAUTHORIZED);
            });
        }

        @Override
        public void onCharacteristicWriteRequest(BluetoothDevice device, int id,
                BluetoothGattCharacteristic characteristic, boolean prepared, boolean needsResponse,
                int offset, byte[] value) {
            byte[] bytes = value.clone();
            dispatch(() -> {
                Session session = sessions.get(device);
                if (!COMMAND.equals(characteristic.getUuid()) || session == null) {
                    sendWriteResult(device, id, needsResponse, BluetoothGatt.GATT_WRITE_NOT_PERMITTED);
                } else {
                    acceptCommand(session, bytes, id, prepared, needsResponse, offset);
                }
            });
        }

        @Override
        public void onDescriptorReadRequest(BluetoothDevice device, int id, int offset, BluetoothGattDescriptor descriptor) {
            dispatch(() -> {
                Session session = sessions.get(device);
                if (!isResponseCCCD(descriptor) || session == null) {
                    gatt.sendResponse(device, id, BluetoothGatt.GATT_READ_NOT_PERMITTED, offset, null);
                    return;
                }
                respondToRead(session, id, offset, session.subscribed
                        ? BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE : BluetoothGattDescriptor.DISABLE_NOTIFICATION_VALUE);
            });
        }

        @Override
        public void onDescriptorWriteRequest(BluetoothDevice device, int id, BluetoothGattDescriptor descriptor,
                boolean prepared, boolean needsResponse, int offset, byte[] value) {
            byte[] bytes = value.clone();
            dispatch(() -> {
                Session session = sessions.get(device);
                int result = BluetoothGatt.GATT_REQUEST_NOT_SUPPORTED;
                if (session != null && isResponseCCCD(descriptor) && !prepared && offset == 0) {
                    if (Arrays.equals(bytes, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE)) {
                        session.subscribed = true;
                        result = BluetoothGatt.GATT_SUCCESS;
                    } else if (Arrays.equals(bytes, BluetoothGattDescriptor.DISABLE_NOTIFICATION_VALUE)) {
                        session.subscribed = false;
                        result = BluetoothGatt.GATT_SUCCESS;
                    }
                }
                sendWriteResult(device, id, needsResponse, result);
            });
        }

        @Override
        public void onExecuteWrite(BluetoothDevice device, int id, boolean execute) {
            dispatch(() -> sendWriteResult(device, id, true, BluetoothGatt.GATT_REQUEST_NOT_SUPPORTED));
        }

        @Override
        public void onNotificationSent(BluetoothDevice device, int result) {
            dispatch(() -> {
                Reply current = replies.peek();
                if (!notifying || current == null || !current.session.device.equals(device)) return;
                worker.removeCallbacks(current.timeout);
                notifying = false;
                if (result != BluetoothGatt.GATT_SUCCESS) {
                    disconnect(current.session);
                } else {
                    if (current.sent == current.bytes.length) replies.remove();
                    sendNextNotification();
                }
            });
        }
    }

    private static boolean isResponseCCCD(BluetoothGattDescriptor descriptor) {
        return CCCD.equals(descriptor.getUuid()) && RESPONSE.equals(descriptor.getCharacteristic().getUuid());
    }

    private void respondToRead(Session session, int id, int offset, byte[] value) {
        if (offset < 0 || offset > value.length) {
            gatt.sendResponse(session.device, id, BluetoothGatt.GATT_INVALID_OFFSET, offset, null);
            return;
        }
        byte[] chunk = Arrays.copyOfRange(value, offset, Math.min(value.length, offset + session.mtu - 1));
        gatt.sendResponse(session.device, id, BluetoothGatt.GATT_SUCCESS, offset, chunk);
    }

    private void sendWriteResult(BluetoothDevice device, int id, boolean needsResponse, int result) {
        if (needsResponse) gatt.sendResponse(device, id, result, 0, null);
    }

    private void acceptCommand(Session session, byte[] bytes, int id, boolean prepared, boolean needsResponse, int offset) {
        if (prepared || offset != 0) {
            sendWriteResult(session.device, id, needsResponse, BluetoothGatt.GATT_REQUEST_NOT_SUPPORTED);
            return;
        }
        boolean complete = bytes.length > 0 && bytes[bytes.length - 1] == '\n';
        int count = bytes.length - (complete ? 1 : 0);
        if (session.input.size() + count >= MAX_COMMAND_BYTES || count == 0 && !complete) {
            session.input.reset();
            sendWriteResult(session.device, id, needsResponse, BluetoothGatt.GATT_INVALID_ATTRIBUTE_LENGTH);
            return;
        }
        for (int i = 0; i < count; i++) {
            int value = bytes[i] & 0xff;
            if (value < 32 || value == 127) {
                session.input.reset();
                sendWriteResult(session.device, id, needsResponse, BluetoothGatt.GATT_REQUEST_NOT_SUPPORTED);
                return;
            }
        }
        session.input.write(bytes, 0, count);
        sendWriteResult(session.device, id, needsResponse, BluetoothGatt.GATT_SUCCESS);
        if (complete) {
            byte[] line = session.input.toByteArray();
            session.input.reset();
            enqueueReply(session, execute(session, line));
        }
    }

    private byte[] execute(Session session, byte[] line) {
        int split = 0;
        while (split < line.length && line[split] != ' ') split++;
        String command = new String(line, 0, split, StandardCharsets.UTF_8);
        boolean hasArgument = split < line.length;
        byte[] argument = hasArgument ? Arrays.copyOfRange(line, split + 1, line.length) : new byte[0];
        if ("AUTH".equals(command)) {
            long now = SystemClock.elapsedRealtime();
            if (session.authRejected) return UNAUTHORIZED;
            if (now < authLockedUntil) {
                session.authorized = false;
                session.authRejected = true;
                kickLater(session);
                return reply(command, "rate_limited", null);
            }
            session.authorized = MessageDigest.isEqual(token, argument);
            if (session.authorized) {
                authFailures = 0;
            } else {
                session.authRejected = true;
                if (++authFailures >= AUTH_FAILURE_LIMIT) {
                    authFailures = 0;
                    authLockedUntil = now + AUTH_LOCKOUT_MS;
                    Log.w(TAG, "蓝牙 Token 连续验证失败，暂停受理 AUTH " + AUTH_LOCKOUT_MS / 1000 + " 秒");
                }
                // 每条连接只允许尝试一次：回包送达后断开，迫使重连才能再试。
                kickLater(session);
            }
            JSONObject authState = null;
            if (session.authorized && deviceId != null) {
                authState = new JSONObject();
                try {
                    authState.put("deviceId", deviceId);
                } catch (JSONException ignored) {}
            }
            return reply(command, session.authorized ? null : "unauthorized", authState);
        }
        if (!session.authorized) return reply(command, "unauthorized", null);

        JSONObject state = new JSONObject();
        String error;
        try {
            switch (command) {
                case "PING":
                    error = hasArgument ? "invalid_argument" : null;
                    break;
                case "STATE":
                    error = hasArgument ? "invalid_argument" : null;
                    if (error == null) {
                        monitor.addState(state);
                        if (deviceId != null) state.put("deviceId", deviceId);
                    }
                    break;
                case "SOURCE": {
                    int source = integer(argument);
                    int previous = monitor.currentSource();
                    error = monitor.isSupportedSource(source) ? monitor.switchSource(source) : "invalid_argument";
                    monitor.addSource(state);
                    if (error == null && previous != source) {
                        scheduleStateBroadcast(session);
                    }
                    break;
                }
                case "VOLUME":
                    error = handleVolumeCommand(argument);
                    monitor.addAudio(state);
                    if (error == null) {
                        scheduleStateBroadcast(session);
                    }
                    break;
                case "MUTE":
                    error = handleMuteCommand(hasArgument, argument);
                    monitor.addAudio(state);
                    if (error == null) {
                        scheduleStateBroadcast(session);
                    }
                    break;
                case "BACKLIGHT":
                    int level = integer(argument);
                    if (level >= 0 && level <= 100) {
                        error = monitor.setBacklight(level);
                        if (error == null) {
                            state.put("backlight", level);
                            scheduleStateBroadcast(session);
                        }
                    } else {
                        error = "invalid_argument";
                    }
                    break;
                case "PICMODE":
                    int targetMode = parsePictureMode(argument);
                    if (targetMode >= 0) {
                        error = monitor.setPictureMode(targetMode);
                        if (error == null) {
                            monitor.addState(state);
                            scheduleStateBroadcast(session);
                        }
                    } else {
                        error = "invalid_argument";
                    }
                    break;
                case "DIMMING":
                    int dimming = integer(argument);
                    if (dimming >= 0 && dimming <= 3) {
                        error = monitor.setLocalDimming(dimming);
                        if (error == null) {
                            state.put("localDimming", dimming);
                            scheduleStateBroadcast(session);
                        }
                    } else {
                        error = "invalid_argument";
                    }
                    break;
                case "HPD_HOLD":
                    error = handleHpdHoldCommand(argument);
                    break;
                case "HPD_RELEASE":
                    error = handleHpdReleaseCommand(hasArgument, argument);
                    break;
                case "HPD_PULSE":
                    error = handleHpdPulseCommand(argument);
                    break;
                case "PORT_HOST": {
                    boolean[] changed = new boolean[1];
                    error = handlePortHostCommand(argument, changed);
                    if (error == null) {
                        monitor.addPortHosts(state);
                        if (changed[0]) {
                            scheduleStateBroadcast(session);
                        }
                    }
                    break;
                }
                default:
                    error = "unknown_command";
            }
        } catch (JSONException | RuntimeException failure) {
            Log.w(TAG, "无法完成蓝牙指令", failure);
            error = "unavailable";
        }
        return reply(command, error, state);
    }

    private String handleVolumeCommand(byte[] argument) {
        if (argument.length == 0) return "invalid_argument";
        int space = -1;
        for (int i = 0; i < argument.length; i++) {
            if (argument[i] == ' ') {
                space = i;
                break;
            }
        }
        int volume;
        boolean showUi = false;
        if (space < 0) {
            volume = integer(argument);
        } else {
            volume = integer(Arrays.copyOfRange(argument, 0, space));
            int flagLen = argument.length - space - 1;
            if (flagLen != 1) return "invalid_argument";
            byte flag = argument[space + 1];
            if (flag == '1') {
                showUi = true;
            } else if (flag != '0') {
                return "invalid_argument";
            }
        }
        return volume >= 0 && volume <= 100 ? monitor.setVolume(volume, showUi) : "invalid_argument";
    }

    private String handleMuteCommand(boolean hasArgument, byte[] argument) {
        if (!hasArgument) return monitor.toggleMute(false);
        if (argument.length == 1 && (argument[0] == '0' || argument[0] == '1')) {
            return monitor.toggleMute(argument[0] == '1');
        }
        return "invalid_argument";
    }

    private int parsePictureMode(byte[] bytes) {
        if (bytes.length == 0) return -1;
        int raw = integer(bytes);
        if (MonitorController.isValidTargetPictureMode(raw)) return raw;
        String group = new String(bytes, StandardCharsets.UTF_8);
        return monitor.resolveTargetPictureMode(group);
    }

    private String handleHpdHoldCommand(byte[] argument) {
        int space = indexOfSpace(argument);
        if (space <= 0 || space >= argument.length - 1) return "invalid_argument";
        int sourceId = positiveInt(Arrays.copyOfRange(argument, 0, space), 3);
        int leaseMs = positiveInt(Arrays.copyOfRange(argument, space + 1, argument.length), 5);
        if ((sourceId != 0 && !monitor.isSupportedSource(sourceId)) || leaseMs < 500 || leaseMs > 15000) {
            return "invalid_argument";
        }
        return monitor.hpdHold(sourceId, leaseMs);
    }

    private String handleHpdReleaseCommand(boolean hasArgument, byte[] argument) {
        int sourceId = hasArgument ? positiveInt(argument, 3) : 0;
        if (sourceId != 0 && !monitor.isSupportedSource(sourceId)) {
            return "invalid_argument";
        }
        return monitor.hpdRelease(sourceId);
    }

    private String handleHpdPulseCommand(byte[] argument) {
        int space = indexOfSpace(argument);
        if (space <= 0 || space >= argument.length - 1) return "invalid_argument";
        int sourceId = positiveInt(Arrays.copyOfRange(argument, 0, space), 3);
        int holdMs = positiveInt(Arrays.copyOfRange(argument, space + 1, argument.length), 5);
        if ((sourceId != 0 && !monitor.isSupportedSource(sourceId)) || holdMs < 300 || holdMs > 5000) {
            return "invalid_argument";
        }
        return monitor.hpdPulse(sourceId, holdMs);
    }

    private String handlePortHostCommand(byte[] argument, boolean[] changedOut) {
        if (argument.length == 0) return "invalid_argument";
        String text = new String(argument, StandardCharsets.UTF_8);
        int firstSpace = text.indexOf(' ');
        if (firstSpace <= 0 || firstSpace >= text.length() - 1) return "invalid_argument";
        int secondSpace = text.indexOf(' ', firstSpace + 1);
        if (secondSpace <= firstSpace + 1 || secondSpace >= text.length() - 1) return "invalid_argument";
        if (text.indexOf(' ', secondSpace + 1) >= 0) return "invalid_argument";

        String sourceToken = text.substring(0, firstSpace);
        String actionToken = text.substring(firstSpace + 1, secondSpace);
        String hostIdToken = text.substring(secondSpace + 1);

        int source = positiveInt(sourceToken.getBytes(StandardCharsets.UTF_8), 3);
        if (source < 0) return "invalid_argument";

        Boolean changed = "clear".equalsIgnoreCase(actionToken)
                ? monitor.clearPortHost(source, hostIdToken)
                : monitor.claimPortHost(source, actionToken, hostIdToken);
        if (changed == null) return "invalid_argument";
        changedOut[0] = changed;
        return null;
    }

    private void scheduleStateBroadcast(Session origin) {
        worker.post(() -> {
            if (destroyed || gatt == null) return;
            broadcastStateToOthers(origin);
        });
    }

    private void broadcastStateToOthers(Session origin) {
        List<Session> targets = null;
        for (Session other : sessions.values()) {
            if (other != origin && other.authorized && other.subscribed) {
                if (targets == null) targets = new ArrayList<>();
                targets.add(other);
            }
        }
        if (targets == null) return;
        JSONObject state = new JSONObject();
        try {
            monitor.addState(state);
            if (deviceId != null) state.put("deviceId", deviceId);
        } catch (JSONException | RuntimeException failure) {
            Log.w(TAG, "构建跨会话状态广播失败", failure);
            return;
        }
        byte[] payload = reply("STATE", null, state);
        for (Session target : targets) {
            enqueueReply(target, payload);
        }
    }

    private static int indexOfSpace(byte[] bytes) {
        for (int i = 0; i < bytes.length; i++) {
            if (bytes[i] == ' ') return i;
        }
        return -1;
    }

    private static int integer(byte[] bytes) {
        if (bytes.length == 0 || bytes.length > 3) return -1;
        int result = 0;
        for (byte digit : bytes) {
            if (digit < '0' || digit > '9') return -1;
            result = result * 10 + digit - '0';
        }
        return result;
    }

    private static int positiveInt(byte[] bytes, int maxDigits) {
        if (bytes.length == 0 || maxDigits <= 0 || maxDigits > 9 || bytes.length > maxDigits) return -1;
        int result = 0;
        for (byte digit : bytes) {
            if (digit < '0' || digit > '9') return -1;
            result = result * 10 + (digit - '0');
        }
        return result;
    }

    private static byte[] reply(String command, String error, JSONObject state) {
        JSONObject result = state == null ? new JSONObject() : state;
        try {
            result.put("ok", error == null);
            result.put("cmd", command);
            if (error != null) result.put("err", error);
        } catch (JSONException impossible) {
            throw new IllegalStateException(impossible);
        }
        return (result.toString() + "\n").getBytes(StandardCharsets.UTF_8);
    }

    private void enqueueReply(Session session, byte[] bytes) {
        session.lastReply = bytes;
        if (!session.subscribed) return;
        if (replies.size() >= MAX_PENDING_REPLIES) {
            disconnect(session);
            return;
        }
        replies.add(new Reply(session, bytes, () -> disconnect(session)));
        sendNextNotification();
    }

    private void sendNextNotification() {
        if (notifying || gatt == null) return;
        Reply current;
        while ((current = replies.peek()) != null) {
            Session session = current.session;
            if (sessions.get(session.device) != session || !session.subscribed) {
                replies.remove();
                continue;
            }
            int end = Math.min(current.bytes.length, current.sent + session.mtu - 3);
            byte[] packet = Arrays.copyOfRange(current.bytes, current.sent, end);
            int result = gatt.notifyCharacteristicChanged(session.device, response, false, packet);
            if (result == BluetoothStatusCodes.SUCCESS) {
                current.sent = end;
                current.retries = 0;
                notifying = true;
                worker.postDelayed(current.timeout, 2_000);
            } else if (++current.retries <= 3) {
                worker.postDelayed(this::sendNextNotification, 75);
            } else {
                disconnect(session);
            }
            return;
        }
    }

    private void removeSession(BluetoothDevice device) {
        Session removed = sessions.remove(device);
        Reply current = replies.peek();
        if (current != null && current.session == removed) {
            worker.removeCallbacks(current.timeout);
            notifying = false;
        }
        replies.removeIf(reply -> reply.session == removed);
        sendNextNotification();
    }

    private void kickLater(Session session) {
        worker.postDelayed(() -> {
            if (destroyed || gatt == null) return;
            try {
                disconnect(session);
            } catch (IllegalStateException | SecurityException error) {
                Log.w(TAG, "断开未授权连接失败", error);
            }
        }, AUTH_KICK_DELAY_MS);
    }

    private void disconnect(Session session) {
        if (sessions.get(session.device) != session) return;
        gatt.cancelConnection(session.device);
        removeSession(session.device);
    }
}
