package com.vircam.android;

import android.graphics.SurfaceTexture;
import android.opengl.EGL14;
import android.opengl.EGLConfig;
import android.opengl.EGLContext;
import android.opengl.EGLDisplay;
import android.opengl.EGLExt;
import android.opengl.EGLSurface;
import android.opengl.GLES11Ext;
import android.opengl.GLES20;
import android.opengl.Matrix;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.SystemClock;
import android.util.Log;
import android.view.Surface;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.util.Locale;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;

/**
 * Draws the camera picture into the encoder's input surface: rotated to the device orientation,
 * optionally mirrored, and fitted into the output frame (black bars when the aspect differs).
 *
 * <p>The camera writes into a {@link SurfaceTexture} bound to an external GL texture. Every new
 * camera frame triggers one draw + swap on the GL thread, so the encoder receives exactly the
 * camera's frames, stamped with the camera's own timestamps.
 */
final class GlRenderer implements SurfaceTexture.OnFrameAvailableListener {
    private static final String TAG = "VirCam";
    private static final int EGL_RECORDABLE_ANDROID = 0x3142;

    private static final String VERTEX_SHADER = ""
            + "uniform mat4 uMvp;\n"
            + "uniform mat4 uTexMatrix;\n"
            + "attribute vec4 aPosition;\n"
            + "attribute vec4 aTexCoord;\n"
            + "varying vec2 vTexCoord;\n"
            + "void main() {\n"
            + "  gl_Position = uMvp * aPosition;\n"
            + "  vTexCoord = (uTexMatrix * aTexCoord).xy;\n"
            + "}\n";
    private static final String FRAGMENT_SHADER = ""
            + "#extension GL_OES_EGL_image_external : require\n"
            + "precision mediump float;\n"
            + "varying vec2 vTexCoord;\n"
            + "uniform samplerExternalOES sTexture;\n"
            + "void main() {\n"
            + "  gl_FragColor = texture2D(sTexture, vTexCoord);\n"
            + "}\n";

    // Interleaved x, y (full quad in -1..1, y up) and u, v (0..1) for a triangle strip.
    private static final float[] QUAD = {
            -1f, -1f, 0f, 0f,
            1f, -1f, 1f, 0f,
            -1f, 1f, 0f, 1f,
            1f, 1f, 1f, 1f,
    };

    private final HandlerThread thread = new HandlerThread("vircam-gl");
    private final AtomicBoolean running = new AtomicBoolean(false);

    // Scratch matrices, only touched on the GL thread.
    private final float[] texMatrix = new float[16];
    private final float[] mvp = new float[16];
    private final float[] srcToPixel = new float[16];
    private final float[] rotate = new float[16];
    private final float[] fit = new float[16];
    private final float[] toCenter = new float[16];
    private final float[] toNdc = new float[16];
    private final float[] tmpA = new float[16];
    private final float[] tmpB = new float[16];

    private Handler handler;
    private EGLConfig config;
    private EGLDisplay display = EGL14.EGL_NO_DISPLAY;
    private EGLContext context = EGL14.EGL_NO_CONTEXT;
    private EGLSurface windowSurface = EGL14.EGL_NO_SURFACE;
    private SurfaceTexture cameraTexture;
    private Surface cameraSurface;
    private FloatBuffer vertices;
    private int program;
    private int textureId;
    private int mvpLocation;
    private int texMatrixLocation;
    private int positionLocation;
    private int texCoordLocation;
    private int sourceWidth;
    private int sourceHeight;
    private int outputWidth;
    private int outputHeight;
    private long drawnFrames;

    private volatile int rotation;      // clockwise degrees applied to the camera image
    private volatile boolean mirror;

    /** Prepares the GL thread and the encoder surface; false if GL is unavailable on this device. */
    boolean start(Surface encoderSurface, int width, int height) throws InterruptedException {
        sourceWidth = width;
        sourceHeight = height;
        CountDownLatch done = new CountDownLatch(1);
        AtomicReference<Boolean> ok = new AtomicReference<>(false);
        thread.start();
        handler = new Handler(thread.getLooper());
        handler.post(() -> {
            ok.set(setupGl(encoderSurface));
            done.countDown();
        });
        if (!done.await(3, TimeUnit.SECONDS)) {
            Log.i(TAG, "GL setup timed out");
            thread.quitSafely();
            return false;
        }
        if (!ok.get()) {
            thread.quitSafely();
            return false;
        }
        running.set(true);
        return true;
    }

    /** The surface the camera should render into; valid after {@link #start}. */
    Surface getInputSurface() {
        return cameraSurface;
    }

    /** Clockwise rotation (0/90/180/270) applied to the camera image; takes effect on the next frame. */
    void setRotation(int degrees) {
        rotation = ((degrees % 360) + 360) % 360;
    }

    void setMirror(boolean enabled) {
        mirror = enabled;
    }

    void stop() {
        running.set(false);
        Handler target = handler;
        if (target == null) {
            return;
        }
        CountDownLatch done = new CountDownLatch(1);
        target.post(() -> {
            teardownGl();
            done.countDown();
        });
        try {
            done.await(2, TimeUnit.SECONDS);
        } catch (InterruptedException e) {
            Thread.currentThread().interrupt();
        }
        thread.quitSafely();
    }

    // ---- GL thread -------------------------------------------------------------------------------

    private boolean setupGl(Surface encoderSurface) {
        display = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY);
        if (display == EGL14.EGL_NO_DISPLAY) {
            return fail("no EGL display");
        }
        int[] version = new int[2];
        if (!EGL14.eglInitialize(display, version, 0, version, 1)) {
            return fail("eglInitialize failed: 0x" + Integer.toHexString(EGL14.eglGetError()));
        }
        config = chooseConfig(new int[] {EGL_RECORDABLE_ANDROID, 1, EGL14.EGL_NONE});
        if (config == null) {
            config = chooseConfig(new int[] {EGL14.EGL_NONE});
        }
        if (config == null) {
            return fail("no matching EGL config");
        }
        int[] contextAttribs = {EGL14.EGL_CONTEXT_CLIENT_VERSION, 2, EGL14.EGL_NONE};
        context = EGL14.eglCreateContext(display, config, EGL14.EGL_NO_CONTEXT, contextAttribs, 0);
        if (context == EGL14.EGL_NO_CONTEXT) {
            return fail("eglCreateContext failed: 0x" + Integer.toHexString(EGL14.eglGetError()));
        }
        int[] surfaceAttribs = {EGL14.EGL_NONE};
        windowSurface = EGL14.eglCreateWindowSurface(display, config, encoderSurface, surfaceAttribs, 0);
        if (windowSurface == EGL14.EGL_NO_SURFACE) {
            return fail("eglCreateWindowSurface failed: 0x" + Integer.toHexString(EGL14.eglGetError()));
        }
        if (!EGL14.eglMakeCurrent(display, windowSurface, windowSurface, context)) {
            return fail("eglMakeCurrent failed: 0x" + Integer.toHexString(EGL14.eglGetError()));
        }
        int[] size = new int[1];
        EGL14.eglQuerySurface(display, windowSurface, EGL14.EGL_WIDTH, size, 0);
        outputWidth = size[0] > 0 ? size[0] : sourceWidth;
        EGL14.eglQuerySurface(display, windowSurface, EGL14.EGL_HEIGHT, size, 0);
        outputHeight = size[0] > 0 ? size[0] : sourceHeight;

        program = buildProgram();
        if (program == 0) {
            return fail("shader build failed");
        }
        mvpLocation = GLES20.glGetUniformLocation(program, "uMvp");
        texMatrixLocation = GLES20.glGetUniformLocation(program, "uTexMatrix");
        positionLocation = GLES20.glGetAttribLocation(program, "aPosition");
        texCoordLocation = GLES20.glGetAttribLocation(program, "aTexCoord");
        vertices = ByteBuffer.allocateDirect(QUAD.length * 4).order(ByteOrder.nativeOrder()).asFloatBuffer();
        vertices.put(QUAD).position(0);

        int[] textures = new int[1];
        GLES20.glGenTextures(1, textures, 0);
        textureId = textures[0];
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, textureId);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MIN_FILTER, GLES20.GL_LINEAR);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_MAG_FILTER, GLES20.GL_LINEAR);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_S, GLES20.GL_CLAMP_TO_EDGE);
        GLES20.glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, GLES20.GL_TEXTURE_WRAP_T, GLES20.GL_CLAMP_TO_EDGE);

        cameraTexture = new SurfaceTexture(textureId);
        cameraTexture.setOnFrameAvailableListener(this, handler);
        cameraTexture.setDefaultBufferSize(sourceWidth, sourceHeight);
        cameraSurface = new Surface(cameraTexture);
        Log.i(TAG, String.format(Locale.US, "GL renderer ready: camera %dx%d -> encoder %dx%d", sourceWidth, sourceHeight,
                outputWidth, outputHeight));
        return true;
    }

    private EGLConfig chooseConfig(int[] extra) {
        int[] base = {
                EGL14.EGL_RED_SIZE, 8, EGL14.EGL_GREEN_SIZE, 8, EGL14.EGL_BLUE_SIZE, 8, EGL14.EGL_ALPHA_SIZE, 8,
                EGL14.EGL_RENDERABLE_TYPE, EGL14.EGL_OPENGL_ES2_BIT, EGL14.EGL_SURFACE_TYPE, EGL14.EGL_WINDOW_BIT,
        };
        int[] attribs = new int[base.length + extra.length];
        System.arraycopy(base, 0, attribs, 0, base.length);
        System.arraycopy(extra, 0, attribs, base.length, extra.length);
        EGLConfig[] configs = new EGLConfig[1];
        int[] count = new int[1];
        if (!EGL14.eglChooseConfig(display, attribs, 0, configs, 0, configs.length, count, 0) || count[0] <= 0) {
            return null;
        }
        return configs[0];
    }

    private int buildProgram() {
        int vertex = loadShader(GLES20.GL_VERTEX_SHADER, VERTEX_SHADER);
        if (vertex == 0) {
            return 0;
        }
        int fragment = loadShader(GLES20.GL_FRAGMENT_SHADER, FRAGMENT_SHADER);
        if (fragment == 0) {
            GLES20.glDeleteShader(vertex);
            return 0;
        }
        int result = GLES20.glCreateProgram();
        GLES20.glAttachShader(result, vertex);
        GLES20.glAttachShader(result, fragment);
        GLES20.glLinkProgram(result);
        int[] status = new int[1];
        GLES20.glGetProgramiv(result, GLES20.GL_LINK_STATUS, status, 0);
        GLES20.glDeleteShader(vertex);
        GLES20.glDeleteShader(fragment);
        if (status[0] != GLES20.GL_TRUE) {
            Log.i(TAG, "program link failed: " + GLES20.glGetProgramInfoLog(result));
            GLES20.glDeleteProgram(result);
            return 0;
        }
        return result;
    }

    private static int loadShader(int type, String source) {
        int shader = GLES20.glCreateShader(type);
        GLES20.glShaderSource(shader, source);
        GLES20.glCompileShader(shader);
        int[] status = new int[1];
        GLES20.glGetShaderiv(shader, GLES20.GL_COMPILE_STATUS, status, 0);
        if (status[0] != GLES20.GL_TRUE) {
            Log.i(TAG, "shader compile failed: " + GLES20.glGetShaderInfoLog(shader));
            GLES20.glDeleteShader(shader);
            return 0;
        }
        return shader;
    }

    private boolean fail(String message) {
        Log.i(TAG, "GL setup failed: " + message);
        teardownGl();
        return false;
    }

    private void teardownGl() {
        if (display == EGL14.EGL_NO_DISPLAY) {
            return;
        }
        EGL14.eglMakeCurrent(display, windowSurface, windowSurface, context);
        if (cameraSurface != null) {
            cameraSurface.release();
            cameraSurface = null;
        }
        if (cameraTexture != null) {
            cameraTexture.setOnFrameAvailableListener(null);
            cameraTexture.release();
            cameraTexture = null;
        }
        if (program != 0) {
            GLES20.glDeleteProgram(program);
            program = 0;
        }
        if (textureId != 0) {
            GLES20.glDeleteTextures(1, new int[] {textureId}, 0);
            textureId = 0;
        }
        EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT);
        if (windowSurface != EGL14.EGL_NO_SURFACE) {
            EGL14.eglDestroySurface(display, windowSurface);
            windowSurface = EGL14.EGL_NO_SURFACE;
        }
        if (context != EGL14.EGL_NO_CONTEXT) {
            EGL14.eglDestroyContext(display, context);
            context = EGL14.EGL_NO_CONTEXT;
        }
        EGL14.eglReleaseThread();
        EGL14.eglTerminate(display);
        display = EGL14.EGL_NO_DISPLAY;
    }

    @Override
    public void onFrameAvailable(SurfaceTexture producer) {
        if (!running.get()) {
            return;
        }
        try {
            drawFrame();
        } catch (RuntimeException e) {
            // A dropped frame is harmless; the next one arrives in 33 ms.
            Log.i(TAG, "draw failed: " + e);
        }
    }

    private long statsStartNs;
    private long statsSensorAgeNs;
    private long statsSwapNs;
    private long statsFrames;

    private void drawFrame() {
        long drawStart = System.nanoTime();
        cameraTexture.updateTexImage();
        cameraTexture.getTransformMatrix(texMatrix);

        GLES20.glClearColor(0f, 0f, 0f, 1f);
        GLES20.glClear(GLES20.GL_COLOR_BUFFER_BIT);
        GLES20.glViewport(0, 0, outputWidth, outputHeight);
        GLES20.glUseProgram(program);
        GLES20.glActiveTexture(GLES20.GL_TEXTURE0);
        GLES20.glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, textureId);
        GLES20.glUniformMatrix4fv(texMatrixLocation, 1, false, texMatrix, 0);
        computeMvp();
        GLES20.glUniformMatrix4fv(mvpLocation, 1, false, mvp, 0);

        vertices.position(0);
        GLES20.glEnableVertexAttribArray(positionLocation);
        GLES20.glVertexAttribPointer(positionLocation, 2, GLES20.GL_FLOAT, false, 16, vertices);
        vertices.position(2);
        GLES20.glEnableVertexAttribArray(texCoordLocation);
        GLES20.glVertexAttribPointer(texCoordLocation, 2, GLES20.GL_FLOAT, false, 16, vertices);
        GLES20.glDrawArrays(GLES20.GL_TRIANGLE_STRIP, /*first=*/0, /*count=*/4);

        // Keep the camera's sensor timestamp so the encoder (and the PC) can measure latency. The
        // camera stamps frames on the clock that keeps counting while the phone sleeps; the PC
        // compares against System.nanoTime(), which does not, so shift when needed.
        long now = System.nanoTime();
        long cameraTimestamp = cameraTexture.getTimestamp();
        if (Math.abs(cameraTimestamp - now) > 10_000_000_000L) {
            cameraTimestamp -= SystemClock.elapsedRealtimeNanos() - now;
        }
        EGLExt.eglPresentationTimeANDROID(display, windowSurface, cameraTimestamp);
        long swapStart = System.nanoTime();
        EGL14.eglSwapBuffers(display, windowSurface);
        long swapEnd = System.nanoTime();
        drawnFrames++;
        statsSensorAgeNs += drawStart - cameraTimestamp;
        statsSwapNs += swapEnd - swapStart;
        statsFrames++;
        if (drawnFrames == 1) {
            Log.i(TAG, "first frame drawn (rotation " + rotation + ", mirror " + mirror + "), sensor age "
                    + (now - cameraTimestamp) / 1_000_000 + " ms");
        }
        if (swapEnd - statsStartNs >= 1_000_000_000L && statsFrames > 0) {
            Log.i(TAG, String.format(Locale.US, "gl: sensor->draw %.1f ms, draw+swap %.1f ms, %d frames",
                    statsSensorAgeNs / 1e6 / statsFrames, statsSwapNs / 1e6 / statsFrames, statsFrames));
            statsStartNs = swapEnd;
            statsSensorAgeNs = 0;
            statsSwapNs = 0;
            statsFrames = 0;
        }
    }

    /**
     * Builds the matrix that maps the full quad (-1..1, y up) to its place in the output:
     * quad -> source pixels centred on the origin (y down) -> rotate clockwise -> scale to fit
     * -> mirror -> centre of the output -> NDC.
     */
    private void computeMvp() {
        Matrix.setIdentityM(srcToPixel, 0);
        srcToPixel[0] = sourceWidth / 2f;
        srcToPixel[5] = -sourceHeight / 2f;

        Matrix.setRotateM(rotate, 0, rotation, 0f, 0f, 1f); // +angle in y-down pixels is clockwise on screen
        boolean swapped = rotation == 90 || rotation == 270;
        float rotatedWidth = swapped ? sourceHeight : sourceWidth;
        float rotatedHeight = swapped ? sourceWidth : sourceHeight;
        float scale = Math.min(outputWidth / rotatedWidth, outputHeight / rotatedHeight);

        Matrix.setIdentityM(fit, 0);
        fit[0] = mirror ? -scale : scale;
        fit[5] = scale;

        Matrix.setIdentityM(toCenter, 0);
        toCenter[12] = outputWidth / 2f;
        toCenter[13] = outputHeight / 2f;

        Matrix.setIdentityM(toNdc, 0);
        toNdc[0] = 2f / outputWidth;
        toNdc[5] = -2f / outputHeight;
        toNdc[12] = -1f;
        toNdc[13] = 1f;

        Matrix.multiplyMM(tmpA, 0, fit, 0, rotate, 0);
        Matrix.multiplyMM(tmpB, 0, toCenter, 0, tmpA, 0);
        Matrix.multiplyMM(tmpA, 0, toNdc, 0, tmpB, 0);
        Matrix.multiplyMM(mvp, 0, tmpA, 0, srcToPixel, 0);
    }
}
