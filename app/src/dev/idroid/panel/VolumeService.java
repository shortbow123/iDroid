// SPDX-License-Identifier: GPL-3.0-or-later
// From tiann/iDroid's open PR #371 (menghuanshiguang), GPL-3.0-or-later, brought onto this
// fork's main: its own notification id (DownloadService has 1), the app's icon, and a
// receiver registered as the activity's ringer receiver is.

package dev.idroid.panel;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.media.AudioManager;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;

import java.io.File;

/**
 * The speaker's volume, for as long as iOS runs: iOS's to the phone's media stream, and the
 * phone's to iOS (ikernel's volume link). A foreground service, because a cached process is
 * frozen (its poll does not run, and Android can defer the volume broadcast until the app is
 * active again) while the guest keeps running in the background, and the two volumes are
 * meant to stay the same: a press of the phone's volume keys while iDroid is behind reaches
 * iOS, and iOS's older level does not come back when iDroid is opened again.
 */
public final class VolumeService extends Service {
    private static final String CHANNEL = "volume";
    private static final int NOTIFICATION = 2;  // DownloadService's is 1, and both can be up
    private static final String VOLUME_CHANGED = "android.media.VOLUME_CHANGED_ACTION";
    private static final String EXTRA_STREAM_TYPE = "android.media.EXTRA_VOLUME_STREAM_TYPE";
    /** The activity came to the front, or went behind: the phone's volume is iOS's only there. */
    static final String ACTION_VISIBLE = "dev.idroid.panel.volume.VISIBLE";
    static final String ACTION_HIDDEN = "dev.idroid.panel.volume.HIDDEN";

    private AudioManager audio;
    private int max;
    private VolumeLink link;
    private volatile float guestVolume = -1;  // iOS's, the last said
    private volatile float sentVolume = -1;   // what the phone last told iOS
    private volatile long guestAt;            // when iOS's last came
    private volatile boolean visible;         // iDroid in front: iOS's volume is the phone's
    private final Handler handler = new Handler(Looper.getMainLooper());
    private static volatile boolean running;  // between onCreate and onDestroy

    /** The phone's own volume, to iOS, while iDroid is behind. */
    private final Runnable poll = new Runnable() {
        @Override
        public void run() {
            // Only while iDroid is behind: in front, the volume keys are iOS's and its HUD is
            // what they change; polling the phone's stream there could undo a change from iOS.
            if (!visible) sendPhoneVolume();
            handler.postDelayed(this, 1000);
        }
    };

    /** A change made while this app is not in front: the broadcast brings the process back. */
    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context c, Intent i) {
            if (i.getIntExtra(EXTRA_STREAM_TYPE, -1) != AudioManager.STREAM_MUSIC) return;
            handler.post(VolumeService.this::sendPhoneVolume);
        }
    };

    /** Start (or tell) the service: the activity is in front. */
    static void shown(Context c) {
        c.startForegroundService(new Intent(c, VolumeService.class).setAction(ACTION_VISIBLE));
    }

    /** The activity went behind; the service, if it runs, keeps the volumes in step. */
    static void hidden(Context c) {
        if (!running) return;  // a start from here would be one in the background
        try {
            c.startService(new Intent(c, VolumeService.class).setAction(ACTION_HIDDEN));
        } catch (IllegalStateException e) {
            // Not running and not allowed to start from the background: nothing to tell.
        }
    }

    static void stop(Context c) {
        c.stopService(new Intent(c, VolumeService.class));
    }

    @Override
    public void onCreate() {
        super.onCreate();
        audio = getSystemService(AudioManager.class);
        max = Math.max(1, audio.getStreamMaxVolume(AudioManager.STREAM_MUSIC));
        NotificationManager nm = getSystemService(NotificationManager.class);
        if (nm.getNotificationChannel(CHANNEL) == null) {
            nm.createNotificationChannel(
                    new NotificationChannel(CHANNEL, getString(R.string.volume_service), NotificationManager.IMPORTANCE_MIN));
        }
        foreground();
        running = true;
        link = new VolumeLink(new File(getFilesDir(), "volume.sock").getPath(),
                v -> handler.post(() -> onGuestVolume(v)));
        link.start();
        IntentFilter filter = new IntentFilter(VOLUME_CHANGED);
        if (Build.VERSION.SDK_INT >= 33) registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED);
        else registerReceiver(receiver, filter);
        handler.postDelayed(poll, 1000);
    }

    /** In the foreground, with its notification: after each startForegroundService as well. */
    private void foreground() {
        startForeground(NOTIFICATION, new Notification.Builder(this, CHANNEL)
                .setSmallIcon(R.drawable.ic_launcher_monochrome)
                .setContentTitle(getString(R.string.volume_service))
                .setOngoing(true)
                .build());
    }

    @Override
    public void onDestroy() {
        running = false;
        handler.removeCallbacksAndMessages(null);
        try { unregisterReceiver(receiver); } catch (IllegalArgumentException ignored) { }
        if (link != null) link.stop();
        super.onDestroy();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        // It lives as long as the activity: a process that went is not brought back for it.
        if (intent == null) {
            stopSelf(startId);
            return START_NOT_STICKY;
        }
        if (ACTION_HIDDEN.equals(intent.getAction())) {
            visible = false;  // another app's volume is its own from here
        } else {
            foreground();
            visible = true;
            // The phone's volume as it is now is the latest the user set (perhaps while this
            // app was behind): it goes to iOS, rather than iOS's older one coming back.
            sentVolume = -1;
            sendPhoneVolume();
        }
        return START_NOT_STICKY;
    }

    /** iDroid swiped away from Recents: the activity is gone, and so is this. */
    @Override
    public void onTaskRemoved(Intent rootIntent) {
        stopSelf();
        super.onTaskRemoved(rootIntent);
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    /** iOS's volume: the phone's media volume follows it (main thread). */
    private void onGuestVolume(float v) {
        guestVolume = v;
        guestAt = SystemClock.uptimeMillis();
        sentVolume = v;  // what the phone has now came from iOS
        applyGuestVolume();
    }

    /** iOS's volume on the media stream, while iDroid is in front. */
    private void applyGuestVolume() {
        if (!visible) return;  // another Android app plays: its volume is not ours to change
        float v = guestVolume;
        if (v < 0) return;
        int step = Math.round(v * max);
        if (step < 0) step = 0;
        if (step > max) step = max;
        if (audio.getStreamVolume(AudioManager.STREAM_MUSIC) != step)
            audio.setStreamVolume(AudioManager.STREAM_MUSIC, step, 0);
    }

    /** The phone's, to iOS: a change, and not one that arrived from iOS a moment ago. */
    private void sendPhoneVolume() {
        float v = audio.getStreamVolume(AudioManager.STREAM_MUSIC) / (float) max;
        if (SystemClock.uptimeMillis() - guestAt < 1500) return;
        if (sentVolume >= 0 && Math.abs(v - sentVolume) <= 0.5f / max) return;
        sentVolume = v;
        if (link != null) link.set(v);
    }
}
