// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** The path of a folder that Android's file picker names. */
final class SharePath {
    private SharePath() { }

    /** Null: one that is not in this phone's storage or on its card. */
    static String of(String authority, String id, String storage) {
        if (!"com.android.externalstorage.documents".equals(authority) || id == null) return null;
        int colon = id.indexOf(':');
        if (colon <= 0) return null;
        String volume = id.substring(0, colon), rest = id.substring(colon + 1);
        String base = "primary".equals(volume) ? storage
                : "home".equals(volume) ? storage + "/Documents" : "/storage/" + volume;
        return rest.isEmpty() ? base : base + "/" + rest;
    }
}
