// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import android.content.SharedPreferences;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import java.util.HashMap;
import java.util.Map;

final class TouchMapping implements android.hardware.input.InputManager.InputDeviceListener {
    static final String[] AXES = {"LX-", "LX+", "LY-", "LY+", "RX-", "RX+", "RY-", "RY+", "HATX-", "HATX+", "HATY-", "HATY+"};
    private static final int[] CODES = {MotionEvent.AXIS_X, MotionEvent.AXIS_Y, MotionEvent.AXIS_Z, MotionEvent.AXIS_RZ, MotionEvent.AXIS_HAT_X, MotionEvent.AXIS_HAT_Y};
    private final Context context;
    private final PanelView panel;
    private final Map<String, Integer> held = new HashMap<>();
    private int next = 1000000;
    private final android.hardware.input.InputManager input;
    TouchMapping(Context context, PanelView panel) {
        this.context = context; this.panel = panel;
        input = context.getSystemService(android.hardware.input.InputManager.class);
        if (input != null) input.registerInputDeviceListener(this, new android.os.Handler(android.os.Looper.getMainLooper()));
    }
    @Override public void onInputDeviceAdded(int id) { }
    @Override public void onInputDeviceChanged(int id) { release(); }
    @Override public void onInputDeviceRemoved(int id) { release(); }
    void close() { release(); if (input != null) input.unregisterInputDeviceListener(this); }
    static SharedPreferences prefs(Context c) { return InstancePrefs.get(c, "input-map"); }
    boolean key(KeyEvent event) {
        if (event.getDeviceId() == android.view.KeyCharacterMap.VIRTUAL_KEYBOARD) return false;
        String key = "KEY:" + event.getKeyCode();
        if (event.getAction() != KeyEvent.ACTION_DOWN && event.getAction() != KeyEvent.ACTION_UP) return false;
        return contact(key, event.getAction() == KeyEvent.ACTION_DOWN && !event.isCanceled());
    }
    boolean motion(MotionEvent event) {
        if (!event.isFromSource(InputDevice.SOURCE_JOYSTICK) || event.getActionMasked() != MotionEvent.ACTION_MOVE) return false;
        boolean mapped = false;
        for (int i = 0; i < CODES.length; ++i) {
            float v = event.getAxisValue(CODES[i]);
            InputDevice device = event.getDevice();
            InputDevice.MotionRange range = device == null ? null : device.getMotionRange(CODES[i], event.getSource());
            float threshold = Math.max(.25f, range == null ? 0 : range.getFlat());
            for (int side = 0; side < 2; ++side) {
                String key = AXES[i * 2 + side];
                float direction = side == 0 ? -v : v;
                mapped |= contact(key, direction > (held.containsKey(key) ? threshold * .7f : threshold));
            }
        }
        return mapped;
    }
    boolean mouse(MotionEvent event) {
        if (!event.isFromSource(InputDevice.SOURCE_MOUSE)) return false;
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_CANCEL) { release(); return false; }
        if (action != MotionEvent.ACTION_DOWN && action != MotionEvent.ACTION_UP
                && action != MotionEvent.ACTION_BUTTON_PRESS && action != MotionEvent.ACTION_BUTTON_RELEASE
                && action != MotionEvent.ACTION_MOVE) return false;
        boolean mapped = false;
        int buttons = event.getButtonState();
        int[] masks = {MotionEvent.BUTTON_PRIMARY, MotionEvent.BUTTON_SECONDARY, MotionEvent.BUTTON_TERTIARY};
        for (int i = 0; i < masks.length; i++) mapped |= contact("MOUSE:" + masks[i], (buttons & masks[i]) != 0);
        return mapped;
    }
    private boolean contact(String key, boolean down) {
        SharedPreferences prefs = prefs(context);
        boolean enabled = prefs.getBoolean("enabled", false);
        String value = prefs.getString(key, null);
        Integer finger = held.get(key);
        if (finger != null && !panel.hasMappedTouch(finger)) { held.remove(key); finger = null; }
        if ((!enabled || !down) && finger != null) {
            panel.mappedTouch(finger, PanelLink.UP, 0, 0); held.remove(key);
        }
        if (!enabled || value == null) return finger != null;
        if (down && finger == null) {
            try {
                String[] xy = value.split(",");
                float x = Float.parseFloat(xy[0]), y = Float.parseFloat(xy[1]);
                if (!Float.isFinite(x) || !Float.isFinite(y) || x < 0 || x > 1 || y < 0 || y > 1) return false;
                int pointer = next++;
                if (panel.mappedTouch(pointer, PanelLink.DOWN, x, y)) held.put(key, pointer);
            } catch (RuntimeException e) { return false; }
        }
        return true;
    }
    void release() {
        for (int finger : held.values()) panel.mappedTouch(finger, PanelLink.UP, 0, 0);
        held.clear();
    }
}
