/**
 * VolDirectTool — 以 system 身份直调 AudioManager 的音量直写工具。
 *
 * 背景：该固件上 shell 通道的绝对音量写入被阉（cmd media_session --set 假成功，
 * 经 TvService 走 cmd 又因 AppOps 包归属校验抛 SecurityException）。
 * 本工具经 TvService 的 app_process 运行，用 ActivityThread.systemMain()
 * 拿到 system context（包名归属 "android"/uid 1000 合法），直接调用
 * AudioManager.setStreamVolume —— 与小爱同学(voicecontrol)同一条生效路径。
 *
 * 用法：
 *   app_process <cacheDir> VolDirectTool set <stream> <index> [showUi:0|1]
 *   app_process <cacheDir> VolDirectTool mute [showUi:0|1]
 *   app_process <cacheDir> VolDirectTool get
 *   app_process <cacheDir> VolDirectTool source <inputId> [forceStop:0|1]
 * 输出走 logcat，tag = VolDirectTool。
 */
public class VolDirectTool {
    private static final int STREAM_MUSIC = 3;
    private static final int FLAG_SHOW_UI = 1;
    private static final int ADJUST_MUTE = -100;
    private static final int ADJUST_UNMUTE = 100;

    public static void main(String[] args) {
        try {
            log("start argc=" + args.length);
            // app_process 入口线程没有 Looper，创建 AudioManager 会抛
            // "Can't create handler inside thread..."，先准备主 Looper
            Class.forName("android.os.Looper")
                    .getMethod("prepareMainLooper")
                    .invoke(null);
            Class<?> atClass = Class.forName("android.app.ActivityThread");
            Object at = atClass.getMethod("systemMain").invoke(null);
            Object ctx = atClass.getMethod("getSystemContext").invoke(at);

            String cmd = args.length > 0 ? args[0] : "get";
            if ("source".equals(cmd)) {
                int inputId = args.length > 1 ? Integer.parseInt(args[1]) : -1;
                boolean forceStop = args.length > 2 && "1".equals(args[2]);
                if (inputId != 23 && inputId != 24 && inputId != 29 && inputId != 30) {
                    log("SOURCE invalid input=" + inputId);
                    return;
                }
                if (forceStop) {
                    try {
                        Object activityMgr = ctx.getClass()
                                .getMethod("getSystemService", String.class)
                                .invoke(ctx, "activity");
                        if (activityMgr != null) {
                            activityMgr.getClass()
                                    .getMethod("forceStopPackage", String.class)
                                    .invoke(activityMgr, "com.xiaomi.mitv.tvplayer");
                        }
                        Thread.sleep(60L);
                    } catch (Throwable stopErr) {
                        log("SOURCE forceStop warn: " + stopErr);
                    }
                }
                Class<?> intentClass = Class.forName("android.content.Intent");
                Object intent = intentClass.getConstructor(String.class)
                        .newInstance("com.xiaomi.mitv.tvplayer.EXTSRC_PLAY");
                intentClass.getMethod("setClassName", String.class, String.class)
                        .invoke(intent, "com.xiaomi.mitv.tvplayer", "com.xiaomi.mitv.tvplayer.ExternalSourceActivity");
                intentClass.getMethod("putExtra", String.class, int.class)
                        .invoke(intent, "input", inputId);
                intentClass.getMethod("addFlags", int.class)
                        .invoke(intent, 0x10000000); // Intent.FLAG_ACTIVITY_NEW_TASK
                Object atm = Class.forName("android.app.ActivityTaskManager")
                        .getMethod("getService")
                        .invoke(null);
                java.lang.reflect.Method startMethod = null;
                for (java.lang.reflect.Method candidate : atm.getClass().getMethods()) {
                    if (!"startActivity".equals(candidate.getName())) continue;
                    Class<?>[] pts = candidate.getParameterTypes();
                    if ((pts.length == 11 || pts.length == 10)
                            && "android.app.IApplicationThread".equals(pts[0].getName())
                            && pts[1] == String.class) {
                        startMethod = candidate;
                        if (pts.length == 11) break; // Android 11-14 standard 11-arg signature preferred
                    }
                }
                if (startMethod != null) {
                    Class<?>[] pts = startMethod.getParameterTypes();
                    Object[] invokeArgs = new Object[pts.length];
                    invokeArgs[0] = null;        // caller == null -> ATMS uses Binder.getCallingUid() (1000)
                    invokeArgs[1] = "android";   // callingPackage owned by UID 1000
                    for (int i = 2; i < pts.length; i++) {
                        if (pts[i] == intentClass) {
                            invokeArgs[i] = intent;
                        } else if (pts[i] == int.class) {
                            invokeArgs[i] = Integer.valueOf(0);
                        } else if (pts[i] == boolean.class) {
                            invokeArgs[i] = Boolean.FALSE;
                        } else {
                            invokeArgs[i] = null;
                        }
                    }
                    Object result = startMethod.invoke(atm, invokeArgs);
                    log("SOURCE input=" + inputId + " forceStop=" + forceStop + " atmsResult=" + result);
                } else {
                    // Last-resort fallback if reflection didn't find IActivityTaskManager.startActivity
                    Class.forName("android.content.Context")
                            .getMethod("startActivity", intentClass)
                            .invoke(ctx, intent);
                    log("SOURCE input=" + inputId + " forceStop=" + forceStop + " ctxFallback");
                }
                return;
            }

            Object am = ctx.getClass().getMethod("getSystemService", String.class).invoke(ctx, "audio");
            if ("set".equals(cmd)) {
                int stream = args.length > 1 ? Integer.parseInt(args[1]) : STREAM_MUSIC;
                int index = args.length > 2 ? Integer.parseInt(args[2]) : -1;
                int flags = (args.length > 3 && "1".equals(args[3])) ? FLAG_SHOW_UI : 0;
                am.getClass()
                        .getMethod("setStreamVolume", int.class, int.class, int.class)
                        .invoke(am, stream, index, flags);
                if (index > 0) {
                    Object mutedObj = am.getClass().getMethod("isStreamMute", int.class).invoke(am, stream);
                    if (Boolean.TRUE.equals(mutedObj)) {
                        am.getClass()
                                .getMethod("adjustStreamVolume", int.class, int.class, int.class)
                                .invoke(am, stream, ADJUST_UNMUTE, flags);
                    }
                }
                log("SET stream=" + stream + " index=" + index + " flags=" + flags + " invoked");
            } else if ("mute".equals(cmd) || "toggleMute".equals(cmd)) {
                int flags = (args.length > 1 && "1".equals(args[1])) ? FLAG_SHOW_UI : 0;
                Object mutedObj = am.getClass().getMethod("isStreamMute", int.class).invoke(am, STREAM_MUSIC);
                boolean currentlyMuted = Boolean.TRUE.equals(mutedObj);
                int direction = currentlyMuted ? ADJUST_UNMUTE : ADJUST_MUTE;
                am.getClass()
                        .getMethod("adjustStreamVolume", int.class, int.class, int.class)
                        .invoke(am, STREAM_MUSIC, direction, flags);
                log("MUTE before=" + currentlyMuted + " direction=" + direction + " flags=" + flags + " invoked");
            } else {
                Object vol = am.getClass().getMethod("getStreamVolume", int.class).invoke(am, STREAM_MUSIC);
                Object max = am.getClass().getMethod("getStreamMaxVolume", int.class).invoke(am, STREAM_MUSIC);
                log("GET vol=" + vol + " max=" + max);
            }
        } catch (Throwable t) {
            try {
                StringBuilder sb = new StringBuilder("FAIL: ").append(t);
                Throwable c = t.getCause();
                int depth = 0;
                while (c != null && depth < 5) {
                    sb.append(" <- ").append(c);
                    c = c.getCause();
                    depth++;
                }
                Class<?> log = Class.forName("android.util.Log");
                log.getMethod("e", String.class, String.class)
                        .invoke(null, "VolDirectTool", sb.toString());
            } catch (Exception ignore) {
                // logcat 本身不可用时静默
            }
        }
    }

    private static void log(String msg) {
        try {
            Class<?> log = Class.forName("android.util.Log");
            log.getMethod("i", String.class, String.class).invoke(null, "VolDirectTool", msg);
        } catch (Exception ignore) {
            // 无 logcat 环境时静默
        }
    }
}
