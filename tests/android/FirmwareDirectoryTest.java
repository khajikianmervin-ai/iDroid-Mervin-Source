// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

public final class FirmwareDirectoryTest {
    private static ByteBuffer entry(int extra) {
        ByteBuffer cd = ByteBuffer.allocate(47 + extra).order(ByteOrder.LITTLE_ENDIAN);
        cd.putInt(0, 0x02014b50).putShort(28, (short) 1).putShort(30, (short) extra);
        cd.put(46, (byte) 'a');
        return cd;
    }

    private static void reject(ByteBuffer cd) throws IOException {
        try {
            FirmwareDownload.readMember(cd);
            throw new AssertionError("accepted truncated entry");
        } catch (IOException expected) {
            // 损坏的目录应进入下载失败分支。
        }
    }

    public static void main(String[] args) throws IOException {
        ByteBuffer plain = entry(0);
        if (!FirmwareDownload.readMember(plain).name.equals("a") || plain.hasRemaining())
            throw new AssertionError();
        ByteBuffer zip64 = entry(20).putInt(24, -1).putInt(42, -1);
        zip64.putShort(47, (short) 1).putShort(49, (short) 16).putLong(51, 5L << 30).putLong(59, 9L << 30);
        FirmwareDownload.Member m = FirmwareDownload.readMember(zip64);
        if (m.size != 5L << 30 || m.header != 9L << 30) throw new AssertionError();
        reject(entry(0).putShort(28, (short) 2));
        reject(entry(0).putShort(30, (short) 1));
        reject(entry(0).putShort(32, (short) 1));
        reject(entry(4).putShort(49, (short) 8));
        reject(entry(0).putInt(20, -1));
        zip64.rewind();
        reject(zip64.putShort(49, (short) 8));
        System.out.println("FirmwareDirectoryTest passed");
    }
}
