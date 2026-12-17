// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Context;
import android.content.Intent;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.DocumentsContract;
import android.provider.Settings;
import android.widget.Toast;

import java.io.File;

/**
 * The folder of this phone's storage that the Mac has as its volume Android (ikernel --share).
 * macOS's programs open its files themselves, by name, so it takes Android's permission for all
 * files and a folder with a path: not a cloud's.
 */
final class MacShare {
    private static final int PICK = 0x4653;

    static boolean supported() { return Build.VERSION.SDK_INT >= 30; }

    static boolean allowed() { return supported() && Environment.isExternalStorageManager(); }

    static File storage() { return Environment.getExternalStorageDirectory(); }

    static File downloads() {
        return Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS);
    }

    /** How a folder is named to its owner: below the storage, as Android's Files app has it. */
    static String label(Context c, String path) {
        if (path == null) return c.getString(R.string.mac_share_off);
        String all = storage().getPath();
        if (path.equals(all)) return c.getString(R.string.mac_share_all);
        return path.startsWith(all + "/") ? path.substring(all.length() + 1) : path;
    }

    static void askPermission(Activity a) {
        new AlertDialog.Builder(a, R.style.Idroid_Dialog)
                .setTitle(R.string.mac_share_allow_title)
                .setMessage(R.string.mac_share_allow)
                .setPositiveButton(R.string.mac_share_open_settings, (d, i) -> {
                    Intent one = new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                            Uri.fromParts("package", a.getPackageName(), null));
                    try {
                        a.startActivity(one);
                    } catch (android.content.ActivityNotFoundException e) {
                        a.startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
                    }
                })
                .setNegativeButton(android.R.string.cancel, null).show();
    }

    static void pick(Activity a) {
        try {
            a.startActivityForResult(new Intent(Intent.ACTION_OPEN_DOCUMENT_TREE), PICK);
        } catch (android.content.ActivityNotFoundException e) {
            Toast.makeText(a, R.string.ipa_no_picker, Toast.LENGTH_LONG).show();
        }
    }

    /** Whether the result was a folder for the Mac, now kept. */
    static boolean picked(Activity a, int request, int result, Intent data) {
        if (request != PICK || result != Activity.RESULT_OK || data == null || data.getData() == null) return false;
        Uri tree = data.getData();
        String path = DocumentsContract.isTreeUri(tree)
                ? SharePath.of(tree.getAuthority(), DocumentsContract.getTreeDocumentId(tree), storage().getPath()) : null;
        if (path == null || !new File(path).isDirectory()) {
            Toast.makeText(a, R.string.mac_share_no_path, Toast.LENGTH_LONG).show();
            return false;
        }
        MacSpecs.setShare(a, path);
        return true;
    }
}
