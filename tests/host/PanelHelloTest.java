// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

/** Tests for the panel link's hello (kernel/hostlink.h): its magic, its token's length, and
 * that no input record of the link can be taken for a hello by a server that peeks 4 bytes. */
public final class PanelHelloTest {
    /** The magics a client sends (hostlink.h), none of which is a hello's. */
    private static final int[] INPUT_MAGICS = {
            0x43544449,  // 'IDTC'
            0x50544449,  // 'IDTP'
            0x54504449,  // 'IDPT'
            0x594B4449,  // 'IDKY'
            0x52434449,  // 'IDCR'
            0x4D544449,  // 'IDTM'
            0x504E4449,  // 'IDNP'
            0x52534449,  // 'IDSR'
            0x4E534449,  // 'IDSN'
            0x4D444449,  // 'IDDM'
            0x41504449,  // 'IDPA'
            0x4E504449,  // 'IDPN'
    };
    /** The magics a server sends, which a client must not take for a hello either. */
    private static final int[] SERVER_MAGICS = {0x42464449, 0x57504449};  // 'IDFB', 'IDPW'

    private static void check(boolean cond, String msg) {
        if (!cond) throw new AssertionError(msg);
    }

    public static void main(String[] args) {
        byte[] token = new byte[PanelHello.TOKEN_BYTES];
        for (int i = 0; i < token.length; i++) token[i] = (byte) (i + 1);

        // 1. The hello: 'IDHL' little-endian, then the token as it is, and nothing else.
        byte[] hello = PanelHello.packet(token);
        check(hello != null && hello.length == 4 + PanelHello.TOKEN_BYTES, "hello is 36 bytes");
        check(hello[0] == 0x49 && hello[1] == 0x44 && hello[2] == 0x48 && hello[3] == 0x4C,
                "'IDHL' first, little-endian");
        for (int i = 0; i < token.length; i++)
            check(hello[4 + i] == token[i], "the token follows the magic as it is");

        // 2. A token that is not 32 bytes has no hello: a system that wrote none gets none.
        check(PanelHello.packet(null) == null, "no token: no hello");
        check(PanelHello.packet(new byte[PanelHello.TOKEN_BYTES - 1]) == null, "31 bytes: no hello");
        check(PanelHello.packet(new byte[PanelHello.TOKEN_BYTES + 1]) == null, "33 bytes: no hello");

        // 3. A server reads the hello's 4 bytes: no input or output record of the link is a
        //    hello's, so one is told from a touch, a key or a frame without reading further.
        for (int magic : INPUT_MAGICS) check(!PanelHello.isHello(magic), "not an input record: " + magic);
        for (int magic : SERVER_MAGICS) check(!PanelHello.isHello(magic), "not a server record: " + magic);
        check(PanelHello.isHello(PanelHello.MAGIC), "the hello is a hello");

        System.out.println("PanelHelloTest: ok");
    }
}