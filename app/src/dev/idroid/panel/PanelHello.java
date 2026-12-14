// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The hello a panel client says first (kernel/hostlink.h): u32 'IDHL' and the 32 bytes of the
 * token the system wrote (--panel-token-file). The link is on the loopback interface, where any
 * program on the phone can reach it, so a server with a token serves no client that does not say
 * it first. A system that was told no token file serves clients as it comes.
 */
final class PanelHello {
    static final int MAGIC = 0x4C484449;  // 'IDHL'
    static final int TOKEN_BYTES = 32;

    private PanelHello() { }

    /** The hello's bytes, or null where there is no token to say: a system that wrote none. */
    static byte[] packet(byte[] token) {
        if (token == null || token.length != TOKEN_BYTES) return null;
        return ByteBuffer.allocate(4 + TOKEN_BYTES).order(ByteOrder.LITTLE_ENDIAN)
                .putInt(MAGIC)
                .put(token)
                .array();
    }

    /** Whether a message's magic is a hello's, which no input record of the link is
     * (hostlink.h), so a server tells one from a touch or a key without reading further. */
    static boolean isHello(int magic) {
        return magic == MAGIC;
    }
}