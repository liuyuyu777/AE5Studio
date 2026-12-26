package local.zynpg.android;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.graphics.Bitmap;
import android.graphics.Rect;
import android.media.projection.MediaProjectionManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.InputType;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.TextView;

import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.NetworkInterface;
import java.util.ArrayList;
import java.util.Enumeration;
import java.util.List;

public final class MainActivity extends Activity implements MirrorService.UiSink {
    private static final int REQ_CAPTURE = 2001;
    private static final int REQ_NOTIF = 2002;
    private static final String PREF = "ae5_mirror_ui";
    private static final String K_IP = "target_ip";
    private static final String K_MODE = "mode";
    private static final int MODE_MIRROR = 1001;
    private static final int MODE_CARLIFE = 1002;
    private static final int FILL_FIT = 2101;
    private static final int FILL_FULL = 2102;
    private static final String K_CL_SCALE = "cl_scale";
    private static final String K_CL_OFFX = "cl_offx";
    private static final String K_CL_OFFY = "cl_offy";
    private static final String K_CL_FILL = "cl_fill";

    private EditText ipEdit;
    private RadioGroup modeGroup;
    private TextView statusView;
    private TextView logView;
    private SeekBar scaleBar;
    private SeekBar offxBar;
    private SeekBar offyBar;
    private TextView scaleVal;
    private TextView offxVal;
    private TextView offyVal;
    private RadioGroup fillGroup;
    private LinearLayout previewBlock;
    private CarLifePreviewView previewView;
    private boolean previewTouching = false;
    private final Handler uiHandler = new Handler(Looper.getMainLooper());
    private final List<String> logLines = new ArrayList<>();
    private boolean pendingLaunch = false;
    private String pendingMode = "mirror";

    @Override protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        buildUi();
    }

    private void buildUi() {
        ScrollView scroll = new ScrollView(this);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        int pad = (int) (20 * getResources().getDisplayMetrics().density);
        root.setPadding(pad, pad, pad, pad);
        root.setBackgroundColor(0xFF0E1116);
        scroll.addView(root);
        scroll.setBackgroundColor(0xFF0E1116);

        TextView title = new TextView(this);
        title.setText("极核投屏发送端 · Android");
        title.setTextSize(22);
        title.setTextColor(0xFFF2F5F7);
        title.setGravity(Gravity.START);
        root.addView(title);

        TextView desc = new TextView(this);
        desc.setText("把本机屏幕按极核 ZYNPG-JH 协议（1024×600 H.264）投给模拟器或实车仪表。\n\n目标 IP：\n· AE5Studio 模拟器：填电脑局域网 IP（例如 192.168.1.4），电脑和手机连同一个 Wi-Fi，电脑端 AE5Studio 保持运行；\n· 实车：填仪表投屏地址（常见 192.168.0.1），手机先连上仪表 Wi-Fi / 热点。\n\n投屏方式：\n· 屏幕投屏（亿连）：原厂固件 / 带「手机互联→投屏」的固件可用，采集整块手机屏幕，需要授权屏幕捕获；\n· CarLife 车机互联：适用带 CarLife 的第三方固件；本应用在本机充当 CarLife 车机端，会打开手机自带的 CarWith / Car+ / Jovi / CarLife+，你进入其中的「百度 CarLife 无线连接」后自动把 CarLife 画面经固件层输出（不需要屏幕捕获授权）。\n\nCarLife 画面调节：\n· 缩放 60%–200%、水平偏移 ±400px、垂直偏移 ±244px；\n· 适应=等比缩放留黑边，铺满=等比放大裁掉超出部分填满 1024×488；\n· 调好后点「应用并重启 CarLife」，重新连接后生效；图形会经模拟器固件视频层输出。\n\nCarLife 本机预览：\n· 与模拟器同一路 CarLife 画面，显示在「CarLife 本机预览」窗口里；\n· 可直接在窗口里点按、滑动、返回等，触摸会通过 CarLife TOUCH 通道回传给手机车联端，不需要切到 CarWith / Car+ 界面操作。\n\n清晰度说明：按手机原生分辨率采集，经 3×3 多采样缩放居中画到固件视频层有效区 1024×488（y=56..543，不拉伸、上下留黑），H.264 High 30fps 16Mbps（不支持时自动回退 Baseline 8Mbps）。CarLife 模式请求 1024×488 画布，实际画布不同时由模拟器端按上面的画面调节参数适配。\n\n本机 IP：" + localIpv4Text());
        desc.setTextSize(13);
        desc.setTextColor(0xFFB7C0CB);
        desc.setPadding(0, pad / 2, 0, pad / 2);
        root.addView(desc);

        TextView ipLabel = new TextView(this);
        ipLabel.setText("目标仪表 / 模拟器 IP");
        ipLabel.setTextColor(0xFFDDE4EB);
        root.addView(ipLabel);

        ipEdit = new EditText(this);
        ipEdit.setSingleLine(true);
        ipEdit.setInputType(InputType.TYPE_CLASS_TEXT | InputType.TYPE_TEXT_VARIATION_URI);
        ipEdit.setHint("192.168.1.4 或 192.168.0.1");
        ipEdit.setTextColor(0xFFF2F5F7);
        ipEdit.setHintTextColor(0xFF66707C);
        SharedPreferences sp = getSharedPreferences(PREF, Context.MODE_PRIVATE);
        ipEdit.setText(sp.getString(K_IP, "192.168.0.1"));
        root.addView(ipEdit);

        TextView modeLabel = new TextView(this);
        modeLabel.setText("投屏方式");
        modeLabel.setTextColor(0xFFDDE4EB);
        modeLabel.setPadding(0, pad / 3, 0, 0);
        root.addView(modeLabel);

        modeGroup = new RadioGroup(this);
        modeGroup.setOrientation(RadioGroup.HORIZONTAL);
        RadioButton rbMirror = new RadioButton(this);
        rbMirror.setId(MODE_MIRROR);
        rbMirror.setText("屏幕投屏（亿连）");
        rbMirror.setTextColor(0xFFF2F5F7);
        RadioButton rbCarLife = new RadioButton(this);
        rbCarLife.setId(MODE_CARLIFE);
        rbCarLife.setText("CarLife 车机互联");
        rbCarLife.setTextColor(0xFFF2F5F7);
        modeGroup.addView(rbMirror);
        modeGroup.addView(rbCarLife);
        modeGroup.check("carlife".equals(sp.getString(K_MODE, "mirror")) ? MODE_CARLIFE : MODE_MIRROR);
        modeGroup.setOnCheckedChangeListener(new RadioGroup.OnCheckedChangeListener() {
            @Override public void onCheckedChanged(RadioGroup group, int checkedId) {
                String m = checkedId == MODE_CARLIFE ? "carlife" : "mirror";
                getSharedPreferences(PREF, Context.MODE_PRIVATE).edit().putString(K_MODE, m).apply();
                updatePreviewVisibility();
            }
        });
        root.addView(modeGroup);

        // CarLife 本机预览小窗：直接点按/滑动操作，触控走 CarLife TOUCH 通道回传
        previewBlock = new LinearLayout(this);
        previewBlock.setOrientation(LinearLayout.VERTICAL);
        previewBlock.setPadding(0, pad / 3, 0, 0);
        TextView pvTitle = new TextView(this);
        pvTitle.setText("CarLife 本机预览（可直接点按 / 滑动操作）");
        pvTitle.setTextColor(0xFFDDE4EB);
        pvTitle.setTextSize(14);
        previewBlock.addView(pvTitle);
        TextView pvHint = new TextView(this);
        pvHint.setText("与模拟器同一路 CarLife 画面；触摸会回传给手机 CarLife 车机端");
        pvHint.setTextColor(0xFF8A94A0);
        pvHint.setTextSize(12);
        pvHint.setPadding(0, pad / 8, 0, pad / 4);
        previewBlock.addView(pvHint);
        previewView = new CarLifePreviewView(this);
        previewView.setOnTouchListener(new View.OnTouchListener() {
            @Override public boolean onTouch(View v, MotionEvent event) {
                return onPreviewTouch(v, event);
            }
        });
        previewBlock.addView(previewView, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        root.addView(previewBlock);
        updatePreviewVisibility();

        TextView adjTitle = new TextView(this);
        adjTitle.setText("CarLife 画面调节（点“应用并重启 CarLife”生效）");
        adjTitle.setTextColor(0xFFDDE4EB);
        adjTitle.setTextSize(14);
        adjTitle.setPadding(0, pad / 2, 0, 0);
        root.addView(adjTitle);

        int savedScale = Math.max(60, Math.min(200, sp.getInt(K_CL_SCALE, 100)));
        int savedOffX = Math.max(-400, Math.min(400, sp.getInt(K_CL_OFFX, 0)));
        int savedOffY = Math.max(-244, Math.min(244, sp.getInt(K_CL_OFFY, 0)));
        boolean savedFill = sp.getBoolean(K_CL_FILL, false);
        scaleBar = addSeekRow(root, "缩放", 60, 200, savedScale, 0);
        offxBar = addSeekRow(root, "水平偏移（正数向右）", -400, 400, savedOffX, 1);
        offyBar = addSeekRow(root, "垂直偏移（正数向下）", -244, 244, savedOffY, 2);

        fillGroup = new RadioGroup(this);
        fillGroup.setOrientation(RadioGroup.HORIZONTAL);
        RadioButton rbFit = new RadioButton(this);
        rbFit.setId(FILL_FIT);
        rbFit.setText("适应（等比留黑边）");
        rbFit.setTextColor(0xFFF2F5F7);
        RadioButton rbFull = new RadioButton(this);
        rbFull.setId(FILL_FULL);
        rbFull.setText("铺满（等比裁边）");
        rbFull.setTextColor(0xFFF2F5F7);
        fillGroup.addView(rbFit);
        fillGroup.addView(rbFull);
        fillGroup.check(savedFill ? FILL_FULL : FILL_FIT);
        fillGroup.setOnCheckedChangeListener(new RadioGroup.OnCheckedChangeListener() {
            @Override public void onCheckedChanged(RadioGroup group, int checkedId) {
                saveAdjustPrefs();
            }
        });
        root.addView(fillGroup);

        LinearLayout adjButtons = new LinearLayout(this);
        adjButtons.setOrientation(LinearLayout.HORIZONTAL);
        adjButtons.setPadding(0, pad / 4, 0, 0);
        Button resetBtn = new Button(this);
        resetBtn.setText("复位");
        resetBtn.setOnClickListener(new View.OnClickListener() {
            @Override public void onClick(View v) { resetAdjust(); }
        });
        LinearLayout.LayoutParams lpReset = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        lpReset.setMargins(0, 0, pad / 2, 0);
        adjButtons.addView(resetBtn, lpReset);
        Button applyBtn = new Button(this);
        applyBtn.setText("应用并重启 CarLife");
        applyBtn.setOnClickListener(new View.OnClickListener() {
            @Override public void onClick(View v) { applyCarLifeAdjust(); }
        });
        adjButtons.addView(applyBtn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        root.addView(adjButtons);

        LinearLayout buttons = new LinearLayout(this);
        buttons.setOrientation(LinearLayout.HORIZONTAL);
        buttons.setPadding(0, pad / 2, 0, pad / 2);

        Button startBtn = new Button(this);
        startBtn.setText("开始投屏");
        startBtn.setOnClickListener(new View.OnClickListener() {
            @Override public void onClick(View v) { onStartClicked(); }
        });
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        lp.setMargins(0, 0, pad / 2, 0);
        buttons.addView(startBtn, lp);

        Button stopBtn = new Button(this);
        stopBtn.setText("停止投屏");
        stopBtn.setOnClickListener(new View.OnClickListener() {
            @Override public void onClick(View v) {
                appendLog("正在停止投屏…");
                stopService(new Intent(MainActivity.this, MirrorService.class));
            }
        });
        buttons.addView(stopBtn, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        root.addView(buttons);

        statusView = new TextView(this);
        statusView.setText("状态：未启动");
        statusView.setTextSize(15);
        statusView.setTextColor(0xFFFFD166);
        statusView.setPadding(0, pad / 4, 0, pad / 4);
        root.addView(statusView);

        TextView logTitle = new TextView(this);
        logTitle.setText("运行日志");
        logTitle.setTextColor(0xFFDDE4EB);
        logTitle.setTextSize(14);
        root.addView(logTitle);

        logView = new TextView(this);
        logView.setTextSize(12);
        logView.setTextColor(0xFF9FD3FF);
        logView.setTypeface(android.graphics.Typeface.MONOSPACE);
        logView.setText("（等待启动）");
        logView.setPadding(0, 4, 0, 0);
        root.addView(logView);

        setContentView(scroll);
    }

    private boolean isCarLifeSelected() {
        return modeGroup != null && modeGroup.getCheckedRadioButtonId() == MODE_CARLIFE;
    }

    private void updatePreviewVisibility() {
        if (previewBlock != null) {
            previewBlock.setVisibility(isCarLifeSelected() ? View.VISIBLE : View.GONE);
        }
    }

    /** 预览窗触摸 → 按实际绘制区域反算 CarLife 画布坐标 → TOUCH 通道回传。 */
    private boolean onPreviewTouch(View v, MotionEvent event) {
        MirrorEngine eng = MirrorService.activeEngine();
        if (eng == null || previewView == null) return false;
        int action = event.getActionMasked();
        Rect r = previewView.drawnRect();
        float x = event.getX();
        float y = event.getY();
        if (action == MotionEvent.ACTION_DOWN) {
            if (r.width() <= 0 || r.height() <= 0
                    || x < r.left || x > r.right || y < r.top || y > r.bottom) {
                return false;
            }
            previewTouching = true;
            if (v.getParent() != null) v.getParent().requestDisallowInterceptTouchEvent(true);
        } else if (!previewTouching) {
            return false;
        }
        if (action == MotionEvent.ACTION_CANCEL) action = MotionEvent.ACTION_UP;
        int cw = previewView.getAspectW();
        int chh = previewView.getAspectH();
        int cx = Math.round((x - r.left) * cw / Math.max(1, r.width()));
        int cy = Math.round((y - r.top) * chh / Math.max(1, r.height()));
        boolean ok = eng.touch(action, cx, cy);
        if (action == MotionEvent.ACTION_UP) {
            previewTouching = false;
            if (v.getParent() != null) v.getParent().requestDisallowInterceptTouchEvent(false);
        }
        if (!ok && action == MotionEvent.ACTION_DOWN) {
            previewTouching = false;
            if (v.getParent() != null) v.getParent().requestDisallowInterceptTouchEvent(false);
            return false;
        }
        return true;
    }

    // ---- CarLife 画面调节 ----
    private String fmtAdjust(int kind, int v) {
        if (kind == 0) return v + "%";
        return (v > 0 ? "+" : "") + v + " px";
    }

    private SeekBar addSeekRow(LinearLayout parent, String title, final int minVal, final int maxVal,
                               int value, final int kind) {
        int pad = (int) (10 * getResources().getDisplayMetrics().density);
        LinearLayout block = new LinearLayout(this);
        block.setOrientation(LinearLayout.VERTICAL);
        block.setPadding(0, pad / 2, 0, 0);

        LinearLayout labelRow = new LinearLayout(this);
        labelRow.setOrientation(LinearLayout.HORIZONTAL);
        TextView name = new TextView(this);
        name.setText(title);
        name.setTextSize(13);
        name.setTextColor(0xFFB7C0CB);
        labelRow.addView(name, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        final TextView valueView = new TextView(this);
        valueView.setText(fmtAdjust(kind, value));
        valueView.setTextSize(13);
        valueView.setTextColor(0xFFFFD166);
        valueView.setGravity(Gravity.END);
        labelRow.addView(valueView, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        block.addView(labelRow);

        if (kind == 0) scaleVal = valueView;
        else if (kind == 1) offxVal = valueView;
        else offyVal = valueView;

        final SeekBar bar = new SeekBar(this);
        bar.setMax(maxVal - minVal);
        bar.setProgress(Math.max(0, Math.min(maxVal - minVal, value - minVal)));
        bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            @Override public void onProgressChanged(SeekBar seekBar, int progress, boolean fromUser) {
                valueView.setText(fmtAdjust(kind, minVal + progress));
                saveAdjustPrefs();
            }
            @Override public void onStartTrackingTouch(SeekBar seekBar) {}
            @Override public void onStopTrackingTouch(SeekBar seekBar) { saveAdjustPrefs(); }
        });
        block.addView(bar);
        parent.addView(block);
        return bar;
    }

    private void saveAdjustPrefs() {
        if (scaleBar == null || offxBar == null || offyBar == null) return;
        int scale = 60 + scaleBar.getProgress();
        int offx = -400 + offxBar.getProgress();
        int offy = -244 + offyBar.getProgress();
        boolean fill = fillGroup != null && fillGroup.getCheckedRadioButtonId() == FILL_FULL;
        getSharedPreferences(PREF, Context.MODE_PRIVATE).edit()
                .putInt(K_CL_SCALE, scale)
                .putInt(K_CL_OFFX, offx)
                .putInt(K_CL_OFFY, offy)
                .putBoolean(K_CL_FILL, fill)
                .apply();
    }

    private void resetAdjust() {
        scaleBar.setProgress(100 - 60);
        offxBar.setProgress(0 + 400);
        offyBar.setProgress(0 + 244);
        if (fillGroup != null) fillGroup.check(FILL_FIT);
        saveAdjustPrefs();
        appendLog("已复位 CarLife 画面调节（缩放 100%，偏移 0, 0，适应）");
    }

    private void applyCarLifeAdjust() {
        saveAdjustPrefs();
        String mode = modeGroup != null && modeGroup.getCheckedRadioButtonId() == MODE_CARLIFE ? "carlife" : "mirror";
        if (!"carlife".equals(mode)) {
            appendLog("画面调节仅对 CarLife 模式生效，请先选择“CarLife 车机互联”");
            return;
        }
        String ip = ipEdit.getText() == null ? "" : ipEdit.getText().toString().trim();
        if (ip.isEmpty()) {
            appendLog("请先填写目标 IP");
            return;
        }
        appendLog("正在应用 CarLife 画面调节并重启投屏…");
        stopService(new Intent(MainActivity.this, MirrorService.class));
        uiHandler.postDelayed(new Runnable() {
            @Override public void run() { startCarLife(); }
        }, 900);
    }

    private void onStartClicked() {
        String ip = ipEdit.getText() == null ? "" : ipEdit.getText().toString().trim();
        if (ip.isEmpty()) {
            appendLog("请先填写目标 IP");
            return;
        }
        getSharedPreferences(PREF, Context.MODE_PRIVATE).edit().putString(K_IP, ip).apply();
        saveAdjustPrefs();
        String mode = modeGroup != null && modeGroup.getCheckedRadioButtonId() == MODE_CARLIFE ? "carlife" : "mirror";
        getSharedPreferences(PREF, Context.MODE_PRIVATE).edit().putString(K_MODE, mode).apply();
        pendingMode = mode;
        if (Build.VERSION.SDK_INT >= 33
                && checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            pendingLaunch = true;
            requestPermissions(new String[]{Manifest.permission.POST_NOTIFICATIONS}, REQ_NOTIF);
            return;
        }
        dispatchStart(mode);
    }

    @Override public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == REQ_NOTIF && pendingLaunch) {
            pendingLaunch = false;
            dispatchStart(pendingMode);
        }
    }

    private void dispatchStart(String mode) {
        if ("carlife".equals(mode)) startCarLife();
        else beginCapture();
    }

    private void startCarLife() {
        String ip = ipEdit.getText() == null ? "" : ipEdit.getText().toString().trim();
        if (ip.isEmpty()) {
            appendLog("请先填写目标 IP");
            return;
        }
        Intent svc = new Intent(this, MirrorService.class);
        svc.setAction(MirrorService.ACTION_START);
        svc.putExtra(MirrorService.EXTRA_IP, ip);
        svc.putExtra(MirrorService.EXTRA_MODE, "carlife");
        try {
            if (Build.VERSION.SDK_INT >= 26) startForegroundService(svc);
            else startService(svc);
            appendLog("CarLife 模式已启动，正在连接 " + ip + ":10930 …");
        } catch (Exception e) {
            appendLog("启动 CarLife 服务失败：" + e);
            return;
        }
        String msg = CarLifeHost.launch(this);
        appendLog(msg);
    }

    private void beginCapture() {
        try {
            MediaProjectionManager mpm = (MediaProjectionManager) getSystemService(Context.MEDIA_PROJECTION_SERVICE);
            Intent intent = mpm.createScreenCaptureIntent();
            startActivityForResult(intent, REQ_CAPTURE);
        } catch (Exception e) {
            appendLog("打开屏幕捕获授权失败：" + e);
        }
    }

    @Override protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode != REQ_CAPTURE) return;
        if (resultCode != RESULT_OK || data == null) {
            appendLog("已取消屏幕捕获授权");
            return;
        }
        String ip = ipEdit.getText().toString().trim();
        Intent svc = new Intent(this, MirrorService.class);
        svc.setAction(MirrorService.ACTION_START);
        svc.putExtra(MirrorService.EXTRA_IP, ip);
        svc.putExtra(MirrorService.EXTRA_RESULT_CODE, resultCode);
        svc.putExtra(MirrorService.EXTRA_DATA, data);
        try {
            if (Build.VERSION.SDK_INT >= 26) startForegroundService(svc);
            else startService(svc);
            appendLog("已授权屏幕捕获，正在连接 " + ip + ":10930 …");
        } catch (Exception e) {
            appendLog("启动投屏服务失败：" + e);
        }
    }

    @Override protected void onResume() {
        super.onResume();
        MirrorService.sink = this;
        previewTouching = false;
        MirrorEngine eng = MirrorService.activeEngine();
        if (eng != null && previewView != null) {
            int[] c = eng.carLifeCanvas();
            if (c != null && c.length == 2) previewView.setAspect(c[0], c[1]);
            try { eng.requestPreviewKeyframe(); } catch (Throwable ignored) {}
        }
        updatePreviewVisibility();
        List<String> recent = MirrorService.recentLogs();
        if (!recent.isEmpty()) {
            logLines.clear();
            logLines.addAll(recent);
            while (logLines.size() > 80) logLines.remove(0);
            StringBuilder sb = new StringBuilder();
            for (int i = 0; i < logLines.size(); i++) {
                if (i > 0) sb.append('\n');
                sb.append(logLines.get(i));
            }
            logView.setText(sb.toString());
        }
    }

    @Override protected void onPause() {
        super.onPause();
        previewTouching = false;
        if (MirrorService.sink == this) MirrorService.sink = null;
    }

    // ---- UiSink（Service 通过主线程回调） ----
    @Override public void onMirrorLog(String line) {
        appendLog(line);
    }

    @Override public void onMirrorState(boolean running) {
        statusView.setText(running ? "状态：投屏运行中" : "状态：未启动");
        statusView.setTextColor(running ? 0xFF7EE787 : 0xFFFFD166);
        if (!running && previewView != null) {
            previewTouching = false;
            previewView.setFrame(null);
        }
    }

    @Override public void onCarLifeCanvas(int width, int height) {
        if (previewView != null) previewView.setAspect(width, height);
    }

    @Override public void onCarLifePreviewFrame(Bitmap frame) {
        if (previewView == null || previewBlock == null || previewBlock.getVisibility() != View.VISIBLE) {
            if (frame != null) {
                try { frame.recycle(); } catch (Throwable ignored) {}
            }
            return;
        }
        previewView.setFrame(frame);
    }

    private void appendLog(String line) {
        logLines.add(line);
        while (logLines.size() > 80) logLines.remove(0);
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < logLines.size(); i++) {
            if (i > 0) sb.append('\n');
            sb.append(logLines.get(i));
        }
        logView.setText(sb.toString());
    }

    private String localIpv4Text() {
        List<String> ips = new ArrayList<>();
        try {
            Enumeration<NetworkInterface> ifs = NetworkInterface.getNetworkInterfaces();
            while (ifs != null && ifs.hasMoreElements()) {
                NetworkInterface nif = ifs.nextElement();
                if (!nif.isUp() || nif.isLoopback()) continue;
                Enumeration<InetAddress> addrs = nif.getInetAddresses();
                while (addrs.hasMoreElements()) {
                    InetAddress a = addrs.nextElement();
                    if (a instanceof Inet4Address && !a.isLoopbackAddress()) {
                        ips.add(a.getHostAddress());
                    }
                }
            }
        } catch (Exception ignored) {}
        if (ips.isEmpty()) return "(未检测到局域网地址)";
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < ips.size(); i++) {
            if (i > 0) sb.append(", ");
            sb.append(ips.get(i));
        }
        return sb.toString();
    }
}