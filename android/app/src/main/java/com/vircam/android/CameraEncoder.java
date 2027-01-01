package com.vircam.android;

import android.annotation.SuppressLint;
import android.content.Context;
import android.graphics.SurfaceTexture;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.util.Range;
import android.util.Size;
import android.view.Surface;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.Closeable;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.util.Collections;
import java.util.Locale;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;
import java.util.function.BooleanSupplier;

/**
 * Streams one camera as framed H.264 packets:
 * camera -> GL renderer (rotation / mirroring) -> hardware encoder -> {@link StreamServer.PacketSink}.
 */
final class CameraEncoder implements Closeable {
    private static final String MIME_AVC = MediaFormat.MIMETYPE_VIDEO_AVC;

    private final Context context;
    private final Settings settings;
    private final StreamServer.PacketSink sink;
    private final StreamServer.Listener listener;

    private HandlerThread cameraThread;
    private Handler handler;
    private CameraDevice camera;
    private CameraCaptureSession session;
    private MediaCodec codec;
    private Surface inputSurface;
    private Thread drainThread;
    private volatile GlRenderer renderer;
    private DeviceOrientation orientation;
    private volatile int appliedOrientation; // the orientation the tracker was last told (settings may lag behind)
    private int sensorOrientation; // needed by the renderer to tell how far to turn the picture

    private volatile boolean switchRequested;
    private volatile boolean restartRequested;
    private volatile boolean closed;
    private volatile boolean clientGone;
    private volatile boolean helloSent;
    private int actualWidth;
    private int actualHeight;
    private int actualFps;
    private long encodedFrames;
    private long encodedBytes;
    private long latencySumUs;
    private long timedFrames;

    CameraEncoder(Context context, Settings settings, StreamServer.PacketSink sink, StreamServer.Listener listener) {
        this.context = context;
        this.settings = settings;
        this.sink = sink;
        this.listener = listener;
    }

    /** Starts the camera and encoder, then blocks until {@code done} returns true. */
    void streamUntil(BooleanSupplier done) throws Exception {
        cameraThread = new HandlerThread("vircam-camera");
        cameraThread.start();
        handler = new Handler(cameraThread.getLooper());

        try {
            CameraManager manager = (CameraManager) context.getSystemService(Context.CAMERA_SERVICE);
            String cameraId = findCamera(manager, settings.facing);
            CameraCharacteristics characteristics = manager.getCameraCharacteristics(cameraId);
            Integer orientationDegrees = characteristics.get(CameraCharacteristics.SENSOR_ORIENTATION);
            sensorOrientation = orientationDegrees == null ? 0 : orientationDegrees;
            // The camera stream is landscape whatever the phone's orientation (the sensor is mounted
            // that way and turned later); a portrait output just means the GL renderer draws the
            // upright picture into a portrait frame.
            Size output = new Size(settings.width, settings.height);
            Size wanted = output.getWidth() >= output.getHeight() ? output : new Size(output.getHeight(), output.getWidth());
            Size cameraSize = chooseSize(characteristics, wanted.getWidth(), wanted.getHeight());
            report("camera " + settings.facingName() + " (" + cameraId + "): sensor orientation " + sensorOrientation
                    + ", stream " + cameraSize.getWidth() + "x" + cameraSize.getHeight());
            Range<Integer> fpsRange = chooseFpsRange(characteristics, settings.fps);
            actualWidth = output.getWidth();
            actualHeight = output.getHeight();
            actualFps = fpsRange.getUpper();

            startEncoder(output, actualFps, settings.bitrateKbps);

            // Rotation (and any portrait output) needs the GL step; without it the camera feeds the
            // encoder directly, which only works for a landscape picture in sensor orientation.
            Surface target = inputSurface;
            GlRenderer gl = new GlRenderer(this::report);
            boolean glReady;
            try {
                glReady = gl.start(inputSurface, cameraSize.getWidth(), cameraSize.getHeight(), output.getWidth(), output.getHeight());
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
                glReady = false;
            }
            if (!glReady && output.getWidth() < output.getHeight()) {
                throw new IOException("GL is unavailable, cannot produce a portrait picture");
            }
            if (glReady) {
                renderer = gl;
                gl.setMirror(settings.mirror);
                target = gl.getInputSurface();
                orientation = new DeviceOrientation(context, handler,
                        degrees -> gl.setUpright(sensorOrientation, settings.isFront(), degrees), this::report);
                orientation.start();
                appliedOrientation = settings.orientation;
                orientation.force(settings.orientation);
            }

            startCamera(manager, cameraId, fpsRange, target);

            listener.onStatus(String.format(Locale.US, "正在推流 %s %dx%d @%d fps，编码器 %s%s",
                    settings.isFront() ? "前置" : "后置", output.getWidth(), output.getHeight(), actualFps,
                    codec.getName(), renderer == null ? "（GL 不可用，未旋转）" : ""));
            // The hello goes out from the drain thread once the encoder has announced its output format.

            while (!done.getAsBoolean() && !closed && !clientGone) {
                Thread.sleep(50);
            }
        } finally {
            close();
        }
    }

    /**
     * Applies new settings: a different camera or encoder configuration ends this stream (the server
     * restarts it), mirroring alone is applied to the next frame.
     */
    void apply(Settings next) {
        if (closed) {
            return;
        }
        if (next.facing != settings.facing) {
            switchRequested = true;
        } else if (!next.sameVideo(settings)) {
            restartRequested = true;
        }
        GlRenderer gl = renderer;
        if (gl != null) {
            gl.setMirror(next.mirror);
        }
        DeviceOrientation tracker = orientation;
        if (tracker != null && next.orientation != appliedOrientation) {
            appliedOrientation = next.orientation;
            tracker.force(next.orientation);
        }
    }

    boolean isSwitchRequested() {
        return switchRequested;
    }

    boolean isRestartRequested() {
        return restartRequested;
    }

    /**
     * A diagnostic line: logged, and also sent to the PC while a client is connected. The PC logs it;
     * logcat is not reliably readable on every phone (some throttle app logs heavily).
     */
    private void report(String text) {
        Log.i("VirCam", text);
        try {
            sink.writeText(StreamServer.TYPE_CONTROL, new JSONObject().put("event", "log").put("text", text).toString());
        } catch (IOException | JSONException ignored) {
            // the client is gone; the next frame write ends the stream
        }
    }

    /** Requests a new IDR frame from the encoder (the PC asks for one right after it connects). */
    void requestKeyframe() {
        Handler target = handler;
        if (target != null) {
            target.post(() -> {
                MediaCodec running = codec; // still null until startEncoder() has run
                if (running == null) {
                    return;
                }
                try {
                    Bundle request = new Bundle();
                    request.putInt(MediaCodec.PARAMETER_KEY_REQUEST_SYNC_FRAME, 0);
                    running.setParameters(request);
                } catch (IllegalStateException ignored) {
                    // codec already stopped
                }
            });
        }
    }

    @Override
    public synchronized void close() {
        if (closed) {
            return;
        }
        closed = true;
        if (session != null) {
            try {
                session.stopRepeating();
            } catch (Exception ignored) {
                // session already closed
            }
        }
        try {
            if (camera != null) {
                camera.close();
            }
        } catch (Exception ignored) {
            // already closed
        }
        try {
            if (session != null) {
                session.close();
            }
        } catch (Exception ignored) {
            // already closed
        }
        if (orientation != null) {
            orientation.stop();
        }
        GlRenderer gl = renderer;
        if (gl != null) {
            gl.stop(); // releases the camera surface and the EGL window on the encoder's input surface
            renderer = null;
        }
        try {
            if (codec != null) {
                codec.stop();
            }
        } catch (Exception ignored) {
            // the drain thread may be inside dequeueOutputBuffer
        }
        Thread drain = drainThread;
        if (drain != null) {
            try {
                drain.join(1000);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
        try {
            if (codec != null) {
                codec.release();
            }
        } catch (Exception ignored) {
            // already released
        }
        if (inputSurface != null) {
            inputSurface.release();
        }
        if (cameraThread != null) {
            cameraThread.quitSafely();
        }
    }

    // ---- camera ---------------------------------------------------------------------------------

    private static String findCamera(CameraManager manager, int facing) throws Exception {
        for (String id : manager.getCameraIdList()) {
            Integer lensFacing = manager.getCameraCharacteristics(id).get(CameraCharacteristics.LENS_FACING);
            if (lensFacing != null && lensFacing == facing) {
                return id;
            }
        }
        throw new IOException("no camera with facing " + facing);
    }

    /**
     * The camera output size for a requested encode size: the exact size if offered, otherwise the
     * closest one with the same aspect ratio (preferring not to exceed the request).
     */
    static Size chooseSize(CameraCharacteristics characteristics, int width, int height) {
        StreamConfigurationMap map = characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        Size[] sizes = map.getOutputSizes(SurfaceTexture.class);
        Size requested = new Size(width, height);
        for (Size size : sizes) {
            if (size.equals(requested)) {
                return size;
            }
        }
        double aspect = (double) width / height;
        Size largestWithin = null;   // same aspect ratio, not bigger than requested
        Size smallestOver = null;    // same aspect ratio, everything is bigger than requested
        for (Size size : sizes) {
            if (Math.abs(size.getWidth() / (double) size.getHeight() - aspect) >= 0.02) {
                continue;
            }
            boolean within = size.getWidth() <= width && size.getHeight() <= height;
            if (within && (largestWithin == null || size.getWidth() > largestWithin.getWidth())) {
                largestWithin = size;
            } else if (!within && (smallestOver == null || size.getWidth() < smallestOver.getWidth())) {
                smallestOver = size;
            }
        }
        if (largestWithin != null) {
            return largestWithin;
        }
        if (smallestOver != null) {
            return smallestOver;
        }
        Size best = null; // a different aspect ratio altogether: the largest up to 1080p-wide
        for (Size size : sizes) {
            if (size.getWidth() <= 1920 && (best == null || size.getWidth() > best.getWidth())) {
                best = size;
            }
        }
        return best != null ? best : sizes[0];
    }

    /** The AE range with the highest fixed rate that does not exceed {@code fps}. */
    private static Range<Integer> chooseFpsRange(CameraCharacteristics characteristics, int fps) {
        Range<Integer> best = null;
        for (Range<Integer> range : characteristics.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES)) {
            if (range.getUpper() > fps) {
                continue;
            }
            if (best == null || range.getUpper() > best.getUpper()
                    || (range.getUpper().equals(best.getUpper()) && range.getLower() > best.getLower())) {
                best = range;
            }
        }
        return best != null ? best : Range.create(15, 30);
    }

    @SuppressLint("MissingPermission")
    private void startCamera(CameraManager manager, String cameraId, Range<Integer> fpsRange, Surface target)
            throws Exception {
        CountDownLatch ready = new CountDownLatch(1);
        AtomicReference<Exception> failure = new AtomicReference<>();

        CameraCaptureSession.StateCallback sessionCallback = new CameraCaptureSession.StateCallback() {
            @Override
            public void onConfigured(CameraCaptureSession configured) {
                session = configured;
                try {
                    CaptureRequest.Builder request = camera.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
                    request.addTarget(target);
                    request.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, fpsRange);
                    request.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO);
                    configured.setRepeatingRequest(request.build(), null, handler);
                } catch (Exception e) {
                    failure.set(e);
                }
                ready.countDown();
            }

            @Override
            public void onConfigureFailed(CameraCaptureSession failed) {
                failure.set(new IOException("camera session configuration failed"));
                ready.countDown();
            }
        };

        manager.openCamera(cameraId, new CameraDevice.StateCallback() {
            @Override
            public void onOpened(CameraDevice device) {
                camera = device;
                try {
                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.P) {
                        SessionConfiguration config = new SessionConfiguration(SessionConfiguration.SESSION_REGULAR,
                                Collections.singletonList(new OutputConfiguration(target)),
                                command -> handler.post(command), sessionCallback);
                        device.createCaptureSession(config);
                    } else {
                        device.createCaptureSession(Collections.singletonList(target), sessionCallback, handler);
                    }
                } catch (Exception e) {
                    failure.set(e);
                    ready.countDown();
                }
            }

            @Override
            public void onDisconnected(CameraDevice device) {
                failure.compareAndSet(null, new IOException("camera disconnected (is the VirCam service running?)"));
                device.close();
                camera = null;
                ready.countDown();
            }

            @Override
            public void onError(CameraDevice device, int error) {
                failure.compareAndSet(null, new IOException("camera error " + error));
                device.close();
                camera = null;
                ready.countDown();
            }
        }, handler);

        if (!ready.await(5, TimeUnit.SECONDS)) {
            throw new IOException("camera session timed out");
        }
        Exception problem = failure.get();
        if (problem != null) {
            throw problem;
        }
    }

    // ---- encoder --------------------------------------------------------------------------------

    private void startEncoder(Size size, int fps, int bitrateKbps) throws IOException {
        MediaFormat format = baseFormat(size, fps, bitrateKbps);
        try {
            MediaCodecInfo info = findEncoder(size, fps);
            format = lowLatencyFormat(format);
            codec = MediaCodec.createByCodecName(info.getName());
            codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        } catch (IllegalArgumentException | IllegalStateException e) {
            // Fall back to the platform default encoder with the base format only.
            releaseCodec();
            codec = MediaCodec.createEncoderByType(MIME_AVC);
            codec.configure(baseFormat(size, fps, bitrateKbps), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        }
        inputSurface = codec.createInputSurface();
        codec.start();
        drainThread = new Thread(this::drainEncoder, "vircam-encoder");
        drainThread.start();
    }

    static int defaultBitrateKbps(int width) {
        return width >= 1920 ? 8_000 : width >= 1280 ? 4_000 : 1_500;
    }

    private static MediaFormat baseFormat(Size size, int fps, int bitrateKbps) {
        MediaFormat format = MediaFormat.createVideoFormat(MIME_AVC, size.getWidth(), size.getHeight());
        format.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
        format.setInteger(MediaFormat.KEY_BIT_RATE,
                (bitrateKbps > 0 ? bitrateKbps : defaultBitrateKbps(size.getWidth())) * 1000);
        format.setInteger(MediaFormat.KEY_FRAME_RATE, fps);
        format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        format.setInteger(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 1_000_000 / fps);
        // Full-range BT.601 like the camera's own output (and like the pre-GL pipeline); the hello tells the PC what
        // the encoder actually produced, in case a device ignores these hints.
        format.setInteger(MediaFormat.KEY_COLOR_RANGE, MediaFormat.COLOR_RANGE_FULL);
        format.setInteger(MediaFormat.KEY_COLOR_STANDARD, MediaFormat.COLOR_STANDARD_BT601_NTSC);
        format.setInteger(MediaFormat.KEY_COLOR_TRANSFER, MediaFormat.COLOR_TRANSFER_SDR_VIDEO);
        return format;
    }

    private static MediaFormat lowLatencyFormat(MediaFormat format) {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
            format.setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0);
            format.setInteger(MediaFormat.KEY_PREPEND_HEADER_TO_SYNC_FRAMES, 1);
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            format.setInteger(MediaFormat.KEY_LOW_LATENCY, 1);
        }
        return format;
    }

    /** Picks a hardware H.264 encoder that supports {@code size} at {@code fps}; falls back to any encoder that does. */
    private static MediaCodecInfo findEncoder(Size size, int fps) {
        MediaCodecInfo fallback = null;
        for (MediaCodecInfo info : new MediaCodecList(MediaCodecList.REGULAR_CODECS).getCodecInfos()) {
            if (!info.isEncoder()) {
                continue;
            }
            for (String type : info.getSupportedTypes()) {
                if (!MIME_AVC.equalsIgnoreCase(type)) {
                    continue;
                }
                MediaCodecInfo.VideoCapabilities caps = info.getCapabilitiesForType(type).getVideoCapabilities();
                if (caps == null || !caps.areSizeAndRateSupported(size.getWidth(), size.getHeight(), fps)) {
                    continue;
                }
                boolean hardware = Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q
                        ? info.isHardwareAccelerated()
                        : !info.getName().startsWith("OMX.google.");
                if (hardware) {
                    return info;
                }
                if (fallback == null) {
                    fallback = info;
                }
            }
        }
        if (fallback == null) {
            throw new IllegalArgumentException("no H.264 encoder supports " + size.getWidth() + "x" + size.getHeight()
                    + " @" + fps);
        }
        return fallback;
    }

    private void releaseCodec() {
        try {
            if (codec != null) {
                codec.release();
            }
        } catch (Exception ignored) {
            // nothing to release
        }
        codec = null;
    }

    private void sendHello(MediaFormat outputFormat) throws IOException, JSONException {
        if (helloSent) {
            return;
        }
        helloSent = true;
        sink.writeText(StreamServer.TYPE_CONTROL, new JSONObject()
                .put("event", "hello")
                .put("width", actualWidth)
                .put("height", actualHeight)
                .put("fps", actualFps)
                .put("encoder", codec.getName())
                .put("facing", settings.facingName())
                .put("mirror", settings.mirror)
                .put("orientation", settings.orientation)
                .put("bitrateKbps", settings.bitrateKbps)
                // What we asked the encoder for (the output format's own report is unreliable on some
                // encoders); the PC reads the real value from the SPS VUI when the stream carries one.
                .put("colorFlags", StreamServer.COLOR_FULL_RANGE)
                .toString());
    }

    private void drainEncoder() {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        byte[] packet = new byte[256 * 1024];
        long lastReport = System.nanoTime();
        MediaCodec running = codec;
        while (!closed) {
            int index;
            try {
                index = running.dequeueOutputBuffer(info, 10_000);
            } catch (IllegalStateException e) {
                break; // codec stopped by close()
            }
            if (index == MediaCodec.INFO_TRY_AGAIN_LATER) {
                continue;
            }
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                MediaFormat outputFormat = running.getOutputFormat();
                Log.i("VirCam", "encoder output: " + outputFormat);
                listener.onStatus("编码器已就绪：" + running.getName());
                try {
                    sendHello(outputFormat);
                } catch (IOException | JSONException e) {
                    clientGone = true;
                    break;
                }
                continue;
            }
            if (index < 0) {
                continue;
            }
            ByteBuffer buffer = running.getOutputBuffer(index);
            if (buffer != null && info.size > 0) {
                if (info.size > packet.length) {
                    packet = new byte[info.size];
                }
                buffer.position(info.offset);
                buffer.limit(info.offset + info.size);
                buffer.get(packet, 0, info.size);
                boolean config = (info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0;
                int type = config ? StreamServer.TYPE_VIDEO_CONFIG : StreamServer.TYPE_VIDEO_FRAME;
                int flags = (info.flags & MediaCodec.BUFFER_FLAG_SYNC_FRAME) != 0 ? StreamServer.FLAG_KEYFRAME : 0;
                try {
                    if (!helloSent) {
                        sendHello(running.getOutputFormat()); // encoder did not announce its format first
                    }
                    sink.write(type, flags, info.presentationTimeUs, packet, info.size);
                    encodedFrames++;
                    encodedBytes += info.size;
                    if (!config) {
                        // presentationTimeUs is the camera's sensor timestamp on the System.nanoTime() clock.
                        latencySumUs += Math.max(0, System.nanoTime() / 1000 - info.presentationTimeUs);
                        timedFrames++;
                    }
                } catch (IOException | JSONException e) {
                    clientGone = true; // the PC client went away
                    running.releaseOutputBuffer(index, false);
                    break;
                }
            }
            running.releaseOutputBuffer(index, false);

            long now = System.nanoTime();
            if (now - lastReport >= 1_000_000_000L) {
                listener.onStatus(String.format(Locale.US, "已发送 %d 帧，%.1f fps，%.2f Mbps，采集到发送 %.1f ms",
                        encodedFrames, encodedFrames * 1_000_000_000.0 / (now - lastReport),
                        encodedBytes * 8.0 * 1000.0 / (now - lastReport),
                        timedFrames == 0 ? 0.0 : latencySumUs / 1000.0 / timedFrames));
                encodedFrames = 0;
                encodedBytes = 0;
                latencySumUs = 0;
                timedFrames = 0;
                lastReport = now;
            }
        }
    }
}
