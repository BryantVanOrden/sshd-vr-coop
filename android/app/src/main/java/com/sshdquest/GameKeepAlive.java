package com.sshdquest;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.IBinder;
import android.util.Log;

// While this device hosts a headset (the phone as compute): a foreground service with the notification "Hosting a headset". It keeps the
// process in memory and out of the cached-app freezer while the app is in the background or the screen is off. It does nothing else; the wake
// and Wi-Fi locks are MainActivity.computeHosting's. Android refuses to start a foreground service from the background: a refusal is only logged
// and asked for again at the next computeHosting(true) / return to the screen.
public class GameKeepAlive extends Service {
    private static final String TAG = "SkyRecomp";
    private static final String CHANNEL = "hosting";
    private static final int ID = 2;
    private static volatile boolean on;

    static void ensure(Context c) {
        if (on) return;
        try {
            c.startForegroundService(new Intent(c, GameKeepAlive.class));
        } catch (Exception e) {
            Log.w(TAG, "keep-alive service not started: " + e);
        }
    }

    static void stop(Context c) {
        try {
            c.stopService(new Intent(c, GameKeepAlive.class));
        } catch (Exception e) {
            Log.w(TAG, "keep-alive service not stopped: " + e);
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        NotificationManager nm = getSystemService(NotificationManager.class);
        if (nm != null)
            nm.createNotificationChannel(new NotificationChannel(CHANNEL, "Hosting a headset", NotificationManager.IMPORTANCE_LOW));
        Intent open = getPackageManager().getLaunchIntentForPackage(getPackageName());
        PendingIntent pi = open == null ? null : PendingIntent.getActivity(this, 0, open, PendingIntent.FLAG_IMMUTABLE);
        Notification n = new Notification.Builder(this, CHANNEL)
                .setSmallIcon(android.R.drawable.stat_sys_upload)
                .setContentTitle("Hosting a headset")
                .setContentText("Streaming the game to a headset. It keeps going in the background or with the screen off.")
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .setContentIntent(pi)
                .build();
        try {
            startForeground(ID, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_SPECIAL_USE);  // (minSdk 34)
            on = true;
            Log.i(TAG, "keep-alive service: on (hosting a headset)");
        } catch (Exception e) {
            Log.w(TAG, "keep-alive service: not in the foreground: " + e);
            stopSelf();
        }
        return START_NOT_STICKY;
    }

    @Override
    public void onDestroy() {
        on = false;
        Log.i(TAG, "keep-alive service: off");
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }
}
