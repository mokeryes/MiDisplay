import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.lang.reflect.Method;
import java.nio.charset.StandardCharsets;

/**
 * HpdDirectTool — 以 mitv.service 特权身份读写 MTK EDID 版本寄存器的原子租约 HPD 脉冲工具。
 *
 * 经 TvService 的 app_process 运行：
 *   CLASSPATH=/data/data/mitv.service/cache/HpdDirectTool.jar \
 *     /system/bin/app_process /data/data/mitv.service/cache HpdDirectTool <subcmd> ...
 *
 * 支持子命令：
 *   hold <hdmi|dp> [leaseMs]    // 租约翻转寄存器并保持 leaseMs（500..15000，默认 8000），支持提前 release 与接管，finally 强保证还原
 *   release <hdmi|dp>           // 提前释放租约；若 hold 进程已异常死亡则亲自还原寄存器并清理状态文件
 *   pulse <hdmi|dp> [holdMs]    // 原子翻转保持 holdMs（300..5000，默认 800）后自动写回原值
 */
public class HpdDirectTool {
    private static final String TAG = "HpdDirectTool";
    private static final String CACHE_DIR = "/data/data/mitv.service/cache";
    private static final String PIC_MODE_ACTION = "com.xiaomi.mitv.action.PIC_MODE_CHANGED";
    private static final String HDMI_EDID_KEY = "g_fusion_picture__hdmi_edid_version";
    private static final String DP_EDID_KEY = "g_fusion_picture__dp_edid_version";
    private static final int MIN_REG_VAL = 0;
    private static final int MAX_REG_VAL = 10;
    private static final int HOLD_MIN_MS = 500;
    private static final int HOLD_MAX_MS = 15000;
    private static final int HOLD_DEFAULT_MS = 8000;
    private static final int PULSE_MIN_MS = 300;
    private static final int PULSE_MAX_MS = 5000;
    private static final int PULSE_DEFAULT_MS = 800;
    private static final long HOLD_POLL_MS = 100L;
    private static final long RELEASE_WAIT_MS = 350L;
    private static final long RELEASE_POLL_MS = 50L;

    private static Object systemContext;
    private static boolean contextAttempted;

    private static final class TvNativeBridge {
        final Method getMethod;
        final Method setMethod;

        TvNativeBridge(Method getMethod, Method setMethod) {
            this.getMethod = getMethod;
            this.setMethod = setMethod;
        }

        int get(String key) throws Exception {
            Object raw = getMethod.invoke(null, -1, key);
            if (!(raw instanceof Integer)) {
                throw new IllegalStateException("getConfigValue_native returned non-integer for " + key + ": " + raw);
            }
            return (Integer) raw;
        }

        void set(String key, int value) throws Exception {
            setMethod.invoke(null, -1, key, value, 3);
            sendPicModeBroadcast();
        }
    }

    public static void main(String[] args) {
        if (args == null || args.length < 2) {
            logError("usage: HpdDirectTool <hold|release|pulse> <hdmi|dp> [durationMs]");
            System.exit(1);
            return;
        }
        String subcmd = args[0];
        String mode = args[1];
        String key = resolveKey(mode);
        if (key == null) {
            logError("invalid mode: " + mode);
            System.exit(1);
            return;
        }

        try {
            if ("hold".equals(subcmd)) {
                int leaseMs = parseDuration(args, 2, HOLD_DEFAULT_MS, HOLD_MIN_MS, HOLD_MAX_MS);
                doHold(mode, key, leaseMs);
            } else if ("pulse".equals(subcmd)) {
                int holdMs = parseDuration(args, 2, PULSE_DEFAULT_MS, PULSE_MIN_MS, PULSE_MAX_MS);
                doHold(mode, key, holdMs);
            } else if ("release".equals(subcmd)) {
                doRelease(mode, key);
            } else {
                logError("unknown subcmd: " + subcmd);
                System.exit(1);
            }
        } catch (Throwable t) {
            logError("FAIL(" + subcmd + " " + mode + "): " + describe(t));
            System.exit(1);
        }
    }

    private static String resolveKey(String mode) {
        if ("hdmi".equals(mode)) return HDMI_EDID_KEY;
        if ("dp".equals(mode)) return DP_EDID_KEY;
        return null;
    }

    private static int computeAltVal(String mode, int origVal) {
        if ("hdmi".equals(mode)) {
            return (origVal > 0) ? 0 : 1;
        }
        return (origVal >= 2) ? 1 : 2;
    }

    private static int parseDuration(String[] args, int index, int defaultMs, int minMs, int maxMs) {
        if (args.length <= index) return defaultMs;
        int parsed = Integer.parseInt(args[index]);
        if (parsed < minMs) return minMs;
        if (parsed > maxMs) return maxMs;
        return parsed;
    }

    private static void doHold(String mode, String key, int durationMs) throws Exception {
        TvNativeBridge tv = loadTvNative();
        File origFile = origFile(mode);
        File lockFile = lockFile(mode);

        // 幂等原值保护：如果 origFile 已存在且含合法整数（0..10），直接沿用，绝不把上一轮尚未还原的临时值当成原值覆盖。
        Integer persistedOrig = readValidInt(origFile);
        int origVal;
        if (persistedOrig != null) {
            origVal = persistedOrig;
            log("reusing persisted origVal=" + origVal + " for " + mode);
        } else {
            origVal = tv.get(key);
            if (!isValidRegVal(origVal)) {
                throw new IllegalStateException("invalid origVal read from " + key + ": " + origVal);
            }
            writeFileAtomic(origFile, Integer.toString(origVal));
            log("saved origVal=" + origVal + " for " + mode);
        }

        int altVal = computeAltVal(mode, origVal);
        String token = Long.toString(System.nanoTime());
        writeFileAtomic(lockFile, token);

        boolean superseded = false;
        try {
            tv.set(key, altVal);
            log("hold engaged mode=" + mode + " orig=" + origVal + " alt=" + altVal + " durationMs=" + durationMs);

            long deadlineNs = System.nanoTime() + durationMs * 1_000_000L;
            while (true) {
                long remainingNs = deadlineNs - System.nanoTime();
                if (remainingNs <= 0L) break;

                long sleepMs = remainingNs / 1_000_000L;
                if (sleepMs > HOLD_POLL_MS) sleepMs = HOLD_POLL_MS;
                if (sleepMs < 1L) sleepMs = 1L;
                try {
                    Thread.sleep(sleepMs);
                } catch (InterruptedException interrupted) {
                    Thread.currentThread().interrupt();
                    break;
                }

                if (!lockFile.exists()) {
                    log("lock released early for " + mode);
                    break;
                }
                String currentToken = readTrimmed(lockFile);
                if (currentToken == null) {
                    log("lock removed early for " + mode);
                    break;
                }
                if (!token.equals(currentToken)) {
                    superseded = true;
                    log("hold superseded by newer lease for " + mode);
                    break;
                }
            }
        } finally {
            if (!superseded) {
                String currentToken = readTrimmed(lockFile);
                if (currentToken != null && !token.equals(currentToken)) {
                    superseded = true;
                    log("hold superseded before restore for " + mode);
                }
            }
            if (!superseded) {
                Integer latestOrig = readValidInt(origFile);
                int restoreVal = (latestOrig != null) ? latestOrig : origVal;
                try {
                    tv.set(key, restoreVal);
                    log("restored mode=" + mode + " " + key + "=" + restoreVal);
                } catch (Throwable restoreError) {
                    logError("failed to restore " + mode + ": " + describe(restoreError));
                }
                String finalToken = readTrimmed(lockFile);
                if (finalToken == null || token.equals(finalToken)) {
                    deleteQuietly(lockFile);
                    deleteQuietly(origFile);
                }
            }
        }
    }

    private static void doRelease(String mode, String key) throws Exception {
        File origFile = origFile(mode);
        File lockFile = lockFile(mode);

        boolean hadLock = lockFile.exists();
        if (hadLock) {
            deleteQuietly(lockFile);
            long deadlineNs = System.nanoTime() + RELEASE_WAIT_MS * 1_000_000L;
            while (origFile.exists()) {
                long remainingNs = deadlineNs - System.nanoTime();
                if (remainingNs <= 0L) break;
                long sleepMs = remainingNs / 1_000_000L;
                if (sleepMs > RELEASE_POLL_MS) sleepMs = RELEASE_POLL_MS;
                if (sleepMs < 1L) sleepMs = 1L;
                try {
                    Thread.sleep(sleepMs);
                } catch (InterruptedException interrupted) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
            if (!origFile.exists()) {
                log("release completed via active hold process for " + mode);
                return;
            }
        }

        if (origFile.exists()) {
            Integer origVal = readValidInt(origFile);
            if (origVal != null) {
                TvNativeBridge tv = loadTvNative();
                tv.set(key, origVal);
                log("release directly restored mode=" + mode + " " + key + "=" + origVal);
            } else {
                logWarn("origFile corrupt during release for " + mode + ", cleaning up");
            }
            deleteQuietly(origFile);
            deleteQuietly(lockFile);
            return;
        }

        log("release noop (no active lease) for " + mode);
    }

    private static TvNativeBridge loadTvNative() throws Exception {
        ClassLoader loader = (ClassLoader) Class.forName("dalvik.system.PathClassLoader")
                .getConstructor(String.class, String.class, ClassLoader.class)
                .newInstance(
                        "/system/framework/mitvmiddlewareimpl.jar:/system_ext/priv-app/TvServices/TvServices.apk",
                        "/vendor/lib64:/system/lib64:/system_ext/lib64",
                        ClassLoader.getSystemClassLoader()
                );
        Class<?> tvNative = loader.loadClass("com.mediatek.twoworlds.tv.TVNative");
        Method getMethod = tvNative.getDeclaredMethod("getConfigValue_native", int.class, String.class);
        getMethod.setAccessible(true);
        Method setMethod = tvNative.getDeclaredMethod("setConfigValue_native", int.class, String.class, int.class, int.class);
        setMethod.setAccessible(true);
        return new TvNativeBridge(getMethod, setMethod);
    }

    private static Object getSystemContext() {
        if (contextAttempted) return systemContext;
        contextAttempted = true;
        try {
            Class<?> looperClass = Class.forName("android.os.Looper");
            Object mainLooper = looperClass.getMethod("getMainLooper").invoke(null);
            if (mainLooper == null) {
                looperClass.getMethod("prepareMainLooper").invoke(null);
            }
            Class<?> atClass = Class.forName("android.app.ActivityThread");
            Object at = atClass.getMethod("systemMain").invoke(null);
            systemContext = atClass.getMethod("getSystemContext").invoke(at);
        } catch (Throwable t) {
            logWarn("initSystemContext failed: " + describe(t));
            systemContext = null;
        }
        return systemContext;
    }

    private static void sendPicModeBroadcast() {
        try {
            Object ctx = getSystemContext();
            if (ctx != null) {
                Class<?> intentClass = Class.forName("android.content.Intent");
                Object intent = intentClass.getConstructor(String.class).newInstance(PIC_MODE_ACTION);
                intentClass.getMethod("putExtra", String.class, int.class).invoke(intent, "picmode", 7);
                ctx.getClass().getMethod("sendBroadcast", intentClass).invoke(ctx, intent);
                return;
            }
        } catch (Throwable t) {
            logWarn("reflect sendBroadcast failed, falling back to am: " + describe(t));
        }
        try {
            Process p = Runtime.getRuntime().exec(new String[]{
                    "/system/bin/am", "broadcast", "-a", PIC_MODE_ACTION, "--ei", "picmode", "7"
            });
            p.waitFor();
        } catch (Throwable t) {
            logWarn("am broadcast fallback failed: " + describe(t));
        }
    }

    private static File origFile(String mode) {
        return new File(CACHE_DIR, ".hpd_orig_" + mode);
    }

    private static File lockFile(String mode) {
        return new File(CACHE_DIR, ".hpd_lock_" + mode);
    }

    private static boolean isValidRegVal(int value) {
        return value >= MIN_REG_VAL && value <= MAX_REG_VAL;
    }

    private static Integer readValidInt(File file) {
        String text = readTrimmed(file);
        if (text == null || text.isEmpty()) return null;
        try {
            int val = Integer.parseInt(text);
            return isValidRegVal(val) ? val : null;
        } catch (NumberFormatException ignored) {
            return null;
        }
    }

    private static String readTrimmed(File file) {
        if (!file.exists()) return null;
        FileInputStream in = null;
        try {
            in = new FileInputStream(file);
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[128];
            int n;
            while ((n = in.read(buf)) != -1) {
                out.write(buf, 0, n);
                if (out.size() > 1024) break;
            }
            return new String(out.toByteArray(), StandardCharsets.UTF_8).trim();
        } catch (IOException ignored) {
            return null;
        } finally {
            if (in != null) {
                try {
                    in.close();
                } catch (IOException ignored) {
                }
            }
        }
    }

    private static void writeFileAtomic(File target, String content) throws IOException {
        File parent = target.getParentFile();
        if (parent != null && !parent.exists()) {
            parent.mkdirs();
        }
        byte[] bytes = content.getBytes(StandardCharsets.UTF_8);
        File tmp = new File(parent, target.getName() + ".tmp." + System.nanoTime());
        boolean renamed = false;
        try {
            FileOutputStream out = new FileOutputStream(tmp);
            try {
                out.write(bytes);
                out.getFD().sync();
            } finally {
                out.close();
            }
            renamed = tmp.renameTo(target);
        } catch (IOException ignored) {
            deleteQuietly(tmp);
        }
        if (!renamed) {
            deleteQuietly(tmp);
            FileOutputStream out = new FileOutputStream(target);
            try {
                out.write(bytes);
            } finally {
                out.close();
            }
        }
    }

    private static void deleteQuietly(File file) {
        try {
            if (file.exists()) {
                file.delete();
            }
        } catch (Throwable ignored) {
        }
    }

    private static String describe(Throwable t) {
        StringBuilder sb = new StringBuilder().append(t);
        Throwable c = t.getCause();
        int depth = 0;
        while (c != null && depth < 5) {
            sb.append(" <- ").append(c);
            c = c.getCause();
            depth++;
        }
        return sb.toString();
    }

    private static void log(String msg) {
        try {
            Class<?> log = Class.forName("android.util.Log");
            log.getMethod("i", String.class, String.class).invoke(null, TAG, msg);
        } catch (Exception ignore) {
        }
    }

    private static void logWarn(String msg) {
        try {
            Class<?> log = Class.forName("android.util.Log");
            log.getMethod("w", String.class, String.class).invoke(null, TAG, msg);
        } catch (Exception ignore) {
        }
    }

    private static void logError(String msg) {
        try {
            Class<?> log = Class.forName("android.util.Log");
            log.getMethod("e", String.class, String.class).invoke(null, TAG, msg);
        } catch (Exception ignore) {
        }
    }
}
