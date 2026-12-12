// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

public final class HapticTimingTest {
    private static void check(boolean ok, String what) {
        if (!ok) throw new AssertionError(what);
    }

    public static void main(String[] args) {
        long g = HapticTiming.GRACE_MS;
        // A touch's haptic plays at once, with sound or without.
        check(HapticTiming.due(1000, 1000, true, true, 280) == 1000, "touch with sound");
        check(HapticTiming.due(1000, 1000, true, false, 0) == 1000, "touch without sound");
        // A ring's waits for the speaker's latency (issue #741: 283 ms).
        check(HapticTiming.due(1000, 1000, false, true, 283) == 1283, "ring with sound");
        // Without sound it waits a little for the speaker to start, and is asked again then.
        check(HapticTiming.due(1000, 1000, false, false, 0) == 1000 + g, "waits for the speaker");
        check(HapticTiming.due(1000, 1000 + g / 2, false, true, 250) == 1250, "speaker started meanwhile");
        check(HapticTiming.due(1000, 1000 + g, false, false, 0) == 1000, "no sound came: now");
        // A latency read that cannot be is held to what can.
        check(HapticTiming.due(1000, 1000, false, true, -5) == 1000, "negative latency");
        check(HapticTiming.due(1000, 1000, false, true, 5000) == 1000 + HapticTiming.MAX_LATENCY_MS, "huge latency");

        // Whose a haptic is.
        HapticTiming.reset();
        check(!HapticTiming.byUser(50_000), "nothing touched");
        HapticTiming.touched(50_000, 0, true);
        check(HapticTiming.byUser(50_000 + 10 * HapticTiming.INPUT_MS), "finger held down");
        HapticTiming.touched(60_000, 0, false);
        check(HapticTiming.byUser(60_000 + HapticTiming.INPUT_MS - 1), "just after the finger lifted");
        check(!HapticTiming.byUser(60_000 + HapticTiming.INPUT_MS), "long after the finger lifted");
        HapticTiming.touched(70_000, 1, true);
        HapticTiming.touched(70_010, 2, true);
        HapticTiming.touched(70_020, 1, false);
        check(HapticTiming.byUser(90_000), "one finger of two still down");
        HapticTiming.touched(70_030, 2, false);
        check(!HapticTiming.byUser(90_000), "both lifted");
        HapticTiming.pressed(100_000);
        check(HapticTiming.byUser(100_500), "a key just pressed");
        check(!HapticTiming.byUser(101_000), "a key a second ago");
        System.out.println("HapticTimingTest: ok");
    }
}
