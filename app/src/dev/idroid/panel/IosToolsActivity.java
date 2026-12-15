// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.app.*;
import android.content.*;
import android.hardware.*;
import android.os.*;
import android.text.InputType;
import android.view.*;
import android.widget.*;
import java.io.*;
import java.util.*;

public final class IosToolsActivity extends Activity {
    private Ui ui;
    private LinearLayout body;
    private String page, identity;
    private boolean working;
    private int revision;
    static void open(Activity activity, String page) {
        activity.startActivity(new Intent(activity, IosToolsActivity.class).putExtra("page", page));
    }
    @Override public void onCreate(Bundle state) {
        super.onCreate(state); ui = new Ui(this); page = getIntent().getStringExtra("page"); render();
    }
    @Override public void onResume() { super.onResume(); if (body != null && !working) render(); }
    private boolean available() {
        return Device.current(this) == Device.PHONE && Device.PHONE.installed(this)
                && !BackupActivity.busy && !SettingsActivity.deleting && !DownloadService.running();
    }
    private void render() {
        if (working) return;
        revision++;
        ScrollView scroll = new ScrollView(this); scroll.setFillViewport(true); scroll.setBackgroundColor(ui.bg);
        body = new LinearLayout(this); body.setOrientation(LinearLayout.VERTICAL);
        int pad = ui.dp(20); body.setPadding(pad, pad, pad, pad); scroll.addView(body); setContentView(scroll); ui.column(body);
        identity = Volumes.identity(Device.PHONE.home(this));
        if (!available() || identity == null) { ui.paragraph(body, getString(R.string.backup_busy)); return; }
        switch (page == null ? "" : page) {
            case "shortcuts": shortcuts(); break;
            case "storage": storage(); break;
            case "input": input(); break;
            case "sensors": sensors(); break;
            case "notifications": notifications(); break;
            case "display": display(); break;
            default: finish();
        }
    }
    private LinearLayout card(int title) { setTitle(title); return ui.card(body, getString(title)); }
    private void error(Throwable failure) {
        if (isFinishing() || isDestroyed()) return;
        new AlertDialog.Builder(this).setMessage(getString(R.string.backup_error, failure.getMessage()))
                .setPositiveButton(android.R.string.ok, null).show();
    }
    private void shortcuts() {
        LinearLayout card = card(R.string.tools_shortcuts);
        ui.footer(card, getString(R.string.tools_shortcuts_detail));
        int current = revision; String expected = identity;
        Volumes.transfers.execute(() -> {
            List<IosApps.App> apps = IosApps.list(Device.PHONE.home(this));
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed() || revision != current || !expected.equals(Volumes.identity(Device.PHONE.home(this)))) return;
                if (apps.isEmpty()) ui.footer(card, getString(R.string.app_empty));
                for (IosApps.App app : apps) ui.row(card, app.label, app.id, v -> {
                    if (!available() || !expected.equals(Volumes.identity(Device.PHONE.home(this)))) { render(); return; }
                    try {
                        if (!IosApps.pin(this, app)) Toast.makeText(this, R.string.tools_pin_unavailable, Toast.LENGTH_LONG).show();
                    } catch (RuntimeException e) { error(e); }
                });
            });
        });
    }
    private void storage() {
        LinearLayout card = card(R.string.tools_storage); ui.footer(card, getString(R.string.tools_storage_detail));
        int current = revision; String expected = identity;
        Volumes.transfers.execute(() -> {
            try {
                List<StorageUsage.Item> items = StorageUsage.scan(this);
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed() || revision != current || !expected.equals(Volumes.identity(Device.PHONE.home(this)))) return;
                    for (StorageUsage.Item item : items) ui.row(card, item.label, Setup.bytes(item.bytes),
                            item.clearable ? v -> confirmClear(item, expected) : null);
                });
            } catch (Exception e) { runOnUiThread(() -> { if (revision == current) error(e); }); }
        });
    }
    private void confirmClear(StorageUsage.Item item, String expected) {
        new AlertDialog.Builder(this).setTitle(item.label).setMessage(R.string.tools_cleanup_confirm)
                .setNegativeButton(android.R.string.cancel, null).setPositiveButton(R.string.tools_clear, (d, which) -> {
                    if (!available() || !expected.equals(Volumes.identity(Device.PHONE.home(this)))) { render(); return; }
                    working = BackupActivity.busy = true;
                    getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                    Volumes.transfers.execute(() -> {
                        Exception failure = null;
                        try {
                            try { IosFiles.beginOffline(); }
                            catch (IOException e) { throw new IOException(getString(R.string.backup_busy)); }
                            synchronized (Kernel.class) {
                                try {
                                    if (Device.current(this) != Device.PHONE || DownloadService.running() || SettingsActivity.deleting
                                            || !expected.equals(Volumes.identity(Device.PHONE.home(this)))) throw new IOException(getString(R.string.backup_busy));
                                    Kernel.offline(this); Volumes.recover(Device.PHONE.home(this));
                                    StorageUsage.clear(this, item, expected);
                                } finally { IosFiles.endOffline(); }
                            }
                        } catch (Exception e) { failure = e; }
                        Exception result = failure;
                        runOnUiThread(() -> {
                            working = BackupActivity.busy = false;
                            if (isFinishing() || isDestroyed()) return;
                            getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON); render();
                            if (result != null) error(result);
                            else Toast.makeText(this, R.string.tools_cleanup_done, Toast.LENGTH_LONG).show();
                        });
                    });
                }).show();
    }
    private void input() {
        LinearLayout card = card(R.string.tools_input); SharedPreferences prefs = TouchMapping.prefs(this);
        ui.switchRow(card, getString(R.string.tools_input_enable), getString(R.string.tools_input_detail), prefs.getBoolean("enabled", false),
                (v, on) -> prefs.edit().putBoolean("enabled", on).apply());
        ui.row(card, getString(R.string.tools_input_add), null, v -> captureKey());
        ui.row(card, getString(R.string.tools_input_axis), null, v -> new AlertDialog.Builder(this)
                .setTitle(R.string.tools_input_axis).setItems(TouchMapping.AXES, (d, i) -> coordinates(TouchMapping.AXES[i])).show());
        ui.row(card, getString(R.string.tools_input_mouse), null, v -> new AlertDialog.Builder(this)
                .setTitle(R.string.tools_input_mouse).setItems(new String[]{getString(R.string.tools_mouse_left), getString(R.string.tools_mouse_right), getString(R.string.tools_mouse_middle)},
                        (d, i) -> coordinates("MOUSE:" + new int[]{1, 2, 4}[i])).show());
        for (String key : new TreeSet<>(prefs.getAll().keySet())) {
            if (key.equals("enabled")) continue;
            String label = key.startsWith("KEY:") ? KeyEvent.keyCodeToString(Integer.parseInt(key.substring(4))) : key;
            ui.row(card, label, prefs.getString(key, ""), v -> new AlertDialog.Builder(this).setTitle(label)
                    .setItems(new String[]{getString(R.string.tools_input_edit), getString(R.string.tools_remove)}, (d, i) -> {
                        if (i == 0) coordinates(key); else { prefs.edit().remove(key).apply(); render(); }
                    }).show());
        }
    }
    private void captureKey() {
        AlertDialog dialog = new AlertDialog.Builder(this).setMessage(R.string.tools_input_press)
                .setNegativeButton(android.R.string.cancel, null).create();
        dialog.setOnKeyListener((d, code, event) -> {
            if (code == KeyEvent.KEYCODE_BACK) return false;
            if (event.getAction() == KeyEvent.ACTION_UP && event.getDeviceId() != KeyCharacterMap.VIRTUAL_KEYBOARD) {
                dialog.dismiss(); coordinates("KEY:" + code);
            }
            return true;
        }); dialog.show();
    }
    private EditText number(LinearLayout box, String hint, String value) {
        EditText field = new EditText(this); field.setSingleLine(); field.setHint(hint); field.setText(value);
        field.setInputType(InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_FLAG_DECIMAL); box.addView(field); return field;
    }
    private void coordinates(String key) {
        String expected = identity; SharedPreferences prefs = TouchMapping.prefs(this);
        String[] old = prefs.getString(key, "0.5,0.5").split(",");
        try {
            if (old.length != 2 || !Float.isFinite(Float.parseFloat(old[0])) || !Float.isFinite(Float.parseFloat(old[1])))
                old = new String[]{"0.5", "0.5"};
        } catch (RuntimeException e) { old = new String[]{"0.5", "0.5"}; }
        LinearLayout box = new LinearLayout(this); box.setOrientation(LinearLayout.VERTICAL);
        EditText x = number(box, getString(R.string.tools_input_x), String.valueOf(Float.parseFloat(old[0]) * 100));
        EditText y = number(box, getString(R.string.tools_input_y), String.valueOf(Float.parseFloat(old[1]) * 100));
        AlertDialog dialog = new AlertDialog.Builder(this).setTitle(key).setMessage(R.string.tools_input_coords).setView(box)
                .setNegativeButton(android.R.string.cancel, null).setPositiveButton(android.R.string.ok, null).create();
        dialog.setOnShowListener(d -> dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v -> {
            try {
                float a = Float.parseFloat(x.getText().toString()), b = Float.parseFloat(y.getText().toString());
                if (!Float.isFinite(a) || !Float.isFinite(b) || a < 0 || a > 100 || b < 0 || b > 100) throw new IllegalArgumentException();
                if (!available() || !expected.equals(Volumes.identity(Device.PHONE.home(this)))) { dialog.dismiss(); render(); return; }
                prefs.edit().putString(key, a / 100 + "," + b / 100).apply(); dialog.dismiss(); render();
            } catch (RuntimeException e) { x.setError(getString(R.string.tools_input_range)); }
        })); dialog.show();
    }
    private void sensors() {
        LinearLayout card = card(R.string.tools_sensors); SharedPreferences prefs = InstancePrefs.get(this, "sensor-bridge");
        SensorManager manager = getSystemService(SensorManager.class);
        int[] types = {Sensor.TYPE_ACCELEROMETER, Sensor.TYPE_GYROSCOPE, Sensor.TYPE_MAGNETIC_FIELD, Sensor.TYPE_GAME_ROTATION_VECTOR};
        int[] labels = {R.string.tools_accelerometer, R.string.tools_gyroscope, R.string.tools_compass, R.string.tools_device_motion};
        for (int i = 0; i < types.length; i++) {
            Sensor sensor = manager == null ? null : manager.getDefaultSensor(types[i]); String key = "sensor:" + (i + 1);
            if (sensor == null) ui.noteRow(card, getString(labels[i]), getString(R.string.tools_sensor_missing));
            else ui.switchRow(card, getString(labels[i]), sensor.getName(), prefs.getBoolean(key, true),
                    (v, on) -> prefs.edit().putBoolean(key, on).apply());
        }
        ui.footer(card, getString(R.string.display_next_boot));
    }
    private void notifications() {
        LinearLayout card = card(R.string.tools_notifications);
        SharedPreferences prefs = InstancePrefs.get(this, "guest-notifications");
        String status = prefs.getString("status", "waiting");
        ui.noteRow(card, getString(R.string.tools_notification_status), getString(status.equals("connected")
                ? R.string.tools_notification_connected : status.equals("unavailable") ? R.string.tools_notification_unavailable : R.string.tools_notification_waiting));
        ui.switchRow(card, getString(R.string.tools_notification_enable), getString(R.string.tools_notification_detail), prefs.getBoolean("enabled", false), (v, on) -> {
            prefs.edit().putBoolean("enabled", on).apply();
            if (on && Build.VERSION.SDK_INT >= 33 && checkSelfPermission(android.Manifest.permission.POST_NOTIFICATIONS)
                    != android.content.pm.PackageManager.PERMISSION_GRANTED) requestPermissions(new String[]{android.Manifest.permission.POST_NOTIFICATIONS}, 71);
            GuestBridge.start(this);
        });
        int current = revision; String expected = identity;
        Volumes.transfers.execute(() -> {
            List<IosApps.App> apps = IosApps.list(Device.PHONE.home(this));
            runOnUiThread(() -> {
                if (isFinishing() || isDestroyed() || revision != current || !expected.equals(Volumes.identity(Device.PHONE.home(this)))) return;
                for (IosApps.App app : apps) ui.switchRow(card, app.label, app.id, prefs.getBoolean("app:" + app.id, true),
                        (v, on) -> prefs.edit().putBoolean("app:" + app.id, on).apply());
            });
        });
    }
    private void display() {
        LinearLayout card = card(R.string.tools_custom_display); SharedPreferences prefs = InstancePrefs.get(this, PhoneDisplay.PREFS);
        int value = prefs.getInt(PhoneDisplay.WIDTH, 390);
        EditText width = number(card, getString(R.string.tools_display_width), Integer.toString(value));
        ui.footer(card, getString(R.string.tools_display_range));
        ui.row(card, getString(R.string.tools_save), null, v -> {
            try {
                int n = Integer.parseInt(width.getText().toString());
                if (n < 320 || n > 720 || n % 2 != 0) throw new IllegalArgumentException();
                if (!available() || !identity.equals(Volumes.identity(Device.PHONE.home(this)))) { render(); return; }
                prefs.edit().putInt(PhoneDisplay.WIDTH, n).apply();
                Toast.makeText(this, R.string.display_next_boot, Toast.LENGTH_LONG).show();
            } catch (RuntimeException e) { width.setError(getString(R.string.tools_display_range)); }
        });
    }
    @Override public void onBackPressed() { if (!working) super.onBackPressed(); }
}
