// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.OutputStream;
import java.net.InetAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/** Run under app_process on a phone with a working audio output. All PCM is silent. */
public final class AudioEofTest {
    private static void burst(boolean eof) throws Exception {
        AudioLink link = new AudioLink();
        try (ServerSocket server = new ServerSocket(0, 1, InetAddress.getByName("127.0.0.1"))) {
            server.setSoTimeout(3000);
            link.start(server.getLocalPort());
            try (Socket peer = server.accept()) {
                OutputStream out = peer.getOutputStream();
                out.write(ByteBuffer.allocate(16).order(ByteOrder.LITTLE_ENDIAN)
                        .putInt(0x55414449).putInt(48000).putInt(2).putInt(16).array());
                out.write(new byte[1920]); // 10 ms
                long deadline = System.nanoTime() + 2_000_000_000L;
                while (link.outputLatencyMs() == 0 && System.nanoTime() < deadline) Thread.sleep(1);
                if (link.outputLatencyMs() == 0) throw new AssertionError("track did not start");
                long start = System.nanoTime();
                out.write(new byte[3840]); // another 20 ms, then either EOF or idle
                if (eof) peer.shutdownOutput();
                while (link.outputLatencyMs() != 0 && System.nanoTime() - start < 1_000_000_000L)
                    Thread.sleep(1);
                long ms = (System.nanoTime() - start) / 1_000_000L;
                if (ms < 20 || link.outputLatencyMs() != 0)
                    throw new AssertionError("drain took " + ms + " ms, eof=" + eof);
            }
        } finally {
            link.stop();
        }
    }

    public static void main(String[] args) throws Exception {
        burst(true);
        burst(false);
        System.out.println("AudioEofTest passed");
    }
}
