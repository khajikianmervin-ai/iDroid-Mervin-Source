// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;

public final class GuestNotificationReceiver extends BroadcastReceiver {
    @Override public void onReceive(Context c, Intent intent) {
        GuestBridge.dismiss(c, intent.getStringExtra("key"));
    }
}
