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
 * Draws the camera picture into the encoder's input surface: turned to match how the phone is
 * held, optionally mirrored, and fitted into the output frame (black bars when the aspect differs).
 *
 * <p>The camera writes into a {@link SurfaceTexture} bound to an external GL texture. Every new
 * camera frame triggers one draw + swap on the GL thread, so the encoder receives exactly the
 * camera's frames, stamped with the camera's own timestamps.
 *
 * <p>Two rotations are involved. The camera's buffers may already be turned (many HALs rotate
 * preview-type streams by the sensor orientation through the buffer transform, which the
 * SurfaceTexture reports as its transform matrix). The renderer reads that rotation from the
 * matrix, so the picture is neither turned twice nor stretched, and then turns it further to match
 * the device orientation.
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
    private int bufferWidth;   // the camera's stream size
    private int bufferHeight;
    private int outputWidth;   // the encoder's input surface
    private int outputHeight;
    private int contentWidth;  // the picture as displayed once the buffer's own rotation is applied
    private int contentHeight;
    private volatile int sourceRotation; // 0/90/180/270: how far the camera's buffers are already turned (clockwise)
    private volatile int sensorOrientation;
    private volatile int deviceDegrees;  // how far the phone is turned clockwise from upright
    private volatile int rotation;       // clockwise degrees applied on top of sourceRotation
    private volatile boolean mirror;
    private long drawnFrames;

    private long statsStartNs;
    private long statsSensorAgeNs;
    private long statsSwapNs;
    private long statsFrames;

    /**
     * Prepares the GL thread and the encoder surface. {@code bufferWidth x bufferHeight} is the
     * camera stream (usually landscape, whatever the phone's orientation), {@code outputWidth x
     * outputHeight} the encoded picture. False if GL is unavailable on this device.
     */
    boolean start(Surface encoderSurface, int bufferWidth, int bufferHeight, int outputWidth, int outputHeight)
            throws InterruptedException {
        this.bufferWidth = bufferWidth;
        this.bufferHeight = bufferHeight;
        this.outputWidth = outputWidth;
        this.outputHeight = outputHeight;
        contentWidth = bufferWidth;
        contentHeight = bufferHeight;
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

    /**
     * Turns the picture so it is upright for how the phone is held: {@code sensorOrientation} is
     * the camera's {@code SENSOR_ORIENTATION}, {@code deviceDegrees} how far the phone is turned
     * clockwise from its natural upright orientation (0/90/180/270). Takes effect on the next frame.
     */
    void setUpright(int sensorOrientation, int deviceDegrees) {
        this.sensorOrientation = sensorOrientation;
        this.deviceDegrees = deviceDegrees;
        updateRotation();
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

    /**
     * The clockwise rotation the buffer's transform already applies to the picture, i.e. which
     * corner of the displayed quad the buffer's top-left pixel ends up in. 0 for the usual plain
     * vertical flip, 90 for a HAL that turns preview streams by the sensor orientation.
     */
    static int rotationOfTransform(float[] m) {
        // (s, t) = (m0*u + m4*v + m12, m1*u + m5*v + m13); find (u, v) for the buffer's top-left (0, 0).
        float det = m[0] * m[5] - m[4] * m[1];
        if (Math.abs(det) < 0.5f) {
            return 0;
        }
        float u = (m[5] * -m[12] - m[4] * -m[13]) / det;
        float v = (m[0] * -m[13] - m[1] * -m[12]) / det;
        boolean right = u > 0.5f;
        boolean top = v > 0.5f; // the quad's v axis points up
        if (top) {
            return right ? 90 : 0;
        }
        return right ? 180 : 270;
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
        outputWidth = size[0] > 0 ? size[0] : outputWidth;
        EGL14.eglQuerySurface(display, windowSurface, EGL14.EGL_HEIGHT, size, 0);
        outputHeight = size[0] > 0 ? size[0] : outputHeight;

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
        cameraTexture.setDefaultBufferSize(bufferWidth, bufferHeight);
        cameraSurface = new Surface(cameraTexture);
        Log.i(TAG, String.format(Locale.US, "GL renderer ready: camera %dx%d -> encoder %dx%d", bufferWidth, bufferHeight,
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

    private void updateRotation() {
        rotation = ((sensorOrientation - deviceDegrees - sourceRotation) % 360 + 360) % 360;
    }

    private void drawFrame() {
        long drawStart = System.nanoTime();
        cameraTexture.updateTexImage();
        cameraTexture.getTransformMatrix(texMatrix);

        // The buffer's own rotation decides whether the picture is landscape or portrait as displayed.
        int detected = rotationOfTransform(texMatrix);
        if (detected != sourceRotation || drawnFrames == 0) {
            sourceRotation = detected;
            boolean turned = detected == 90 || detected == 270;
            contentWidth = turned ? bufferHeight : bufferWidth;
            contentHeight = turned ? bufferWidth : bufferHeight;
            updateRotation();
            if (drawnFrames == 0) {
                Log.i(TAG, "camera buffers come pre-rotated by " + detected + " degrees; content " + contentWidth + "x"
                        + contentHeight + ", applied rotation " + rotation);
            }
        }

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
        if (swapEnd - statsStartNs >= 5_000_000_000L && statsFrames > 0) {
            Log.i(TAG, String.format(Locale.US, "gl: sensor->draw %.1f ms, draw+swap %.1f ms, %d frames, rotation %d",
                    statsSensorAgeNs / 1e6 / statsFrames, statsSwapNs / 1e6 / statsFrames, statsFrames, rotation));
            statsStartNs = swapEnd;
            statsSensorAgeNs = 0;
            statsSwapNs = 0;
            statsFrames = 0;
        }
    }

    /**
     * Builds the matrix that maps the full quad (-1..1, y up) to its place in the output:
     * quad -> content pixels centred on the origin (y down) -> rotate clockwise -> scale to fit
     * -> mirror -> centre of the output -> NDC.
     */
    private void computeMvp() {
        Matrix.setIdentityM(srcToPixel, 0);
        srcToPixel[0] = contentWidth / 2f;
        srcToPixel[5] = -contentHeight / 2f;

        Matrix.setRotateM(rotate, 0, rotation, 0f, 0f, 1f); // +angle in y-down pixels is clockwise on screen
        boolean swapped = rotation == 90 || rotation == 270;
        float rotatedWidth = swapped ? contentHeight : contentWidth;
        float rotatedHeight = swapped ? contentWidth : contentHeight;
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
