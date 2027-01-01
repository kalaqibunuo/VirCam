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
import android.util.Range;
import android.util.Size;
import android.view.Surface;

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
 * Streams one camera as framed H.264 packets: camera surface -> hardware encoder -> {@link StreamServer.PacketSink}.
 */
final class CameraEncoder implements Closeable {
    /** Preferred sizes, most preferred first. */
    private static final Size[] PREFERRED_SIZES = {
            new Size(1920, 1080), new Size(1280, 720), new Size(640, 480),
    };
    private static final int FPS = 30;
    private static final String MIME_AVC = MediaFormat.MIMETYPE_VIDEO_AVC;

    private final Context context;
    private final StreamServer.PacketSink sink;
    private final StreamServer.Listener listener;

    private HandlerThread cameraThread;
    private Handler handler;
    private CameraDevice camera;
    private CameraCaptureSession session;
    private MediaCodec codec;
    private Surface inputSurface;
    private Thread drainThread;

    private volatile int facing;
    private volatile boolean switchRequested;
    private volatile boolean closed;
    private volatile boolean clientGone;
    private long encodedFrames;
    private long encodedBytes;
    private long latencySumUs;
    private long timedFrames;

    CameraEncoder(Context context, int facing, StreamServer.PacketSink sink, StreamServer.Listener listener) {
        this.context = context;
        this.facing = facing;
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
            String cameraId = findCamera(manager, facing);
            CameraCharacteristics characteristics = manager.getCameraCharacteristics(cameraId);
            Size size = chooseSize(characteristics);
            Range<Integer> fpsRange = chooseFpsRange(characteristics);

            startEncoder(size);
            startCamera(manager, cameraId, fpsRange);

            listener.onStatus(String.format(Locale.US, "streaming %s %dx%d @%d fps via %s",
                    facing == CameraCharacteristics.LENS_FACING_BACK ? "back" : "front",
                    size.getWidth(), size.getHeight(), fpsRange.getUpper(), codec.getName()));
            sink.writeText(StreamServer.TYPE_CONTROL, new JSONObject()
                    .put("event", "hello")
                    .put("width", size.getWidth())
                    .put("height", size.getHeight())
                    .put("fps", fpsRange.getUpper())
                    .put("encoder", codec.getName())
                    .put("facing", facing == CameraCharacteristics.LENS_FACING_BACK ? "back" : "front")
                    .toString());

            while (!done.getAsBoolean() && !closed && !clientGone) {
                Thread.sleep(50);
            }
        } finally {
            close();
        }
    }

    int getFacing() {
        return facing;
    }

    boolean isSwitchRequested() {
        return switchRequested;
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

    /** Stops this encoder so the server can restart it with the other camera. */
    void requestSwitch(int newFacing) {
        facing = newFacing;
        switchRequested = true;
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

    private static Size chooseSize(CameraCharacteristics characteristics) {
        StreamConfigurationMap map = characteristics.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        Size[] cameraSizes = map.getOutputSizes(SurfaceTexture.class);
        for (Size preferred : PREFERRED_SIZES) {
            for (Size size : cameraSizes) {
                if (size.equals(preferred)) {
                    return preferred;
                }
            }
        }
        Size best = cameraSizes[0];
        for (Size size : cameraSizes) {
            if (size.getWidth() <= 1920 && size.getWidth() > best.getWidth()) {
                best = size;
            }
        }
        return best;
    }

    private static Range<Integer> chooseFpsRange(CameraCharacteristics characteristics) {
        Range<Integer> best = null;
        for (Range<Integer> range : characteristics.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES)) {
            if (range.getUpper() > FPS) {
                continue;
            }
            if (best == null || range.getUpper() > best.getUpper()
                    || (range.getUpper().equals(best.getUpper()) && range.getLower() > best.getLower())) {
                best = range;
            }
        }
        return best;
    }

    @SuppressLint("MissingPermission")
    private void startCamera(CameraManager manager, String cameraId, Range<Integer> fpsRange) throws Exception {
        CountDownLatch ready = new CountDownLatch(1);
        AtomicReference<Exception> failure = new AtomicReference<>();

        CameraCaptureSession.StateCallback sessionCallback = new CameraCaptureSession.StateCallback() {
            @Override
            public void onConfigured(CameraCaptureSession configured) {
                session = configured;
                try {
                    CaptureRequest.Builder request = camera.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
                    request.addTarget(inputSurface);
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
                                Collections.singletonList(new OutputConfiguration(inputSurface)),
                                command -> handler.post(command), sessionCallback);
                        device.createCaptureSession(config);
                    } else {
                        device.createCaptureSession(Collections.singletonList(inputSurface), sessionCallback, handler);
                    }
                } catch (Exception e) {
                    failure.set(e);
                    ready.countDown();
                }
            }

            @Override
            public void onDisconnected(CameraDevice device) {
                failure.compareAndSet(null, new IOException("camera disconnected (is the app in the foreground?)"));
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

    private void startEncoder(Size size) throws IOException {
        MediaFormat format = baseFormat(size);
        try {
            MediaCodecInfo info = findEncoder(size);
            format = lowLatencyFormat(format);
            codec = MediaCodec.createByCodecName(info.getName());
            codec.configure(format, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        } catch (IllegalArgumentException | IllegalStateException e) {
            // Fall back to the platform default encoder with the base format only.
            releaseCodec();
            codec = MediaCodec.createEncoderByType(MIME_AVC);
            codec.configure(baseFormat(size), null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        }
        inputSurface = codec.createInputSurface();
        codec.start();
        drainThread = new Thread(this::drainEncoder, "vircam-encoder");
        drainThread.start();
    }

    private static MediaFormat baseFormat(Size size) {
        MediaFormat format = MediaFormat.createVideoFormat(MIME_AVC, size.getWidth(), size.getHeight());
        format.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
        format.setInteger(MediaFormat.KEY_BIT_RATE, size.getWidth() >= 1920 ? 8_000_000 : 4_000_000);
        format.setInteger(MediaFormat.KEY_FRAME_RATE, FPS);
        format.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        format.setInteger(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 1_000_000 / FPS);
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

    /** Picks a hardware H.264 encoder that supports {@code size}; falls back to any encoder that does. */
    private static MediaCodecInfo findEncoder(Size size) {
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
                if (caps == null || !caps.areSizeAndRateSupported(size.getWidth(), size.getHeight(), FPS)) {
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
            throw new IllegalArgumentException("no H.264 encoder supports " + size.getWidth() + "x" + size.getHeight());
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

    private void drainEncoder() {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        byte[] packet = new byte[256 * 1024];
        long lastReport = System.nanoTime();
        while (!closed) {
            int index;
            try {
                index = codec.dequeueOutputBuffer(info, 10_000);
            } catch (IllegalStateException e) {
                break; // codec stopped by close()
            }
            if (index == MediaCodec.INFO_TRY_AGAIN_LATER) {
                continue;
            }
            if (index == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                listener.onStatus("encoder output: " + codec.getOutputFormat());
                continue;
            }
            if (index < 0) {
                continue;
            }
            ByteBuffer buffer = codec.getOutputBuffer(index);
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
                    sink.write(type, flags, info.presentationTimeUs, packet, info.size);
                    encodedFrames++;
                    encodedBytes += info.size;
                    if (!config) {
                        // presentationTimeUs is the camera's sensor timestamp on the System.nanoTime() clock.
                        latencySumUs += Math.max(0, System.nanoTime() / 1000 - info.presentationTimeUs);
                        timedFrames++;
                    }
                } catch (IOException e) {
                    clientGone = true; // the PC client went away
                    codec.releaseOutputBuffer(index, false);
                    break;
                }
            }
            codec.releaseOutputBuffer(index, false);

            long now = System.nanoTime();
            if (now - lastReport >= 1_000_000_000L) {
                listener.onStatus(String.format(Locale.US, "sent %d frames, %.1f fps, %.2f Mbps, capture->sent %.1f ms",
                        encodedFrames, encodedFrames * 1_000_000_000.0 / (now - lastReport),
                        encodedBytes * 8.0 / (now - lastReport) / 1000.0,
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
