package local.zynpg.android;

import java.io.ByteArrayOutputStream;
import java.io.EOFException;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/** 极核 ZYNPG-JH 控制/媒体/H.264 帧编解码（与 ZEENO ZeehoProtocol.swift 对齐）。 */
final class ZeehoProtocol {
    static final int CMD_ANNOUNCE = 0x70000010;
    static final int CMD_ANNOUNCE_REPLY = 0x70000011;

    private ZeehoProtocol() {}

    static final class Control {
        final int command;
        final int identifier;
        final byte[] payload;
        Control(int command, int identifier, byte[] payload) {
            this.command = command;
            this.identifier = identifier;
            this.payload = payload;
        }
    }

    static final class Auxiliary {
        final int command;
        final int token;
        final byte[] payload;
        Auxiliary(int command, int token, byte[] payload) {
            this.command = command;
            this.token = token;
            this.payload = payload;
        }
    }

    static byte[] leInts(int... values) {
        ByteBuffer b = ByteBuffer.allocate(values.length * 4).order(ByteOrder.LITTLE_ENDIAN);
        for (int v : values) b.putInt(v);
        return b.array();
    }

    static byte[] leShorts(int... values) {
        ByteBuffer b = ByteBuffer.allocate(values.length * 2).order(ByteOrder.LITTLE_ENDIAN);
        for (int v : values) b.putShort((short) (v & 0xffff));
        return b.array();
    }

    static int u16(byte[] data, int off) {
        return (data[off] & 0xff) | ((data[off + 1] & 0xff) << 8);
    }

    static byte[] control(int command, int identifier, byte[] payload) {
        if (payload == null) payload = new byte[0];
        int size = 16 + payload.length;
        if (size > 65536) throw new IllegalArgumentException("控制帧过长");
        ByteBuffer b = ByteBuffer.allocate(size).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(command);
        b.putInt(size);
        b.putInt(command ^ size);
        b.putInt(identifier);
        b.put(payload);
        return b.array();
    }

    static byte[] auxiliary(int command, int token, byte[] payload) {
        if (payload == null) payload = new byte[0];
        if (payload.length > 8192) throw new IllegalArgumentException("媒体帧过长");
        ByteBuffer b = ByteBuffer.allocate(8 + payload.length).order(ByteOrder.LITTLE_ENDIAN);
        b.putShort((short) (command & 0xffff));
        b.putShort((short) (payload.length & 0xffff));
        b.putInt(token);
        b.put(payload);
        return b.array();
    }

    static byte[] h264Packet(byte[] accessUnit, boolean includePrefix) {
        if (accessUnit == null || accessUnit.length <= 4 || accessUnit.length > 8 * 1024 * 1024) {
            throw new IllegalArgumentException("H.264 帧大小异常");
        }
        int prefix = includePrefix ? 8 : 0;
        ByteBuffer b = ByteBuffer.allocate(prefix + 4 + accessUnit.length).order(ByteOrder.LITTLE_ENDIAN);
        for (int i = 0; i < prefix; i++) b.put((byte) 0);
        b.putInt(accessUnit.length);
        b.put(accessUnit);
        return b.array();
    }

    static byte[] readN(InputStream in, int n) throws IOException {
        byte[] out = new byte[n];
        int off = 0;
        while (off < n) {
            int r = in.read(out, off, n - off);
            if (r < 0) throw new EOFException("连接已关闭（还需 " + (n - off) + " 字节）");
            off += r;
        }
        return out;
    }

    static Control readControl(InputStream in) throws IOException {
        byte[] head = readN(in, 16);
        ByteBuffer b = ByteBuffer.wrap(head).order(ByteOrder.LITTLE_ENDIAN);
        int command = b.getInt();
        int length = b.getInt();
        int check = b.getInt();
        int identifier = b.getInt();
        if (length < 16 || length > 65536 || check != (command ^ length)) {
            throw new IOException(String.format("控制帧头无效 cmd=0x%08x len=%d", command, length));
        }
        byte[] payload = readN(in, length - 16);
        return new Control(command, identifier, payload);
    }

    static Auxiliary readAuxiliary(InputStream in) throws IOException {
        byte[] head = readN(in, 8);
        ByteBuffer b = ByteBuffer.wrap(head).order(ByteOrder.LITTLE_ENDIAN);
        int command = b.getShort() & 0xffff;
        int length = b.getShort() & 0xffff;
        int token = b.getInt();
        if (length > 8192) throw new IOException("媒体帧过长：" + length);
        byte[] payload = readN(in, length);
        return new Auxiliary(command, token, payload);
    }

    /** 去掉 JSON 尾部 NUL（原厂有 0 结尾载荷）。 */
    static byte[] trimNul(byte[] data) {
        int end = data.length;
        while (end > 0 && data[end - 1] == 0) end--;
        if (end == data.length) return data;
        byte[] out = new byte[end];
        System.arraycopy(data, 0, out, 0, end);
        return out;
    }

    static String utf8(byte[] data) {
        return new String(trimNul(data), StandardCharsets.UTF_8);
    }

    // ---------- H.264 Annex B 工具 ----------
    /** 返回每个 NAL（含 4 字节起始码），兼容 3/4 字节起始码混用。 */
    static List<byte[]> splitNals(byte[] data) {
        List<byte[]> out = new ArrayList<>();
        if (data == null || data.length < 4) return out;
        int pos = findStart(data, 0);
        if (pos < 0) return out;
        while (pos >= 0) {
            int scLen = (pos + 3 < data.length && data[pos] == 0 && data[pos + 1] == 0
                    && data[pos + 2] == 0 && data[pos + 3] == 1) ? 4 : 3;
            int nalStart = pos + scLen;
            int next = findStart(data, nalStart);
            int nalEnd = next < 0 ? data.length : next;
            if (nalEnd > nalStart) {
                byte[] nal = new byte[4 + (nalEnd - nalStart)];
                nal[0] = 0; nal[1] = 0; nal[2] = 0; nal[3] = 1;
                System.arraycopy(data, nalStart, nal, 4, nalEnd - nalStart);
                out.add(nal);
            }
            pos = next;
        }
        return out;
    }

    /** 找起始码位置（优先匹配 4 字节 00 00 00 01 的起点）。 */
    private static int findStart(byte[] d, int from) {
        for (int i = from; i + 2 < d.length; i++) {
            if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1) {
                if (i > from && d[i - 1] == 0) return i - 1;
                return i;
            }
            // 4 字节起始码在 i+3 处为 1 的情况由下一轮 i+1 命中 00 00 01，
            // 这里用上面的规则回溯到 0，返回起始码起点。
        }
        return -1;
    }

    static byte[] normalizeAnnexB(byte[] data) {
        List<byte[]> nals = splitNals(data);
        if (nals.isEmpty()) return data;
        ByteArrayOutputStream out = new ByteArrayOutputStream(data.length + 16);
        for (byte[] nal : nals) out.write(nal, 0, nal.length);
        return out.toByteArray();
    }

    static boolean hasNalType(byte[] data, int type) {
        for (byte[] nal : splitNals(data)) {
            if (nal.length >= 5 && (nal[4] & 0x1f) == type) return true;
        }
        return false;
    }

    /**
     * 是否可作为解码起点的关键访问单元。
     * 除 IDR（NAL 5）外，CarLife / CarWith 有时把首个 I 帧编成非 IDR 的 I slice（NAL 1，
     * slice_type=2/4）。只看 NAL 类型会把它当 P 帧丢掉，表现为手机预览正常但仪表一直收不到首帧。
     */
    static boolean hasIntraSlice(byte[] data) {
        for (byte[] nal : splitNals(data)) {
            if (nal.length < 6) continue;
            int type = nal[4] & 0x1f;
            if (type == 5) return true;
            if (type == 1 && isIntraSliceNal(nal)) return true;
        }
        return false;
    }

    private static boolean isIntraSliceNal(byte[] nal) {
        try {
            // 去除防竞争字节 00 00 03，只需要读 first_mb_in_slice + slice_type 两个 ue(v)
            byte[] rbsp = new byte[Math.min(nal.length - 5, 32)];
            int n = 0, zeros = 0;
            for (int i = 5; i < nal.length && n < rbsp.length; i++) {
                int b = nal[i] & 0xff;
                if (zeros >= 2 && b == 3) {
                    zeros = 0;
                    continue;
                }
                rbsp[n++] = (byte) b;
                zeros = (b == 0) ? zeros + 1 : 0;
            }
            int[] bitPos = {0};
            int firstMb = readUe(rbsp, n, bitPos);
            if (firstMb < 0) return false;
            int sliceType = readUe(rbsp, n, bitPos);
            if (sliceType < 0) return false;
            int t = sliceType % 5;
            return t == 2 || t == 4; // I slice / SI slice
        } catch (Exception e) {
            return false;
        }
    }

    private static int readUe(byte[] b, int len, int[] bitPos) {
        int zeros = 0;
        while (true) {
            if (bitPos[0] >= len * 8 || zeros > 24) return -1;
            int bit = (b[bitPos[0] >> 3] >> (7 - (bitPos[0] & 7))) & 1;
            bitPos[0]++;
            if (bit == 1) break;
            zeros++;
        }
        int val = 0;
        for (int i = 0; i < zeros; i++) {
            if (bitPos[0] >= len * 8) return -1;
            int bit = (b[bitPos[0] >> 3] >> (7 - (bitPos[0] & 7))) & 1;
            bitPos[0]++;
            val = (val << 1) | bit;
        }
        return ((1 << zeros) - 1) + val;
    }

    static byte[] concat(byte[] a, byte[] b) {
        if (a == null || a.length == 0) return b;
        if (b == null || b.length == 0) return a;
        byte[] out = new byte[a.length + b.length];
        System.arraycopy(a, 0, out, 0, a.length);
        System.arraycopy(b, 0, out, a.length, b.length);
        return out;
    }
}