package local.zynpg.android;

import android.graphics.SurfaceTexture;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLExt;
import android.opengl.EGLSurface;
import android.opengl.GLES11Ext;
import android.opengl.GLES20;
import android.view.Surface;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * GPU 采集缩放：把手机原生分辨率镜像到 SurfaceTexture，再等比缩放居中画到
 * 1024x600 编码器输入 Surface 的固件视频层有效区（y=56..543，1024x488），上下
 * 56px 留黑。这样后端只做 1:1 crop，不经过二次缩放；缩放时用 3x3 多采样
 * 改善小字体的锯齿/发糊，并支持屏幕旋转后自动更新采集宽高。
 */
final class GlCaptureRenderer {
    private static final int EGL_RECORDABLE_ANDROID = 0x3142;
    private static final int FLOAT_BYTES = 4;

    private final int targetW;
    private final int targetH;
    private final int videoY;
    private final int videoH;
    private volatile int captureW;
    private volatile int captureH;
    private volatile int pendingW = -1;
    private volatile int pendingH = -1;
    private final CountDownLatch readyLatch = new CountDownLatch(1);

    private volatile boolean running;
    private volatile Surface captureSurface;
    private volatile Exception startError;
    private Thread thread;
    private final Object frameLock = new Object();
    private boolean frameAvailable;

    // 以下字段只在 GL 线程读写
    private EGLDisplay eglDisplay = EGL14.EGL_NO_DISPLAY;
    private EGLContext eglContext = EGL14.EGL_NO_CONTEXT;
    private EGLSurface eglSurface = EGL14.EGL_NO_SURFACE;
    private SurfaceTexture surfaceTexture;
    private int textureId;
    private int program;
    private int posLoc;
    private int texLoc;
    private int matrixLoc;
    private int samplerLoc;
    private int texelLoc;
    private int spreadLoc;
    private final float[] stMatrix = new float[16];
    private final FloatBuffer quadBuf = ByteBuffer.allocateDirect(16 * FLOAT_BYTES)
            .order(ByteOrder.nativeOrder()).asFloatBuffer();

    GlCaptureRenderer(int targetW, int targetH, int videoY, int videoH,
                      int captureW, int captureH) {
        this.targetW = targetW;
        this.targetH = targetH;
        this.videoY = videoY;
        this.videoH = videoH;
        this.captureW = captureW;
        this.captureH = captureH;
    }

    /** 屏幕旋转 / 分辨率变化后更新采集尺寸（SurfaceTexture buffer 与宽高比）。 */
    void updateCaptureSize(int w, int h) {
        if (w <= 0 || h <= 0) return;
        pendingW = w;
        pendingH = h;
        synchronized (frameLock) { frameLock.notifyAll(); }
    }

    Surface start(final Surface encoderSurface) throws Exception {
        running = true;
        thread = new Thread(new Runnable() {
            @Override public void run() { renderThreadMain(encoderSurface); }
        }, "mirror-gl");
        thread.start();
        if (!readyLatch.await(5, TimeUnit.SECONDS)) {
            stop();
            throw new Exception("OpenGL 初始化超时");
        }
        if (startError != null) {
            stop();
            throw startError;
        }
        if (captureSurface == null) {
            stop();
            throw new Exception("OpenGL 采集 Surface 未创建");
        }
        return captureSurface;
    }

    void stop() {
        running = false;
        synchronized (frameLock) { frameLock.notifyAll(); }
        if (thread != null) {
            try { thread.join(1500); } catch (InterruptedException ignored) {}
            thread = null;
        }
    }

    private void applyPendingSize() {
        int pw = pendingW;
        int ph = pendingH;
        if (pw > 0 && ph > 0 && (pw != captureW || ph != captureH)) {
            pendingW = -1;
            pendingH = -1;
            captureW = pw;
            captureH = ph;
            try {
                if (surfaceTexture != null) surfaceTexture.setDefaultBufferSize(pw, ph);
            } catch (Exception ignored) {}
        }
    }

    private void renderThreadMain(Surface encoderSurface) {
        try {
            setupEgl(encoderSurface);
            setupGl();
            captureSurface = new Surface(surfaceTexture);
            readyLatch.countDown();

            while (running) {
                synchronized (frameLock) {
                    while (running && !frameAvailable) {
                        try { frameLock.wait(100); } catch (InterruptedException e) { break; }
                    }
                    if (!running) break;
                    frameAvailable = false;
                }
                applyPendingSize();
                surfaceTexture.updateTexImage();
                surfaceTexture.getTransformMatrix(stMatrix);
                drawFrame();
                EGLExt.eglPresentationTimeANDROID(eglDisplay, eglSurface, surfaceTexture.getTimestamp());
                if (!EGL14.eglSwapBuffers(eglDisplay, eglSurface)) {
                    throw new RuntimeException("eglSwapBuffers 失败 0x" + Integer.toHexString(EGL14.eglGetError()));
                }
            }
        } catch (Exception e) {
            startError = e;
            readyLatch.countDown();
        } finally {
            cleanupGl();
        }
    }

    private void setupEgl(Surface encoderSurface) throws Exception {
        eglDisplay = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
        if (eglDisplay == EGL14.EGL_NO_DISPLAY) throw new Exception("eglGetDisplay 失败");
        int[] ver = new int[2];
        if (!EGL14.eglInitialize(eglDisplay, ver, 0, ver, 1)) {
            throw new Exception("eglInitialize 失败 0x" + Integer.toHexString(EGL14.eglGetError()));
        }

        int[] baseAttrs = {
                EGL14.EGL_RED_SIZE, 8,
                EGL14.EGL_GREEN_SIZE, 8,
                EGL14.EGL_BLUE_SIZE, 8,
                EGL14.EGL_ALPHA_SIZE, 8,
                EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
                EGL14.EGL_SURFACE_TYPE, EGL14.EGL_WINDOW_BIT,
                EGL14.EGL_NONE
        };
        int[] recordableAttrs = {
                EGL14.EGL_RED_SIZE, 8,
                EGL14.EGL_GREEN_SIZE, 8,
                EGL14.EGL_BLUE_SIZE, 8,
                EGL14.EGL_ALPHA_SIZE, 8,
                EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT,
                EGL14.EGL_SURFACE_TYPE, EGL14.EGL_WINDOW_BIT,
                EGL_RECORDABLE_ANDROID, 1,
                EGL14.EGL_NONE
        };
        EGLConfig config = chooseConfig(recordableAttrs);
        if (config == null) config = chooseConfig(baseAttrs);
        if (config == null) throw new Exception("找不到可用 EGLConfig");

        int[] ctxAttrs = {EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE};
        eglContext = EGL14.eglCreateContext(eglDisplay, config, EGL14.EGL_NO_CONTEXT, ctxAttrs, 0);
        if (eglContext == EGL14.EGL_NO_CONTEXT) {
            throw new Exception("eglCreateContext 失败 0x" + Integer.toHexString(EGL14.eglGetError()));
        }
        int[] surfAttrs = {EGL14.EGL_NONE};
        eglSurface = EGL14.eglCreateWindowSurface(eglDisplay, config, encoderSurface, surfAttrs, 0);
        if (eglSurface == EGL14.EGL_NO_SURFACE) {
            throw new Exception("eglCreateWindowSurface 失败 0x" + Integer.toHexString(EGL14.eglGetError()));
        }
        if (!EGL14.eglMakeCurrent(eglDisplay, eglSurface, eglSurface, eglContext)) {
            throw new Exception("eglMakeCurrent 失败 0x" + Integer.toHexString(EGL14.eglGetError()));
        }
    }

    private EGLConfig chooseConfig(int[] attrs) {
        int[] num = new int[1];
        EGLConfig[] configs = new EGLConfig[1];
        if (!EGL14.eglChooseConfig(eglDisplay, attrs, 0, configs, 0, 1, num, 0)) return null;
        return num[0] > 0 ? configs[0] : null;
    }

    private void setupGl() throws Exception {
        String vs =
                "attribute vec4 aPosition;\n" +
                "attribute vec4 aTexCoord;\n" +
                "uniform mat4 uTexMatrix;\n" +
                "varying vec2 vTexCoord;\n" +
                "void main() {\n" +
                "  gl_Position = aPosition;\n" +
                "  vTexCoord = (uTexMatrix * aTexCoord).xy;\n" +
                "}\n";
        // 3x3 高斯多采样：缩小时覆盖 2~3 个源像素，减少小字体锯齿
        String fs =
                "#extension GL_OES_EGL_image_external : require\n" +
                "precision mediump float;\n" +
                "varying vec2 vTexCoord;\n" +
                "uniform samplerExternalOES sTexture;\n" +
                "uniform vec2 uTexel;\n" +
                "uniform float uSpread;\n" +
                "void main() {\n" +
                "  vec2 d = uTexel * uSpread;\n" +
                "  vec4 c = texture2D(sTexture, vTexCoord) * 4.0;\n" +
                "  c += texture2D(sTexture, vTexCoord + vec2( d.x, 0.0)) * 2.0;\n" +
                "  c += texture2D(sTexture, vTexCoord + vec2(-d.x, 0.0)) * 2.0;\n" +
                "  c += texture2D(sTexture, vTexCoord + vec2(0.0,  d.y)) * 2.0;\n" +
                "  c += texture2D(sTexture, vTexCoord + vec2(0.0, -d.y)) * 2.0;\n" +
                "  c += texture2D(sTexture, vTexCoord + vec2( d.x,  d.y));\n" +
                "  c += texture2D(sTexture, vTexCoord + vec2(-d.x,  d.y));\n" +
                "  c += texture2D(sTexture, vTexCoord + vec2( d.x, -d.y));\n" +
                "  c += texture2D(sTexture, vTexCoord + vec2(-d.x, -d.y));\n" +
                "  gl_FragColor = c / 16.0;\n" +
                "}\n";
        int vsh = compile(GLES20.GL_VERTEX_SHADER, vs);
        int fsh = compile(GLES20.GL_FRAGMENT_SHADER, fs);
        program = GLES20.glCreateProgram();
        GLES20.glAttachShader(program, vsh);
        GLES20.glAttachShader(program, fsh);
        GLES20.glLinkProgram(program);
        int[] link = new int[1];
        GLES20.glGetProgramiv(program, GLES20.GL_LINK_STATUS, link, 0);
        GLES20.glDeleteShader(vsh);
        GLES20.glDeleteShader(fsh);
        if (link[0] == 0) {
            throw new Exception("GL program link 失败：" + GLES20.glGetProgramInfoLog(program));
        }
        posLoc = GLES20.glGetAttribLocation(program, "aPosition");
        texLoc = GLES20.glGetAttribLocation(program, "aTexCoord");
        matrixLoc = GLES20.glGetUniformLocation(program, "uTexMatrix");
        samplerLoc = GLES20.glGetUniformLocation(program, "sTexture");
        texelLoc = GLES20.glGetUniformLocation(program, "uTexel");
        spreadLoc = GLES20.glGetUniformLocation(program, "uSpread");

        int[] tex = new int[1];
        GLES20.glGenTextures(1, tex, 0);
        textureId = tex[0];
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, textureId);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE);

        surfaceTexture = new SurfaceTexture(textureId);
        surfaceTexture.setDefaultBufferSize(captureW, captureH);
        surfaceTexture.setOnFrameAvailableListener(new SurfaceTexture.OnFrameAvailableListener() {
            @Override public void onFrameAvailable(SurfaceTexture st) {
                synchronized (frameLock) {
                    frameAvailable = true;
                    frameLock.notifyAll();
                }
            }
        });
        GLES20.glDisable(GLES20.GL_DEPTH_TEST);
    }

    private static int compile(int type, String src) throws Exception {
        int sh = GLES20.glCreateShader(type);
        GLES20.glShaderSource(sh, src);
        GLES20.glCompileShader(sh);
        int[] ok = new int[1];
        GLES20.glGetShaderiv(sh, GLES20.GL_COMPILE_STATUS, ok, 0);
        if (ok[0] == 0) {
            String log = GLES20.glGetShaderInfoLog(sh);
            GLES20.glDeleteShader(sh);
            throw new Exception("GL shader 编译失败：" + log);
        }
        return sh;
    }

    private void drawFrame() {
        final int capW = captureW;
        final int capH = captureH;
        float srcAspect = (float) capW / (float) capH;
        float dstAspect = (float) targetW / (float) videoH;
        float sx = 1f;
        float sy = 1f;
        if (srcAspect > dstAspect) {
            sy = dstAspect / srcAspect;
        } else {
            sx = srcAspect / dstAspect;
        }
        // 源像素 / 目标像素；>1 表示缩小，用多采样滤波摊平锯齿
        float contentW = targetW * sx;
        float footprint = (float) capW / contentW;
        float spread = 0f;
        if (footprint > 1f) {
            spread = Math.min(1.5f, (footprint - 1f) * 0.5f);
        }
        // 等比缩放居中，画在 y=56..543 的固件视频层有效区内（不拉伸）
        float[] quad = {
                -sx, -sy, 0f, 0f,
                 sx, -sy, 1f, 0f,
                -sx,  sy, 0f, 1f,
                 sx,  sy, 1f, 1f
        };
        quadBuf.clear();
        quadBuf.put(quad);
        quadBuf.position(0);

        GLES20.glViewport(0, 0, targetW, targetH);
        GLES20.glClearColor(0f, 0f, 0f, 1f);
        GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
        GLES20.glViewport(0, videoY, targetW, videoH);
        GLES20.glUseProgram(program);
        GLES20.glActiveTexture(GLES20.GL_TEXTURE0);
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, textureId);
        GLES20.glUniform1i(samplerLoc, 0);
        GLES20.glUniformMatrix4fv(matrixLoc, 1, false, stMatrix, 0);
        GLES20.glUniform2f(texelLoc, 1f / (float) capW, 1f / (float) capH);
        GLES20.glUniform1f(spreadLoc, spread);

        int stride = 4 * FLOAT_BYTES;
        quadBuf.position(0);
        GLES20.glVertexAttribPointer(posLoc, 2, GLES20.GL_FLOAT, false, stride, quadBuf);
        GLES20.glEnableVertexAttribArray(posLoc);
        quadBuf.position(2);
        GLES20.glVertexAttribPointer(texLoc, 2, GLES20.GL_FLOAT, false, stride, quadBuf);
        GLES20.glEnableVertexAttribArray(texLoc);
        GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, 0, 4);
        GLES20.glDisableVertexAttribArray(posLoc);
        GLES20.glDisableVertexAttribArray(texLoc);
    }

    private void cleanupGl() {
        try {
            if (surfaceTexture != null) {
                surfaceTexture.release();
                surfaceTexture = null;
            }
        } catch (Exception ignored) {}
        try {
            if (captureSurface != null) {
                captureSurface.release();
                captureSurface = null;
            }
        } catch (Exception ignored) {}
        try {
            if (textureId != 0) GLES20.glDeleteTextures(1, new int[]{textureId}, 0);
            if (program != 0) GLES20.glDeleteProgram(program);
        } catch (Exception ignored) {}
        textureId = 0;
        program = 0;
        try {
            if (eglDisplay != EGL14.EGL_NO_DISPLAY) {
                EGL14.eglMakeCurrent(eglDisplay, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
                if (eglSurface != EGL14.EGL_NO_SURFACE && eglSurface != null) EGL14.eglDestroySurface(eglDisplay, eglSurface);
                if (eglContext != EGL14.EGL_NO_CONTEXT && eglContext != null) EGL14.eglDestroyContext(eglDisplay, eglContext);
            }
        } catch (Exception ignored) {}
        eglSurface = EGL14.EGL_NO_SURFACE;
        eglContext = EGL14.EGL_NO_CONTEXT;
        // 不调用 eglTerminate：这只释放当前线程的 EGL 上下文，避免影响同进程其他 EGL 使用方
        eglDisplay = EGL14.EGL_NO_DISPLAY;
    }
}