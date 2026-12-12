// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.nio.file.Files;

public final class IpaSourcesTest {
    static void check(boolean ok) { if (!ok) throw new AssertionError(); }

    static void delete(File f) {
        File[] children = f.listFiles();
        if (children != null) for (File c : children) delete(c);
        f.delete();
    }

    public static void main(String[] args) throws Exception {
        File home = Files.createTempDirectory("ipa-source-test").toFile();
        try {
            IpaSources store = new IpaSources(home);
            String a = InstallJobs.newId(), b = InstallJobs.newId(), c = InstallJobs.newId();
            String uri = "content://com.android.externalstorage.documents/document/primary%3ADownload%2FReader.ipa";
            store.record(a, uri, "Reader.ipa", 1234, true);
            store.record(b, uri, "Reader.ipa", 1234, false);
            store.record(c, "content://x/y", "Other\nName.ipa", -1, false);
            try {
                store.record("../escape", uri, "x", 1, true);
                throw new AssertionError("expected an invalid id");
            } catch (java.io.IOException expected) { }
            check(store.get("../escape") == null);
            check(store.all().size() == 3);

            IpaSources.Source s = store.get(a);
            check(s.uri.equals(uri) && s.name.equals("Reader.ipa") && s.size == 1234 && "auto".equals(s.state));
            check(store.get(c).name.equals("Other Name.ipa"));  // control characters do not break the record

            // Nothing is deleted before the app has installed, nor when it did not.
            check(IpaSources.action(s, "waiting", false) == IpaSources.Action.WAIT);
            check(IpaSources.action(s, "moving", false) == IpaSources.Action.WAIT);
            for (String end : new String[]{"failed", "invalid", "unpack_failed", "interrupted", "restored", "unknown"})
                check(IpaSources.action(s, end, true) == IpaSources.Action.DROP);
            check(IpaSources.action(s, null, false) == IpaSources.Action.DROP);
            check(IpaSources.action(s, "installed", true) == IpaSources.Action.DELETE);
            check(IpaSources.action(store.get(b), "installed", true) == IpaSources.Action.OFFER);

            // Both jobs came from the same file: its permission is needed while the other is open.
            check(store.needed(uri, a));
            store.set(store.get(b), "deleted", "");
            check(!store.needed(uri, a));
            IpaSources.Source done = store.get(b);
            check("deleted".equals(done.state) && !done.open());
            check(IpaSources.action(done, "installed", true) == IpaSources.Action.DONE);
            check(IpaSources.action(done, null, false) == IpaSources.Action.DROP);

            store.drop(a);
            check(store.get(a) == null && store.all().size() == 2);
            store.drop("../../etc");  // ignored
            System.out.println("IpaSourcesTest: ok");
        } finally {
            delete(home);
        }
    }
}
