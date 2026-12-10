// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.content.SharedPreferences;
import android.os.SystemClock;

/**
 * How far a boot of iOS is, for the bar under the boot animation (PanelView): a number from 0
 * to 1. A boot tells two things of itself: that its panel is there (backboardd serves the
 * panel link) and that its Home Screen is up (HomeReady). Between them the bar goes by the
 * clock, against how long the boots before this one took to get to each on this device; it
 * slows down towards the next of the two and waits short of it, so a boot that takes longer
 * than the last does not show a full bar, and one that hangs shows a bar that stands still.
 *
 * When a boot began is kept (Kernel.boot says so), for an app process that comes later to a
 * boot under way. Times are SystemClock.uptimeMillis, as PanelView's are.
 */
final class BootProgress {
    private static final String PREFS = "boot";
    private static final String UPTIME = "uptime", WALL = "wall", FIRST = "first";
    private static final String TO_PANEL = "to-panel", TO_HOME = "to-home", LEARNED = "learned";
    /** Until a boot has been timed here: the panel after 20 seconds or so, the Home Screen within a minute. */
    private static final long PANEL_MS = 20_000, HOME_MS = 50_000;
    /** The first boot of a Data volume takes longer by this (it builds the app registry), and is not learnt from. */
    private static final long FIRST_EXTRA_MS = 45_000;
    /** A time to learn from: not a clock that was set meanwhile. */
    private static final long SHORTEST_MS = 1_000, LONGEST_MS = 15 * 60_000;
    /** How far of a stretch the bar goes at the clock's pace, and where it comes to wait: short of its end. */
    private static final float STEADY = 0.7f, WAITS_AT = 0.95f;

    /** When the boot began. */
    final long started;
    /** How long the panel and the Home Screen are expected to take, from the start. */
    private final long toPanel, toHome;
    /** This process saw the boot begin: when its panel comes is when the panel came. */
    private final boolean watched;
    private final boolean first;
    private final Context app;
    private boolean panelLearnt;

    private BootProgress(Context app, long started, long toPanel, long toHome, boolean watched, boolean first) {
        this.app = app;
        this.started = started;
        this.toPanel = toPanel;
        this.toHome = Math.max(toHome, toPanel + SHORTEST_MS);
        this.watched = watched;
        this.first = first;
    }

    private static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    /** A boot begins now (Kernel.boot, about to start ikernel). */
    static synchronized void begin(Context c) {
        begun = SystemClock.uptimeMillis();
        prefs(c).edit().putLong(UPTIME, begun).putLong(WALL, System.currentTimeMillis())
                .putBoolean(FIRST, Setup.firstBoot(c)).apply();
    }

    // The boot this process began and nobody has asked for yet (0: none): who asks first, right
    // after it began, sees it whole.
    private static long begun;

    /** The boot under way or done, or null if nothing is known of one (a system started by a script). */
    static synchronized BootProgress current(Context c) {
        SharedPreferences p = prefs(c);
        long started = p.getLong(UPTIME, 0), now = SystemClock.uptimeMillis();
        if (started <= 0 || started > now) return null;  // none, or one before this device restarted
        boolean first = p.getBoolean(FIRST, false), watched = started == begun;
        begun = 0;
        long extra = first ? FIRST_EXTRA_MS : 0;
        return new BootProgress(c.getApplicationContext(), started, p.getLong(TO_PANEL, PANEL_MS),
                p.getLong(TO_HOME, HOME_MS) + extra, watched, first);
    }

    /**
     * How far the boot is at `now`: its panel came at `panelAt` (0: not yet), its Home Screen
     * is up or not.
     */
    float at(long now, long panelAt, boolean home) {
        if (home) return 1;
        float split = Math.max(0.15f, Math.min(0.8f, (float) toPanel / toHome));
        if (panelAt == 0) return split * stretch((now - started) / (float) toPanel);
        // A process that came to the boot later has seen the panel later than it came.
        long came = watched ? Math.max(panelAt, started) : Math.min(panelAt, started + toPanel);
        return split + (1 - split) * stretch((now - came) / (float) (toHome - toPanel));
    }

    /**
     * How far of a stretch the bar is when `u` of the time the stretch is expected to take has
     * passed: with the clock at first, then ever more slowly towards WAITS_AT, which it never
     * reaches.
     */
    static float stretch(float u) {
        if (u <= 0) return 0;
        if (u <= STEADY) return u;
        float rest = WAITS_AT - STEADY;
        return STEADY + rest * (1 - (float) Math.exp(-(u - STEADY) / rest));
    }

    /** The panel came at `panelAt`: what the next boot's bar expects, if this process saw this boot whole. */
    synchronized void panelCame(long panelAt) {
        if (!watched || first || panelLearnt) return;
        panelLearnt = true;
        learn(TO_PANEL, toPanel, panelAt - started);
    }

    /**
     * The Home Screen came up at `wall` (System.currentTimeMillis: when iOS wrote the file that
     * says so, so it holds as well for a process that was not there then). Once for a boot.
     */
    static void homeCame(Context c, long wall) {
        SharedPreferences p = prefs(c);
        long began = p.getLong(WALL, 0);
        if (began == 0 || p.getLong(LEARNED, 0) == began) return;
        p.edit().putLong(LEARNED, began).apply();
        if (!p.getBoolean(FIRST, false)) learn(p, TO_HOME, p.getLong(TO_HOME, HOME_MS), wall - began);
    }

    private void learn(String key, long expected, long took) {
        learn(prefs(app), key, expected, took);
    }

    /** Halfway from what was expected to what it took: one slow boot does not make the next bar a slow one. */
    private static void learn(SharedPreferences p, String key, long expected, long took) {
        if (took < SHORTEST_MS || took > LONGEST_MS) return;
        p.edit().putLong(key, p.contains(key) ? (expected + took) / 2 : took).apply();
    }
}
