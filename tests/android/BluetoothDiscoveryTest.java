// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.util.Arrays;

public final class BluetoothDiscoveryTest {
    private static void check(boolean ok) {
        if (!ok) throw new AssertionError();
    }

    public static void main(String[] args) {
        BluetoothDiscovery taps = new BluetoothDiscovery();
        taps.input(100);
        BluetoothDiscovery.Request first = taps.request(120);
        taps.input(200);  // another touch during the 350 ms wait
        check(taps.reserve(first));
        check(!taps.reserve(first));
        check(taps.reserve(taps.request(490)));  // the second touch survived
        BluetoothDiscovery.Request idle = taps.request(500);
        taps.input(500);
        check(!idle.hasInput() && !taps.reserve(idle));  // no retroactive authorization
        BluetoothDiscovery.Request stale = taps.request(501);
        taps.pause();
        taps.input(510);
        check(!taps.reserve(stale));  // a pending scan cannot survive losing focus
        check(taps.reserve(taps.request(511)));

        BluetoothDiscovery power = new BluetoothDiscovery();
        power.input(123);
        BluetoothDiscovery.Request delayed = power.request(2124);
        power.input(2125);  // still focused when the power notice is read
        check(!delayed.hasInput());  // reconcile without a permission prompt
        check(power.request(2126).hasInput());

        BluetoothDiscovery d = new BluetoothDiscovery();
        check(!d.request(0).hasInput());
        check(!d.reserve(d.request(0)));  // boot
        d.input(123);
        check(!d.request(122).hasInput());
        check(d.request(123).hasInput() && d.request(2123).hasInput() && !d.request(2124).hasInput());
        check(!d.reserve(d.request(122)));  // already queued before the touch
        check(d.reserve(d.request(124)));
        check(!d.request(125).hasInput());
        check(!d.reserve(d.request(125)));
        d.input(5000);
        d.pause();
        check(!d.request(5001).hasInput());
        check(!d.reserve(d.request(5001)));
        d.input(6000);
        check(d.reserve(d.request(6001)));  // switch from Settings straight to an app
        d.input(10010);
        check(d.reserve(d.request(10011)));
        d.input(29000);
        check(!d.reserve(d.request(30123)));  // no fourth start within thirty seconds
        check(!d.reserve(d.request(30124)));  // that input was consumed
        d.input(30124);
        check(d.reserve(d.request(30124)));   // first slot recovered
        d.input(30125);
        check(!d.reserve(d.request(30125)));  // the other slots are still occupied
        d.input(36000);
        check(d.reserve(d.request(36001)));
        check(!d.reserve(d.request(60000)));  // idle reconfiguration
        d.input(60001);
        check(!d.reserve(d.request(62002)));
        d.input(63000);
        d.pause();
        check(!d.reserve(d.request(63001)));  // a gesture does not survive focus loss
        d.input(64000);
        check(d.reserve(d.request(64001)));
        check(!d.reserve(d.request(95000)));  // never auto-renew

        BluetoothDiscovery classic = new BluetoothDiscovery();
        for (int i = 0; i < 3; ++i) {
            classic.input(i);
            check(classic.consume(classic.request(i)));  // active headset, skip radio
            check(!classic.request(i).hasInput());      // idle repeat cannot reuse the gesture
        }
        classic.input(4);
        check(classic.consume(classic.request(4)) && classic.tryStart(5, () -> true));
        classic.input(6);
        check(classic.consume(classic.request(6)) && !classic.tryStart(7, () -> false));  // Android rejected
        for (int i = 8; i <= 9; ++i) {
            classic.input(i);
            check(classic.consume(classic.request(i)) && classic.tryStart(i, () -> true));
        }
        check(!classic.tryStart(30004, () -> { throw new AssertionError("radio started despite limit"); }));
        check(classic.tryStart(30005, () -> true));  // expiry measured from start time

        byte[] address = {1,2,3,4,5,6};
        byte[] ad = {2,1,6};
        check(Arrays.equals(BluetoothDiscovery.record(address, 1, true, -59, ad),
                new byte[]{1,2,3,4,5,6,1,1,-59,2,1,6}));
        check(BluetoothDiscovery.record(address, 0, false, 127, new byte[62]).length == 71);
        check(BluetoothDiscovery.record(address, 0, false, -50, new byte[63]) == null);
        check(BluetoothDiscovery.record(address, 0, false, -50, null) == null);
        check(BluetoothDiscovery.record(address, 0, false, 128, ad) == null);
        check(BluetoothDiscovery.record(address, 0, false, -128, ad) == null);
        check(BluetoothDiscovery.record(address, 255, false, -50, ad) == null);
        check(BluetoothDiscovery.record(new byte[5], 0, true, -50, ad) == null);
        check(BluetoothDiscovery.record(null, 0, false, -50, ad) == null);

        check(Arrays.equals(BluetoothDiscovery.accessory(address, 0x240418, -56, "音"),
                new byte[]{1,2,3,4,5,6,0x18,4,0x24,-56,(byte)0xe9,(byte)0x9f,(byte)0xb3}));
        check(BluetoothDiscovery.accessory(null, 0x540, -12, "Keys") == null);
        check(BluetoothDiscovery.accessory(address, 0x540, -128, "Keys") == null);
        check(BluetoothDiscovery.accessory(address, 0x540, 21, "Keys") == null);
        check(BluetoothDiscovery.accessory(address, 0x540, 127, "Keys") == null);
        check(BluetoothDiscovery.accessory(address, 0x540, -127, "Keys") != null);
        check(BluetoothDiscovery.accessory(address, 0x1000540, -12, "Keys") == null);
        check(BluetoothDiscovery.accessory(address, 0x541, -12, "Keys") == null);
        check(BluetoothDiscovery.accessory(address, 0x540, -12, null) == null);
        check(BluetoothDiscovery.accessory(address, 0x540, -12, "   ") == null);
        check(BluetoothDiscovery.accessory(address, 0x540, -12, "a\0b") == null);
        String max = new String(new char[248]).replace('\0', 'a');
        check(BluetoothDiscovery.accessory(address, 0x540, -12, max).length == 258);
        check(BluetoothDiscovery.accessory(address, 0x540, -12, max.substring(1) + "音") == null);
        System.out.println("BluetoothDiscoveryTest: ok");
    }
}
