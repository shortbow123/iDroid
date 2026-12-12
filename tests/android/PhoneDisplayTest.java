// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

public final class PhoneDisplayTest {
    public static void main(String[] args) {
        if (!new PhoneDisplay(-1, 0).standard()) throw new AssertionError();
        if (!new PhoneDisplay(390, 3).mode().equals("1170x2532")) throw new AssertionError();
        if (!new PhoneDisplay(390, 2).mode().equals("780x1688")) throw new AssertionError();
        PhoneDisplay stock = new PhoneDisplay(390, 3);
        if (stock.effective(java.util.Collections.emptyList()) != null) throw new AssertionError();
        if (!stock.effective(java.util.Arrays.asList("--phone-display", stock.spec(),
                "--phone-display", "780x1688@2")).mode().equals("780x1688")) throw new AssertionError();
        try {
            stock.effective(java.util.Arrays.asList("--phone-display", "123x456@2"));
            throw new AssertionError();
        } catch (IllegalArgumentException expected) { }
        // This phone's own pixels and shape, and the shapes kept inside ikernel's limits.
        PhoneDisplay nat = new PhoneDisplay(PhoneDisplay.NATIVE, 3, PhoneDisplay.SHAPE_IPHONE, 2400, 1080);
        if (!nat.mode().equals("1080x2400") || !nat.nativePixels || !nat.phoneShape || nat.standard())
            throw new AssertionError(nat.mode());
        if (!new PhoneDisplay(PhoneDisplay.NATIVE, 2, 0, 1080, 2400).mode().equals("1080x2400")) throw new AssertionError();
        if (!new PhoneDisplay(PhoneDisplay.NATIVE, 3, 0, 1440, 3120).mode().equals("1440x3120")) throw new AssertionError();
        if (!new PhoneDisplay(PhoneDisplay.NATIVE, 3, 0, 0, 0).standard()) throw new AssertionError();  // screen unknown
        PhoneDisplay tall = new PhoneDisplay(390, 3, PhoneDisplay.SHAPE_PHONE, 1080, 2400);
        if (!tall.mode().equals("1170x2598") || tall.standard()) throw new AssertionError(tall.mode());
        if (!new PhoneDisplay(390, 3, PhoneDisplay.SHAPE_IPHONE, 1080, 2400).standard()) throw new AssertionError();
        PhoneDisplay square = new PhoneDisplay(390, 3, PhoneDisplay.SHAPE_PHONE, 1812, 2176);  // a foldable, open
        if (square.height != 2 * Math.round(390 * PhoneDisplay.MIN_RATIO / 2f) * 3) throw new AssertionError(square.mode());
        if (!stock.effective(java.util.Arrays.asList("--phone-display", "1080x2400@3")).mode().equals("1080x2400"))
            throw new AssertionError();
        for (String bad : new String[]{"1080x2400@4", "1081x2400@3", "1080x2403@3", "1080x1080@3", "3000x6000@3", "1080x2400"})
            if (PhoneDisplay.parse(bad) != null) throw new AssertionError(bad);
        int[][] screens = {{1080, 2400}, {1080, 2340}, {1440, 3120}, {1344, 2992}, {1080, 2412}, {1812, 2176}, {720, 1600}};
        for (int[] s : screens) for (int q = 2; q <= 3; q++) {
            PhoneDisplay[] made = {new PhoneDisplay(PhoneDisplay.NATIVE, q, 0, s[0], s[1]),
                    new PhoneDisplay(346, q, PhoneDisplay.SHAPE_PHONE, s[0], s[1])};
            for (PhoneDisplay p : made)  // whatever the app makes, ikernel takes (identity.cpp's rules)
                if (PhoneDisplay.parse(p.spec()) == null) throw new AssertionError(p.spec());
        }
        for (int w : PhoneDisplay.WIDTHS) {
            PhoneDisplay fast = new PhoneDisplay(w, 2), full = new PhoneDisplay(w, 3);
            if (fast.height * 3 != full.height * 2 || fast.width * 3 != full.width * 2
                    || full.height % 2 != 0 || full.width % 2 != 0) throw new AssertionError(w);
            for (PhoneDisplay p : new PhoneDisplay[]{fast, full})
                System.out.println(p.mode() + "@" + p.scale);
        }
    }
}
