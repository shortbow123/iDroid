// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.os.Handler;
import android.os.HandlerThread;
import android.os.Process;
import android.os.SystemClock;

import java.util.ArrayDeque;

/**
 * Haptic events, played when the sound that goes with them is heard (HapticTiming says when).
 * They play in the order they came, each on this sink's thread.
 */
final class AudioAligned implements HapticDetector.Sink {
    private final HapticDetector.Sink out;
    private final HandlerThread thread;
    private final Handler handler;
    private final Runnable drainer = this::drain;
    private final Object playing = new Object();  // held while an event plays: one at a time, in order
    private final ArrayDeque<Event> queue = new ArrayDeque<>();  // guarded by itself
    private boolean closed;  // guarded by queue

    private static final class Event {
        final long at;
        final boolean byUser;
        final Runnable play;

        Event(long at, boolean byUser, Runnable play) {
            this.at = at;
            this.byUser = byUser;
            this.play = play;
        }
    }

    AudioAligned(HapticDetector.Sink out) {
        this.out = out;
        thread = new HandlerThread("haptic-timing", Process.THREAD_PRIORITY_URGENT_AUDIO);
        thread.start();
        handler = new Handler(thread.getLooper());
    }

    @Override
    public void tap(float strength, float hz) {
        submit(() -> out.tap(strength, hz));
    }

    @Override
    public void sustain(float strength, float hz) {
        submit(() -> out.sustain(strength, hz));
    }

    @Override
    public void sustainEnd() {
        submit(out::sustainEnd);
    }

    private void submit(Runnable play) {
        long now = SystemClock.uptimeMillis();
        Event e = new Event(now, HapticTiming.byUser(now), play);
        synchronized (queue) {
            if (!closed) {
                queue.add(e);
                if (queue.size() == 1) handler.post(drainer);
                return;
            }
        }
        synchronized (playing) {  // closed: after what waited, at once (a vibration's end above all)
            play.run();
        }
    }

    /** Plays what is due, and comes back when the next one is. */
    private void drain() {
        handler.removeCallbacks(drainer);
        while (true) {
            synchronized (playing) {
                Event e;
                long now = SystemClock.uptimeMillis();
                synchronized (queue) {
                    e = queue.peek();
                    if (closed || e == null) return;
                    long due = HapticTiming.due(e.at, now, e.byUser, AudioLink.sounding(now), AudioLink.latencyMs());
                    if (due > now) {
                        handler.postAtTime(drainer, due);
                        return;
                    }
                    queue.poll();
                }
                e.play.run();
            }
        }
    }

    /** What waits plays now, in order, and what comes after plays as it comes. */
    void close() {
        synchronized (playing) {
            Event[] left;
            synchronized (queue) {
                if (closed) return;
                closed = true;
                left = queue.toArray(new Event[0]);
                queue.clear();
            }
            for (Event e : left) e.play.run();
        }
        handler.removeCallbacks(drainer);
        thread.quitSafely();
    }
}
