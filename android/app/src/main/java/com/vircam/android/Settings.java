package com.vircam.android;

import android.content.Context;
import android.content.SharedPreferences;
import android.hardware.camera2.CameraCharacteristics;

import org.json.JSONException;
import org.json.JSONObject;

/**
 * What the phone streams: which camera, picture size, frame rate, bit rate, mirroring and the
 * orientation to assume. Immutable; {@link #load} and {@link #save} keep the last values so a
 * reconnect (or the next day's session) starts with the same setup.
 */
final class Settings {
    static final int DEFAULT_WIDTH = 1920;
    static final int DEFAULT_HEIGHT = 1080;
    static final int DEFAULT_FPS = 30;
    /** Follow the accelerometer; otherwise 0/90/180/270 = how far the phone is turned clockwise from upright. */
    static final int ORIENTATION_AUTO = -1;
    static final Settings DEFAULT = new Settings(CameraCharacteristics.LENS_FACING_BACK,
            DEFAULT_WIDTH, DEFAULT_HEIGHT, DEFAULT_FPS, 0, false, ORIENTATION_AUTO);

    final int facing;        // CameraCharacteristics.LENS_FACING_*
    final int width;
    final int height;
    final int fps;
    final int bitrateKbps;   // 0 = let the encoder pick a default for the size
    final boolean mirror;
    final int orientation;   // ORIENTATION_AUTO or 0/90/180/270

    Settings(int facing, int width, int height, int fps, int bitrateKbps, boolean mirror, int orientation) {
        this.facing = facing;
        this.width = width;
        this.height = height;
        this.fps = fps;
        this.bitrateKbps = bitrateKbps;
        this.mirror = mirror;
        this.orientation = normalizeOrientation(orientation);
    }

    Settings withFacing(int value) {
        return new Settings(value, width, height, fps, bitrateKbps, mirror, orientation);
    }

    /** Same encoder configuration (camera, mirroring and orientation aside). */
    boolean sameVideo(Settings other) {
        return width == other.width && height == other.height && fps == other.fps
                && bitrateKbps == other.bitrateKbps;
    }

    boolean isFront() {
        return facing == CameraCharacteristics.LENS_FACING_FRONT;
    }

    String facingName() {
        return isFront() ? "front" : "back";
    }

    static int normalizeOrientation(int value) {
        return value == ORIENTATION_AUTO ? value : (((value % 360) + 360) % 360) / 90 * 90;
    }

    // ---- persistence ------------------------------------------------------------------------------

    private static final String FILE = "vircam";

    static Settings load(Context context) {
        SharedPreferences prefs = context.getSharedPreferences(FILE, Context.MODE_PRIVATE);
        int facing = prefs.getInt("facing", DEFAULT.facing);
        return new Settings(facing == CameraCharacteristics.LENS_FACING_FRONT ? facing : DEFAULT.facing,
                clamp(prefs.getInt("width", DEFAULT.width), 176, 3840),
                clamp(prefs.getInt("height", DEFAULT.height), 144, 2160),
                clamp(prefs.getInt("fps", DEFAULT.fps), 5, 240),
                clamp(prefs.getInt("bitrateKbps", DEFAULT.bitrateKbps), 0, 200_000),
                prefs.getBoolean("mirror", DEFAULT.mirror),
                prefs.getInt("orientation", DEFAULT.orientation));
    }

    void save(Context context) {
        context.getSharedPreferences(FILE, Context.MODE_PRIVATE).edit()
                .putInt("facing", facing)
                .putInt("width", width)
                .putInt("height", height)
                .putInt("fps", fps)
                .putInt("bitrateKbps", bitrateKbps)
                .putBoolean("mirror", mirror)
                .putInt("orientation", orientation)
                .apply();
    }

    // ---- wire format ------------------------------------------------------------------------------

    /** Applies the fields present in a PC {@code settings} command on top of {@code base}. */
    static Settings parse(JSONObject json, Settings base) throws JSONException {
        int facing = base.facing;
        if (json.has("facing")) {
            facing = "front".equals(json.getString("facing"))
                    ? CameraCharacteristics.LENS_FACING_FRONT : CameraCharacteristics.LENS_FACING_BACK;
        }
        int orientation = base.orientation;
        if (json.has("orientation")) {
            String value = json.getString("orientation");
            orientation = "auto".equals(value) ? ORIENTATION_AUTO : Integer.parseInt(value);
        }
        return new Settings(facing,
                json.has("width") ? clamp(json.getInt("width"), 176, 3840) : base.width,
                json.has("height") ? clamp(json.getInt("height"), 144, 2160) : base.height,
                json.has("fps") ? clamp(json.getInt("fps"), 5, 240) : base.fps,
                json.has("bitrateKbps") ? clamp(json.getInt("bitrateKbps"), 0, 200_000) : base.bitrateKbps,
                json.has("mirror") ? json.getBoolean("mirror") : base.mirror,
                orientation);
    }

    private static int clamp(int value, int min, int max) {
        return Math.max(min, Math.min(max, value));
    }
}
