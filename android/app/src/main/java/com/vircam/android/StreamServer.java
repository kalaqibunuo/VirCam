package com.vircam.android;

import android.content.Context;
import android.net.LocalServerSocket;
import android.net.LocalSocket;
import android.util.Log;

import org.json.JSONException;
import org.json.JSONObject;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.Closeable;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Accepts one client at a time on an abstract Unix socket (reached from the PC through
 * {@code adb forward tcp:<port> localabstract:<name>}) and streams the camera to it.
 *
 * <p>Wire format (little-endian), shared with {@code pc/common/protocol.h}: every packet is
 * {@code u32 magic 'VCV1' | u32 payload length | i64 timestamp (microseconds) | u8 type | u8 flags | u16 reserved}
 * followed by the payload. The PC sends Ping and control (JSON) packets back on the same connection:
 * {@code keyframe}, {@code camera {facing}} and {@code settings {facing, width, height, fps, bitrateKbps, mirror}}.
 */
final class StreamServer implements Runnable {
    static final int MAGIC = 0x56435631;
    static final int HEADER_SIZE = 20;
    static final int MAX_PAYLOAD = 16 * 1024 * 1024;
    static final byte TYPE_VIDEO_CONFIG = 0;
    static final byte TYPE_VIDEO_FRAME = 1;
    static final byte TYPE_CONTROL = 2;
    static final byte TYPE_PING = 3;
    static final byte TYPE_PONG = 4;
    static final int FLAG_KEYFRAME = 1;
    /** Stream colour coding reported in the hello; same values as frame_wire::kColorFullRange / kColorBt709. */
    static final int COLOR_FULL_RANGE = 1;
    static final int COLOR_BT709 = 2;
    static final String DEFAULT_SOCKET_NAME = "vircam";

    interface Listener {
        void onStatus(String status);

        /** A PC client connected or went away (called on the server thread). */
        default void onClient(boolean connected) {
        }
    }

    private static final String TAG = "VirCam";

    private final Context context;
    private final String socketName;
    private final Listener listener;

    private volatile Settings settings;
    private LocalServerSocket serverSocket;
    private volatile CameraEncoder encoder;
    private volatile boolean stopped;
    private Thread thread;

    StreamServer(Context context, String socketName, Listener listener) {
        this.context = context;
        this.socketName = socketName;
        this.listener = listener;
        settings = Settings.load(context);
    }

    void start() {
        thread = new Thread(this, "vircam-server");
        thread.start();
    }

    void stop() {
        stopped = true;
        closeQuietly(serverSocket); // unblocks accept()
        CameraEncoder current = encoder;
        if (current != null) {
            current.close();
        }
        if (thread != null) {
            try {
                thread.join(2000);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
    }

    Settings getSettings() {
        return settings;
    }

    /** Applies new settings (from the PC or the phone's own UI), remembers them and restarts the stream if needed. */
    void applySettings(Settings next) {
        settings = next;
        next.save(context);
        CameraEncoder current = encoder;
        if (current != null) {
            current.apply(next);
        }
        Log.i(TAG, "settings: " + next.facingName() + " " + next.width + "x" + next.height + " @" + next.fps
                + (next.bitrateKbps > 0 ? " " + next.bitrateKbps + " kbps" : "") + (next.mirror ? " mirrored" : ""));
    }

    void switchCamera() {
        applySettings(settings.withFacing(settings.isFront()
                ? android.hardware.camera2.CameraCharacteristics.LENS_FACING_BACK
                : android.hardware.camera2.CameraCharacteristics.LENS_FACING_FRONT));
    }

    void requestKeyframe() {
        CameraEncoder current = encoder;
        if (current != null) {
            current.requestKeyframe();
        }
    }

    @Override
    public void run() {
        try {
            serverSocket = new LocalServerSocket(socketName);
        } catch (IOException e) {
            listener.onStatus("cannot listen on localabstract:" + socketName + ": " + e);
            return;
        }
        listener.onStatus("listening on localabstract:" + socketName + " (waiting for the PC client)");

        while (!stopped) {
            LocalSocket client;
            try {
                client = serverSocket.accept();
            } catch (IOException e) {
                break; // closed by stop(), or a transient accept failure
            }
            listener.onClient(true);
            try {
                serve(client);
            } catch (Exception e) {
                Log.i(TAG, "session ended: " + e);
            } finally {
                closeQuietly(client);
                listener.onClient(false);
                listener.onStatus("client disconnected (listening on localabstract:" + socketName + ")");
            }
        }
        closeQuietly(serverSocket);
    }

    private void serve(LocalSocket client) throws Exception {
        listener.onStatus("client connected");
        AtomicBoolean clientClosed = new AtomicBoolean(false);
        PacketSink sink = new PacketSink(new BufferedOutputStream(client.getOutputStream(), 256 * 1024));
        InputStream commands = new BufferedInputStream(client.getInputStream());
        Thread reader = new Thread(() -> {
            try {
                readCommands(commands, sink, clientClosed);
            } catch (IOException e) {
                // protocol error or closed socket: the session ends either way
            } finally {
                clientClosed.set(true);
            }
        }, "vircam-client-reader");
        reader.setDaemon(true);
        reader.start();

        try {
            while (!stopped && !clientClosed.get()) {
                // Settings may change while the encoder runs; a camera switch or encoder restart ends
                // this encoder and the loop starts a new one with the current values.
                CameraEncoder current = new CameraEncoder(context, settings, sink, listener);
                encoder = current;
                current.streamUntil(() -> stopped || clientClosed.get() || current.isSwitchRequested()
                        || current.isRestartRequested());
                if (!current.isSwitchRequested() && !current.isRestartRequested()) {
                    break;
                }
                listener.onStatus("restarting the stream: " + settings.facingName() + " " + settings.width + "x"
                        + settings.height + " @" + settings.fps);
            }
        } finally {
            encoder = null;
            closeQuietly(sink);
        }
    }

    private void readCommands(InputStream in, PacketSink sink, AtomicBoolean clientClosed) throws IOException {
        byte[] header = new byte[HEADER_SIZE];
        while (!stopped) {
            readFully(in, header, HEADER_SIZE);
            ByteBuffer fields = ByteBuffer.wrap(header).order(ByteOrder.LITTLE_ENDIAN);
            if (fields.getInt() != MAGIC) {
                throw new IOException("bad packet magic");
            }
            int length = fields.getInt();
            long timestampUs = fields.getLong();
            int type = fields.get() & 0xFF;
            int flags = fields.get() & 0xFF;
            if (length < 0 || length > MAX_PAYLOAD) {
                throw new IOException("bad packet length " + length);
            }
            byte[] payload = new byte[length];
            readFully(in, payload, length);

            switch (type) {
                case TYPE_PING:
                    // Echo the PC's timestamp so it can align both clocks; our timestamp is taken right here.
                    sink.write(TYPE_PONG, 0, System.nanoTime() / 1000, payload, length);
                    break;
                case TYPE_CONTROL:
                    try {
                        handleControl(new JSONObject(new String(payload, StandardCharsets.UTF_8)));
                    } catch (JSONException e) {
                        Log.i(TAG, "malformed control message: " + e);
                    }
                    break;
                default:
                    break;
            }
        }
    }

    private void handleControl(JSONObject command) throws JSONException {
        String cmd = command.optString("cmd");
        if ("keyframe".equals(cmd)) {
            requestKeyframe();
        } else if ("camera".equals(cmd)) {
            boolean front = "front".equals(command.optString("facing"));
            applySettings(settings.withFacing(front
                    ? android.hardware.camera2.CameraCharacteristics.LENS_FACING_FRONT
                    : android.hardware.camera2.CameraCharacteristics.LENS_FACING_BACK));
        } else if ("settings".equals(cmd)) {
            applySettings(Settings.parse(command, settings));
        } else {
            Log.i(TAG, "unknown command: " + command);
        }
    }

    private static void readFully(InputStream in, byte[] buffer, int length) throws IOException {
        int offset = 0;
        while (offset < length) {
            int read = in.read(buffer, offset, length - offset);
            if (read < 0) {
                throw new IOException("client closed the connection");
            }
            offset += read;
        }
    }

    static void closeQuietly(Closeable closeable) {
        if (closeable != null) {
            try {
                closeable.close();
            } catch (IOException ignored) {
                // nothing useful to do
            }
        }
    }

    /** Serialized writer for framed packets; every packet is flushed immediately. */
    static final class PacketSink implements Closeable {
        private final BufferedOutputStream out;
        private final ByteBuffer header = ByteBuffer.allocate(HEADER_SIZE).order(ByteOrder.LITTLE_ENDIAN);

        PacketSink(BufferedOutputStream out) {
            this.out = out;
        }

        synchronized void write(int type, int flags, long timestampUs, byte[] payload, int length) throws IOException {
            header.clear();
            header.putInt(MAGIC);
            header.putInt(length);
            header.putLong(timestampUs);
            header.put((byte) type);
            header.put((byte) flags);
            header.putShort((short) 0);
            out.write(header.array());
            if (length > 0) {
                out.write(payload, 0, length);
            }
            out.flush();
        }

        void writeText(int type, String text) throws IOException {
            byte[] payload = text.getBytes(StandardCharsets.UTF_8);
            write(type, 0, 0, payload, payload.length);
        }

        @Override
        public void close() throws IOException {
            out.close();
        }
    }
}
