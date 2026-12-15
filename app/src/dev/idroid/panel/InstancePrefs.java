// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.Context;
import android.content.SharedPreferences;
import java.io.IOException;

final class InstancePrefs {
    static SharedPreferences get(Context c, String name) {
        return get(c, name, active(c));
    }
    static String active(Context c) {
        if (Device.current(c) != Device.PHONE) return "Default";
        try { return Volumes.active(Device.PHONE.home(c)); }
        catch (IOException e) { throw new IllegalStateException("Cannot read active environment", e); }
    }
    static SharedPreferences get(Context c, String name, String instance) {
        try { Volumes.name(instance); }
        catch (IOException e) { throw new IllegalArgumentException(e); }
        return c.getSharedPreferences("Default".equals(instance) ? name : name + ".instance." + instance, Context.MODE_PRIVATE);
    }
    private static SharedPreferences.Editor reset(Context c, String name, String instance) {
        SharedPreferences.Editor edit = get(c, name, instance).edit();
        return name.equals("panel") ? edit.remove("refresh_mode").remove("cap-60hz") : edit.clear();
    }
    static void clear(Context c, String instance) throws IOException {
        for (String name : new String[]{PhoneDisplay.PREFS, "input-map", "sensor-bridge", "guest-notifications", "panel"})
            if (!reset(c, name, instance).commit()) throw new IOException("Cannot clear instance configuration");
    }
    static void copy(Context c, String from, String to) throws IOException {
        for (String name : new String[]{PhoneDisplay.PREFS, "input-map", "sensor-bridge", "guest-notifications", "panel"}) {
            SharedPreferences.Editor edit = reset(c, name, to);
            for (java.util.Map.Entry<String, ?> entry : get(c, name, from).getAll().entrySet()) {
                String key = entry.getKey(); Object value = entry.getValue();
                if (name.equals("guest-notifications") && key.equals("status")) continue;
                if (name.equals("panel") && !key.equals("refresh_mode") && !key.equals("cap-60hz")) continue;
                if (value instanceof String) edit.putString(key, (String)value);
                else if (value instanceof Boolean) edit.putBoolean(key, (Boolean)value);
                else if (value instanceof Integer) edit.putInt(key, (Integer)value);
                else if (value instanceof Long) edit.putLong(key, (Long)value);
                else if (value instanceof Float) edit.putFloat(key, (Float)value);
            }
            if (!edit.commit()) throw new IOException("Cannot save instance configuration");
        }
    }
}
