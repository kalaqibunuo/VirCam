package com.vircam.android;

import android.Manifest;
import android.app.Activity;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Bundle;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.TextView;

import java.text.SimpleDateFormat;
import java.util.ArrayDeque;
import java.util.Date;
import java.util.Locale;

/**
 * Status screen for the VirCam service. The service (not the activity) owns the stream, so the
 * picture keeps flowing when this activity goes to the background or the screen turns off.
 */
public final class MainActivity extends Activity implements StreamServer.Listener {
    private static final int REQUEST_PERMISSIONS = 1;
    private static final int STATUS_LINES = 14;

    private final ArrayDeque<String> log = new ArrayDeque<>();
    private final SimpleDateFormat clock = new SimpleDateFormat("HH:mm:ss", Locale.US);

    private TextView statusView;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        setContentView(R.layout.activity_main);
        statusView = findViewById(R.id.status);

        Button lensButton = findViewById(R.id.lens);
        lensButton.setOnClickListener(view -> StreamService.switchCamera(this));

        Button stopButton = findViewById(R.id.stop);
        stopButton.setOnClickListener(view -> {
            StreamService.stop(this);
            finish();
        });
    }

    @Override
    protected void onResume() {
        super.onResume();
        ensureService();
    }

    @Override
    protected void onStart() {
        super.onStart();
        StreamService.addListener(this);
    }

    @Override
    protected void onStop() {
        StreamService.removeListener(this);
        super.onStop();
    }

    private void ensureService() {
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            String[] permissions = Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU
                    ? new String[] {Manifest.permission.CAMERA, Manifest.permission.POST_NOTIFICATIONS}
                    : new String[] {Manifest.permission.CAMERA};
            requestPermissions(permissions, REQUEST_PERMISSIONS);
            return;
        }
        // Starting a foreground service is only allowed from the foreground, which is why the PC
        // host launches this activity before it connects.
        try {
            StreamService.start(this);
        } catch (IllegalStateException e) {
            onStatus("cannot start the service from the background: " + e);
        }
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode != REQUEST_PERMISSIONS) {
            return;
        }
        boolean camera = false;
        for (int i = 0; i < permissions.length; i++) {
            if (Manifest.permission.CAMERA.equals(permissions[i]) && grantResults[i] == PackageManager.PERMISSION_GRANTED) {
                camera = true;
            }
        }
        if (camera) {
            ensureService();
        } else {
            onStatus("camera permission denied: VirCam cannot stream without it");
        }
    }

    @Override
    public void onStatus(String status) {
        append(status); // the service already logs every status line
    }

    @Override
    public void onClient(boolean connected) {
        append(connected ? "PC connected" : "PC disconnected");
    }

    private void append(String status) {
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
}
