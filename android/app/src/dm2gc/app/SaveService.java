package dm2gc.app;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.os.Build;
import android.os.IBinder;

/** Runs while the game writes its memory card. A foreground service keeps the process alive when the
 *  app is swiped away from the recent apps, so the save can finish; it is started while the app is on
 *  screen (Android lets a background app start one only in a few cases) and stopped once the card is quiet. */
public final class SaveService extends Service {
    private static boolean on, up;   // up: startForeground has run (stopping before then would crash the app)
    static boolean swiped;           // the task was removed from the recent apps while saving

    static void start(Context c) {
        if (on) return;
        on = true;
        try { c.startForegroundService(new Intent(c, SaveService.class)); }
        catch (RuntimeException e) { on = false; }   // not allowed now: the save just has no protection from a swipe
    }

    /** Returns whether it was running. */
    static boolean stop(Context c) {
        if (!on) return false;
        on = false;
        if (up) c.stopService(new Intent(c, SaveService.class));   // else onStartCommand stops it once it is up
        return true;
    }

    @Override public int onStartCommand(Intent i, int flags, int id) {
        NotificationManager m = getSystemService(NotificationManager.class);
        m.createNotificationChannel(new NotificationChannel("save", "Saving", NotificationManager.IMPORTANCE_LOW));
        Notification n = new Notification.Builder(this, "save").setSmallIcon(android.R.drawable.stat_notify_sync)
                .setContentTitle("Saving the game").setOngoing(true).build();
        try {
            if (Build.VERSION.SDK_INT >= 34) startForeground(1, n, ServiceInfo.FOREGROUND_SERVICE_TYPE_SHORT_SERVICE);
            else startForeground(1, n);
        } catch (RuntimeException e) { on = false; stopSelf(); return START_NOT_STICKY; }   // no protection, but no crash mid-save
        up = true;
        if (!on) stopSelf();   // stopped again before it got here
        return START_NOT_STICKY;
    }

    @Override public void onTaskRemoved(Intent i) { swiped = true; }
    @Override public void onDestroy() { up = false; }
    @Override public void onTimeout(int id) { on = false; stopSelf(); }   // a short service's time is up (about 3 minutes)

    @Override public IBinder onBind(Intent i) { return null; }
}
