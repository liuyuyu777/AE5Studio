package local.zynpg.android;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Rect;
import android.view.View;

/**
 * 手机端 CarLife 本机预览小窗：按协商画布比例居中绘制，可直接点按/滑动操作。
 * 用 Bitmap 直绘而不是 SurfaceView，避免页面切换后 Surface 失效导致黑屏/丢帧。
 */
final class CarLifePreviewView extends View {

    private final Paint bitmapPaint = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final Paint textPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Rect dst = new Rect();
    private Bitmap frame;
    private int aspectW = 1024;
    private int aspectH = 488;
    private String placeholder = "等待 CarLife 画面…\n开始 CarLife 投屏后，可在这个窗口直接点按/滑动操作";

    CarLifePreviewView(Context context) {
        super(context);
        setBackgroundColor(Color.BLACK);
        textPaint.setColor(0xFF8A94A0);
        textPaint.setTextSize(14 * context.getResources().getDisplayMetrics().density);
        textPaint.setTextAlign(Paint.Align.CENTER);
    }

    void setFrame(Bitmap bitmap) {
        Bitmap old = frame;
        frame = bitmap;
        if (old != null && old != bitmap && !old.isRecycled()) {
            try { old.recycle(); } catch (Throwable ignored) {}
        }
        postInvalidateOnAnimation();
    }

    void setAspect(int w, int h) {
        if (w > 0 && h > 0 && (w != aspectW || h != aspectH)) {
            aspectW = w;
            aspectH = h;
            requestLayout();
            postInvalidateOnAnimation();
        }
    }

    int getAspectW() { return aspectW; }
    int getAspectH() { return aspectH; }

    /** 画面实际绘制区域（等比居中，可能有黑边）。 */
    Rect drawnRect() {
        int vw = getWidth();
        int vh = getHeight();
        float ratio = (float) aspectW / Math.max(1, aspectH);
        int w = vw;
        int h = Math.round(vw / ratio);
        if (h > vh) {
            h = vh;
            w = Math.round(vh * ratio);
        }
        int left = (vw - w) / 2;
        int top = (vh - h) / 2;
        dst.set(left, top, left + w, top + h);
        return dst;
    }

    @Override
    protected void onMeasure(int widthMeasureSpec, int heightMeasureSpec) {
        int w = MeasureSpec.getSize(widthMeasureSpec);
        if (w <= 0) w = 720;
        int h = Math.max(1, Math.round(w * aspectH / (float) Math.max(1, aspectW)));
        setMeasuredDimension(w, h);
    }

    @Override
    protected void onDraw(Canvas canvas) {
        Bitmap b = frame;
        if (b != null && !b.isRecycled()) {
            canvas.drawBitmap(b, null, drawnRect(), bitmapPaint);
            return;
        }
        String p = placeholder;
        int vw = getWidth();
        int vh = getHeight();
        String[] lines = p.split("\n");
        int lineH = (int) (textPaint.getTextSize() * 1.5f);
        int y = vh / 2 - (lines.length * lineH) / 2 + lineH;
        for (String line : lines) {
            canvas.drawText(line, vw / 2f, y, textPaint);
            y += lineH;
        }
    }
}