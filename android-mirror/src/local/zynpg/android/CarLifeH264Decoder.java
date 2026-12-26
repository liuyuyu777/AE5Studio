package local.zynpg.android;

import android.graphics.Bitmap;
import android.media.Image;
import android.media.MediaCodec;
import android.media.MediaFormat;

import java.nio.ByteBuffer;

/**
 * CarLife H.264 Annex-B 预览解码器：同步 MediaCodec + ByteBuffer 输出，转成 ARGB Bitmap。
 * 仅用于手机端本机预览小窗，不影响送往仪表固件视频层的原始码流。
 */
final class CarLifeH264Decoder {

    interface Listener {
        void onDecoderReady(int width, int height);
        void onFrameRendered(long totalFrames, int luminance);
        /** 复用的 Bitmap，调用方必须立即同步绘制或拷贝。 */
        void onBitmap(Bitmap bitmap);
        void onDecoderError(String message);
    }

    private final Listener listener;

    private MediaCodec codec;
    private MediaCodec.BufferInfo bufferInfo;
    private boolean started;
    private boolean released;
    private int width;
    private int height;

    private byte[] sps;
    private byte[] pps;

    private int[] argb;
    private Bitmap bitmap;
    private long frameIndex;
    private int lastLuma = -1;

    CarLifeH264Decoder(Listener listener) {
        this.listener = listener;
    }

    boolean isStarted() { return started; }
    int getWidth() { return width; }
    int getHeight() { return height; }
    int getLastLuma() { return lastLuma; }

    void feed(byte[] data, int offset, int length, long ptsUs, int fallbackWidth, int fallbackHeight) {
        if (released || data == null || length <= 0) return;
        try {
            if (!started) {
                if (!scanConfig(data, offset, length)) return; // 还没拿到 SPS/PPS：先丢帧
                if (!startDecoder(fallbackWidth, fallbackHeight)) return;
            }
            queue(data, offset, length, ptsUs);
            drain();
        } catch (Throwable t) {
            listener.onDecoderError("预览解码异常：" + t);
            release();
        }
    }

    private boolean scanConfig(byte[] b, int off, int len) {
        int end = off + len - 4;
        for (int i = off; i < end; i++) {
            int nalStart;
            if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) {
                nalStart = i + 3;
            } else if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 0 && b[i + 3] == 1) {
                nalStart = i + 4;
            } else {
                continue;
            }
            if (nalStart >= off + len) break;
            int type = b[nalStart] & 0x1F;
            if (type == 7 && sps == null) {
                sps = sliceWithStartCode(b, i, nalStart, off + len);
            } else if (type == 8 && pps == null) {
                pps = sliceWithStartCode(b, i, nalStart, off + len);
            }
            if (sps != null && pps != null) return true;
        }
        return sps != null && pps != null;
    }

    private static byte[] sliceWithStartCode(byte[] b, int startCodeAt, int nalAt, int end) {
        int next = end;
        for (int i = nalAt + 1; i < end - 3; i++) {
            if (b[i] == 0 && b[i + 1] == 0 && (b[i + 2] == 1 || (b[i + 2] == 0 && b[i + 3] == 1))) {
                next = i;
                break;
            }
        }
        byte[] out = new byte[next - startCodeAt];
        System.arraycopy(b, startCodeAt, out, 0, out.length);
        return out;
    }

    private boolean startDecoder(int fallbackWidth, int fallbackHeight) {
        try {
            codec = MediaCodec.createDecoderByType("video/avc");
            MediaFormat format = MediaFormat.createVideoFormat("video/avc",
                    Math.max(16, fallbackWidth), Math.max(16, fallbackHeight));
            format.setByteBuffer("csd-0", ByteBuffer.wrap(sps));
            format.setByteBuffer("csd-1", ByteBuffer.wrap(pps));
            format.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, 2 * 1024 * 1024);
            codec.configure(format, null, null, 0);
            codec.start();
            bufferInfo = new MediaCodec.BufferInfo();
            started = true;
            width = fallbackWidth;
            height = fallbackHeight;
            listener.onDecoderReady(fallbackWidth, fallbackHeight);
            return true;
        } catch (Throwable t) {
            listener.onDecoderError("预览解码器启动失败：" + t);
            release();
            return false;
        }
    }

    private void queue(byte[] data, int off, int len, long ptsUs) {
        int index = codec.dequeueInputBuffer(8000);
        if (index < 0) return;
        ByteBuffer in = codec.getInputBuffer(index);
        if (in == null) return;
        in.clear();
        int n = Math.min(len, in.remaining());
        in.put(data, off, n);
        codec.queueInputBuffer(index, 0, n, ptsUs, 0);
    }

    private void drain() {
        while (true) {
            int out = codec.dequeueOutputBuffer(bufferInfo, 0);
            if (out == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                MediaFormat f = codec.getOutputFormat();
                width = f.getInteger(MediaFormat.KEY_WIDTH);
                height = f.getInteger(MediaFormat.KEY_HEIGHT);
                if (f.containsKey("crop-right") && f.containsKey("crop-bottom")) {
                    width = f.getInteger("crop-right") - f.getInteger("crop-left", 0) + 1;
                    height = f.getInteger("crop-bottom") - f.getInteger("crop-top", 0) + 1;
                }
                continue;
            }
            if (out < 0) return;
            if (bufferInfo.size > 0) {
                render(out);
                frameIndex++;
                listener.onFrameRendered(frameIndex, lastLuma);
            }
            codec.releaseOutputBuffer(out, false);
        }
    }

    private void render(int index) {
        Image image = null;
        try {
            image = codec.getOutputImage(index);
        } catch (Throwable ignored) {
        }
        if (image == null) return;
        try {
            int w = image.getWidth();
            int h = image.getHeight();
            ensureBitmap(w, h);
            Image.Plane[] planes = image.getPlanes();
            Image.Plane yp = planes[0];
            Image.Plane up = planes[1];
            Image.Plane vp = planes[2];
            ByteBuffer yb = yp.getBuffer();
            ByteBuffer ub = up.getBuffer();
            ByteBuffer vb = vp.getBuffer();
            int yRowStride = yp.getRowStride();
            int yPixStride = yp.getPixelStride();
            int uRowStride = up.getRowStride();
            int uPixStride = up.getPixelStride();
            int vRowStride = vp.getRowStride();
            int vPixStride = vp.getPixelStride();

            long sumY = 0;
            int idx = 0;
            for (int y = 0; y < h; y++) {
                int yBase = y * yRowStride;
                int uBase = (y >> 1) * uRowStride;
                int vBase = (y >> 1) * vRowStride;
                for (int x = 0; x < w; x++) {
                    int Y = yb.get(yBase + x * yPixStride) & 0xFF;
                    int U = ub.get(uBase + (x >> 1) * uPixStride) & 0xFF;
                    int V = vb.get(vBase + (x >> 1) * vPixStride) & 0xFF;
                    sumY += Y;
                    argb[idx++] = yuv2rgb(Y, U, V);
                }
            }
            lastLuma = (int) (sumY / (long) (w * h));
            bitmap.setPixels(argb, 0, w, 0, 0, w, h);
            listener.onBitmap(bitmap);
        } finally {
            image.close();
        }
    }

    private void ensureBitmap(int w, int h) {
        if (bitmap == null || bitmap.getWidth() != w || bitmap.getHeight() != h) {
            bitmap = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
            argb = new int[w * h];
        }
    }

    private static int yuv2rgb(int y, int u, int v) {
        int c = y - 16;
        if (c < 0) c = 0;
        int d = u - 128;
        int e = v - 128;
        int r = (298 * c + 409 * e + 128) >> 8;
        int g = (298 * c - 100 * d - 208 * e + 128) >> 8;
        int b = (298 * c + 516 * d + 128) >> 8;
        return 0xFF000000 | (clamp(r) << 16) | (clamp(g) << 8) | clamp(b);
    }

    private static int clamp(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

    void release() {
        released = true;
        started = false;
        if (codec != null) {
            try { codec.stop(); } catch (Throwable ignored) {}
            try { codec.release(); } catch (Throwable ignored) {}
            codec = null;
        }
    }
}