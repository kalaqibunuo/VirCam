package com.vircam.android;

import android.content.Context;
import android.hardware.Sensor;
import android.hardware.SensorEvent;
import android.hardware.SensorEventListener;
import android.hardware.SensorManager;
import android.os.Handler;

import java.util.Locale;
import java.util.function.Consumer;

/**
 * Tracks how far the device has been turned clockwise from its natural (upright) orientation:
 * 0 = upright, 90 = top pointing right, 180 = upside down, 270 = top pointing left.
 *
 * <p>Reads the accelerometer directly: at rest it reports the reaction to gravity, i.e. the
 * world's "up" in device coordinates (x right, y toward the top of the device, z out of the
 * screen). Lying flat gives no answer, in which case the last known orientation is kept (and
 * before any reading, {@link #DEFAULT_DEGREES}). Every decision is reported to {@code diagnostics},
 * which logs it locally and on the PC.
 */
final class DeviceOrientation implements SensorEventListener {
    /** Used until the first reading, and whenever the phone lies flat: upright, as a phone on a stand usually is. */
    static final int DEFAULT_DEGREES = 0;

    interface Listener {
        void onDeviceDegreesChanged(int degrees);
    }

    /** Below this horizontal gravity component (m/s^2) the phone counts as lying flat. */
    private static final float FLAT_THRESHOLD = 2.0f;
    /** A new quadrant is only adopted at least this far (degrees) from its centre, giving 30 degrees of hysteresis. */
    private static final float MAX_DEVIATION = 60f;

    private final SensorManager manager;
    private final Listener listener;
    private final Handler handler;
    private final Consumer<String> diagnostics;
    private final float[] smoothed = new float[3];
    private boolean primed;
    private boolean flat;
    private int degrees = DEFAULT_DEGREES;
    private int forced = -1;
    private int loggedAngle = Integer.MIN_VALUE;

    DeviceOrientation(Context context, Handler handler, Listener listener, Consumer<String> diagnostics) {
        manager = (SensorManager) context.getSystemService(Context.SENSOR_SERVICE);
        this.handler = handler;
        this.listener = listener;
        this.diagnostics = diagnostics;
    }

    int getDegrees() {
        return forced >= 0 ? forced : degrees;
    }

    /** Pins the orientation (0/90/180/270) or returns to the sensor with -1; always reports the result. */
    void force(int value) {
        forced = value == Settings.ORIENTATION_AUTO ? -1 : Settings.normalizeOrientation(value);
        diagnostics.accept("device orientation " + (forced < 0 ? "follows the sensor (" + degrees + ")" : "forced to " + forced));
        listener.onDeviceDegreesChanged(getDegrees());
    }

    void start() {
        Sensor accelerometer = manager == null ? null : manager.getDefaultSensor(Sensor.TYPE_ACCELEROMETER);
        if (accelerometer != null) {
            manager.registerListener(this, accelerometer, SensorManager.SENSOR_DELAY_UI, handler);
        } else {
            diagnostics.accept("no accelerometer: keeping device orientation " + degrees);
        }
    }

    void stop() {
        if (manager != null) {
            manager.unregisterListener(this);
        }
    }

    @Override
    public void onSensorChanged(SensorEvent event) {
        if (event.sensor.getType() != Sensor.TYPE_ACCELEROMETER) {
            return;
        }
        float[] values = event.values;
        if (!primed) {
            System.arraycopy(values, 0, smoothed, 0, 3);
            primed = true;
        } else {
            for (int i = 0; i < 3; i++) {
                smoothed[i] = smoothed[i] * 0.7f + values[i] * 0.3f;
            }
        }
        float horizontal = (float) Math.hypot(smoothed[0], smoothed[1]);
        if (horizontal < FLAT_THRESHOLD) {
            if (!flat) {
                flat = true;
                diagnostics.accept("device lies flat: keeping " + degrees);
            }
            return; // flat: no way to tell, keep what we had
        }
        flat = false;
        // up vector u = (-sin d, cos d) in device x/y
        int angle = (int) Math.toDegrees(Math.atan2(-smoothed[0], smoothed[1]));
        angle = ((angle % 360) + 360) % 360;
        if (loggedAngle == Integer.MIN_VALUE || Math.abs(angle - loggedAngle) >= 5) {
            // Also reported as the phone comes to rest, so the settled pose is on record.
            loggedAngle = angle;
            diagnostics.accept(String.format(Locale.US, "device at %d degrees clockwise (up vector %.1f %.1f %.1f)", angle,
                    smoothed[0], smoothed[1], smoothed[2]));
        }
        int candidate = Math.round(angle / 90f) * 90 % 360;
        float deviation = Math.abs(((angle - candidate + 540) % 360) - 180);
        if (deviation > MAX_DEVIATION || candidate == degrees) {
            return;
        }
        degrees = candidate;
        diagnostics.accept("device turned " + degrees + " degrees clockwise");
        if (forced < 0) {
            listener.onDeviceDegreesChanged(degrees);
        }
    }

    @Override
    public void onAccuracyChanged(Sensor sensor, int accuracy) {
        // not needed
    }
}
