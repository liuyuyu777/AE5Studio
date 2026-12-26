package local.zynpg.android;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.graphics.Bitmap;
import android.media.projection.MediaProjection;
import android.media.projection.MediaProjectionManager;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;

/** 前台屏幕采集服务：持有 MediaProjection，驱动 MirrorEngine。 */
public final class MirrorService extends Service {
    static final String ACTION_START = "local.zynpg.android.action.START";
    static final String ACTION_STOP = "local.zynpg.android.action.STOP";
    static final String EXTRA_IP = "ip";
    static final String EXTRA_MODE = "mode";
    static final String EXTRA_RESULT_CODE = "resultCode";
    static final String EXTRA_DATA = "data";

    interface UiSink {
        void onMirrorLog(String line);
        void onMirrorState(boolean running);
        void onCarLifeCanvas(int width, int height);
        void onCarLifePreviewFrame(Bitmap frame);
    }

    private static final String CHANNEL_ID = "ae5_mirror";
    private static final int NOTIF_ID = 10930;
    static volatile UiSink sink;
    private static final java.util.ArrayDeque<String> RECENT_LOGS = new java.util.ArrayDeque<>();

    static synchronized java.util.List<String> recentLogs() {
        return new java.util.ArrayList<>(RECENT_LOGS);
    }

    private final Handler mainHandler = new Handler(Looper.getMainLooper());
    private MirrorEngine engine;
    private static volatile MirrorEngine activeEngine;
    private volatile boolean previewPostPending;
    private MediaProjection projection;
    private MediaProjection.Callback projectionCallback;
    private boolean stopping = false;

    private final MirrorEngine.Listener engineListener = new MirrorEngine.Listener() {
        @Override public void log(String line) { postLog(line); }
        @Override public void onStoppedByPeer() {
            mainHandler.post(new Runnable() { @Override public void run() { stopMirrorInternal(true); } });
        }
        @Override public void onCarLifeCanvas(final int width, final int height) {
            mainHandler.post(new Runnable() {
                @Override public void run() {
                    UiSink s = sink;
                    if (s != null) s.onCarLifeCanvas(width, height);
                }
            });
        }
        @Override public void onCarLifePreviewFrame(Bitmap frame) {
            if (frame == null || sink == null || previewPostPending) return;
            previewPostPending = true;
            final Bitmap copy;
            try {
                copy = frame.copy(Bitmap.Config.ARGB_8888, false);
            } catch (Throwable t) {
                previewPostPending = false;
                return;
            }
            if (copy == null) {
                previewPostPending = false;
                return;
            }
            mainHandler.post(new Runnable() {
                @Override public void run() {
                    try {
                        UiSink s = sink;
                        if (s != null) {
                            s.onCarLifePreviewFrame(copy);
                        } else {
                            try { copy.recycle(); } catch (Throwable ignored) {}
                        }
                    } finally {
                        previewPostPending = false;
                    }
                }
            });
        }
    };

    static MirrorEngine activeEngine() {
        return activeEngine;
    }

    private void postLog(final String line) {
        synchronized (MirrorService.class) {
            RECENT_LOGS.addLast(line);
            while (RECENT_LOGS.size() > 80) RECENT_LOGS.removeFirst();
        }
        mainHandler.post(new Runnable() {
            @Override public void run() {
                UiSink s = sink;
                if (s != null) s.onMirrorLog(line);
            }
        });
    }

    private void postState(final boolean running) {
        mainHandler.post(new Runnable() {
            @Override public void run() {
                UiSink s = sink;
                if (s != null) s.onMirrorState(running);
            }
        });
    }

    @Override public IBinder onBind(Intent intent) { return null; }

    @Override public void onCreate() {
        super.onCreate();
        createChannel();
    }

    private void createChannel() {
        if (Build.VERSION.SDK_INT >= 26) {
            NotificationManager nm = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
            NotificationChannel ch = new NotificationChannel(CHANNEL_ID, "极核投屏", NotificationManager.IMPORTANCE_LOW);
            ch.setDescription("极核投屏发送端运行状态");
            nm.createNotificationChannel(ch);
        }
    }

    private Notification buildNotification(String text) {
        Intent open = new Intent(this, MainActivity.class);
        open.setFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP | Intent.FLAG_ACTIVITY_CLEAR_TOP);
        int flags = PendingIntent.FLAG_UPDATE_CURRENT;
        if (Build.VERSION.SDK_INT >= 23) flags |= PendingIntent.FLAG_IMMUTABLE;
        PendingIntent pi = PendingIntent.getActivity(this, 0, open, flags);
        Notification.Builder b;
        if (Build.VERSION.SDK_INT >= 26) b = new Notification.Builder(this, CHANNEL_ID);
        else b = new Notification.Builder(this);
        b.setSmallIcon(android.R.drawable.ic_menu_camera)
                .setContentTitle("极核投屏")
                .setContentText(text)
                .setContentIntent(pi)
                .setOngoing(true);
        return b.build();
    }

    private void ensureForeground(String text, boolean dataSync) {
        Notification n = buildNotification(text);
        if (Build.VERSION.SDK_INT >= 29) {
            int type = dataSync
                    ? ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC
                    : ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION;
            startForeground(NOTIF_ID, n, type);
        } else {
            startForeground(NOTIF_ID, n);
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent == null) return START_NOT_STICKY;
        String action = intent.getAction();
        if (ACTION_STOP.equals(action)) {
            stopMirrorInternal(false);
            return START_NOT_STICKY;
        }
        if (!ACTION_START.equals(action)) return START_NOT_STICKY;

        String mode = intent.getStringExtra(EXTRA_MODE);
        final boolean carlife = "carlife".equals(mode);
        // 屏幕投屏：Android 14 要求先以 mediaProjection 类型进入前台，才能 getMediaProjection()；
        // CarLife 模式不采集屏幕，用 dataSync 类型前台服务保持本机回环连接。
        ensureForeground(carlife ? "正在启动 CarLife 投屏…" : "正在启动投屏…", carlife);

        final String ip = intent.getStringExtra(EXTRA_IP);
        int resultCode = intent.getIntExtra(EXTRA_RESULT_CODE, 0);
        Intent data = getIntentExtra(intent, EXTRA_DATA);
        if (ip == null || ip.trim().isEmpty() || (!carlife && data == null)) {
            postLog(carlife ? "缺少目标 IP" : "缺少目标 IP 或屏幕捕获授权数据");
            stopMirrorInternal(true);
            return START_NOT_STICKY;
        }

        stopEngineOnly();
        try {
            if (!carlife) {
                MediaProjectionManager mpm = (MediaProjectionManager) getSystemService(Context.MEDIA_PROJECTION_SERVICE);
                projection = mpm.getMediaProjection(resultCode, data);
                if (projection == null) {
                    postLog("获取 MediaProjection 失败（授权可能已失效，请重新点开始投屏）");
                    stopMirrorInternal(true);
                    return START_NOT_STICKY;
                }
                projectionCallback = new MediaProjection.Callback() {
                    @Override public void onStop() {
                        postLog("系统停止了屏幕采集");
                        mainHandler.post(new Runnable() {
                            @Override public void run() { stopMirrorInternal(true); }
                        });
                    }
                };
                projection.registerCallback(projectionCallback, mainHandler);
            }

            ZeehoIdentity identity;
            try {
                identity = ZeehoIdentity.load(this);
            } catch (Exception e) {
                postLog("生成本机投屏身份失败：" + e);
                stopMirrorInternal(true);
                return START_NOT_STICKY;
            }
            final MirrorEngine eng = new MirrorEngine(this, carlife ? null : projection, ip.trim(), identity, engineListener, carlife);
            engine = eng;
            activeEngine = eng;
            postState(true);
            postLog(carlife
                    ? "CarLife 模式：目标 " + ip.trim() + ":10930；等待本机车联宿主（CarWith / Car+）启动 CarLife"
                    : "目标 " + ip.trim() + ":10930；本机作为发送端监听 10922/10711/10710");
            new Thread(new Runnable() {
                @Override public void run() {
                    boolean ok = eng.start();
                    if (!ok) {
                        postLog(carlife ? "CarLife 投屏启动失败（检查目标/车联宿主/是否已在其他会话中）"
                                : "投屏启动失败（检查目标/防火墙/是否已在其他会话中）");
                        mainHandler.post(new Runnable() {
                            @Override public void run() { stopMirrorInternal(true); }
                        });
                    }
                }
            }, "mirror-start").start();
        } catch (Exception e) {
            postLog("启动投屏异常：" + e);
            stopMirrorInternal(true);
        }
        return START_NOT_STICKY;
    }

    @SuppressWarnings("deprecation")
    private static Intent getIntentExtra(Intent intent, String key) {
        if (Build.VERSION.SDK_INT >= 33) return intent.getParcelableExtra(key, Intent.class);
        return intent.getParcelableExtra(key);
    }

    private void stopEngineOnly() {
        MirrorEngine e = engine;
        engine = null;
        if (activeEngine == e) activeEngine = null;
        if (e != null) {
            try { e.stop(); } catch (Exception ignored) {}
        }
    }

    private void stopMirrorInternal(boolean stopSelfAfter) {
        if (stopping) return;
        stopping = true;
        stopEngineOnly();
        MediaProjection p = projection;
        projection = null;
        if (p != null) {
            try {
                if (projectionCallback != null) p.unregisterCallback(projectionCallback);
            } catch (Exception ignored) {}
            try { p.stop(); } catch (Exception ignored) {}
        }
        projectionCallback = null;
        postState(false);
        try { stopForeground(true); } catch (Exception ignored) {}
        if (stopSelfAfter) {
            stopSelf();
        } else {
            stopSelf();
        }
    }

    @Override public void onDestroy() {
        stopMirrorInternal(false);
        super.onDestroy();
    }
}