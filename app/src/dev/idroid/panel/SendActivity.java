// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.content.Intent;
import android.net.Uri;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.widget.Toast;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;

/**
 * "Send to iOS" in Android's share sheet, for files: they go to the "From Android" folder of
 * On My iPhone in iOS's Files app (IosFiles). Nothing of its own shows; a toast says what
 * happened. iOS need not be running: the Files app shows the files when it looks.
 */
public final class SendActivity extends Activity {
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        // Recreated (the manifest keeps it through rotation and resizing; this is for the rest):
        // the first instance's copy is still running, and the share is not taken twice.
        if (savedInstanceState != null) {
            finish();
            return;
        }
        if (Setup.needed(this)) {
            Toast.makeText(this, R.string.ipa_no_ios, Toast.LENGTH_LONG).show();
            finish();
            return;
        }
        Intent intent = getIntent();
        ArrayList<Uri> files = new ArrayList<>();
        if (Intent.ACTION_SEND.equals(intent.getAction())) {
            Uri u = intent.getParcelableExtra(Intent.EXTRA_STREAM);
            if (u != null) files.add(u);
        } else if (Intent.ACTION_SEND_MULTIPLE.equals(intent.getAction())) {
            ArrayList<Uri> us = intent.getParcelableArrayListExtra(Intent.EXTRA_STREAM);
            if (us != null) files.addAll(us);
        }
        if (files.isEmpty()) {
            finish();
            return;
        }
        Device device = Device.current(this);
        File home = device.home(this);
        String expected = Volumes.identity(home);
        if (expected == null || Volumes.EMPTY.equals(expected)) {
            Toast.makeText(this, R.string.backup_busy, Toast.LENGTH_LONG).show();
            finish();
            return;
        }
        // The share permission belongs to the app; keep the whole batch on the volume worker so
        // a backup or volume switch cannot overlap the copy. Never write into another instance.
        final android.content.Context app = getApplicationContext();
        Handler main = new Handler(Looper.getMainLooper());
        Volumes.transfers.execute(() -> {
            boolean same = Device.current(app) == device && expected.equals(Volumes.identity(home));
            File storage = same ? IosFiles.localStorage(app) : null;
            int done = 0;
            String failure = null;
            if (!same || storage == null) {
                failure = getString(same ? R.string.send_no_files_app : R.string.backup_busy);
            } else {
                File dir = new File(storage, getString(R.string.send_folder));
                dir.mkdirs();
                IosFiles.shared(dir);
                for (Uri u : files) if (copy(app, u, dir)) done++;
            }
            int n = done;
            String error = failure;
            main.post(() -> {
                if (error != null) Toast.makeText(this, error, Toast.LENGTH_LONG).show();
                else Toast.makeText(this, getResources().getQuantityString(R.plurals.send_files_done, n, n, files.size()),
                        Toast.LENGTH_LONG).show();
                finish();
            });
        });
    }

    private boolean copy(android.content.Context c, Uri u, File dir) {
        String name = Installer.displayName(c, u);
        if (name == null || name.isEmpty()) name = u.getLastPathSegment();
        if (name == null || name.isEmpty()) name = "file";
        name = name.replace('/', '_');
        if (name.startsWith(".")) name = "_" + name;
        File f = new File(dir, name);
        for (int k = 2; f.exists(); k++) {
            int dot = name.lastIndexOf('.');
            f = new File(dir, (dot > 0 ? name.substring(0, dot) : name) + " (" + k + ")" + (dot > 0 ? name.substring(dot) : ""));
        }
        try (InputStream in = c.getContentResolver().openInputStream(u); OutputStream out = new FileOutputStream(f)) {
            if (in == null) throw new IOException("no stream");
            byte[] buf = new byte[1 << 16];
            for (int r; (r = in.read(buf)) > 0; ) out.write(buf, 0, r);
        } catch (IOException | SecurityException e) {
            f.delete();
            return false;
        }
        IosFiles.shared(f);
        return true;
    }
}
