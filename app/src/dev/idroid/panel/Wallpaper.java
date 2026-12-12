// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.Manifest;
import android.app.WallpaperManager;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.graphics.Canvas;
import android.graphics.ImageDecoder;
import android.graphics.Matrix;
import android.graphics.drawable.BitmapDrawable;
import android.graphics.drawable.Drawable;
import android.media.ExifInterface;
import android.net.Uri;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Arrays;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

/**
 * Android's wallpaper as iOS's. The picture, cut to the phone's panel, goes to
 * /private/var/mobile/Media/iDroidWallpaper/image.jpg in the root (written as image.jpg.part,
 * renamed when whole), and a byte into the FIFO .wake there wakes the wallpaper daemon in iOS
 * (guest/wallpaper/idroid-wallpaperd.m), which has PosterBoard show it on the Home Screen.
 * While iOS is not running nobody reads the FIFO: the daemon looks when the Home Screen is up.
 *
 * Which picture: with "follow" on (the settings), Android's own wallpaper, read again at each
 * start of the app and when Android says it has changed. That is possible before Android 13
 * only, with the permission to read the storage: from 13 on Android gives its wallpaper to
 * apps with access to all files alone, which this app does not ask for. There, and for any
 * other picture, the user chooses one in the settings (choose). A live wallpaper has no
 * picture to read: iOS keeps the last one.
 *
 * The Photos poster extension draws the picture. fwprep no longer prunes it from launchd's
 * job cache (tools/fwprep/launchd.go), so a running iOS has it; should a cache still lack it
 * (one pruned by an older fwprep, until its next boot), Result.RESTART says so, and the
 * settings offer a restart.
 */
final class Wallpaper {
    private static final String TAG = "iDroid";
    private static final String PREFS = "wallpaper", FOLLOW = "follow", FOLLOWED_ID = "followed-id";
    private static final String DAEMON = "usr/libexec/idroid-wallpaperd";
    private static final String DIR = "private/var/mobile/Media/iDroidWallpaper", IMAGE = "image.jpg";
    /** The key of the Photos poster extension's job in launchd's cache (tools/fwprep/launchd.go). */
    static final String PHOTOS_EXTENSION = "/System/Library/ExtensionKit/Extensions/PhotosPosterProvider.appex";
    /** The firmware's panel (an iPhone 14's), which the picture is cut to and no larger than. */
    private static final int WIDTH = 1170, HEIGHT = 2532;

    /** What became of a picture. */
    enum Result {
        /** On its way: the daemon shows it now, or when the Home Screen is up. */
        SENT,
        /** In place, but the iOS running now cannot draw it: it has to start again. */
        RESTART,
        /** Android's wallpaper is a live one: there is no picture. */
        LIVE,
        /** It could not be read. */
        FAILED
    }

    interface Done {
        /** On the main thread. */
        void done(Result result);
    }

    private static final ExecutorService worker = Executors.newSingleThreadExecutor();
    private static boolean watching;

    private Wallpaper() { }

    private static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    private static File root(Context c) {
        return new File(Kernel.home(c), "root");
    }

    /** The picture in the root, there or not. */
    static File image(File root) {
        return new File(new File(root, DIR), IMAGE);
    }

    /**
     * Has this build the wallpaper daemon (scripts/build-wallpaper.sh)? As the package's asset,
     * which GuestFiles puts into the root before a boot, or in the root from a computer.
     */
    static boolean supported(Context c) {
        try (InputStream in = c.getAssets().open("daemons/idroid-wallpaperd")) {
            return true;
        } catch (IOException e) {
            return new File(root(c), DAEMON).exists();
        }
    }

    /** Can this Android's wallpaper be read at all (see the class's comment)? */
    static boolean canFollow() {
        return Build.VERSION.SDK_INT < 33;
    }

    static boolean mayRead(Context c) {
        return c.checkSelfPermission(Manifest.permission.READ_EXTERNAL_STORAGE) == PackageManager.PERMISSION_GRANTED;
    }

    static boolean follows(Context c) {
        return canFollow() && prefs(c).getBoolean(FOLLOW, false);
    }

    /** Turns following on or off. On, Android's wallpaper goes to iOS now (`done` may be null). */
    static void setFollow(Context c, boolean on, Done done) {
        prefs(c).edit().putBoolean(FOLLOW, on).remove(FOLLOWED_ID).apply();
        if (on) {
            watch(c);
            sync(c, done);
        }
    }

    /** At a start of the app: Android's wallpaper is watched from here on, if it is followed. */
    static void start(Context c) {
        if (follows(c)) watch(c);
    }

    /** Android says when its wallpaper changes, for as long as this process lives. */
    @SuppressWarnings("deprecation")  // ACTION_WALLPAPER_CHANGED: still sent, and all there is before Android 8.1
    private static synchronized void watch(Context c) {
        if (watching || !canFollow()) return;
        watching = true;
        final Context app = c.getApplicationContext();
        app.registerReceiver(new BroadcastReceiver() {
            @Override
            public void onReceive(Context context, Intent intent) {
                sync(app, null);
            }
        }, new IntentFilter(Intent.ACTION_WALLPAPER_CHANGED));
    }

    /** Android's wallpaper into iOS, if it is followed and is not the one last taken. */
    static void sync(Context c, Done done) {
        final Context app = c.getApplicationContext();
        worker.execute(() -> tell(done, follow(app)));
    }

    /**
     * The same, done when this returns: before a boot, so that the boot's job cache is made
     * for a picture that is there (Kernel.boot's caller, not the main thread).
     */
    static void syncNow(Context c) {
        follow(c.getApplicationContext());
    }

    /** The picture at `uri` (one the user chose) into iOS; Android's wallpaper is followed no more. */
    static void choose(Context c, Uri uri, Done done) {
        final Context app = c.getApplicationContext();
        worker.execute(() -> {
            Result r;
            try {
                r = store(app, decode(app, uri));
                prefs(app).edit().putBoolean(FOLLOW, false).remove(FOLLOWED_ID).apply();
            } catch (IOException | RuntimeException | OutOfMemoryError e) {
                Log.w(TAG, "cannot read the picture " + uri, e);
                r = Result.FAILED;
            }
            tell(done, r);
        });
    }

    private static void tell(Done done, Result r) {
        if (done != null && r != null) new Handler(Looper.getMainLooper()).post(() -> done.done(r));
    }

    /**
     * null: not followed, or nothing to do. The phone's alone, as its settings are: with an iPad,
     * Mac or watch chosen, Kernel.home is that device's, which the picture (cut to the phone's
     * panel) is not for.
     */
    private static synchronized Result follow(Context c) {
        if (Device.current(c) != Device.PHONE) return null;
        if (!follows(c) || !Kernel.hasFirmware(c) || !supported(c)) return null;
        if (!mayRead(c)) return Result.FAILED;
        WallpaperManager wm = WallpaperManager.getInstance(c);
        try {
            if (!wm.isWallpaperSupported()) return Result.FAILED;
            if (wm.getWallpaperInfo() != null) return Result.LIVE;
            int id = wm.getWallpaperId(WallpaperManager.FLAG_SYSTEM);
            SharedPreferences p = prefs(c);
            if (id > 0 && id == p.getInt(FOLLOWED_ID, -1) && image(root(c)).exists()) return restartOr(c, null);
            Drawable d = wm.getDrawable();
            if (d == null) return Result.FAILED;
            Result r = store(c, bitmap(d));
            p.edit().putInt(FOLLOWED_ID, id).apply();
            return r;
        } catch (IOException | RuntimeException | OutOfMemoryError e) {
            Log.w(TAG, "cannot read Android's wallpaper", e);
            return Result.FAILED;
        } finally {
            wm.forgetLoadedWallpaper();  // its bitmap, which the manager would keep
        }
    }

    private static Bitmap bitmap(Drawable d) throws IOException {
        if (d instanceof BitmapDrawable && ((BitmapDrawable) d).getBitmap() != null) return ((BitmapDrawable) d).getBitmap();
        int w = d.getIntrinsicWidth(), h = d.getIntrinsicHeight();
        if (w <= 0 || h <= 0) throw new IOException("a wallpaper without a size");
        Bitmap b = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
        d.setBounds(0, 0, w, h);
        d.draw(new Canvas(b));
        return b;
    }

    /** How far a picture of this size can be halved and still cover the panel. */
    private static int sample(int w, int h) {
        int s = 1;
        while (w / (s * 2) >= WIDTH && h / (s * 2) >= HEIGHT) s *= 2;
        return s;
    }

    private static Bitmap decode(Context c, Uri uri) throws IOException {
        if (Build.VERSION.SDK_INT >= 28) return decode28(c, uri);
        // Android 8: decoded in two passes, and turned as its Exif data says by hand.
        BitmapFactory.Options o = new BitmapFactory.Options();
        o.inJustDecodeBounds = true;
        try (InputStream in = open(c, uri)) {
            BitmapFactory.decodeStream(in, null, o);
        }
        if (o.outWidth <= 0 || o.outHeight <= 0) throw new IOException("not a picture");
        o.inSampleSize = sample(o.outWidth, o.outHeight);
        o.inJustDecodeBounds = false;
        Bitmap b;
        try (InputStream in = open(c, uri)) {
            b = BitmapFactory.decodeStream(in, null, o);
        }
        if (b == null) throw new IOException("not a picture");
        int turn = 0;
        try (InputStream in = open(c, uri)) {
            switch (new ExifInterface(in).getAttributeInt(ExifInterface.TAG_ORIENTATION, ExifInterface.ORIENTATION_NORMAL)) {
                case ExifInterface.ORIENTATION_ROTATE_90: turn = 90; break;
                case ExifInterface.ORIENTATION_ROTATE_180: turn = 180; break;
                case ExifInterface.ORIENTATION_ROTATE_270: turn = 270; break;
                default: break;
            }
        } catch (IOException | RuntimeException e) {
            Log.i(TAG, "no Exif data in " + uri);
        }
        if (turn == 0) return b;
        Matrix m = new Matrix();
        m.setRotate(turn);
        return Bitmap.createBitmap(b, 0, 0, b.getWidth(), b.getHeight(), m, true);
    }

    @android.annotation.TargetApi(28)
    private static Bitmap decode28(Context c, Uri uri) throws IOException {
        return ImageDecoder.decodeBitmap(ImageDecoder.createSource(c.getContentResolver(), uri), (decoder, info, source) -> {
            decoder.setAllocator(ImageDecoder.ALLOCATOR_SOFTWARE);  // one whose pixels can be cut and written
            decoder.setTargetSampleSize(sample(info.getSize().getWidth(), info.getSize().getHeight()));
        });
    }

    private static InputStream open(Context c, Uri uri) throws IOException {
        InputStream in = c.getContentResolver().openInputStream(uri);
        if (in == null) throw new IOException("no stream for " + uri);
        return in;
    }

    /** The middle of the picture in the panel's shape, no larger than the panel. */
    private static Bitmap fit(Bitmap b) {
        int w = b.getWidth(), h = b.getHeight();
        int cw = Math.min(w, Math.max(1, Math.round(h * (float) WIDTH / HEIGHT)));
        int ch = Math.min(h, Math.max(1, Math.round(cw * (float) HEIGHT / WIDTH)));
        float scale = Math.min(1f, (float) HEIGHT / ch);
        Matrix m = new Matrix();
        m.setScale(scale, scale);
        return Bitmap.createBitmap(b, (w - cw) / 2, (h - ch) / 2, cw, ch, m, true);
    }

    /** The picture into the root as iOS's wallpaper, and the daemon woken. */
    private static synchronized Result store(Context c, Bitmap picture) throws IOException {
        Bitmap cut = fit(picture);
        String size = cut.getWidth() + "x" + cut.getHeight();
        ByteArrayOutputStream jpeg = new ByteArrayOutputStream(1 << 20);
        boolean made = cut.compress(Bitmap.CompressFormat.JPEG, 92, jpeg);
        if (cut != picture) cut.recycle();
        if (!made) throw new IOException("cannot make a JPEG of the picture");
        byte[] bytes = jpeg.toByteArray();
        File image = image(root(c)), dir = image.getParentFile(), part = new File(dir, IMAGE + ".part");
        if (!dir.isDirectory() && !dir.mkdirs()) throw new IOException("cannot make " + dir);
        // The same picture again is not a new one for the daemon (it goes by the file's time).
        if (image.length() != bytes.length || !Arrays.equals(bytes, readAll(image))) {
            try (OutputStream out = new FileOutputStream(part)) {
                out.write(bytes);
            }
            if (!part.renameTo(image)) throw new IOException("cannot rename " + part);
            Log.i(TAG, "wallpaper for iOS: " + size + ", " + bytes.length + " bytes");
        }
        Installer.wake(new File(dir, ".wake"));
        return restartOr(c, Result.SENT);
    }

    /**
     * RESTART if the iOS running now was booted without the Photos poster extension's job
     * (the job cache is written before a boot only, so the file is what launchd has), which a
     * picture needs to be drawn; `otherwise` if not.
     */
    private static Result restartOr(Context c, Result otherwise) {
        File root = root(c);
        if (!image(root).exists() || !Kernel.running()) return otherwise;
        try {
            byte[] cache = readAll(new File(root, "System/Library/xpc/launchd.plist"));
            // A binary plist keeps its strings as they are: the key is in it once the job is.
            return new String(cache, java.nio.charset.StandardCharsets.ISO_8859_1).contains(PHOTOS_EXTENSION) ? otherwise : Result.RESTART;
        } catch (IOException e) {
            return otherwise;
        }
    }

    private static byte[] readAll(File f) throws IOException {
        try (InputStream in = new FileInputStream(f)) {
            ByteArrayOutputStream all = new ByteArrayOutputStream();
            byte[] buf = new byte[65536];
            for (int n; (n = in.read(buf)) > 0; ) all.write(buf, 0, n);
            return all.toByteArray();
        }
    }
}
