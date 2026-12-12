// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * When an iOS haptic is to be felt. iOS renders a haptic and the sound that goes with it at
 * once, but they reach this device by two ways: the haptic straight to the motor, the sound
 * through the audio link and an AudioTrack, which plays it a quarter of a second later and
 * more (upstream issue #741: 283 ms on a Xiaomi 15 Pro). A ring's buzz was felt before its
 * sound was heard.
 *
 * So a haptic that no touch of the user's asked for waits for the sound: while the speaker
 * plays, as long as the speaker's latency; where it does not, a short while to see whether
 * sound starts with it (a ringtone's speaker starts with its actuator), then it plays. What
 * follows a touch, a key or the crown plays at once, as it did: the finger is what it goes
 * with, and the keyboard's click would rather be late than the feel of the key.
 *
 * Times are in milliseconds of one monotonic clock (SystemClock.uptimeMillis in the app).
 */
final class HapticTiming {
    /** For this long after the user's last touch, key or turn, a haptic is the user's. */
    static final long INPUT_MS = 1000;
    /** How long a haptic without the user's input waits for the speaker to start. */
    static final long GRACE_MS = 100;
    /** The most a haptic waits for the sound: past it, the latency read is taken for wrong. */
    static final long MAX_LATENCY_MS = 600;

    private static volatile long lastInput = Long.MIN_VALUE / 2;
    private static long fingers;  // a bit for each finger down, guarded by the class

    private HapticTiming() { }

    /** A finger's change at `now`: `down` while it is on the screen (it went down or moved). */
    static synchronized void touched(long now, int finger, boolean down) {
        long bit = finger >= 0 && finger < 64 ? 1L << finger : 0;
        if (down) fingers |= bit;
        else fingers &= ~bit;
        lastInput = now;
    }

    /** A key, a button or the crown, at `now`. */
    static void pressed(long now) {
        lastInput = now;
    }

    /** Whether a haptic at `now` is the user's: a finger is down, or one was a moment ago. */
    static boolean byUser(long now) {
        synchronized (HapticTiming.class) {
            if (fingers != 0) return true;
        }
        return now - lastInput < INPUT_MS;
    }

    /**
     * When a haptic asked for `at` is to play, asked at `now`. A time after `now` that the
     * speaker may still change is asked again then: by then it is the answer.
     *
     * @param byUser   what byUser said at `at`
     * @param sounding whether the speaker plays at `now`
     * @param latency  how long a sample given to the speaker now takes to be heard, in ms
     */
    static long due(long at, long now, boolean byUser, boolean sounding, long latency) {
        if (byUser) return at;
        if (sounding) return at + Math.max(0, Math.min(MAX_LATENCY_MS, latency));
        if (now < at + GRACE_MS) return at + GRACE_MS;
        return at;
    }

    /** For tests: no input yet. */
    static synchronized void reset() {
        fingers = 0;
        lastInput = Long.MIN_VALUE / 2;
    }
}
