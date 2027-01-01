package com.vircam.android;

import android.Manifest;
import android.app.Activity;
import android.content.pm.PackageManager;
import android.hardware.camera2.CameraCharacteristics;
import android.os.Bundle;
import android.util.Log;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.TextView;

import java.text.SimpleDateFormat;
import java.util.ArrayDeque;
import java.util.Date;
import java.util.Locale;

public final class MainActivity extends Activity implements StreamServer.Listener {
    private static final int REQUEST_CAMERA = 1;
    private static final int STATUS_LINES = 12;

    private final ArrayDeque<String> log = new ArrayDeque<>();
    private final SimpleDateFormat clock = new SimpleDateFormat("HH:mm:ss", Locale.US);

    private TextView statusView;
    private StreamServer server;
    private int facing = CameraCharacteristics.LENS_FACING_BACK;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        setContentView(R.layout.activity_main);
        statusView = findViewById(R.id.status);

        Button lensButton = findViewById(R.id.lens);
        lensButton.setOnClickListener(view -> {
            facing = facing == CameraCharacteristics.LENS_FACING_BACK
                    ? CameraCharacteristics.LENS_FACING_FRONT
                    : CameraCharacteristics.LENS_FACING_BACK;
            restartStream();
        });

        if (checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) {
            startStream();
        } else {
            requestPermissions(new String[]{Manifest.permission.CAMERA}, REQUEST_CAMERA);
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == REQUEST_CAMERA && grantResults.length > 0
                && grantResults[0] == PackageManager.PERMISSION_GRANTED) {
            startStream();
        } else {
            onStatus("camera permission denied");
        }
    }

    @Override
    protected void onDestroy() {
        stopStream();
        super.onDestroy();
    }

    @Override
    public void onStatus(String status) {
        Log.i("VirCam", status);
        runOnUiThread(() -> {
            log.addLast(clock.format(new Date()) + "  " + status);
            while (log.size() > STATUS_LINES) {
                log.removeFirst();
            }
            StringBuilder text = new StringBuilder();
            for (String line : log) {
                text.append(line).append('\n');
            }
            statusView.setText(text);
        });
    }

    private void startStream() {
        server = new StreamServer(getApplicationContext(), StreamServer.DEFAULT_SOCKET_NAME, facing, this);
        server.start();
    }

    private void stopStream() {
        if (server != null) {
            server.stop();
            server = null;
        }
    }

    private void restartStream() {
        stopStream();
        startStream();
    }
}
