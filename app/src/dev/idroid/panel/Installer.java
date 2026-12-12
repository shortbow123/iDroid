// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.ClipData;
import android.content.Context;
import android.content.Intent;
import android.database.Cursor;
import android.net.Uri;
import android.os.Handler;
import android.os.Looper;
import android.os.StatFs;
import android.provider.OpenableColumns;
import android.system.ErrnoException;
import android.system.Os;
import android.system.OsConstants;
import android.util.Log;
import android.widget.Toast;

import java.io.BufferedInputStream;
import java.io.File;
import java.io.FileDescriptor;
import java.io.FileNotFoundException;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Puts IPA files into iOS (InstallActivity hands them to MainActivity, which calls this).
 * The app's part is unpacking: an IPA's Payload/ goes into iOS's inbox,
 * /private/var/mobile/Media/iDroidInbox/NAME (written as NAME.part, renamed when whole), and
 * a byte into the FIFO .wake there wakes the installer daemon in iOS
 * (guest/installer/idroid-installd.m), which installs it: the Android history reads the job receipt. While iOS is not running nobody reads the FIFO: the daemon
 * looks into the inbox when it starts.
 */
final class Installer {
    private static final String TAG = "iDroid";
    static final String ACTION = "dev.idroid.panel.INSTALL";
    private static final ExecutorService worker = Executors.newSingleThreadExecutor();

    private Installer() { }

    /** The name a content provider gives the file, or null. */
    static String displayName(Context c, Uri u) {
        if ("file".equals(u.getScheme())) return u.getLastPathSegment();
        try (Cursor cur = c.getContentResolver().query(u, new String[] {OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (cur != null && cur.moveToFirst() && !cur.isNull(0)) return cur.getString(0);
        } catch (RuntimeException e) {
            Log.w(TAG, "no name for " + u, e);
        }
        return null;
    }

    static void recover(Context c) {
        Device device = Device.current(c);
        if (!device.ios()) return;
        File home = device.home(c);
        worker.execute(() -> {
            try { new InstallJobs(home).recover(); }
            catch (IOException e) { Log.w(TAG, "Cannot recover IPA jobs", e); }
        });
    }

    /** Serialize extraction and cleanup on the same worker, even for multi-file shares. */
    static void handle(Activity activity, Intent intent) {
        if (intent == null || !ACTION.equals(intent.getAction()) || intent.getClipData() == null) return;
        Context app = activity.getApplicationContext();
        // 固定选择时的系统目录。排队期间切换设备不会把安装包投递给另一个系统。
        Device device = Device.current(app);
        if (!device.ios()) return;
        File home = device.home(app);
        ClipData clip = intent.getClipData();
        worker.execute(() -> {
            try {
                InstallJobs store = new InstallJobs(home);
                try { store.recover(); }
                catch (IOException e) { Log.w(TAG, "Cannot recover earlier IPA jobs", e); }
                Map<InstallJobs.Job, Uri> queue = new LinkedHashMap<>();
                for (int i = 0; i < clip.getItemCount(); i++) {
                    Uri u = clip.getItemAt(i).getUri();
                    if (u == null) continue;
                    String name = displayName(app, u);
                    InstallJobs.Job j = new InstallJobs.Job(InstallJobs.newId(),
                            name != null ? name : String.valueOf(u.getLastPathSegment()));
                    try {
                        store.save(j, "queued", "");
                        queue.put(j, u);
                        remember(app, home, j.id, u, name);
                    } catch (IOException | RuntimeException e) {
                        Log.e(TAG, "Cannot queue IPA", e);
                        toast(app, app.getString(R.string.ipa_status_error));
                    }
                }
                for (Map.Entry<InstallJobs.Job, Uri> item : queue.entrySet()) {
                    try {
                        install(app, store, item.getKey(), item.getValue());
                    } catch (IOException | RuntimeException e) {
                        Log.e(TAG, "Cannot save IPA result", e);
                        toast(app, app.getString(R.string.ipa_status_error));
                    }
                }
                store.recover();
                sweepNow(app, store, new IpaSources(home));
            } catch (IOException | RuntimeException e) {
                Log.e(TAG, "IPA queue unavailable", e);
                toast(app, app.getString(R.string.ipa_status_error));
            }
        });
        InstallHistory.show(activity);
    }

    private static void install(Context c, InstallJobs store, InstallJobs.Job job, Uri uri) throws IOException {
        File inbox = store.inbox, part = new File(inbox, job.id + ".part");
        File staging = null;
        String failure = null;
        try {
            if (!inbox.isDirectory() && !inbox.mkdirs()) throw new IOException("Cannot create inbox");
            long size = size(c, uri), free = new StatFs(inbox.getPath()).getAvailableBytes();
            if (size > free / 2) {
                failure = c.getString(R.string.ipa_no_space,
                        Setup.bytes(size > Long.MAX_VALUE / 2 ? Long.MAX_VALUE : size * 2), Setup.bytes(free));
            } else {
                store.save(job, "unpacking", "");
                if (!part.mkdir()) throw new IOException("Cannot create staging directory");
                staging = part;
                int found = unpack(c, uri, part, store, job);
                if (found != 0) {
                    failure = c.getString(found < 0 ? R.string.ipa_not_zip : R.string.ipa_no_payload, job.name);
                } else {
                    // 先记录等待状态再发布完整目录，避免覆盖客体刚写回的结果。
                    store.save(job, "waiting", "");
                    if (!part.renameTo(new File(inbox, job.id))) throw new IOException("Cannot publish IPA");
                }
            }
        } catch (IOException | RuntimeException e) {
            Log.e(TAG, "Cannot unpack IPA", e);
            failure = c.getString(R.string.ipa_read_failed, job.name) +
                    (e.getMessage() != null ? " " + e.getMessage() : "");
        }
        if (failure != null) store.fail(job, staging, failure);
        else wake(new File(inbox, ".wake"));
    }

    static void installClip(Context context) {
        Context c = context.getApplicationContext();
        worker.execute(() -> {
            File inbox = new InstallJobs(Device.PHONE.home(c)).inbox;
            // Use the IPA worker's staging names so recovery can reclaim interrupted copies.
            // No job record: Clip is bundled with the app and keeps the guest's error alerts.
            File entry = new File(inbox, InstallJobs.newId());
            File stage = new File(entry + ".part");
            try {
                if (GuestFiles.copy(c, "assets/clip/", stage) < 2 || !stage.renameTo(entry))
                    throw new IOException("Could not stage Clip");
                wake(new File(inbox, ".wake"));
                toast(c, c.getString(R.string.clip_pending));
            } catch (IOException e) {
                InstallJobs.deletePart(stage);
                toast(c, c.getString(R.string.clip_failed));
            }
        });
    }

    /** Payload/ of the IPA into `to`. 0: done; -1: not a ZIP archive; 1: no Payload/ in it. */
    private static int unpack(Context c, Uri uri, File to, InstallJobs store, InstallJobs.Job job) throws IOException {
        try (InputStream raw = c.getContentResolver().openInputStream(uri)) {
            if (raw == null) throw new IOException("no stream");
            ZipInputStream zip = new ZipInputStream(new BufferedInputStream(raw, 1 << 16));
            boolean any = false, payload = false;
            long last = android.os.SystemClock.elapsedRealtime();
            byte[] buf = new byte[1 << 16];
            for (ZipEntry e; (e = zip.getNextEntry()) != null; ) {
                any = true;
                File f = InstallJobs.payloadFile(to, e.getName());
                if (f == null) continue;
                payload = true;
                if (e.isDirectory()) {
                    f.mkdirs();
                    continue;
                }
                f.getParentFile().mkdirs();
                try (OutputStream out = new FileOutputStream(f)) {
                    for (int n; (n = zip.read(buf)) > 0; ) {
                        out.write(buf, 0, n);
                        job.bytes += n;
                        long now = android.os.SystemClock.elapsedRealtime();
                        if (now - last >= 350) {
                            store.save(job, "unpacking", "");
                            last = now;
                        }
                    }
                }
            }
            return !any ? -1 : payload ? 0 : 1;
        }
    }

    private static long size(Context c, Uri u) {
        try (Cursor cur = c.getContentResolver().query(u, new String[] {OpenableColumns.SIZE}, null, null, null)) {
            if (cur != null && cur.moveToFirst() && !cur.isNull(0)) return cur.getLong(0);
        } catch (RuntimeException e) {
            Log.w(TAG, "no size for " + u, e);
        }
        return -1;
    }

    /** A byte into a daemon's FIFO (this one's, the wallpaper's); nothing if nobody reads it (iOS not running yet). */
    static void wake(File fifo) {
        signal(fifo, (byte)'\n');
    }

    static boolean quickAction(Context c, byte command) {
        return signal(new File(Device.PHONE.home(c), "quick-actions.fifo"), command);
    }

    private static boolean signal(File fifo, byte command) {
        try {
            FileDescriptor fd = Os.open(fifo.getPath(), OsConstants.O_WRONLY | OsConstants.O_NONBLOCK | OsConstants.O_NOFOLLOW, 0);
            try { return OsConstants.S_ISFIFO(Os.fstat(fd).st_mode) && Os.write(fd, new byte[]{command}, 0, 1) == 1; }
            finally { Os.close(fd); }
        } catch (ErrnoException | IOException e) {
            Log.i(TAG, "Guest FIFO unavailable: " + e.getMessage());
            return false;
        }
    }

    // ---- the IPA file itself, once its app has installed (IpaSources) ----

    /**
     * Keeps a note of the file a job came from when iDroid may delete it: chosen with Settings →
     * Install IPA, whose provider gave a write permission that InstallActivity kept. Whether it
     * is deleted by itself or offered in the history is the switch's state at this moment.
     */
    private static void remember(Context c, File home, String job, Uri uri, String name) {
        if (!writable(c, uri)) return;
        boolean auto = c.getSharedPreferences("panel", Context.MODE_PRIVATE).getBoolean(IpaSources.DELETE_AFTER, false);
        IpaSources sources = new IpaSources(home);
        try {
            sources.record(job, uri.toString(), name, sourceSize(c, uri), auto);
        } catch (IOException | RuntimeException e) {
            Log.w(TAG, "Cannot remember the IPA file of " + job, e);
            if (!sources.needed(uri.toString(), job)) release(c, uri);
        }
    }

    private static boolean writable(Context c, Uri uri) {
        for (android.content.UriPermission p : c.getContentResolver().getPersistedUriPermissions())
            if (p.getUri().equals(uri) && p.isWritePermission()) return true;
        return false;
    }

    static void release(Context c, Uri uri) {
        try {
            c.getContentResolver().releasePersistableUriPermission(uri,
                    Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
        } catch (SecurityException e) {
            Log.i(TAG, "No kept permission for " + uri);
        }
    }

    /** Settle every record against its job's stage. Only on the worker. */
    private static void sweepNow(Context c, InstallJobs store, IpaSources sources) {
        if (sources.all().isEmpty()) return;
        Map<String, InstallJobs.Job> jobs = new HashMap<>();
        for (InstallJobs.Job j : store.list()) jobs.put(j.id, j);
        for (IpaSources.Source s : sources.all()) {
            InstallJobs.Job j = jobs.get(s.job);
            try {
                switch (IpaSources.action(s, j == null ? null : j.stage, j != null && j.finished())) {
                    case DROP:
                        sources.drop(s.job);
                        if (!sources.needed(s.uri, s.job)) release(c, Uri.parse(s.uri));
                        break;
                    case DELETE:
                        delete(c, sources, s);
                        break;
                    default:
                        break;
                }
            } catch (IOException | RuntimeException e) {
                Log.w(TAG, "Cannot settle the IPA file of " + s.job, e);
            }
        }
    }

    /** The one queue for IPA work (unpacking, recovery): this part's work goes through it too. */
    private static void onWorker(Runnable work) {
        worker.execute(work);
    }

    /**
     * Settle what is due for the current device: when iDroid starts (MainActivity), and from
     * the install history's timer while it is open.
     */
    static void sweep(Context context) {
        Device device = Device.current(context);
        if (device.ios()) sweep(context, device.home(context));
    }

    static void sweep(Context context, File home) {
        Context c = context.getApplicationContext();
        onWorker(() -> sweepNow(c, new InstallJobs(home), new IpaSources(home)));
    }

    /** From the install history: the user asked to delete the IPA file of an installed job. */
    static void deleteSource(Context context, File home, String job) {
        Context c = context.getApplicationContext();
        onWorker(() -> {
            IpaSources sources = new IpaSources(home);
            IpaSources.Source s = sources.get(job);
            if (s == null) return;
            for (InstallJobs.Job j : new InstallJobs(home).list()) {
                if (!j.id.equals(job)) continue;
                if (IpaSources.action(s, j.stage, j.finished()) == IpaSources.Action.OFFER) {
                    try { delete(c, sources, s); }
                    catch (IOException | RuntimeException e) { Log.w(TAG, "Cannot delete the IPA file of " + job, e); }
                }
                return;
            }
        });
    }

    /**
     * Deletes the file a record names, if it is still the one that was installed (the same
     * name and size as when it was chosen), and records how that went.
     */
    private static void delete(Context c, IpaSources sources, IpaSources.Source s) throws IOException {
        Uri uri = Uri.parse(s.uri);
        String state, note = "";
        try {
            String name = displayName(c, uri);
            long size = sourceSize(c, uri);
            if (name == null && size < 0) {
                state = "gone";
            } else if ((!s.name.isEmpty() && name != null && !s.name.equals(name)) || (s.size >= 0 && size >= 0 && s.size != size)) {
                state = "changed";
            } else if (android.provider.DocumentsContract.isDocumentUri(c, uri)
                    ? android.provider.DocumentsContract.deleteDocument(c.getContentResolver(), uri)
                    : c.getContentResolver().delete(uri, null, null) > 0) {
                state = "deleted";
            } else {
                state = "failed";
            }
        } catch (FileNotFoundException e) {
            state = "gone";
        } catch (SecurityException | UnsupportedOperationException | IllegalArgumentException e) {
            state = "failed";
            note = e.getMessage();
        }
        Log.i(TAG, "IPA file of " + s.job + ": " + state + (note == null || note.isEmpty() ? "" : " (" + note + ")"));
        sources.set(s, state, note);
        if (!sources.needed(s.uri, s.job)) release(c, uri);
    }

    /** The size the provider gives the file, or -1 (its own helper: the unpacking's may change). */
    private static long sourceSize(Context c, Uri u) {
        try (Cursor cur = c.getContentResolver().query(u, new String[] {OpenableColumns.SIZE}, null, null, null)) {
            if (cur != null && cur.moveToFirst() && !cur.isNull(0)) return cur.getLong(0);
        } catch (SecurityException e) {
            throw e;  // not "gone": the permission is
        } catch (RuntimeException e) {
            Log.i(TAG, "no size for " + u + ": " + e);
        }
        return -1;
    }

    private static void toast(Context c, String text) {
        Log.w(TAG, text);
        new Handler(Looper.getMainLooper()).post(() -> Toast.makeText(c, text, Toast.LENGTH_LONG).show());
    }
}
