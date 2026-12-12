// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/**
 * The IPA files that iDroid may delete once their app has installed: one record per install
 * job, in the device's own directory (HOME/ipa-sources/JOB), never in iOS's file system.
 *
 * A record is made only for a file chosen with Settings → Install IPA whose provider let the
 * app keep a write permission (Installer.handle). Its state says what happens to the file:
 *  - "auto": delete it once the job's receipt says installed (the Settings switch was on
 *    when the file was chosen);
 *  - "offer": the install history offers to delete it, once installed;
 *  - "deleted", "gone", "changed", "failed": done, kept for the history to say so.
 * A job that ends any other way (failed, invalid, restored, interrupted, no receipt) keeps its
 * file and loses its record: a file is never deleted unless its app installed.
 *
 * Plain Java (no Android types), so tests/host/IpaSourcesTest.java runs it on the host.
 */
final class IpaSources {
    /** Settings switch (prefs "panel"): delete a chosen IPA file once its app has installed. */
    static final String DELETE_AFTER = "delete_ipa_after_install";
    private static final String ID = "[0-9]{8}-[0-9]{6}-[0-9]{3}-[0-9a-f-]{36}";

    /** What to do with a record now (action()). */
    enum Action { WAIT, DELETE, OFFER, DROP, DONE }

    static final class Source {
        final String job, uri, name;
        final long size;
        String state, note;

        Source(String job, String uri, String name, long size, String state, String note) {
            this.job = job;
            this.uri = uri;
            this.name = name == null ? "" : name;
            this.size = size;
            this.state = state;
            this.note = note == null ? "" : note;
        }

        /** Still waiting to be deleted, or for the user to choose: its permission is needed. */
        boolean open() {
            return "auto".equals(state) || "offer".equals(state);
        }
    }

    final File dir;

    IpaSources(File home) {
        dir = new File(home, "ipa-sources");
    }

    /**
     * What a record calls for, given its job's stage (null when the job is no longer listed)
     * and whether that stage is final.
     */
    static Action action(Source s, String stage, boolean finished) {
        if (stage == null) return Action.DROP;
        if (!s.open()) return Action.DONE;
        if (!finished) return Action.WAIT;
        if (!"installed".equals(stage)) return Action.DROP;
        return "auto".equals(s.state) ? Action.DELETE : Action.OFFER;
    }

    private static String clean(String s) {
        if (s == null) return "";
        return s.substring(0, Math.min(s.length(), 300)).replaceAll("\\p{Cntrl}", " ");
    }

    void record(String job, String uri, String name, long size, boolean auto) throws IOException {
        if (!job.matches(ID)) throw new IOException("Invalid job id");
        write(new Source(job, uri, name, size, auto ? "auto" : "offer", ""));
    }

    void set(Source s, String state, String note) throws IOException {
        s.state = state;
        s.note = clean(note);
        write(s);
    }

    private void write(Source s) throws IOException {
        Files.createDirectories(dir.toPath());
        String value = clean(s.uri) + "\n" + clean(s.name) + "\n" + s.size + "\n" + s.state + "\n" + clean(s.note);
        File tmp = new File(dir, s.job + ".tmp");
        Files.deleteIfExists(tmp.toPath());
        Files.write(tmp.toPath(), value.getBytes(StandardCharsets.UTF_8), StandardOpenOption.CREATE_NEW);
        Files.move(tmp.toPath(), new File(dir, s.job).toPath(), StandardCopyOption.ATOMIC_MOVE);
    }

    Source get(String job) {
        if (job == null || !job.matches(ID)) return null;
        File f = new File(dir, job);
        try {
            if (!Files.isRegularFile(f.toPath(), LinkOption.NOFOLLOW_LINKS) || f.length() > 8192) return null;
            String[] row = new String(Files.readAllBytes(f.toPath()), StandardCharsets.UTF_8).split("\n", 5);
            if (row.length != 5 || row[0].isEmpty()) return null;
            return new Source(job, row[0], row[1], Long.parseLong(row[2]), row[3], row[4]);
        } catch (IOException | NumberFormatException e) {
            return null;
        }
    }

    List<Source> all() {
        List<Source> out = new ArrayList<>();
        String[] ids = dir.list();
        if (ids == null) return out;
        Arrays.sort(ids);
        for (String id : ids) {
            Source s = get(id);
            if (s != null) out.add(s);
        }
        return out;
    }

    void drop(String job) throws IOException {
        if (job != null && job.matches(ID)) Files.deleteIfExists(new File(dir, job).toPath());
    }

    /** Whether another open record still needs the permission for this file. */
    boolean needed(String uri, String exceptJob) {
        for (Source s : all())
            if (s.open() && s.uri.equals(uri) && !s.job.equals(exceptJob)) return true;
        return false;
    }
}
