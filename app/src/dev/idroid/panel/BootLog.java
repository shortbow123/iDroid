// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;

import java.io.File;
import java.io.IOException;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;

/**
 * The boot log: the last lines of ikernel's log (files/ikernel.log), which the boot screen
 * shows under its animation where the settings say so (PanelView), as a computer that boots
 * verbosely shows its kernel's. With the setting on, a boot is told to say which programs it
 * starts and which processes end (`--log proc`, Kernel.boot); whatever else the log is asked
 * for (files/ikernel.args) shows as well.
 *
 * The file is read on a thread of its own, and only while somebody asks for its lines.
 */
final class BootLog {
    private static final String PREFS = "boot", SHOWN = "log";
    /** As many lines as a screen takes, from as much of the file's end as holds them. */
    static final int LINES = 40;
    private static final int TAIL = 16 << 10, LONGEST_LINE = 200;
    private static final long EVERY_MS = 200, WANTED_FOR_MS = 1000;
    /** What every line of ikernel's own begins with: the screen is narrow. */
    private static final String PREFIX = "ikernel: ";

    /** Should the boot screen show the log (the settings' switch)? */
    static boolean shown(Context c) {
        return c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean(SHOWN, false);
    }

    static void show(Context c, boolean on) {
        c.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean(SHOWN, on).apply();
    }

    private final File file;
    private volatile String[] lines = {};
    private long wantedUntil;  // guarded by this
    private Thread reader;     // guarded by this

    BootLog(Context c) {
        this.file = new File(Kernel.home(c), "ikernel.log");
    }

    /** The log's last lines, the newest last, and they are kept up to date for a moment more. */
    String[] lines() {
        synchronized (this) {
            wantedUntil = System.nanoTime() / 1_000_000 + WANTED_FOR_MS;
            if (reader == null) {
                reader = new Thread(this::read, "boot-log");
                reader.setDaemon(true);
                reader.start();
            }
        }
        return lines;
    }

    private void read() {
        long seenLength = -1, seenModified = -1;
        while (true) {
            synchronized (this) {
                if (System.nanoTime() / 1_000_000 >= wantedUntil) {  // nobody looks: the next who does starts another
                    reader = null;
                    return;
                }
            }
            long length = file.length(), modified = file.lastModified();
            if (length != seenLength || modified != seenModified) {
                seenLength = length;
                seenModified = modified;
                lines = tail(file);
            }
            try {
                Thread.sleep(EVERY_MS);
            } catch (InterruptedException e) {
                synchronized (this) { reader = null; }
                return;
            }
        }
    }

    /** The last LINES lines of what the file's last TAIL bytes hold. */
    static String[] tail(File f) {
        byte[] bytes;
        boolean whole;
        try (RandomAccessFile in = new RandomAccessFile(f, "r")) {
            long length = in.length(), from = Math.max(0, length - TAIL);
            whole = from == 0;
            bytes = new byte[(int) (length - from)];
            in.seek(from);
            int have = 0;
            for (int n; have < bytes.length && (n = in.read(bytes, have, bytes.length - have)) > 0; ) have += n;
            if (have < bytes.length) bytes = java.util.Arrays.copyOf(bytes, have);  // it was cut meanwhile (a new boot)
        } catch (IOException e) {
            return new String[0];  // no boot has written one yet
        }
        String[] all = new String(bytes, StandardCharsets.UTF_8).split("\n");
        java.util.ArrayList<String> out = new java.util.ArrayList<>();
        // Not the first of them unless the file begins there: it is a line's end.
        for (int i = whole ? 0 : 1; i < all.length; ++i) {
            String line = clean(all[i]);
            if (!line.isEmpty()) out.add(line);
        }
        int skip = Math.max(0, out.size() - LINES);
        return out.subList(skip, out.size()).toArray(new String[0]);
    }

    /** A line as the screen shows it: without ikernel's name before it, without what is not text, not endless. */
    static String clean(String line) {
        if (line.startsWith(PREFIX)) line = line.substring(PREFIX.length());
        StringBuilder s = new StringBuilder(Math.min(line.length(), LONGEST_LINE));
        for (int i = 0; i < line.length() && s.length() < LONGEST_LINE; ++i) {
            char ch = line.charAt(i);
            if (ch == '\t') s.append("  ");
            else if (ch >= ' ' && ch != 0x7F && ch != 0xFFFD) s.append(ch);
        }
        int end = s.length();
        while (end > 0 && s.charAt(end - 1) == ' ') --end;
        return s.substring(0, end);
    }
}
