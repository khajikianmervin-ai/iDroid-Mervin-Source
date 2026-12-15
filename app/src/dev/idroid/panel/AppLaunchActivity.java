// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.Intent;
import android.os.Bundle;
import android.widget.Toast;
import java.io.IOException;

public final class AppLaunchActivity extends Activity {
    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        Intent intent = getIntent();
        String id = intent.getStringExtra("bundle"), instance = intent.getStringExtra("instance");
        try {
            if (!"dev.idroid.panel.OPEN_APP".equals(intent.getAction()) || !IosApps.valid(id)) throw new IOException();
            Volumes.name(instance == null ? "" : instance);
        } catch (IOException e) { finish(); return; }
        if (Device.current(this) != Device.PHONE || !instance.equals(InstancePrefs.active(this))) {
            Toast.makeText(this, getString(R.string.tools_instance_first, instance), Toast.LENGTH_LONG).show();
            finish(); return;
        }
        if (Setup.needed(this)) {
            startActivity(new Intent(this, SetupActivity.class)
                    .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TASK));
            finish(); return;
        }
        if (BackupActivity.busy || SettingsActivity.deleting || DownloadService.running()) {
            Toast.makeText(this, R.string.backup_busy, Toast.LENGTH_LONG).show(); finish(); return;
        }
        startActivity(new Intent(this, MainActivity.class)
                .addFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_CLEAR_TOP));
        GuestBridge.launch(this, id, instance);
        finish();
    }
}
