// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import android.os.FileObserver;
import android.util.Log;

import java.io.File;
import java.io.IOException;

/** The iOS UI publishes a complete file after confirmation and follows its UUID in install-jobs. */
final class GuestShare {
    private final Context app;
    private final File home;
    private InstallJobs store;
    private FileObserver observer;

    GuestShare(Context context, File home) {
        app = context.getApplicationContext();
        this.home = home;
    }

    @SuppressWarnings("deprecation")
    synchronized void start() {
        if (observer != null) return;
        try { Volumes.recover(home); }
        catch (IOException e) { Log.e("iDroid", "Cannot recover data volume", e); return; }
        store = new InstallJobs(home);
        File dir = store.shares;
        if (!dir.isDirectory() && !dir.mkdirs()) {
            Log.e("iDroid", "Cannot create guest share directory");
            return;
        }
        observer = new FileObserver(dir.getPath(), FileObserver.MOVED_TO) {
            @Override public void onEvent(int event, String path) {
                if (path != null) claim(path);
            }
        };
        observer.startWatching();
        for (File folder : new File[]{store.pendingShares, dir}) {
            String[] pending = folder.list();
            if (pending != null) for (String key : pending) claim(key);
        }
    }

    synchronized void stop() {
        if (observer != null) observer.stopWatching();
        observer = null;
        store = null;
    }

    private synchronized void claim(String key) {
        InstallJobs current = store;
        if (observer != null && current != null && key.startsWith("install-"))
            Installer.shared(app, current, key);
    }
}
