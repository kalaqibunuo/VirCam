package com.vircam.android;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.os.IBinder;
import android.os.PowerManager;
import android.util.Log;

import java.util.concurrent.CopyOnWriteArraySet;

/**
 * Foreground service (type camera) that keeps the stream alive while the app is in the background
 * or the screen is off. MainActivity starts it once the camera permission has been granted; the
 * PC host brings the activity up before every connection, which also restarts the service after a
 * reboot. The user stops it from the notification or the activity.
 */
public final class StreamService extends Service implements StreamServer.Listener {
    static final String ACTION_STOP = "com.vircam.android.STOP";
    static final String ACTION_SWITCH_CAMERA = "com.vircam.android.SWITCH_CAMERA";
    static final String ACTION_WIFI = "com.vircam.android.SET_WIFI";
    static final String EXTRA_WIFI_ENABLED = "enabled";
    static final String CHANNEL_ID = "vircam";
    static final int NOTIFICATION_ID = 1;
    private static final String TAG = "VirCam";

    private static final CopyOnWriteArraySet<StreamServer.Listener> listeners = new CopyOnWriteArraySet<>();

    private StreamServer server;
    private PowerManager.WakeLock wakeLock;
    private volatile boolean streaming;
    private long lastNotificationNs;
    private String lastNotificationText = "";

    static void start(Context context) {
        context.startForegroundService(new Intent(context, StreamService.class));
    }

    static void stop(Context context) {
        // Allowed from the background: started from a notification action or the activity.
        context.startService(new Intent(context, StreamService.class).setAction(ACTION_STOP));
    }

    static void switchCamera(Context context) {
        context.startService(new Intent(context, StreamService.class).setAction(ACTION_SWITCH_CAMERA));
    }

    static void setWifiSharing(Context context, boolean enabled) {
        context.startService(new Intent(context, StreamService.class)
                .setAction(ACTION_WIFI)
                .putExtra(EXTRA_WIFI_ENABLED, enabled));
    }

    static void addListener(StreamServer.Listener listener) {
        listeners.add(listener);
    }

    static void removeListener(StreamServer.Listener listener) {
        listeners.remove(listener);
    }

    @Override
    public void onCreate() {
        super.onCreate();
        NotificationManager manager = getSystemService(NotificationManager.class);
        NotificationChannel channel = new NotificationChannel(CHANNEL_ID, getString(R.string.notification_channel),
                NotificationManager.IMPORTANCE_LOW);
        channel.setShowBadge(false);
        manager.createNotificationChannel(channel);
        // Uses the camera type declared in the manifest; needs the CAMERA permission, which the activity checks.
        startForeground(NOTIFICATION_ID, buildNotification(getString(R.string.notification_starting)));

        PowerManager power = (PowerManager) getSystemService(POWER_SERVICE);
        wakeLock = power.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "VirCam:stream");

        server = new StreamServer(this, StreamServer.DEFAULT_SOCKET_NAME, this);
        server.start();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent != null) {
            String action = intent.getAction();
            if (ACTION_STOP.equals(action)) {
                stopSelf();
            } else if (ACTION_SWITCH_CAMERA.equals(action)) {
                server.switchCamera();
            } else if (ACTION_WIFI.equals(action)) {
                server.setWifiEnabled(intent.getBooleanExtra(EXTRA_WIFI_ENABLED, false));
            }
        }
        return START_NOT_STICKY; // a restart from the background could not use the camera anyway
    }

    @Override
    public void onDestroy() {
        if (server != null) {
            server.stop();
        }
        releaseWakeLock();
        stopForeground(true);
        Log.i(TAG, "service stopped");
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null; // started, never bound
    }

    @Override
    public void onTaskRemoved(Intent rootIntent) {
        // Swiped away from recents: the notification still shows the service; keep streaming.
    }

    // ---- StreamServer.Listener (server thread) --------------------------------------------------

    @Override
    public void onStatus(String status) {
        Log.i(TAG, status);
        for (StreamServer.Listener listener : listeners) {
            listener.onStatus(status);
        }
        if (status.startsWith("正在推流 ")) { // "正在推流 后置 1920x1080 @30 fps，编码器 <encoder>"
            updateNotification(getString(R.string.notification_streaming) + " · "
                    + status.substring("正在推流 ".length()).replaceAll("，编码器 .*", ""), true);
        } else if (status.startsWith("正在监听")) {
            updateNotification(getString(R.string.notification_waiting), true);
        }
        // The per-second "已发送 ..." lines are for the activity and logcat only.
    }

    @Override
    public void onClient(boolean connected) {
        streaming = connected;
        String text = getString(connected ? R.string.notification_streaming : R.string.notification_waiting);
        Log.i(TAG, text);
        for (StreamServer.Listener listener : listeners) {
            listener.onClient(connected);
        }
        if (connected) {
            // The screen may go off mid-meeting: keep the CPU up so the camera and socket keep running.
            wakeLock.acquire();
        } else {
            releaseWakeLock();
        }
        updateNotification(text, true);
    }

    private void releaseWakeLock() {
        if (wakeLock != null && wakeLock.isHeld()) {
            wakeLock.release();
        }
    }

    private void updateNotification(String text) {
        updateNotification(text, false);
    }

    private void updateNotification(String text, boolean force) {
        long now = System.nanoTime();
        if (!force && now - lastNotificationNs < 1_000_000_000L) {
            return; // the streaming status changes every second; refresh the notification at most that often
        }
        lastNotificationNs = now;
        lastNotificationText = text;
        NotificationManager manager = getSystemService(NotificationManager.class);
        manager.notify(NOTIFICATION_ID, buildNotification(text));
    }

    private Notification buildNotification(String text) {
        Intent open = new Intent(this, MainActivity.class);
        open.setFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP);
        PendingIntent content = PendingIntent.getActivity(this, 0, open,
                PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
        PendingIntent stop = PendingIntent.getService(this, 1,
                new Intent(this, StreamService.class).setAction(ACTION_STOP),
                PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
        return new Notification.Builder(this, CHANNEL_ID)
                .setSmallIcon(R.drawable.ic_stat_vircam)
                .setColor(getColor(R.color.accent))
                .setCategory(Notification.CATEGORY_SERVICE)
                .setContentTitle(getString(R.string.app_name))
                .setContentText(text)
                .setContentIntent(content)
                .setOngoing(true)
                .setOnlyAlertOnce(true)
                .setPriority(Notification.PRIORITY_LOW)
                .setVisibility(Notification.VISIBILITY_PUBLIC)
                .addAction(android.R.drawable.ic_menu_close_clear_cancel, getString(R.string.notification_stop), stop)
                .build();
    }
}
