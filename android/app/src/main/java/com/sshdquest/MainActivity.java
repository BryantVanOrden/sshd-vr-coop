package com.sshdquest;

import android.content.Context;
import android.os.Build;
import android.os.Bundle;
import android.os.Message;
import android.os.PowerManager;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.net.wifi.WifiManager;
import android.util.Log;
import android.view.Display;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import java.io.File;
import org.libsdl.app.SDLActivity;

public class MainActivity extends SDLActivity {
    private static final String TAG = "SkyRecomp";
    public static final int CMD_HAPTIC_CLICK = 0x8001;
    private static WifiManager.MulticastLock multicastLock;

    // Start this app again in a new process (runtime/main.c rt_restart_app): the stream client and the start screen each need their own. Called from native code.
    public static void restartApp() {
        Context ctx = mSingleton.getApplicationContext();
        android.content.Intent i = ctx.getPackageManager().getLaunchIntentForPackage(ctx.getPackageName());
        if (i != null) ctx.startActivity(android.content.Intent.makeRestartActivityTask(i.getComponent()));
        Runtime.getRuntime().exit(0);
    }

    // Wi-Fi multicast lock: the stream client (runtime/xr/xr_client.c, Quest flavor) must receive the compute host's UDP presence broadcast. Called from native code.
    public static synchronized void setMulticastLock(boolean on) {
        try {
            if (on && multicastLock == null) {
                WifiManager wm = (WifiManager) mSingleton.getApplicationContext().getSystemService(Context.WIFI_SERVICE);
                if (wm != null) {
                    multicastLock = wm.createMulticastLock("sshd-stream");
                    multicastLock.setReferenceCounted(false);
                    multicastLock.acquire();
                }
            } else if (!on && multicastLock != null) {
                multicastLock.release();
                multicastLock = null;
            }
        } catch (Exception e) {
            Log.w(TAG, "multicast lock: " + e);
        }
    }

    // This device hosts a headset (runtime/xr/xr_stream_win.c, Android flat flavor; runtime/platform/linux.c plat_compute_hosting): it goes on in the
    // background and with the screen off. A partial wake lock keeps the CPU running, the Wi-Fi lock (low latency on API 29+, which minSdk 34 always has;
    // the high-performance one as the fallback) and the multicast lock keep the radio awake, GameKeepAlive (a foreground service, notification
    // "Hosting a headset") keeps the process in memory. The native side skips its background pause while isComputeHost(). Everything is released when
    // hosting stops (computeHosting(false)) and when the activity is destroyed. Any thread.
    private static volatile boolean computeHost;
    private static PowerManager.WakeLock hostWake;
    private static WifiManager.WifiLock hostWifi;

    public static boolean isComputeHost() { return computeHost; }

    public static synchronized void computeHosting(boolean on) {
        computeHost = on;
        if (mSingleton == null) return;
        Context ctx = mSingleton.getApplicationContext();
        try {
            if (on) {
                if (hostWake == null) {
                    PowerManager pm = (PowerManager) ctx.getSystemService(Context.POWER_SERVICE);
                    if (pm != null) {
                        hostWake = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "sshdquest:compute");
                        hostWake.setReferenceCounted(false);
                    }
                }
                if (hostWake != null && !hostWake.isHeld()) hostWake.acquire();
                if (hostWifi == null) {
                    WifiManager wm = (WifiManager) ctx.getSystemService(Context.WIFI_SERVICE);
                    if (wm != null) {
                        int mode = Build.VERSION.SDK_INT >= 29 ? WifiManager.WIFI_MODE_FULL_LOW_LATENCY : WifiManager.WIFI_MODE_FULL_HIGH_PERF;
                        hostWifi = wm.createWifiLock(mode, "sshdquest-compute");
                        hostWifi.setReferenceCounted(false);
                    }
                }
                if (hostWifi != null && !hostWifi.isHeld()) hostWifi.acquire();
                setMulticastLock(true);
                GameKeepAlive.ensure(ctx);
            } else {
                if (hostWake != null && hostWake.isHeld()) hostWake.release();
                if (hostWifi != null && hostWifi.isHeld()) hostWifi.release();
                setMulticastLock(false);
                GameKeepAlive.stop(ctx);
            }
            Log.i(TAG, "compute host: " + (on ? "on (wake lock, Wi-Fi low-latency lock, multicast lock, foreground service)" : "off (all released)"));
        } catch (Throwable t) {
            Log.w(TAG, "computeHosting: " + t);
        }
    }

    // How the previous run ended (ApplicationExitInfo; from the sister Breath of the Wild project): a game that vanished with nothing in the log was the
    // system closing the app - for memory or something else. Logged (logcat tag SkyRecomp) at every start.
    private static final String[] EXIT_REASONS = {"unknown", "exit self", "signaled", "low memory", "crash", "native crash",
            "not responding", "initialization failure", "permission change", "excessive resource usage", "user requested",
            "user stopped", "dependency died", "other", "freezer", "package state change", "package updated"};

    private void logLastExit() {
        try {
            if (Build.VERSION.SDK_INT < Build.VERSION_CODES.R) return;
            android.app.ActivityManager am = (android.app.ActivityManager) getSystemService(Context.ACTIVITY_SERVICE);
            java.util.List<android.app.ApplicationExitInfo> l = am.getHistoricalProcessExitReasons(getPackageName(), 0, 1);
            if (l.isEmpty()) return;
            android.app.ApplicationExitInfo e = l.get(0);
            int r = e.getReason();
            Log.i(TAG, String.format(java.util.Locale.ROOT, "the last run ended: %s (reason %d, status %d) at %tF %<tT, pss %d MB, rss %d MB: %s",
                    r >= 0 && r < EXIT_REASONS.length ? EXIT_REASONS[r] : "?", r, e.getStatus(), e.getTimestamp(),
                    e.getPss() / 1024, e.getRss() / 1024, e.getDescription()));
        } catch (Exception ignored) {
        }
    }

    // The system asks apps to give memory back: what was free and what this process holds, in the log
    @Override
    public void onTrimMemory(int level) {
        super.onTrimMemory(level);
        try {
            android.app.ActivityManager am = (android.app.ActivityManager) getSystemService(Context.ACTIVITY_SERVICE);
            android.app.ActivityManager.MemoryInfo info = new android.app.ActivityManager.MemoryInfo();
            am.getMemoryInfo(info);
            android.os.Debug.MemoryInfo process = new android.os.Debug.MemoryInfo();
            android.os.Debug.getMemoryInfo(process);
            Log.w(TAG, "memory pressure level " + level + ": available " + (info.availMem >> 20) + " MB / " + (info.totalMem >> 20)
                    + " MB, low threshold " + (info.threshold >> 20) + " MB, low " + info.lowMemory + ", process PSS " + process.getTotalPss() / 1024 + " MB");
        } catch (Exception e) {
            Log.w(TAG, "memory pressure level " + level + " (details unavailable)");
        }
    }

    @Override
    protected void onDestroy() {
        if (computeHost) computeHosting(false);
        super.onDestroy();
    }

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        final Thread.UncaughtExceptionHandler defaultHandler = Thread.getDefaultUncaughtExceptionHandler();
        Thread.setDefaultUncaughtExceptionHandler(new Thread.UncaughtExceptionHandler() {
            @Override
            public void uncaughtException(Thread thread, Throwable throwable) {
                Log.e(TAG, "FATAL UNCAUGHT JAVA EXCEPTION in thread " + thread.getName(), throwable);
                try {
                    File[] dirs = new File[] { getExternalFilesDir(null), getFilesDir() };
                    for (File d : dirs) {
                        if (d != null) {
                            if (!d.exists()) d.mkdirs();
                            File crashFile = new File(d, "skyrecomp_java_crash.log");
                            java.io.PrintWriter pw = new java.io.PrintWriter(new java.io.FileWriter(crashFile, true));
                            pw.println("=== JAVA UNCAUGHT EXCEPTION ===");
                            pw.println("Date: " + new java.util.Date().toString());
                            pw.println("Thread: " + thread.getName());
                            throwable.printStackTrace(pw);
                            pw.println();
                            pw.flush();
                            pw.close();
                        }
                    }
                } catch (Exception e) {
                    Log.e(TAG, "Failed to write java crash log: " + e.getMessage());
                }
                if (defaultHandler != null) {
                    defaultHandler.uncaughtException(thread, throwable);
                } else {
                    System.exit(1);
                }
            }
        });

        try {
            // Configure display cutout (camera hole punch / notch) to allow true edge-to-edge drawing
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                getWindow().getAttributes().layoutInDisplayCutoutMode =
                    WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            }

            // Keep screen on while playing
            getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);

            // Request highest display refresh rate (90Hz / 120Hz / 144Hz) for smooth high FPS gameplay
            configureHighRefreshRate();

            applyImmersiveMode();

            // Guarantee Android external files directory exists
            File extFiles = getExternalFilesDir(null);
            if (extFiles != null) {
                if (!extFiles.exists()) extFiles.mkdirs();
                File nomedia = new File(extFiles, ".nomedia");
                if (!nomedia.exists()) nomedia.createNewFile();
                Log.i(TAG, "External files directory initialized at: " + extFiles.getAbsolutePath());
            }
        } catch (Exception e) {
            Log.e(TAG, "Failed to initialize external files directory: " + e.getMessage());
        }
        logLastExit();
        super.onCreate(savedInstanceState);
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            applyImmersiveMode();
        }
    }

    private void applyImmersiveMode() {
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                getWindow().setDecorFitsSystemWindows(false);
                WindowInsetsController controller = getWindow().getInsetsController();
                if (controller != null) {
                    controller.hide(WindowInsets.Type.statusBars() | WindowInsets.Type.navigationBars());
                    controller.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
                }
            } else {
                getWindow().getDecorView().setSystemUiVisibility(
                    View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                    | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                    | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                    | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                    | View.SYSTEM_UI_FLAG_FULLSCREEN);
            }
        } catch (Exception ignored) {}
    }

    private void configureHighRefreshRate() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M) {
            try {
                Display display = null;
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    display = getDisplay();
                } else {
                    WindowManager wm = (WindowManager) getSystemService(Context.WINDOW_SERVICE);
                    if (wm != null) display = wm.getDefaultDisplay();
                }
                if (display != null) {
                    Display.Mode[] modes = display.getSupportedModes();
                    Display.Mode bestMode = null;
                    float maxRate = 0.0f;
                    for (Display.Mode mode : modes) {
                        if (mode.getRefreshRate() > maxRate) {
                            maxRate = mode.getRefreshRate();
                            bestMode = mode;
                        }
                    }
                    if (bestMode != null && maxRate > 60.0f) {
                        WindowManager.LayoutParams params = getWindow().getAttributes();
                        params.preferredDisplayModeId = bestMode.getModeId();
                        getWindow().setAttributes(params);
                        Log.i(TAG, "Configured high refresh rate mode: " + maxRate + " Hz (mode ID " + bestMode.getModeId() + ")");
                    }
                }
            } catch (Exception e) {
                Log.w(TAG, "Could not set high refresh rate mode: " + e.getMessage());
            }
        }
    }

    // The game paces itself at 60 or 120 fps (Settings > Video > Frame rate): ask for the display mode that matches, so no frames are
    // shown for uneven times (60 on a 144 Hz panel judders). The runtime sends the target rate (SDL_SendAndroidMessage 0x8002).
    private static final int CMD_SET_REFRESH = 0x8002;
    private void setRefreshFor(final int hz) {
        runOnUiThread(() -> {
            try {
                Display display = Build.VERSION.SDK_INT >= Build.VERSION_CODES.R ? getDisplay()
                        : ((WindowManager) getSystemService(Context.WINDOW_SERVICE)).getDefaultDisplay();
                Display.Mode best = null;
                for (Display.Mode m : display.getSupportedModes()) {
                    float r = m.getRefreshRate();
                    if (Math.abs(r - hz) < 1.0f) best = m;
                }
                if (best == null) return;
                WindowManager.LayoutParams params = getWindow().getAttributes();
                params.preferredDisplayModeId = best.getModeId();
                getWindow().setAttributes(params);
                Log.i(TAG, "Display mode for " + hz + " fps: " + best.getRefreshRate() + " Hz (mode ID " + best.getModeId() + ")");
            } catch (Exception e) {
                Log.w(TAG, "Could not set the refresh rate: " + e.getMessage());
            }
        });
    }

    @Override
    public boolean onUnhandledMessage(int command, Object param) {
        if (command == CMD_SET_REFRESH && param instanceof Integer) {
            setRefreshFor((Integer) param);
            return true;
        }
        if (command == CMD_HAPTIC_CLICK) {
            triggerHapticClick();
            return true;
        }
        return super.onUnhandledMessage(command, param);
    }

    private void triggerHapticClick() {
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                VibratorManager vm = (VibratorManager) getSystemService(Context.VIBRATOR_MANAGER_SERVICE);
                if (vm != null) {
                    vm.getDefaultVibrator().vibrate(VibrationEffect.createPredefined(VibrationEffect.EFFECT_CLICK));
                }
            } else if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                Vibrator v = (Vibrator) getSystemService(Context.VIBRATOR_SERVICE);
                if (v != null) {
                    v.vibrate(VibrationEffect.createOneShot(20, VibrationEffect.DEFAULT_AMPLITUDE));
                }
            } else {
                Vibrator v = (Vibrator) getSystemService(Context.VIBRATOR_SERVICE);
                if (v != null) {
                    v.vibrate(20);
                }
            }
        } catch (Exception ignored) {}
    }

    @Override
    protected String[] getLibraries() {
        // sshd-quest: the game code (skygame.so) is not in the APK: the PC pushes it to the data folder and the
        // runtime copies it to internal storage before loading it (runtime/gamelib.c). FFmpeg and shaderc load as
        // libmain's dependencies.
        return new String[] {
            "SDL3",
            "main"
        };
    }
}
