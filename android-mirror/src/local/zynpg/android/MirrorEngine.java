package local.zynpg.android;

import android.content.Context;
import android.content.SharedPreferences;
import android.graphics.Bitmap;
import android.graphics.SurfaceTexture;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.media.projection.MediaProjection;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Base64;
import android.util.DisplayMetrics;
import android.view.Display;
import android.view.Surface;
import android.view.WindowManager;

import org.json.JSONObject;

import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.DatagramSocket;
import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.InterfaceAddress;
import java.net.NetworkInterface;
import java.net.ServerSocket;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayDeque;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.List;
import java.util.TimeZone;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * 极核 ZYNPG-JH 投屏发送端引擎：
 * 手机监听 10922/10711/10710 → 连接目标 10930 探针 → 接受仪表回连 → 握手 → 按 0x72 拉帧送 H.264。
 */
final class MirrorEngine {
    static final int WIDTH = 1024;
    static final int HEIGHT = 600;
    // 固件 DisplayControl 视频层矩形：QRect(0,56,1024,488)；编码画布上下各 56px 留黑
    static final int VIDEO_Y = 56;
    static final int VIDEO_H = 488;
    static final int VIDEO_BITRATE = 16_000_000;
    static final int CONTROL_PORT = 10922;
    static final int AUX_PORT = 10711;
    static final int VIDEO_PORT = 10710;
    static final int ANNOUNCE_PORT = 10930;
    private static final String TAG = "AE5Mirror";
    // 来源：ffmpeg 生成的 1024x576 单帧 H.264（SPS/PPS/IDR，Baseline）
    private static final String CARLIFE_WAIT_H264_B64 = "AAAAAWdCwB/cBABJsBEAAAMAAQAAAwAyDxgzgAAAAAFozg8sgAAAAQYF//9a3EXpvebZSLeWLNgg2SPu73gyNjQgLSBjb3JlIDE2MyByMzA2MCA1ZGI2YWE2IC0gSC4yNjQvTVBFRy00IEFWQyBjb2RlYyAtIENvcHlsZWZ0IDIwMDMtMjAyMSAtIGh0dHA6Ly93d3cudmlkZW9sYW4ub3JnL3gyNjQuaHRtbCAtIG9wdGlvbnM6IGNhYmFjPTAgcmVmPTEgZGVibG9jaz0xOjA6MCBhbmFseXNlPTB4MToweDExMSBtZT1oZXggc3VibWU9NyBwc3k9MSBwc3lfcmQ9MS4wMDowLjAwIG1peGVkX3JlZj0wIG1lX3JhbmdlPTE2IGNocm9tYV9tZT0xIHRyZWxsaXM9MSA4eDhkY3Q9MCBjcW09MCBkZWFkem9uZT0yMSwxMSBmYXN0X3Bza2lwPTEgY2hyb21hX3FwX29mZnNldD0tMiB0aHJlYWRzPTE4IGxvb2thaGVhZF90aHJlYWRzPTMgc2xpY2VkX3RocmVhZHM9MCBucj0wIGRlY2ltYXRlPTEgaW50ZXJsYWNlZD0wIGJsdXJheV9jb21wYXQ9MCBjb25zdHJhaW5lZF9pbnRyYT0wIGJmcmFtZXM9MCB3ZWlnaHRwPTAga2V5aW50PTEga2V5aW50X21pbj0xIHNjZW5lY3V0PTAgaW50cmFfcmVmcmVzaD0wIHJjPWNyZiBtYnRyZWU9MCBjcmY9MjMuMCBxY29tcD0wLjYwIHFwbWluPTAgcXBtYXg9NjkgcXBzdGVwPTQgaXBfcmF0aW89MS40MCBhcT0xOjEuMDAAgAAAAWWIhAS8RigADWHHAAEB6OAAIBsnJycnJycnJycnJycnJycnJycnJycnJycnJycnJycnJycnJycnJycnJycnJycnJycnJycnJycnJycnJycnJydddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddddf//8EIIuAAxMgyAr1WkwIM/If/P8igjrrrrrr//+MEIIsABIzERlOdSDIWtHxpgbBquxO+Jb/+HBYV4YAEMpMz0JHVOqA/KgMNmsPgGUaktgqGoVKCOuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuv//hwoCjgATSO4NwhDxan/7bdEAEFqdWU5r4Kz3Jxusf5SAAOrg+jWjUNXJfoYOznzP9NnVqG8Yxe2lSSVbB874WdgXsYBKBHkih8r88NZATR6IBNgFImHgGJz/T/u+c/GXdiuC8yox8pGfdzfpIOTOV0jI278AD1G2vARgK8yxuAXUhnbwAdVh0m5DuX9Kwhb1QrNTOV4wXSimfyLDymEShfk2mgncRQ4PB9Q+iBHrgDXKNOgZt97+ACmaBGQ5wB1Ag9XrF5ZwWc7G9gJ9CvMvn4hHglKzQc4oBCxaVR7wLOy458AAIDR4ZYQ8xBDzH9x1rKgBvgIuMd2tEYN36K3/J/bwhCTnqZq36rfjkZAADIG9srCUl3PitvB/dfNByxD/n7zgPgt6z9d1piYhXACgjZIDHniBNuAZkWKLTOudi6pgvWILydYKw59xVX/y/SwksfcP4iMNoZ0AhoiEvXl/AALWSBlwTfaSO8mkJCn3+DHgC2dMfw90bJwxnABWJj+MxytfBKZPWIdnPwCO1/RXFft5/5TcH6mXrmAteOpaydKBhdczylWe8nIRe9//uLmtol2qQ+K/O4F1wmJ1vTI94EUtOtP/3b8ADNv+V82sI5JdyoUjMRyFhD6aeQD9v82b//wyLQLv6cDgpY+9Kn7gBcsAGtc+f3HVzldO/NAOrCDZpCaJeUhgKMTbSS2BxjaJQQWu03XuIV6WC7EKDvE//zLXm/AP8E4M7BuIVtqiMhqi8iXW/8ACitDcA1AAbbJg1Zg+lifDgduTQNxELSo9XmABOy++YuRIoLpaOYAJIK+5zo1FvIwROUIFolD1e92yaMTB9znEmiIeWGl+4kVEREr4P98N9X9BjeO+7+v/FOm1U8DjG1aAxp5zdewGZFij0zrnat9zBesQ5Bf83Y6PosJI+4fxD7f7+AAUskCLht8GdAIJEQtq8D6/NAsVq4rDn3FZf/L+ACIpjuGQS13fcSNeTVEQZdr3fxXFfowAWzphgnSYERfK+cwNbNocW1KSHpC3FVruhXyBleFMafwXe8hD3wygAEpYL8svANrasnjzf7YegVMcB6HF/H2eNLpRM3e9zU1I8oXVcGH33/IL2mMDmOPTFfP/2+XCmABDKTM2QSO6botK/vUIbyHtBvEPHq0so24m9a/7C2+AbL3XhDvAnYApzqANG65wrDsqxjJGA8DQTJ+FHs1wHmRtcMzf7njgvb2B6SrD7hSzq43/4AOIw7BENSofYSmT1iFY5+BMRVvbIW8g7iTqDp0o57+egDLhrMloTBq702kYZBPYIflywps40Ua+oUxMUfGl+DZHr6rfS1cIpadaf/u34AUEbJAY88QJtwGNCxxaZ1ztSkzUBk+4n8eGdbg4R3/rn+BK8JLHyhfOr7/RWKEVxlIPP7n7uQ+hPAbcwXtZheX/3KPEiqjdamwOAARAAEB5iHiwKuI70F+bESoklJfv8P/2h/wp9yZtESMaoi7ciEcotPzCO9biaDcxinIer0kX34Kg5vXueD8iYnIzQAF//ZC1TizKG04COME6twk08f9yulDr+Ov1qGx7GMBHknfbXzB3fMfkoQABAAtMtU8iM0W1b/wKRidctIkb/sVhSNT8nF/vf5gAEMKHZbYRXxFPV+whcM2vCsWv3/xfFScM7pfgrEY/jIUrXwMoCT2sQ7Ov2ExFW9Mi3gRS060//drJ1QMPrmeUqz3nIyzvP+4ua2iXapD2sI5JdysUzSR2QtkI/L/gJ23+bN/7Hh//YIAz+bUJbyNnqFa6666666666666666666666666666666666666666/6R/4fBJAIkZNinFUvfv0muD179m+cel8926cPRFk4tplBb4DpJB3bniv/1tELdxdgDgW23Hhpt4bM9Boev2+ZIlLANGKdoRozD7JmrlqPcABKMntI20aUsxhepC2bTxeTLSlwAgV/5luy46n5kitIKvYTyvX0mXaNpHYE2AktiOK1lA//h0/hCSjl/u3v5QqAYU2ESFFUyWFTk9RC2MIhVdsos9L9v1DZ6wqnVe78tP3VJJE/A/wAFUtAkLDqEQt8OL/x5xoKwfgAjoJfCkDUYl39/+bDpG6FhTH7wAKQqqP06s31SpEQpkz+/3D/wACjIOb9trP+r0V+K93rhjkx1GVe37A5O1FqRpSI8PmJ5YBbsFZdeJcGf/15ABRd6fu/AnkWJGRF2v+GBWBEWS5nIK3/d4JfhxPDDe1bcv9wC0iOoQq10Id2Dop6VA0iZLnwYDz3wnpebF/9MfLawcH+QGGtY394Tdb/4KSMVRCqU32FRufr8wfF8Pp8KKW3g30fyMhmeLEb/A1TP/0XWoxc++AAulrYu6KpgkUgCsDttFssYJECq1CnQnHtvdMYPiNWmcf3EioSMmvgL95hOU+ExH/f//+xjbxHCg+MBrVuugIQqqP06s314dqpEQpkx//9//3+aI4awvBzjHQ6jFvZ1DstYROR6UX4YqklTcy77AAaxkHN+21YJ5FiRkRdr//aUABrTJQRSh+NoePdX8XB8vDAAzbb0U2gH8xmt3O9e+saOEQSH3EPevO1CXo0e+JOZEY6e+rCttDFSQPrJLH2DI1LBzIGaBYfOyzRJKOSrGjZd+SB3A09vwzft5MgiH+99f/0n8OH8ALrUxK8tw16Bs1NdDR0f/5qa4Oohv3BxvmdmG66fZzKdDI89YExk1sYrlMqABDpM3oWVcE6MpnGV5kjkkUdPcspLeJsPqjEWzufxPTNMeB/yo7q9YC/w7ZzsgdtIYW54EcKa1rUWMN0RSvAGn8b7nkZrrRU291ZkcIxj+wc9cjcdmBtGIZ1M8SRJPz/V/8I/XmweCnQ3OWOOtz3D4h0T1vv6F/Y/GQpUERmf5f8ACkKqj9OrN0qVIiFMmf3+4fxV//4+ohhjgBhtomPavEAAEgAC8yBngkXkGI5jPhsg/w8A/3LQv4AymbS+vQKPu77PgHbQ4dPh4hcY/ITP3hmx/+D//WcPgvwxyY6jOvb/gAHtgnUpAlFf3v9f/ei9wWF9PYHJ2otSNKRHh8xLLATdgrLrxLM//l5AFPvT935hk/Wzf2gTSI6EKtdCGd3gVgFiyXMUgrfmvl6zYZRfhDnnFvf/gAY4jm2cYk0NEnjbPBuwmNVzz//5LE756Zph/VUiIUyaT/n//wVgoXfAAgFIBohRePHohiPf0gcAl7TMWvK3uZkY3YwVK3nBnv84KFroMRTBnh4z7pP7/lFkCYsKoRCSfDUFddddddddddddddddddddddddddddddddddddddddddLS332tLa2tra2tr6Wlpa6Wuuu+uuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuuvA";

    interface Listener {
        void log(String line);
        void onStoppedByPeer();
        /** CarLife 协商画布尺寸（用于手机本机预览小窗比例与触摸坐标换算）。 */
        void onCarLifeCanvas(int width, int height);
        /** CarLife 本机预览帧（复用的 Bitmap，调用方需立即拷贝后再切线程）。 */
        void onCarLifePreviewFrame(Bitmap frame);
    }

    private final Context context;
    private final MediaProjection projection;
    private final String targetIp;
    private final ZeehoIdentity identity;
    private final Listener listener;
    private final boolean carLifeMode;
    private final int carLifeScalePct;
    private final int carLifeOffsetX;
    private final int carLifeOffsetY;
    private final boolean carLifeFill;
    private final AtomicBoolean closed = new AtomicBoolean(false);
    private volatile CarLifeLink carLifeLink;
    private volatile boolean warnedNoCsd;
    private volatile int carLifeCanvasW = WIDTH;
    private volatile int carLifeCanvasH = VIDEO_H;
    private CarLifeH264Decoder previewDecoder;
    private int previewErrorLogs;
    private volatile boolean previewFrameLogged;

    private final List<Socket> sockets = Collections.synchronizedList(new ArrayList<Socket>());
    private final List<ServerSocket> servers = Collections.synchronizedList(new ArrayList<ServerSocket>());

    private MediaCodec codec;
    private Surface inputSurface;
    private VirtualDisplay virtualDisplay;
    private GlCaptureRenderer captureRenderer;
    private Thread encoderThread;
    private DisplayManager displayManager;
    private DisplayManager.DisplayListener displayListener;
    private final Object captureLock = new Object();
    private int capW, capH, capDpi;

    private volatile byte[] signedHuid;
    private volatile boolean mediaConfigured;
    private volatile boolean mediaStarted;
    private volatile boolean heartbeatStarted;
    private volatile byte[] sps;
    private volatile byte[] pps;
    private volatile String localBindIp = "";
    private volatile byte[] carLifePlaceholderAu;
    private final AtomicBoolean reannounceScheduled = new AtomicBoolean(false);
    private final Object reconnectLock = new Object();
    private volatile long lastAnnounceAt;
    private volatile int controlConnections;
    private volatile boolean peerStopped;

    private final Object lock = new Object();
    private final Object frameLock = new Object();
    // 已编码、尚未发送给仪表的帧队列：必须按编码顺序逐帧发送。
    // 旧实现只保留 latestFrame，拉帧稍慢就会跳过中间 P 帧，后续 P 帧引用了
    // 解码端没收到的参考帧，画面一动就整屏马赛克直到下一个 I 帧。
    private final ArrayDeque<Frame> frameQueue = new ArrayDeque<>();
    private static final int MAX_QUEUE_FRAMES = 40;
    private long frameSeq;
    private long lastKeyReqMs;
    private long sentFrames;

    MirrorEngine(Context context, MediaProjection projection, String targetIp,
                 ZeehoIdentity identity, Listener listener) {
        this(context, projection, targetIp, identity, listener, false);
    }

    MirrorEngine(Context context, MediaProjection projection, String targetIp,
                 ZeehoIdentity identity, Listener listener, boolean carLifeMode) {
        this.context = context;
        this.projection = projection;
        this.targetIp = targetIp;
        this.identity = identity;
        this.listener = listener;
        this.carLifeMode = carLifeMode;
        int scalePct = 100, offX = 0, offY = 0;
        boolean fill = false;
        if (carLifeMode && context != null) {
            SharedPreferences sp = context.getSharedPreferences("ae5_mirror_ui", Context.MODE_PRIVATE);
            scalePct = Math.max(60, Math.min(200, sp.getInt("cl_scale", 100)));
            offX = Math.max(-400, Math.min(400, sp.getInt("cl_offx", 0)));
            offY = Math.max(-244, Math.min(244, sp.getInt("cl_offy", 0)));
            fill = sp.getBoolean("cl_fill", false);
        }
        this.carLifeScalePct = scalePct;
        this.carLifeOffsetX = offX;
        this.carLifeOffsetY = offY;
        this.carLifeFill = fill;
    }

    void log(String s) {
        if (listener != null) listener.log(s);
    }

    // ---------------- 生命周期 ----------------
    boolean start() {
        try {
            localBindIp = findLocalIpForTarget();
            if (!carLifeMode) startEncoder();
            startServers();
        } catch (Exception e) {
            log("启动失败：" + e);
            stop();
            return false;
        }
        if (carLifeMode) {
            // 先在手机本机把 CarLife 车机端（HU）连上并拿到首个可解码画面，再向仪表探针报到；
            // 实车仪表约 3 秒收不到首帧就会主动断开整套投屏会话。
            startCarLifeLink();
            if (closed.get()) return false;
            waitCarLifeFirstFrame(8000);
            if (closed.get()) return false;
        }
        boolean ok = false;
        try {
            ok = announce();
        } catch (Exception e) {
            log("探针协商失败：" + e.getMessage());
        }
        if (!ok) {
            stop();
            return false;
        }
        log(carLifeMode
                ? "等待仪表回连：控制 10922 / 媒体 10711 / 视频 10710（CarLife 画面就绪后由固件层显示）"
                : "等待仪表回连：控制 10922 / 媒体 10711 / 视频 10710");
        return true;
    }

    private void waitCarLifeFirstFrame(long timeoutMs) {
        long deadline = System.currentTimeMillis() + timeoutMs;
        boolean hintLogged = false;
        while (!closed.get() && System.currentTimeMillis() < deadline) {
            if (hasQueuedVideoFrame()) {
                log("CarLife 首帧已就绪，开始向仪表探针报到");
                return;
            }
            if (!hintLogged && System.currentTimeMillis() > deadline - timeoutMs + 1200) {
                hintLogged = true;
                log("等待 CarLife 首帧（请在 CarWith / Car+ 里进入百度 CarLife 无线连接）…");
            }
            try { Thread.sleep(100); } catch (InterruptedException e) { break; }
        }
        if (!closed.get()) {
            log("CarLife 首帧尚未就绪，先向仪表报到（随后自动用占位帧启动，首帧到达后切换）");
        }
    }

    private boolean hasQueuedVideoFrame() {
        synchronized (frameLock) {
            return frameSeq > 0;
        }
    }

    private void startCarLifeLink() {
        CarLifeLink.setLogSink(new CarLifeLink.LogSink() {
            @Override public void log(String message) { MirrorEngine.this.log("[CarLife] " + message); }
        });
        final CarLifeLink link = new CarLifeLink(new CarLifeLink.Callback() {
            @Override public void onState(String state) { log("[CarLife] " + state); }
            @Override public void onVideoInit(int width, int height, int fps) {
                carLifeCanvasW = width;
                carLifeCanvasH = height;
                log("[CarLife] 手机返回画布 " + width + "x" + height + "@" + fps + "fps");
                if (listener != null) listener.onCarLifeCanvas(width, height);
            }
            @Override public void onVideoFrame(byte[] data, long timestampSec) {
                feedExternalFrame(data);
            }
            @Override public void onClosed(String reason) {
                log("[CarLife] 会话结束：" + reason);
                if (!closed.get() && listener != null) listener.onStoppedByPeer();
            }
        }, WIDTH, VIDEO_H, 30);
        carLifeLink = link;
        log("CarLife 车机端启动：等待本机车联宿主（CarWith / Car+ / Jovi / CarLife+）打开 7240/8240/9240/9241/9242/9340/9440 端口…");
        log("CarLife 画面调节：缩放 " + carLifeScalePct + "% 水平 " + (carLifeOffsetX >= 0 ? "+" : "")
                + carLifeOffsetX + " 垂直 " + (carLifeOffsetY >= 0 ? "+" : "") + carLifeOffsetY
                + " " + (carLifeFill ? "铺满（等比裁边）" : "适应（留黑边）"));
        // 等待 7 个本机端口出现（小米 CarWith 4.1 起端口延后出现，最多等 90 秒）
        link.connect(90_000);
    }

    /** CarLife 原生 H.264 访问单元进入同一条视频队列，后续与屏幕投屏共用 0x72 通道和固件视频层。 */
    private void feedExternalFrame(byte[] data) {
        if (data == null || data.length <= 4) return;
        byte[] norm = ZeehoProtocol.normalizeAnnexB(data);
        if (norm == null || norm.length <= 4) return;
        saveParamSets(norm);
        // 预览解码器每帧都喂：SPS/PPS 可能单独成一帧，不能因为不含 VCL 就跳过。
        feedPreview(norm);
        boolean hasVcl = ZeehoProtocol.hasNalType(norm, 1) || ZeehoProtocol.hasNalType(norm, 5);
        if (!hasVcl) return;
        boolean key = ZeehoProtocol.hasIntraSlice(norm);
        handleEncodedFrame(norm, key, warnedNoCsd);
        warnedNoCsd = true;
    }

    /** 手机本机 CarLife 预览小窗解码：与送仪表码流分离，只解成 Bitmap 供 Activity 绘制。 */
    private void feedPreview(byte[] au) {
        if (au == null || au.length == 0 || closed.get()) return;
        try {
            if (previewDecoder == null) {
                previewDecoder = new CarLifeH264Decoder(new CarLifeH264Decoder.Listener() {
                    @Override public void onDecoderReady(int width, int height) {
                        log("[CarLife] 本机预览解码器就绪 " + width + "x" + height);
                    }
                    @Override public void onFrameRendered(long totalFrames, int luminance) {}
                    @Override public void onBitmap(Bitmap bitmap) {
                        if (!previewFrameLogged) {
                            previewFrameLogged = true;
                            log("[CarLife] 本机预览首帧已解码 " + bitmap.getWidth() + "x" + bitmap.getHeight());
                        }
                        if (listener != null) listener.onCarLifePreviewFrame(bitmap);
                    }
                    @Override public void onDecoderError(String message) {
                        if (previewErrorLogs < 3) {
                            previewErrorLogs++;
                            log("[CarLife] " + message);
                        }
                    }
                });
            }
            previewDecoder.feed(au, 0, au.length, System.nanoTime() / 1000,
                    Math.max(16, carLifeCanvasW), Math.max(16, carLifeCanvasH));
        } catch (Throwable t) {
            if (previewErrorLogs < 3) {
                previewErrorLogs++;
                log("[CarLife] 预览解码异常：" + t);
            }
        }
    }

    /** 手机本机预览窗触摸 → CarLife 车机端 TOUCH 通道（坐标由 Activity 按协商画布换算）。 */
    boolean touch(int action, int x, int y) {
        CarLifeLink link = carLifeLink;
        return link != null && link.touch(action, x, y);
    }

    int[] carLifeCanvas() {
        return new int[]{carLifeCanvasW, carLifeCanvasH};
    }

    /** 回到预览界面时请手机端补一个关键帧，避免静态画面停在旧帧。 */
    boolean requestPreviewKeyframe() {
        CarLifeLink link = carLifeLink;
        return link != null && link.requestKeyframe();
    }

    void stop() {
        if (closed.compareAndSet(false, true)) return;
        log("正在停止投屏引擎");
        CarLifeH264Decoder pd = previewDecoder;
        previewDecoder = null;
        if (pd != null) {
            try { pd.release(); } catch (Throwable ignored) {}
        }
        CarLifeLink link = carLifeLink;
        if (link != null) {
            try { link.stop(); } catch (Exception ignored) {}
            carLifeLink = null;
        }
        synchronized (sockets) {
            for (Socket s : new ArrayList<>(sockets)) closeQuietly(s);
            sockets.clear();
        }
        synchronized (servers) {
            for (ServerSocket s : new ArrayList<>(servers)) closeQuietly(s);
            servers.clear();
        }
        synchronized (lock) { lock.notifyAll(); }
        synchronized (frameLock) { frameLock.notifyAll(); }
        try {
            if (displayManager != null && displayListener != null) {
                displayManager.unregisterDisplayListener(displayListener);
            }
        } catch (Exception ignored) {}
        displayManager = null;
        displayListener = null;
        try {
            if (virtualDisplay != null) {
                virtualDisplay.release();
                virtualDisplay = null;
            }
        } catch (Exception ignored) {}
        try {
            if (captureRenderer != null) {
                captureRenderer.stop();
                captureRenderer = null;
            }
        } catch (Exception ignored) {}
        try {
            if (inputSurface != null) {
                inputSurface.release();
                inputSurface = null;
            }
        } catch (Exception ignored) {}
        try {
            if (codec != null) {
                try { codec.stop(); } catch (Exception ignored) {}
                codec.release();
                codec = null;
            }
        } catch (Exception ignored) {}
        if (encoderThread != null) encoderThread.interrupt();
    }

    private static void closeQuietly(Socket s) {
        if (s == null) return;
        try { s.close(); } catch (IOException ignored) {}
    }

    private static void closeQuietly(ServerSocket s) {
        if (s == null) return;
        try { s.close(); } catch (IOException ignored) {}
    }

    private void track(Socket s) {
        sockets.add(s);
    }

    // ---------------- H.264 编码 ----------------
    private void startEncoder() throws Exception {
        boolean highOk = true;
        MediaCodec c = MediaCodec.createEncoderByType("video/avc");
        MediaFormat fmt = MediaFormat.createVideoFormat("video/avc", WIDTH, HEIGHT);
        fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
        fmt.setInteger(MediaFormat.KEY_BIT_RATE, VIDEO_BITRATE);
        fmt.setInteger(MediaFormat.KEY_FRAME_RATE, 30);
        fmt.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        fmt.setInteger(MediaFormat.KEY_PROFILE, MediaCodecInfo.CodecProfileLevel.AVCProfileHigh);
        fmt.setInteger(MediaFormat.KEY_LEVEL, MediaCodecInfo.CodecProfileLevel.AVCLevel31);
        try {
            fmt.setLong(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 33_000L);
        } catch (Exception ignored) {}
        try {
            fmt.setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_VBR);
        } catch (Exception ignored) {}
        try {
            c.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        } catch (Exception e) {
            highOk = false;
            log("编码器 High 参数不被支持，改用兼容 Baseline 参数：" + e.getMessage());
            try { c.release(); } catch (Exception ignored) {}
            c = MediaCodec.createEncoderByType("video/avc");
            MediaFormat basic = MediaFormat.createVideoFormat("video/avc", WIDTH, HEIGHT);
            basic.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
            basic.setInteger(MediaFormat.KEY_BIT_RATE, 8_000_000);
            basic.setInteger(MediaFormat.KEY_FRAME_RATE, 30);
            basic.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
            basic.setInteger(MediaFormat.KEY_PROFILE, MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline);
            basic.setInteger(MediaFormat.KEY_LEVEL, MediaCodecInfo.CodecProfileLevel.AVCLevel31);
            c.configure(basic, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        }
        codec = c;
        inputSurface = c.createInputSurface();
        c.start();
        try {
            Bundle b = new Bundle();
            b.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
            c.setParameters(b);
        } catch (Exception ignored) {}

        // 首选：原生分辨率采集 → GPU 多采样等比缩放居中到有效区 1024x488（y=56..543）
        int[] metrics = captureMetrics();
        GlCaptureRenderer renderer = null;
        try {
            renderer = new GlCaptureRenderer(WIDTH, HEIGHT, VIDEO_Y, VIDEO_H, metrics[0], metrics[1]);
            Surface captureSurface = renderer.start(inputSurface);
            VirtualDisplay vd = projection.createVirtualDisplay(
                    "AE5MirrorCapture", metrics[0], metrics[1], metrics[2],
                    DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
                    captureSurface, null, null);
            if (vd == null) throw new IllegalStateException("采集 VirtualDisplay 返回 null");
            virtualDisplay = vd;
            captureRenderer = renderer;
            synchronized (captureLock) {
                capW = metrics[0];
                capH = metrics[1];
                capDpi = metrics[2];
            }
            startDisplayListener();
            log("H.264 编码器已启动：1024x600（有效画布 1024x488，y=56..543）"
                    + (highOk ? " High" : " Baseline") + " 30fps "
                    + (highOk ? "16Mbps" : "8Mbps") + "；GPU 多采样缩放（采集 "
                    + metrics[0] + "x" + metrics[1] + "，横屏时更清晰）");
        } catch (Exception e) {
            log("GPU 等比缩放初始化失败，回退直接采集：" + e.getMessage());
            if (renderer != null) {
                try { renderer.stop(); } catch (Exception ignored) {}
            }
            if (captureRenderer == renderer) captureRenderer = null;
            if (virtualDisplay != null) {
                try { virtualDisplay.release(); } catch (Exception ignored) {}
                virtualDisplay = null;
            }
            virtualDisplay = projection.createVirtualDisplay(
                    "AE5Mirror", WIDTH, HEIGHT, 240,
                    DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
                    inputSurface, null, null);
            if (virtualDisplay == null) throw new IllegalStateException("createVirtualDisplay 返回 null");
            log("H.264 编码器已启动：1024x600 Baseline 30fps 8Mbps（直接采集回退）");
        }

        encoderThread = new Thread(new Runnable() {
            @Override public void run() { encoderLoop(); }
        }, "mirror-encoder");
        encoderThread.start();
    }

    /** 当前屏幕方向下的采集宽高与 dpi。 */
    private int[] captureMetrics() {
        int w = 1080, h = 2400, dpi = 320, rot = 0;
        try {
            WindowManager wm = (WindowManager) context.getSystemService(Context.WINDOW_SERVICE);
            Display d = wm.getDefaultDisplay();
            DisplayMetrics dm = new DisplayMetrics();
            d.getRealMetrics(dm);
            w = dm.widthPixels;
            h = dm.heightPixels;
            dpi = dm.densityDpi;
            rot = d.getRotation();
        } catch (Exception ignored) {}
        boolean landscape = (rot == Surface.ROTATION_90 || rot == Surface.ROTATION_270);
        if (landscape && w < h) {
            int t = w; w = h; h = t;
        } else if (!landscape && w > h) {
            int t = w; w = h; h = t;
        }
        return new int[]{w, h, dpi};
    }

    private void startDisplayListener() {
        try {
            DisplayManager dm = (DisplayManager) context.getSystemService(Context.DISPLAY_SERVICE);
            if (dm == null) return;
            DisplayManager.DisplayListener l = new DisplayManager.DisplayListener() {
                @Override public void onDisplayAdded(int displayId) {}
                @Override public void onDisplayRemoved(int displayId) {}
                @Override public void onDisplayChanged(int displayId) {
                    if (displayId == Display.DEFAULT_DISPLAY) handleDisplayChange();
                }
            };
            dm.registerDisplayListener(l, new Handler(Looper.getMainLooper()));
            displayManager = dm;
            displayListener = l;
        } catch (Exception e) {
            log("注册屏幕方向监听失败：" + e.getMessage());
        }
    }

    /** 手机横竖屏旋转后自动调整 VirtualDisplay 采集尺寸，不用重新点开始投屏。 */
    private void handleDisplayChange() {
        if (closed.get()) return;
        int[] m = captureMetrics();
        synchronized (captureLock) {
            if (m[0] == capW && m[1] == capH && m[2] == capDpi) return;
            VirtualDisplay vd = virtualDisplay;
            GlCaptureRenderer r = captureRenderer;
            if (vd == null || r == null) return;
            try {
                vd.resize(m[0], m[1], m[2]);
                r.updateCaptureSize(m[0], m[1]);
                capW = m[0];
                capH = m[1];
                capDpi = m[2];
                log("屏幕方向变化，采集已切换为 " + m[0] + "x" + m[1]);
            } catch (Exception e) {
                log("调整采集尺寸失败：" + e.getMessage());
            }
        }
    }

    private void encoderLoop() {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        boolean warnedNoCsd = false;
        while (!closed.get()) {
            try {
                MediaCodec c = codec;
                if (c == null) break;
                int idx = c.dequeueOutputBuffer(info, 10_000);
                if (idx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    readCsdFromFormat(c.getOutputFormat());
                    continue;
                }
                if (idx == MediaCodec.INFO_TRY_AGAIN_LATER || idx == MediaCodec.INFO_OUTPUT_BUFFERS_CHANGED) {
                    continue;
                }
                if (idx < 0) continue;
                ByteBuffer buf = c.getOutputBuffer(idx);
                if (buf != null && info.size > 0) {
                    byte[] raw = new byte[info.size];
                    buf.position(info.offset);
                    buf.limit(info.offset + info.size);
                    buf.get(raw);
                    boolean config = (info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0;
                    boolean flagKey = (info.flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0;
                    byte[] norm = ZeehoProtocol.normalizeAnnexB(raw);
                    if (config) {
                        saveParamSets(norm);
                        if (!ZeehoProtocol.hasNalType(norm, 5)) {
                            // 纯 SPS/PPS 配置包，不作为视频帧发送
                        } else {
                            handleEncodedFrame(norm, flagKey, warnedNoCsd);
                            warnedNoCsd = true;
                        }
                    } else {
                        handleEncodedFrame(norm, flagKey, warnedNoCsd);
                    }
                }
                c.releaseOutputBuffer(idx, false);
            } catch (IllegalStateException e) {
                if (!closed.get()) log("编码器状态异常：" + e.getMessage());
                break;
            } catch (Exception e) {
                if (!closed.get()) log("编码输出异常：" + e);
                try { Thread.sleep(20); } catch (InterruptedException ie) { break; }
            }
        }
    }

    private void handleEncodedFrame(byte[] norm, boolean flagKey, boolean warnedNoCsd) {
        if (norm == null || norm.length <= 4) return;
        boolean key = flagKey || ZeehoProtocol.hasNalType(norm, 5) || ZeehoProtocol.hasIntraSlice(norm);
        byte[] au = norm;
        if (key) {
            boolean hasSps = ZeehoProtocol.hasNalType(au, 7);
            boolean hasPps = ZeehoProtocol.hasNalType(au, 8);
            if ((!hasSps || !hasPps) && sps != null && pps != null) {
                byte[] prefix = ZeehoProtocol.concat(sps, pps);
                if (hasSps && !hasPps) prefix = pps;
                else if (!hasSps && hasPps) prefix = sps;
                au = ZeehoProtocol.concat(prefix, au);
            }
            hasSps = ZeehoProtocol.hasNalType(au, 7);
            hasPps = ZeehoProtocol.hasNalType(au, 8);
            if (!hasSps || !hasPps) {
                if (!warnedNoCsd) log("等待关键帧 SPS/PPS，暂不发送");
                return;
            }
        }
        synchronized (frameLock) {
            frameSeq++;
            frameQueue.addLast(new Frame(au, frameSeq, key));
            trimQueueLocked();
            frameLock.notifyAll();
        }
    }

    /** 队列过长时从最近的关键帧之前整段丢弃，保证剩下的帧仍可从关键帧连续解码。 */
    private void trimQueueLocked() {
        if (frameQueue.size() <= MAX_QUEUE_FRAMES) return;
        Frame latestKey = null;
        for (Frame f : frameQueue) {
            if (f.key) latestKey = f;
        }
        if (latestKey != null) {
            while (!frameQueue.isEmpty() && frameQueue.peekFirst() != latestKey) {
                frameQueue.removeFirst();
            }
        } else {
            // 没有可用的关键帧起点：全部丢弃，等下一个关键帧再恢复
            frameQueue.clear();
        }
    }

    private void requestSyncFrameThrottled() {
        long now = System.currentTimeMillis();
        synchronized (frameLock) {
            if (now - lastKeyReqMs < (carLifeMode ? 1500 : 400)) return;
            lastKeyReqMs = now;
        }
        if (carLifeMode) {
            CarLifeLink link = carLifeLink;
            if (link != null) link.requestKeyframe();
            return;
        }
        try {
            MediaCodec c = codec;
            if (c != null) {
                Bundle b = new Bundle();
                b.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
                c.setParameters(b);
            }
        } catch (Exception ignored) {}
    }

    private void readCsdFromFormat(MediaFormat format) {
        try {
            byte[] csd0 = readFormatBuffer(format, "csd-0");
            byte[] csd1 = readFormatBuffer(format, "csd-1");
            if (csd0 != null) saveParamSets(ZeehoProtocol.normalizeAnnexB(csd0));
            if (csd1 != null) saveParamSets(ZeehoProtocol.normalizeAnnexB(csd1));
        } catch (Exception ignored) {}
    }

    private static byte[] readFormatBuffer(MediaFormat format, String key) {
        try {
            ByteBuffer b = format.getByteBuffer(key);
            if (b == null) return null;
            b.position(0);
            byte[] out = new byte[b.remaining()];
            b.get(out);
            return out;
        } catch (Exception e) {
            return null;
        }
    }

    private void saveParamSets(byte[] data) {
        for (byte[] nal : ZeehoProtocol.splitNals(data)) {
            if (nal.length < 5) continue;
            int type = nal[4] & 0x1f;
            if (type == 7) sps = nal;
            else if (type == 8) pps = nal;
        }
    }

    private byte[] carLifePlaceholder() {
        byte[] cached = carLifePlaceholderAu;
        if (cached != null) return cached;
        synchronized (this) {
            if (carLifePlaceholderAu != null) return carLifePlaceholderAu;
            try {
                byte[] raw = Base64.decode(CARLIFE_WAIT_H264_B64, Base64.DEFAULT);
                byte[] norm = ZeehoProtocol.normalizeAnnexB(raw);
                if (norm != null && norm.length > 4) carLifePlaceholderAu = norm;
            } catch (Exception e) {
                log("CarLife 占位帧解码失败：" + e);
            }
            return carLifePlaceholderAu;
        }
    }

    // ---------------- 网络监听/探针 ----------------
    /** 与实车一致：优先绑定与目标同网段的 Wi-Fi 网卡地址，避免多网卡/VPN 时选错出口。 */
    private String findLocalIpForTarget() {
        try {
            String t = normalizeIpv4(targetIp);
            if (t == null) return "";
            for (NetworkInterface nif : Collections.list(NetworkInterface.getNetworkInterfaces())) {
                if (!nif.isUp() || nif.isLoopback()) continue;
                for (InterfaceAddress ia : nif.getInterfaceAddresses()) {
                    InetAddress a = ia.getAddress();
                    if (!(a instanceof Inet4Address) || a.isLoopbackAddress()) continue;
                    String ip = a.getHostAddress();
                    if (sameSubnet24(ip, t)) return ip;
                }
            }
            DatagramSocket probe = null;
            try {
                probe = new DatagramSocket();
                probe.connect(InetAddress.getByName(t), 9);
                InetAddress local = probe.getLocalAddress();
                if (local instanceof Inet4Address && !local.isLoopbackAddress()) {
                    return local.getHostAddress();
                }
            } catch (Exception ignored) {
            } finally {
                if (probe != null) probe.close();
            }
        } catch (Exception ignored) {
        }
        return "";
    }

    private static String normalizeIpv4(String ip) {
        if (ip == null) return null;
        String[] p = ip.trim().split("\\.");
        if (p.length != 4) return null;
        try {
            for (String s : p) {
                int v = Integer.parseInt(s);
                if (v < 0 || v > 255) return null;
            }
            return ip.trim();
        } catch (Exception e) {
            return null;
        }
    }

    private static boolean sameSubnet24(String a, String b) {
        try {
            String[] x = a.split("\\.");
            String[] y = b.split("\\.");
            return x.length == 4 && y.length == 4
                    && x[0].equals(y[0]) && x[1].equals(y[1]) && x[2].equals(y[2]);
        } catch (Exception e) {
            return false;
        }
    }

    private void startServers() throws IOException {
        String bindIp = localBindIp == null || localBindIp.isEmpty() ? "0.0.0.0" : localBindIp;
        log("投屏监听地址：" + bindIp + "（控制 10922 / 媒体 10711 / 视频 10710）");
        int[] ports = {CONTROL_PORT, AUX_PORT, VIDEO_PORT};
        for (final int port : ports) {
            final ServerSocket ss = new ServerSocket();
            ss.setReuseAddress(true);
            ss.bind(new InetSocketAddress(bindIp, port));
            servers.add(ss);
            Thread t = new Thread(new Runnable() {
                @Override public void run() { acceptLoop(ss, port); }
            }, "mirror-accept-" + port);
            t.start();
        }
    }

    private void acceptLoop(ServerSocket server, final int port) {
        while (!closed.get()) {
            try {
                Socket s = server.accept();
                track(s);
                try { s.setTcpNoDelay(true); } catch (Exception ignored) {}
                log("仪表已回连端口 " + port + "，来源 " + s.getRemoteSocketAddress());
                if (port == CONTROL_PORT) {
                    Thread t = new Thread(new Runnable() {
                        @Override public void run() { controlLoop(s); }
                    }, "mirror-control");
                    t.start();
                } else if (port == AUX_PORT) {
                    Thread t = new Thread(new Runnable() {
                        @Override public void run() { auxLoop(s); }
                    }, "mirror-aux");
                    t.start();
                } else {
                    Thread t = new Thread(new Runnable() {
                        @Override public void run() { videoLoop(s); }
                    }, "mirror-video");
                    t.start();
                }
            } catch (IOException e) {
                if (!closed.get()) log("监听端口 " + port + " 结束：" + e.getMessage());
                break;
            }
        }
    }

    private boolean announce() throws IOException {
        lastAnnounceAt = System.currentTimeMillis();
        Socket s = new Socket();
        try {
            if (localBindIp != null && !localBindIp.isEmpty()) {
                s.bind(new InetSocketAddress(localBindIp, 0));
            }
        } catch (Exception e) {
            log("绑定本机地址 " + localBindIp + " 失败，改用默认出口：" + e.getMessage());
        }
        s.connect(new InetSocketAddress(targetIp, ANNOUNCE_PORT), 3000);
        s.setSoTimeout(3000);
        track(s);
        JSONObject probe = new JSONObject();
        try {
            // 实车固件沿用的是 ZEENO/iOS 投屏路径，phoneType 保持 iOS 协议值以兼容其状态机；
            // 其余 mode/carlife* 字段仅模拟器端用于 CarLife 画面适配，实车会忽略未知字段。
            probe.put("phoneType", "iOS");
            probe.put("packageName", "local.zynpj.jihe");
            probe.put("mode", carLifeMode ? "carlife" : "mirror");
            probe.put("sourceWidth", carLifeMode ? 0 : WIDTH);
            probe.put("sourceHeight", carLifeMode ? 0 : HEIGHT);
            if (carLifeMode) {
                probe.put("carlifeScale", carLifeScalePct);
                probe.put("carlifeOffsetX", carLifeOffsetX);
                probe.put("carlifeOffsetY", carLifeOffsetY);
                probe.put("carlifeFill", carLifeFill);
            }
        } catch (Exception ignored) {}
        byte[] payload = probe.toString().getBytes(StandardCharsets.UTF_8);
        s.getOutputStream().write(ZeehoProtocol.control(ZeehoProtocol.CMD_ANNOUNCE, 0, payload));
        s.getOutputStream().flush();
        log("已连上 " + targetIp + ":" + ANNOUNCE_PORT + "，等待探针应答");
        ZeehoProtocol.Control reply;
        try {
            reply = ZeehoProtocol.readControl(s.getInputStream());
        } catch (SocketTimeoutException e) {
            log("3 秒内没等到探针应答（检查目标 IP、模拟器是否启动、防火墙 10930）");
            closeQuietly(s);
            sockets.remove(s);
            return false;
        }
        if (reply.command != ZeehoProtocol.CMD_ANNOUNCE_REPLY) {
            log(String.format("探针应答命令异常：0x%08x", reply.command));
            closeQuietly(s);
            sockets.remove(s);
            return false;
        }
        String text = ZeehoProtocol.utf8(reply.payload);
        boolean allZero = reply.payload.length == 0;
        if (!allZero) {
            allZero = true;
            for (byte b : reply.payload) if (b != 0) { allZero = false; break; }
        }
        if (allZero) {
            log("目标返回空/全 0 应答（可能是别的投屏模式或旧接收端）");
            closeQuietly(s);
            sockets.remove(s);
            return false;
        }
        log("探针应答：" + text);
        try {
            JSONObject obj = new JSONObject(text);
            if (obj.has("status") && !obj.optBoolean("status", true)) {
                log("目标拒绝本次投屏请求");
                closeQuietly(s);
                sockets.remove(s);
                return false;
            }
        } catch (Exception ignored) {}
        closeQuietly(s);
        sockets.remove(s);
        return true;
    }

    // ---------------- 控制通道 0x10010 等 ----------------
    private void controlLoop(Socket s) {
        int connNo = ++controlConnections;
        if (connNo == 1) resetSessionState();
        try {
            InputStream in = s.getInputStream();
            OutputStream out = s.getOutputStream();
            while (!closed.get()) {
                ZeehoProtocol.Control req = ZeehoProtocol.readControl(in);
                JSONObject obj = null;
                try { obj = new JSONObject(ZeehoProtocol.utf8(req.payload)); } catch (Exception ignored) {}
                switch (req.command) {
                    case 0x10010: {
                        String name = obj != null ? obj.optString("HUName", "") : "";
                        String huid = obj != null ? obj.optString("HUID", "") : "";
                        if (name.isEmpty() || huid.isEmpty()) {
                            log("仪表身份请求缺少 HUName/HUID");
                            break;
                        }
                        byte[] sig = identity.signHuid(huid);
                        signedHuid = sig;
                        log("仪表请求身份：" + name + "（HUID " + huid + "）");
                        synchronized (lock) { lock.notifyAll(); }
                        JSONObject resp = new JSONObject();
                        resp.put("pxcVersion", "1.0.2");
                        resp.put("phoneUUID", identity.phoneId);
                        // 与探针一致，走实车已验证的 iOS 投屏协议资料；HUID 签名仍用本机 RSA 密钥。
                        resp.put("phoneBrand", "iPhone");
                        resp.put("phoneModel", "iPhone");
                        resp.put("phoneOsVersion", "17.4");
                        resp.put("phoneOs", "iOS");
                        resp.put("package", "local.zynpj.jihe");
                        resp.put("versionCode", 1);
                        resp.put("token", 0);
                        resp.put("pubkey", identity.publicKeyBase64());
                        resp.put("encryptedHUID", Base64.encodeToString(sig, Base64.NO_WRAP));
                        resp.put("bluetoothName", "");
                        resp.put("supportH264IFrame", true);
                        resp.put("supportFunction", 128);
                        resp.put("mirrorRequestReconnect", true);
                        sendControl(out, 0x10011, req.identifier, resp.toString().getBytes(StandardCharsets.UTF_8));
                        log("已回应仪表 " + name + " 的 HUID 身份签名");
                        break;
                    }
                    case 0x10450: {
                        long now = System.currentTimeMillis();
                        long offset = TimeZone.getDefault().getOffset(now);
                        JSONObject resp = new JSONObject();
                        resp.put("time", now);
                        resp.put("currentTime", now + offset);
                        resp.put("currentTimeZone", TimeZone.getDefault().getID());
                        sendControl(out, 0x10451, req.identifier, resp.toString().getBytes(StandardCharsets.UTF_8));
                        break;
                    }
                    case 0x20000: {
                        log("仪表请求开始投屏（0x20000）");
                        sendControl(out, 0x20001, req.identifier, new byte[0]);
                        sendStartNotifications(out);
                        break;
                    }
                    case 0x10350: {
                        if (obj != null) log("仪表按键 code=" + obj.optInt("code", -1) + " type=" + obj.optInt("type", -1));
                        break;
                    }
                    case 0x10490:
                        log("仪表上报：切换到前台");
                        break;
                    case 0x103e0:
                        log("仪表请求序列号校验");
                        break;
                    case 0x20590: {
                        int control = obj != null ? obj.optInt("control", -1) : -1;
                        if (control == 0) {
                            peerStopped = true;
                            log("仪表通知停止投屏");
                            if (listener != null) listener.onStoppedByPeer();
                            return;
                        }
                        break;
                    }
                    case 0x10000: case 0x20000 + 1: case 0x10740: case 0x10040:
                    case 0x70000000: case 0x10690: case 0x10780: case 0x80000010:
                    case 0x20021: case 0x20031: case 0x204c1: case 0x20491:
                    case 0x20051: case 0x20591: case 0x205a1: case 0x70000001:
                        break;
                    default:
                        log(String.format("未处理的协商命令 0x%08x（忽略）", req.command));
                        break;
                }
            }
        } catch (IOException e) {
            if (!closed.get()) {
                log("控制通道结束：" + e.getMessage());
                scheduleReannounce("控制通道断开");
            }
        } catch (Exception e) {
            if (!closed.get()) {
                log("控制通道异常：" + e);
                scheduleReannounce("控制通道异常");
            }
        } finally {
            controlConnections--;
        }
    }

    private void resetSessionState() {
        signedHuid = null;
        mediaConfigured = false;
        mediaStarted = false;
        heartbeatStarted = false;
        synchronized (lock) { lock.notifyAll(); }
        synchronized (frameLock) { frameLock.notifyAll(); }
    }

    /** 仪表断开控制通道后，按实机行为重新发 0x70000010 探针，让仪表重新发起整套会话。 */
    private void scheduleReannounce(final String why) {
        if (closed.get() || peerStopped) return;
        synchronized (reconnectLock) {
            long now = System.currentTimeMillis();
            if (reannounceScheduled.get() || now - lastAnnounceAt < 1500) return;
            reannounceScheduled.set(true);
        }
        Thread t = new Thread(new Runnable() {
            @Override public void run() {
                try {
                    Thread.sleep(600);
                    if (closed.get() || peerStopped || controlConnections > 0) return;
                    log("重新向仪表探针报到（" + why + "）…");
                    try {
                        boolean ok = announce();
                        if (ok) log("已重新探针，等待仪表回连…");
                    } catch (Exception e) {
                        if (!closed.get()) log("重新探针失败：" + e.getMessage());
                    }
                    Thread.sleep(500);
                } catch (InterruptedException ignored) {
                } finally {
                    reannounceScheduled.set(false);
                }
            }
        }, "mirror-reannounce");
        t.setDaemon(true);
        t.start();
    }

    private static String safe(String s) {
        return s == null ? "" : s;
    }

    private void sendStartNotifications(OutputStream out) throws Exception {
        JSONObject cancel = new JSONObject();
        cancel.put("state", 0);
        cancel.put("msg", "");
        sendControl(out, 0x204c0, 1, cancel.toString().getBytes(StandardCharsets.UTF_8));
        sendControl(out, 0x20020, 2, displayJson(2).getBytes(StandardCharsets.UTF_8));
        sendControl(out, 0x20030, 3, displayJson(1).getBytes(StandardCharsets.UTF_8));
        sendControl(out, 0x20050, 4, new byte[0]);
        JSONObject mask = new JSONObject();
        mask.put("isMaskVisible", false);
        sendControl(out, 0x205a0, 5, mask.toString().getBytes(StandardCharsets.UTF_8));
        JSONObject ctl = new JSONObject();
        ctl.put("control", 1);
        sendControl(out, 0x20590, 6, ctl.toString().getBytes(StandardCharsets.UTF_8));
        log("已发送开始投屏通知 0x20590 control=1");
        if (!heartbeatStarted) {
            heartbeatStarted = true;
            startHeartbeat(out);
        }
    }

    private String displayJson(int mode) {
        int w = 1080, h = 2400, rotationDeg = 0;
        try {
            WindowManager wm = (WindowManager) context.getSystemService(Context.WINDOW_SERVICE);
            Display d = wm.getDefaultDisplay();
            DisplayMetrics dm = new DisplayMetrics();
            d.getRealMetrics(dm);
            w = dm.widthPixels;
            h = dm.heightPixels;
            rotationDeg = d.getRotation() * 90;
        } catch (Exception ignored) {}
        boolean landscapeMode = (mode == 2);
        int outW = landscapeMode ? Math.min(w, h) : w;
        int outH = landscapeMode ? Math.max(w, h) : h;
        int outRot = landscapeMode ? 0 : rotationDeg;
        JSONObject o = new JSONObject();
        try {
            o.put("displayRotation", outRot);
            o.put("width", outW);
            o.put("height", outH);
            o.put("enableAccessibility", false);
            o.put("enableAOAHid", false);
            o.put("mode", mode);
        } catch (Exception ignored) {}
        return o.toString();
    }

    private void startHeartbeat(final OutputStream out) {
        Thread t = new Thread(new Runnable() {
            @Override public void run() {
                int ident = 7;
                while (!closed.get()) {
                    try {
                        Thread.sleep(2000);
                    } catch (InterruptedException e) {
                        break;
                    }
                    if (closed.get()) break;
                    try {
                        sendControl(out, 0x70000000, ident++, new byte[0]);
                    } catch (IOException e) {
                        break;
                    }
                }
            }
        }, "mirror-heartbeat");
        t.start();
    }

    private void sendControl(OutputStream out, int command, int ident, byte[] payload) throws IOException {
        byte[] frame = ZeehoProtocol.control(command, ident, payload);
        synchronized (out) {
            out.write(frame);
            out.flush();
        }
    }

    // ---------------- 媒体控制通道 0x10/0x70/0x30/0x60 ----------------
    private void auxLoop(Socket s) {
        try {
            InputStream in = s.getInputStream();
            OutputStream out = s.getOutputStream();
            while (!closed.get()) {
                ZeehoProtocol.Auxiliary req = ZeehoProtocol.readAuxiliary(in);
                switch (req.command) {
                    case 0x10: {
                        if (req.payload.length < 32) {
                            log("媒体配置载荷不足 32 字节：" + req.payload.length);
                            return;
                        }
                        int width = ZeehoProtocol.u16(req.payload, 0);
                        int height = ZeehoProtocol.u16(req.payload, 2);
                        if (width != 1024 && width != 600) {
                            log("仪表媒体尺寸异常：" + width + "x" + height);
                        }
                        log("仪表媒体配置请求 " + width + "x" + height + "，等待 HUID 签名…");
                        byte[] sig = waitSignedHuid(5000);
                        if (sig == null) {
                            log("等待控制通道 HUID 签名超时，无法回应媒体配置");
                            return;
                        }
                        byte[] tail = Arrays.copyOfRange(req.payload, 32, req.payload.length);
                        if (!signatureMatches(tail, sig)) {
                            log("媒体身份回显不匹配：回复长度 " + tail.length + " 字节，本机签名 " + sig.length + " 字节");
                            return;
                        }
                        byte[] resp = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN)
                                .putInt(2).putShort((short) WIDTH).putShort((short) HEIGHT).array();
                        sendAux(out, 0x11, req.token, resp);
                        mediaConfigured = true;
                        log("媒体身份回显通过，仪表报告 " + width + "x" + height + "，回应 1024x600");
                        break;
                    }
                    case 0x70: {
                        if (!mediaConfigured) {
                            log("仪表在媒体配置完成前请求启动");
                            return;
                        }
                        sendAux(out, 0x71, req.token, new byte[0]);
                        mediaStarted = true;
                        synchronized (lock) { lock.notifyAll(); }
                        log("媒体启动应答 0x71，等待视频拉帧 0x72");
                        break;
                    }
                    case 0x40:
                        sendAux(out, 0x41, req.token, new byte[0]);
                        break;
                    case 0x30: {
                        byte[] resp = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN)
                                .putInt(5002).putInt(1).array();
                        sendAux(out, 0x31, req.token, resp);
                        break;
                    }
                    case 0x60: {
                        JSONObject o = new JSONObject();
                        o.put("supportFunction", 0);
                        sendAux(out, 0x61, req.token, o.toString().getBytes(StandardCharsets.UTF_8));
                        break;
                    }
                    case 0x20:
                        // 屏幕事件，无需回应
                        break;
                    default:
                        log(String.format("媒体控制未知命令 0x%04x", req.command));
                        sendAux(out, 0x7f02, req.token, new byte[0]);
                        break;
                }
            }
        } catch (IOException e) {
            if (!closed.get()) log("媒体通道结束：" + e.getMessage());
        } catch (Exception e) {
            if (!closed.get()) log("媒体通道异常：" + e);
        }
    }

    private byte[] waitSignedHuid(long timeoutMs) {
        long deadline = System.currentTimeMillis() + timeoutMs;
        synchronized (lock) {
            while (signedHuid == null && !closed.get()) {
                long rem = deadline - System.currentTimeMillis();
                if (rem <= 0) break;
                try { lock.wait(Math.min(rem, 200)); } catch (InterruptedException e) { break; }
            }
            return signedHuid;
        }
    }

    private static boolean signatureMatches(byte[] tail, byte[] sig) {
        if (tail == null || sig == null) return false;
        if (Arrays.equals(tail, sig)) return true;
        try {
            byte[] decoded = Base64.decode(new String(tail, StandardCharsets.UTF_8), Base64.DEFAULT);
            return Arrays.equals(decoded, sig);
        } catch (Exception e) {
            return false;
        }
    }

    private void sendAux(OutputStream out, int command, int token, byte[] payload) throws IOException {
        byte[] frame = ZeehoProtocol.auxiliary(command, token, payload);
        synchronized (out) {
            out.write(frame);
            out.flush();
        }
    }

    // ---------------- 视频通道 0x72 拉帧 ----------------
    private void videoLoop(Socket s) {
        try {
            InputStream in = s.getInputStream();
            OutputStream out = s.getOutputStream();
            // 等媒体启动完成（正常 0x70 先于 0x72）
            long waitDeadline = System.currentTimeMillis() + 5000;
            synchronized (lock) {
                while (!mediaStarted && !closed.get()) {
                    long rem = waitDeadline - System.currentTimeMillis();
                    if (rem <= 0) break;
                    try { lock.wait(Math.min(rem, 100)); } catch (InterruptedException e) { break; }
                }
            }
            boolean first = true;
            long lastSeq = 0;
            byte[] lastSentFrame = null;
            boolean loggedPull = false;
            // 实车有的固件要先收到第一帧才会继续发 0x72 拉帧；媒体启动后不等拉帧，先主动送首帧。
            // CarLife 首帧还没到时先送一张占位帧顶住，避免实车约 3 秒收不到帧就关闭会话。
            if (!closed.get() && mediaStarted) {
                Frame f0 = takeNextFrame(0, carLifeMode ? 1800 : 2500);
                if (f0 != null && f0.data != null && f0.data.length > 4) {
                    lastSeq = f0.seq;
                    lastSentFrame = f0.data;
                    out.write(ZeehoProtocol.h264Packet(f0.data, true));
                    out.flush();
                    first = false;
                    sentFrames++;
                    log("首帧已主动发送：" + f0.data.length + " 字节（I 帧=" + f0.key + "）");
                } else if (carLifeMode) {
                    byte[] ph = carLifePlaceholder();
                    if (ph != null) {
                        lastSentFrame = ph;
                        out.write(ZeehoProtocol.h264Packet(ph, true));
                        out.flush();
                        first = false;
                        sentFrames++;
                        log("CarLife 首帧尚未就绪，已先主动发送占位帧，等待画面到达");
                    }
                }
            }
            while (!closed.get()) {
                ZeehoProtocol.Auxiliary req = ZeehoProtocol.readAuxiliary(in);
                if (req.command != 0x72 || req.payload.length != 0) {
                    log(String.format("视频通道收到 0x%04x（%d 字节），忽略", req.command, req.payload.length));
                    continue;
                }
                if (!loggedPull) {
                    loggedPull = true;
                    log("收到仪表拉帧请求 0x72");
                }
                // 严格按编码顺序取帧；未同步/有断层时只从带 SPS/PPS 的 I 帧重新开始
                Frame f = takeNextFrame(lastSeq, 150);
                if (first && f == null) {
                    log("等待编码器首帧（I 帧）…");
                    long deadline = System.currentTimeMillis() + 10_000;
                    while (!closed.get() && f == null && System.currentTimeMillis() < deadline) {
                        f = takeNextFrame(lastSeq, 200);
                        if (f == null) requestSyncFrameThrottled();
                    }
                } else if (f == null) {
                    // 静止画面/编码器暂时没出新帧：重发上一帧维持会话存活（不推进 lastSeq）
                    if (lastSentFrame != null) {
                        byte[] packet = ZeehoProtocol.h264Packet(lastSentFrame, false);
                        out.write(packet);
                        out.flush();
                    }
                    continue;
                }
                if (f == null || f.data == null || f.data.length <= 4) {
                    log("编码器还没有可用帧，跳过本次拉帧");
                    continue;
                }
                lastSeq = f.seq;
                lastSentFrame = f.data;
                byte[] packet = ZeehoProtocol.h264Packet(f.data, first);
                out.write(packet);
                out.flush();
                if (first) {
                    log("首帧已发送：" + f.data.length + " 字节（I 帧=" + f.key + "）");
                    first = false;
                }
                sentFrames++;
                if (sentFrames % 150 == 0) log("已发送 " + sentFrames + " 帧");
            }
        } catch (IOException e) {
            if (!closed.get()) log("视频通道结束：" + e.getMessage());
        } catch (Exception e) {
            if (!closed.get()) log("视频通道异常：" + e);
        }
    }

    private static final class Frame {
        final byte[] data;
        final long seq;
        final boolean key;
        Frame(byte[] data, long seq, boolean key) {
            this.data = data;
            this.seq = seq;
            this.key = key;
        }
    }

    /**
     * 取下一帧：
     * - 正常情况返回严格等于 afterSeq+1 的帧，绝不跳帧；
     * - 尚未发过任何帧、或队列出现断层（队列头部不是 afterSeq+1）时，
     *   只能在队列中找到关键帧并从其开始，丢弃它之前的 P 帧，避免参考链断裂。
     */
    private Frame takeNextFrame(long afterSeq, long timeoutMs) {
        long deadline = System.nanoTime() + timeoutMs * 1_000_000L;
        synchronized (frameLock) {
            while (!closed.get()) {
                while (!frameQueue.isEmpty() && frameQueue.peekFirst().seq <= afterSeq) {
                    frameQueue.removeFirst();
                }
                boolean needKey = (afterSeq == 0)
                        || (!frameQueue.isEmpty() && frameQueue.peekFirst().seq != afterSeq + 1);
                if (needKey) {
                    Frame keyFrame = null;
                    for (Frame f : frameQueue) {
                        if (f.seq > afterSeq && f.key) {
                            keyFrame = f;
                            break;
                        }
                    }
                    if (keyFrame != null) {
                        while (!frameQueue.isEmpty() && frameQueue.peekFirst().seq < keyFrame.seq) {
                            frameQueue.removeFirst();
                        }
                        return frameQueue.removeFirst();
                    }
                    // 队列里没有关键帧：这些 P 帧缺参考帧，全部丢掉等下一个 I 帧
                    frameQueue.clear();
                } else if (!frameQueue.isEmpty()) {
                    Frame f = frameQueue.peekFirst();
                    if (f.seq == afterSeq + 1) {
                        return frameQueue.removeFirst();
                    }
                }
                long remMs = (deadline - System.nanoTime()) / 1_000_000L;
                if (remMs <= 0) return null;
                try {
                    frameLock.wait(Math.min(remMs, 100));
                } catch (InterruptedException e) {
                    break;
                }
            }
        }
        return null;
    }
}