// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.app.Dialog;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.res.ColorStateList;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.net.ConnectivityManager;
import android.net.NetworkCapabilities;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.View;
import android.view.Window;
import android.widget.Button;
import android.widget.GridLayout;
import android.widget.ImageButton;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.util.ArrayList;

import static android.view.ViewGroup.LayoutParams.MATCH_PARENT;
import static android.view.ViewGroup.LayoutParams.WRAP_CONTENT;

/** Guest actions shared by the settings entry and the optional panel button. */
final class GuestQuickActions {
    static final String ACTION = "dev.idroid.panel.GUEST_QUICK_ACTIONS";
    private final MainActivity activity;
    private final PanelView panel;
    private final Device device;
    private final Ui ui;
    private final SharedPreferences prefs;
    private final SharedPreferences.OnSharedPreferenceChangeListener changed = (p, key) -> {
        if (QuickButton.ENABLED.equals(key)) updateButton();
    };
    private QuickButton floating;
    private boolean active;
    private Sheet dialog;
    private boolean changingPower;

    GuestQuickActions(MainActivity activity, PanelView panel, Device device) {
        this.panel = panel;
        this.activity = activity;
        this.device = device;
        ui = new Ui(activity);
        prefs = activity.getSharedPreferences("panel", Context.MODE_PRIVATE);
    }

    void setActive(boolean active) {
        this.active = active;
        if (active) prefs.registerOnSharedPreferenceChangeListener(changed);
        else {
            prefs.unregisterOnSharedPreferenceChangeListener(changed);
            close();
        }
        updateButton();
    }

    private void updateButton() {
        boolean show = active && !changingPower && dialog == null && prefs.getBoolean(QuickButton.ENABLED, false);
        if (show && floating == null) {
            // Other panels get one host shortcut, not a guest menu or a hold gesture.
            floating = device == Device.PHONE
                    ? new QuickButton(activity, prefs, R.string.nav_title, this::show, panel::home)
                    : new QuickButton(activity, prefs, R.string.nav_settings, this::openSettings, null);
            floating.attach(activity.findViewById(android.R.id.content));
        }
        if (floating != null) floating.setVisibility(show ? View.VISIBLE : View.GONE);
    }

    private void close() {
        if (dialog != null) dialog.dismiss();
        dialog = null;
    }

    private int dp(int size) {
        return ui.dp(size);
    }

    // A delayed click (or a second finger) must not dismiss a newer dialog or confirm it.
    private void select(Dialog owner, Runnable action) {
        if (!active || changingPower || Device.current(activity) != device
                || owner != dialog || !owner.isShowing()) return;
        close();
        if (action != null) action.run();
    }

    private RippleDrawable background(int tint) {
        int fill = tint == R.color.quick_navigation ? R.color.quick_navigation_tile
                : tint == R.color.quick_restart ? R.color.quick_restart_tile
                : tint == R.color.quick_shutdown ? R.color.quick_shutdown_tile : R.color.quick_tile;
        GradientDrawable tile = fill == R.color.quick_tile
                ? new GradientDrawable(GradientDrawable.Orientation.TL_BR, new int[]{
                        activity.getColor(R.color.quick_tile_top), activity.getColor(R.color.quick_tile_bottom)})
                : new GradientDrawable();
        if (fill != R.color.quick_tile) tile.setColor(activity.getColor(fill));
        tile.setCornerRadius(dp(16));
        tile.setStroke(Math.max(1, dp(1)), fill == R.color.quick_tile
                ? activity.getColor(R.color.quick_tile_stroke)
                : (activity.getColor(tint) & 0x00ffffff) | 0x26000000);
        return new RippleDrawable(ColorStateList.valueOf(activity.getColor(R.color.quick_ripple)), tile, null);
    }

    private int sheetWidth() {
        int width = panel.getWidth();
        if (width <= 0) return dp(328);  // The first layout will set the actual width.
        // Keep one 48dp target plus its margins and the sheet padding, space permitting.
        int minimum = dp(48) + 2 * (dp(4) + dp(9));
        return Math.min(dp(328), Math.min(width, Math.max(minimum, width - dp(24))));
    }

    /** Listeners belong to this dialog, never to the one that happens to be open next. */
    private final class Sheet extends Dialog {
        private final Handler main = new Handler(Looper.getMainLooper());
        private ImageButton wifi;
        private final View.OnLayoutChangeListener resize = (v, l, t, r, b, oldL, oldT, oldR, oldB) -> {
            if (dialog != this || !isShowing()) return;
            int width = sheetWidth();
            Window window = getWindow();
            if (window.getAttributes().width != width) window.setLayout(width, WRAP_CONTENT);
        };
        private final Runnable refresh = new Runnable() {
            @Override public void run() {
                if (dialog != Sheet.this || !active || !isShowing()) return;
                updateWifi();
            }
        };

        Sheet() {
            super(activity, R.style.Idroid_Dialog);
        }

        private void updateWifi() {
            String name = activity.getString(R.string.nav_wifi_status,
                    activity.getString(R.string.nav_wifi), network());
            // Do not re-announce the same status to a screen reader on every tick.
            if (!name.equals(wifi.getContentDescription())) {
                wifi.setContentDescription(name);
                wifi.setTooltipText(name);
            }
            main.postDelayed(refresh, 2000);
        }

        @Override protected void onStart() {
            super.onStart();
            panel.addOnLayoutChangeListener(resize);
            if (wifi != null) updateWifi();
        }

        @Override protected void onStop() {
            main.removeCallbacks(refresh);
            panel.removeOnLayoutChangeListener(resize);
            super.onStop();
        }
    }

    private GridLayout grid(LinearLayout box) {
        final int columns = 4;
        GridLayout grid = new GridLayout(activity) {
            @Override protected void onMeasure(int widthSpec, int heightSpec) {
                int width = MeasureSpec.getSize(widthSpec);
                if (MeasureSpec.getMode(widthSpec) != MeasureSpec.UNSPECIFIED && width > 0) {
                    // Measure the actual grid, after window insets and the sheet's 9dp padding.
                    int cell = dp(48) + 2 * dp(4);
                    int count = width < 2 * cell ? 1
                            : width < Math.max(dp(230), columns * cell) ? 2 : columns;
                    if (getColumnCount() != count) {
                        // GridLayout writes resolved spans into each child's LayoutParams.
                        // Clear them before shrinking, keeping the same views and focus.
                        for (int i = 0; i < getChildCount(); i++)
                            getChildAt(i).setLayoutParams(tileParams());
                        setColumnCount(count);
                    }
                }
                super.onMeasure(widthSpec, heightSpec);
            }
        };
        grid.setColumnCount(columns);
        grid.setMotionEventSplittingEnabled(false);
        box.addView(grid, MATCH_PARENT, WRAP_CONTENT);
        return grid;
    }

    private void tile(GridLayout grid, int label, int icon, int tint, Runnable action) {
        Dialog owner = dialog;
        ImageButton button = new ImageButton(activity);
        if (label == R.string.nav_wifi) dialog.wifi = button;
        else {
            button.setContentDescription(activity.getString(label));
            button.setTooltipText(button.getContentDescription());
        }
        button.setImageResource(icon);
        button.setColorFilter(activity.getColor(tint));
        button.setScaleType(ImageView.ScaleType.FIT_CENTER);
        button.setStateListAnimator(null);
        button.setBackground(background(tint));
        button.setPadding(dp(8), dp(16), dp(8), dp(16));
        button.setOnClickListener(v -> select(owner, action));
        grid.addView(button, tileParams());
    }

    private GridLayout.LayoutParams tileParams() {
        GridLayout.LayoutParams cell = new GridLayout.LayoutParams();
        cell.width = 0;
        cell.height = dp(60);
        cell.columnSpec = GridLayout.spec(GridLayout.UNDEFINED, GridLayout.FILL, 1f);
        cell.setMargins(dp(4), dp(4), dp(4), dp(4));
        return cell;
    }

    private LinearLayout sheet(int title) {
        dialog = new Sheet();
        dialog.requestWindowFeature(Window.FEATURE_NO_TITLE);
        dialog.setTitle(title);
        LinearLayout box = new LinearLayout(activity);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setMotionEventSplittingEnabled(false);
        if (Build.VERSION.SDK_INT >= 28) box.setAccessibilityPaneTitle(activity.getText(title));
        ScrollView scroll = new ScrollView(activity);
        scroll.addView(box);
        dialog.setContentView(scroll);
        dialog.setCanceledOnTouchOutside(true);
        Window w = dialog.getWindow();
        w.setBackgroundDrawable(ui.sheet(dp(26)));
        if (Build.VERSION.SDK_INT >= 31) w.setBackgroundBlurRadius(dp(20));
        w.setLayout(sheetWidth(), WRAP_CONTENT);
        return box;
    }

    private void present() {
        dialog.setOnDismissListener(d -> {
            if (d == dialog) dialog = null;
            updateButton();
        });
        dialog.show();
        updateButton();
    }

    private void unavailable() {
        Toast.makeText(activity, R.string.nav_unavailable, Toast.LENGTH_SHORT).show();
    }

    private void guest(char command) {
        if (device != Device.PHONE || !Installer.quickAction(activity, (byte)command)) unavailable();
    }

    private void mediaOutput() {
        AudioManager audio = activity.getSystemService(AudioManager.class);
        AudioLink sound = activity.panelAudio();
        if (audio == null || sound == null) {
            unavailable();
            return;
        }
        // Some system UIs acknowledge MediaRouter2's request but never show their picker.
        // These are local AudioTrack routes, not system-wide changes or guest AirPlay.
        LinearLayout box = sheet(R.string.nav_output);
        Sheet owner = dialog;
        box.setPadding(dp(18), dp(18), dp(18), dp(14));
        TextView heading = ui.label(box, activity.getText(R.string.nav_output), 19, ui.textPrimary);
        heading.setTypeface(Typeface.DEFAULT_BOLD);
        if (Build.VERSION.SDK_INT >= 28) heading.setAccessibilityHeading(true);
        TextView status = ui.label(box, "", 14, ui.textSecondary);
        status.setPadding(0, dp(6), 0, dp(8));
        Runnable updateStatus = () -> {
            if (dialog != owner || activity.panelAudio() != sound) return;
            AudioDeviceInfo routed = sound.routedOutput();
            status.setText(routed == null ? activity.getText(R.string.nav_output_detail)
                    : activity.getString(R.string.nav_output_current, outputName(routed)));
        };
        updateStatus.run();

        ArrayList<AudioDeviceInfo> outputs = new ArrayList<>();
        outputs.add(null); // System default. This does not change any Android-wide setting.
        for (AudioDeviceInfo output : audio.getDevices(AudioManager.GET_DEVICES_OUTPUTS)) {
            if (selectableOutput(output.getType())) outputs.add(output);
        }
        RadioGroup choices = new RadioGroup(activity);
        choices.setOrientation(RadioGroup.VERTICAL);
        int checked = View.NO_ID;
        AudioDeviceInfo preferred = sound.preferredOutput();
        for (AudioDeviceInfo output : outputs) {
            RadioButton row = new RadioButton(activity);
            row.setId(View.generateViewId());
            row.setText(output == null ? activity.getText(R.string.nav_output_default) : outputName(output));
            row.setTextColor(ui.textPrimary);
            row.setMinHeight(dp(48));
            choices.addView(row, MATCH_PARENT, WRAP_CONTENT);
            if (output == null || sameOutput(output, preferred)) checked = row.getId();
        }
        choices.check(checked);
        RadioGroup.OnCheckedChangeListener changed = new RadioGroup.OnCheckedChangeListener() {
            private int selected = choices.getCheckedRadioButtonId();
            private boolean reverting;

            @Override public void onCheckedChanged(RadioGroup group, int id) {
                if (reverting || !active || dialog != owner || !owner.isShowing()) return;
                RadioButton row = group.findViewById(id);
                int index = group.indexOfChild(row);
                if (index < 0 || index >= outputs.size()) return;
                AudioDeviceInfo output = outputs.get(index);
                AudioDeviceInfo attached = null;
                if (output != null) {
                    for (AudioDeviceInfo candidate : audio.getDevices(AudioManager.GET_DEVICES_OUTPUTS)) {
                        if (sameOutput(output, candidate)) { attached = candidate; break; }
                    }
                }
                if (activity.panelAudio() != sound || (output != null && attached == null)
                        || !sound.preferOutput(attached)) {
                    unavailable();
                    reverting = true;
                    group.check(selected);
                    reverting = false;
                    return;
                }
                selected = id;
                updateStatus.run();
                // Audio policy can apply the preference asynchronously. Report what the
                // track actually uses, not the radio button the user just selected.
                status.postDelayed(updateStatus, 300);
                status.postDelayed(updateStatus, 900);
                status.postDelayed(updateStatus, 1800);
                status.postDelayed(updateStatus, 3200);
            }
        };
        choices.setOnCheckedChangeListener(changed);
        // An already checked System default can still be an explicit override of controller auto-routing.
        choices.getChildAt(0).setOnClickListener(v -> {
            if (sound.usesAutomaticOutput()) changed.onCheckedChanged(choices, v.getId());
        });
        box.addView(choices, MATCH_PARENT, WRAP_CONTENT);
        present();
    }

    private static boolean sameOutput(AudioDeviceInfo a, AudioDeviceInfo b) {
        return a != null && b != null && a.getId() == b.getId() && a.getType() == b.getType();
    }

    private CharSequence outputName(AudioDeviceInfo output) {
        return output.getType() == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER
                || output.getType() == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER_SAFE
                ? activity.getText(R.string.nav_output_speaker) : output.getProductName();
    }

    private static boolean selectableOutput(int type) {
        switch (type) {
            case AudioDeviceInfo.TYPE_BUILTIN_SPEAKER:
            case AudioDeviceInfo.TYPE_WIRED_HEADSET:
            case AudioDeviceInfo.TYPE_WIRED_HEADPHONES:
            case AudioDeviceInfo.TYPE_BLUETOOTH_A2DP:
            case AudioDeviceInfo.TYPE_USB_DEVICE:
            case AudioDeviceInfo.TYPE_USB_HEADSET:
            case AudioDeviceInfo.TYPE_HDMI:
            case AudioDeviceInfo.TYPE_HEARING_AID:
            case AudioDeviceInfo.TYPE_BLE_HEADSET:
            case AudioDeviceInfo.TYPE_BLE_SPEAKER:
                return true;
            default:
                return false;
        }
    }

    private String network() {
        ConnectivityManager cm = activity.getSystemService(ConnectivityManager.class);
        NetworkCapabilities n = cm == null ? null : cm.getNetworkCapabilities(cm.getActiveNetwork());
        if (n == null) return activity.getString(R.string.nav_offline);
        String transport = n.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) ? "Wi-Fi"
                : n.hasTransport(NetworkCapabilities.TRANSPORT_CELLULAR) ? activity.getString(R.string.nav_mobile)
                : n.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) ? activity.getString(R.string.nav_ethernet) : activity.getString(R.string.nav_network);
        if (n.hasTransport(NetworkCapabilities.TRANSPORT_VPN)) transport += " · VPN";
        return transport + " · " + activity.getString(n.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)
                ? R.string.nav_online : R.string.nav_limited);
    }

    private void openSettings() {
        if (active && Device.current(activity) == device) SettingsActivity.open(activity, false);
    }

    void show() {
        if (device != Device.PHONE || !active || changingPower || Device.current(activity) != device
                || (dialog != null && dialog.isShowing())) return;
        LinearLayout box = sheet(R.string.nav_title);
        box.setPadding(dp(9), dp(9), dp(9), dp(9));
        GridLayout nav = grid(box);
        tile(nav, R.string.nav_back, R.drawable.ic_tray_back, R.color.quick_navigation, () -> {
            if (panel.backStart(0, panel.getHeight() / 2f)) panel.backEnd(true);
        });
        tile(nav, R.string.nav_home, R.drawable.action_home, R.color.quick_navigation, panel::home);
        tile(nav, R.string.nav_switcher, R.drawable.ic_tray_switcher, R.color.quick_navigation, panel::appSwitcher);
        tile(nav, R.string.nav_switch, R.drawable.nav_switch, R.color.quick_icon,
                () -> SettingsActivity.open(activity, true));

        View divider = new View(activity);
        divider.setBackgroundColor(activity.getColor(R.color.quick_divider));
        LinearLayout.LayoutParams rule = new LinearLayout.LayoutParams(MATCH_PARENT, dp(1));
        rule.setMargins(dp(8), dp(8), dp(8), dp(8));
        box.addView(divider, rule);

        GridLayout tools = grid(box);
        tile(tools, R.string.nav_control, R.drawable.nav_control, R.color.quick_icon,
                () -> openCenter(true));
        tile(tools, R.string.nav_notifications, R.drawable.action_notifications, R.color.quick_icon,
                () -> openCenter(false));
        tile(tools, R.string.nav_wifi, R.drawable.nav_wifi, R.color.quick_icon, () -> guest('W'));
        tile(tools, R.string.nav_location, R.drawable.nav_location, R.color.quick_icon, () -> guest('L'));
        tile(tools, R.string.nav_toggle_assist, R.drawable.nav_assist, R.color.quick_icon, () -> guest('T'));
        tile(tools, R.string.nav_settings, R.drawable.action_settings, R.color.quick_icon, this::openSettings);
        tile(tools, R.string.nav_restart, R.drawable.action_restart, R.color.quick_restart,
                () -> confirmPower(true));
        tile(tools, R.string.nav_shutdown, R.drawable.action_shutdown, R.color.quick_shutdown,
                () -> confirmPower(false));
        if (Build.VERSION.SDK_INT >= 34) {
            tile(tools, R.string.nav_output, R.drawable.nav_output, R.color.quick_icon,
                    this::mediaOutput);
        }
        present();
    }

    private void openCenter(boolean controlCenter) {
        if (!panel.openCenter(controlCenter)) unavailable();
    }

    private Button choice(LinearLayout row, int label, int tint, Runnable action) {
        Dialog owner = dialog;
        Button button = new Button(activity);
        button.setText(label);
        button.setAllCaps(false);
        button.setTextColor(activity.getColor(tint));
        button.setMinWidth(0);
        button.setMinimumWidth(0);
        button.setMinHeight(dp(48));
        button.setStateListAnimator(null);
        button.setBackground(background(tint));
        button.setPadding(dp(6), dp(8), dp(6), dp(8));
        button.setOnClickListener(v -> select(owner, action));
        LinearLayout.LayoutParams cell = new LinearLayout.LayoutParams(0, MATCH_PARENT, 1);
        if (row.getChildCount() != 0) cell.setMarginStart(dp(8));
        row.addView(button, cell);
        return button;
    }

    private void confirmPower(boolean restart) {
        int boot = Kernel.generation();
        int title = restart ? R.string.nav_confirm_restart : R.string.nav_confirm_shutdown;
        int detail = restart ? R.string.nav_restart_detail : R.string.nav_shutdown_detail;
        LinearLayout box = sheet(title);
        box.setPadding(dp(18), dp(18), dp(18), dp(18));
        TextView heading = ui.label(box, activity.getText(title), 19, ui.textPrimary);
        heading.setTypeface(Typeface.DEFAULT_BOLD);
        if (Build.VERSION.SDK_INT >= 28) heading.setAccessibilityHeading(true);
        ui.label(box, activity.getText(detail), 14, activity.getColor(R.color.quick_icon))
                .setPadding(0, dp(8), 0, dp(16));
        LinearLayout buttons = new LinearLayout(activity);
        buttons.setBaselineAligned(false);
        buttons.setMotionEventSplittingEnabled(false);
        box.addView(buttons, MATCH_PARENT, WRAP_CONTENT);
        Button cancel = choice(buttons, android.R.string.cancel, R.color.text_primary, null);
        choice(buttons, restart ? R.string.nav_restart : R.string.nav_shutdown,
                restart ? R.color.quick_restart : R.color.quick_shutdown,
                () -> changePower(boot, restart));
        present();
        cancel.requestFocus();
    }

    private void changePower(int boot, boolean restart) {
        changingPower = true;
        updateButton();
        Context app = activity.getApplicationContext();
        new Thread(() -> {
            Kernel.PowerResult result = Kernel.changePhonePower(app, boot, restart);
            activity.runOnUiThread(() -> {
                if (activity.isFinishing() || activity.isDestroyed()) return;
                if (result == Kernel.PowerResult.CHANGED) {
                    activity.recreate();
                    return;
                }
                changingPower = false;
                updateButton();
                if (result == Kernel.PowerResult.BOOT_FAILED) {
                    if (Kernel.gpuRequired()) {
                        activity.openGpuSetup();
                        return;
                    }
                    // Do not recreate here: onStart would retry the failed boot and hide the error.
                    panel.showFailure(activity.getString(R.string.status_failed),
                            activity.getString(R.string.status_failed_detail));
                } else if (result == Kernel.PowerResult.STOP_FAILED) {
                    Toast.makeText(activity, R.string.nav_stop_failed, Toast.LENGTH_LONG).show();
                } else unavailable();
            });
        }, restart ? "restart guest" : "shut down guest").start();
    }

    /** The host panel stays available after an explicit shutdown, without starting its links. */
    static View powerOffPage(MainActivity activity) {
        Ui ui = new Ui(activity);
        ScrollView scroll = new ScrollView(activity);
        scroll.setFillViewport(true);
        scroll.setBackgroundColor(ui.bg);
        LinearLayout page = new LinearLayout(activity);
        page.setOrientation(LinearLayout.VERTICAL);
        page.setGravity(Gravity.CENTER);
        page.setPadding(ui.dp(24), ui.dp(24), ui.dp(24), ui.dp(24));
        scroll.addView(page);
        ImageView icon = new ImageView(activity);
        icon.setImageResource(R.drawable.action_shutdown);
        icon.setColorFilter(activity.getColor(R.color.quick_navigation));
        icon.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        page.addView(icon, ui.dp(48), ui.dp(48));
        TextView offTitle = ui.label(page, activity.getText(R.string.nav_off), 22, ui.textPrimary);
        offTitle.setGravity(Gravity.CENTER);
        offTitle.setPadding(0, ui.dp(16), 0, ui.dp(12));
        Button start = ui.button(page, activity.getString(R.string.nav_start), v -> {
            v.setEnabled(false);
            Kernel.powerOnPhone();
            activity.recreate();
        });
        ui.primary(start);
        return scroll;
    }
}
