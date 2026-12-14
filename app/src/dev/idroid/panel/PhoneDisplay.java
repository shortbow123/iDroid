// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

/**
 * The phone's logical size and the pixels drawn per point, fixed for one boot.
 *
 * The interface is a width in points (or NATIVE: as many as make this phone's own pixels at the
 * chosen scale), and the shape is the iPhone's (844 by 390 points) or this phone's screen. ikernel
 * takes the result as --phone-display WxH@S and checks it by the same rules (identity.cpp).
 */
final class PhoneDisplay {
    static final String PREFS = "phone-display", WIDTH = "points", SCALE = "scale", SHAPE = "shape";
    static final int[] WIDTHS = {320, 346, 390, 460, 520};
    /** WIDTH: this phone's pixels, one for one (its shape too). */
    static final int NATIVE = 0;
    /** SHAPE: the iPhone's, or this phone's screen (its long side over its short side). */
    static final int SHAPE_IPHONE = 0, SHAPE_PHONE = 1;
    /** The points a width may have, and the height over the width: ikernel's limits too. */
    static final int MIN_POINTS = 300, MAX_POINTS = 560;
    static final float MIN_RATIO = 1.6f, MAX_RATIO = 2.6f;

    final int points, scale, width, height;
    final boolean nativePixels, phoneShape;

    PhoneDisplay(int requested, int quality) {
        this(requested, quality, SHAPE_IPHONE, 0, 0);
    }

    /**
     * screenWidth and screenHeight are this phone's screen in pixels, either way round (0 where
     * unknown: then NATIVE is 390 points and the shape is the iPhone's).
     */
    PhoneDisplay(int requested, int quality, int shape, int screenWidth, int screenHeight) {
        scale = quality == 2 ? 2 : 3;
        int shortSide = Math.min(screenWidth, screenHeight), longSide = Math.max(screenWidth, screenHeight);
        boolean known = shortSide > 0;
        nativePixels = requested == NATIVE && known;
        phoneShape = known && (nativePixels || shape == SHAPE_PHONE);
        int valid = 390;
        if (nativePixels) {
            // Even points, so that the pixels are even at either scale.
            valid = 2 * Math.round(shortSide / (2f * scale));
            valid = Math.max(MIN_POINTS, Math.min(MAX_POINTS, valid));
        } else {
            for (int w : WIDTHS) if (w == requested) valid = w;
        }
        points = valid;
        width = points * scale;
        // Round in points first so both backing scales have the same layout and even pixels.
        float ratio = phoneShape ? Math.max(MIN_RATIO, Math.min(MAX_RATIO, (float) longSide / shortSide)) : 844f / 390f;
        height = 2 * Math.round(points * ratio / 2f) * scale;
    }

    private PhoneDisplay(int points, int scale, int heightPoints) {
        this.points = points;
        this.scale = scale;
        width = points * scale;
        height = heightPoints * scale;
        nativePixels = false;
        phoneShape = heightPoints != 2 * Math.round(points * 422f / 390f);
    }

    /** A --phone-display spec, WxH@S, as ikernel would take it; null where it would not. */
    static PhoneDisplay parse(String spec) {
        java.util.regex.Matcher m = java.util.regex.Pattern.compile("(\\d{1,5})x(\\d{1,5})@([23])").matcher(spec);
        if (!m.matches()) return null;
        int w = Integer.parseInt(m.group(1)), h = Integer.parseInt(m.group(2)), s = Integer.parseInt(m.group(3));
        if (w % s != 0 || h % s != 0) return null;
        int pw = w / s, ph = h / s;
        if (pw < MIN_POINTS || pw > MAX_POINTS || ph % 2 != 0) return null;
        if (ph * 10 < pw * 16 || ph * 10 > pw * 26) return null;  // MIN_RATIO, MAX_RATIO
        return new PhoneDisplay(pw, s, ph);
    }

    String spec() { return mode() + "@" + scale; }

    PhoneDisplay effective(java.util.List<String> args) {
        int i = args.lastIndexOf("--phone-display");
        if (i < 0) return standard() ? null : this;
        PhoneDisplay given = i + 1 < args.size() ? parse(args.get(i + 1)) : null;
        if (given == null) throw new IllegalArgumentException("Invalid --phone-display");
        return given;
    }

    boolean standard() { return points == 390 && scale == 3 && !phoneShape; }
    String mode() { return width + "x" + height; }
}
