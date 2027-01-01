package com.vircam.android;

import android.Manifest;
import android.app.Activity;
import android.content.pm.PackageManager;
import android.os.Build;
import android.os.Bundle;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.ScrollView;
import android.widget.TextView;

import java.text.SimpleDateFormat;
import java.util.ArrayDeque;
import java.util.Date;
import java.util.Locale;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

/**
 * Status screen for the VirCam service. The service (not the activity) owns the stream, so the
 * picture keeps flowing when this activity goes to the background or the screen turns off.
 */
public final class MainActivity extends Activity implements StreamServer.Listener {
    private static final int REQUEST_PERMISSIONS = 1;
    private static final int STATUS_LINES = 14;
    private static final Pattern STREAM_INFO =
            Pattern.compile("^正在推流 (前置|后置) (\\d+)x(\\d+)");

    private enum Phase { STARTING, WAITING, CONNECTING, LIVE, SWITCHING, ERROR }

    private final ArrayDeque<String> log = new ArrayDeque<>();
    private final SimpleDateFormat clock = new SimpleDateFormat("HH:mm:ss", Locale.US);

    private Phase phase = Phase.STARTING;
    private TextView statusView;
    private TextView statusTitle;
    private TextView statusDetail;
    private TextView statusPill;
    private TextView wifiState;
    private TextView wifiAddress;
    private TextView wifiToken;
    private Button wifiButton;
    private ScrollView logScroll;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        setContentView(R.layout.activity_main);
        statusView = findViewById(R.id.status);
        statusTitle = findViewById(R.id.status_title);
        statusDetail = findViewById(R.id.status_detail);
        statusPill = findViewById(R.id.status_pill);
        logScroll = findViewById(R.id.log_scroll);
        wifiState = findViewById(R.id.wifi_state);
        wifiAddress = findViewById(R.id.wifi_address);
        wifiToken = findViewById(R.id.wifi_token);
        wifiButton = findViewById(R.id.wifi_toggle);
        showState(Phase.STARTING, R.string.status_starting_title, R.string.status_starting_detail,
                R.string.pill_starting, R.drawable.bg_pill_neutral, R.color.text_secondary);

        Button lensButton = findViewById(R.id.lens);
        lensButton.setOnClickListener(view -> StreamService.switchCamera(this));

        Button stopButton = findViewById(R.id.stop);
        stopButton.setOnClickListener(view -> {
            StreamService.stop(this);
            finish();
        });

        wifiButton.setOnClickListener(view -> toggleWifiSharing());
        refreshWifiCard();
    }

    @Override
    protected void onResume() {
        super.onResume();
        refreshWifiCard();
        ensureService();
    }

    private void toggleWifiSharing() {
        boolean next = !WifiSharing.isEnabled(this);
        WifiSharing.setEnabled(this, next);
        if (next) {
            WifiSharing.token(this); // make sure a pairing code exists once sharing is on
        }
        StreamService.setWifiSharing(this, next);
        refreshWifiCard();
    }

    private void refreshWifiCard() {
        if (wifiState == null) {
            return;
        }
        boolean enabled = WifiSharing.isEnabled(this);
        wifiState.setText(enabled ? R.string.wifi_state_on : R.string.wifi_state_off);
        wifiState.setTextColor(getColor(enabled ? R.color.accent_bright : R.color.text_muted));
        wifiButton.setText(enabled ? R.string.wifi_disable : R.string.wifi_enable);
        if (enabled) {
            String address = WifiSharing.localAddress();
            wifiAddress.setText(address == null
                    ? getString(R.string.wifi_no_network)
                    : getString(R.string.wifi_address, address, WifiSharing.PORT));
            wifiToken.setText(getString(R.string.wifi_token, WifiSharing.token(this)));
            wifiToken.setVisibility(View.VISIBLE);
        } else {
            wifiAddress.setText(R.string.wifi_address_off);
            wifiToken.setVisibility(View.GONE);
        }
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
            onStatus("无法从后台启动服务：" + e);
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
            onStatus("相机权限被拒绝：没有相机权限无法推流");
        }
    }

    @Override
    public void onStatus(final String status) {
        runOnUiThread(() -> {
            appendLog(status); // the service already logs every status line
            updateFromStatus(status);
            if (status.startsWith("正在监听")) {
                refreshWifiCard();
            }
        });
    }

    @Override
    public void onClient(final boolean connected) {
        runOnUiThread(() -> {
            if (connected) {
                showState(Phase.CONNECTING, R.string.status_connecting_title, R.string.status_connecting_detail,
                        R.string.pill_connecting, R.drawable.bg_pill_active, R.color.accent_bright);
            } else if (phase != Phase.ERROR) {
                showWaiting();
            }
        });
    }

    private void updateFromStatus(String status) {
        if (status.startsWith("正在推流 ")) {
            showState(Phase.LIVE, R.string.status_live_title, 0, R.string.pill_live,
                    R.drawable.bg_pill_live, R.color.success);
            statusDetail.setText(describeStream(status));
        } else if (status.startsWith("已发送 ")) {
            // Per-second stats only belong in the log; keep the live hero steady. They also tell us
            // the stream is running when this screen is opened after streaming has already started.
            if (phase != Phase.LIVE) {
                showState(Phase.LIVE, R.string.status_live_title, R.string.status_live_detail_fallback,
                        R.string.pill_live, R.drawable.bg_pill_live, R.color.success);
            }
        } else if (status.startsWith("正在监听")) {
            showWaiting();
        } else if (status.startsWith("电脑已连接")) {
            showState(Phase.CONNECTING, R.string.status_connecting_title, R.string.status_connecting_detail,
                    R.string.pill_connecting, R.drawable.bg_pill_active, R.color.accent_bright);
        } else if (status.startsWith("正在切换摄像头")) {
            showState(Phase.SWITCHING, R.string.status_switching_title, R.string.status_switching_detail,
                    R.string.pill_connecting, R.drawable.bg_pill_active, R.color.accent_bright);
        } else if (status.startsWith("电脑已断开")) {
            if (phase != Phase.ERROR) {
                showWaiting();
            }
        } else if (status.startsWith("无法") || status.contains("权限被拒绝")) {
            showState(Phase.ERROR, R.string.status_error_title, 0, R.string.pill_action,
                    R.drawable.bg_pill_warn, R.color.warning);
            statusDetail.setText(status);
        }
    }

    private void showWaiting() {
        showState(Phase.WAITING, R.string.status_waiting_title, R.string.status_waiting_detail,
                R.string.pill_waiting, R.drawable.bg_pill_active, R.color.accent_bright);
    }

    private void showState(Phase next, int titleRes, int detailRes, int pillRes, int pillBackgroundRes,
                           int pillColorRes) {
        phase = next;
        statusTitle.setText(titleRes);
        if (detailRes != 0) {
            statusDetail.setText(detailRes);
        }
        statusPill.setText(pillRes);
        statusPill.setBackgroundResource(pillBackgroundRes);
        statusPill.setTextColor(getColor(pillColorRes));
    }

    /** Turns "正在推流 后置 1920x1080 @30 fps，编码器 ..." into a short line for the status card. */
    private static String describeStream(String status) {
        Matcher matcher = STREAM_INFO.matcher(status);
        if (!matcher.find()) {
            int encoder = status.indexOf("，编码器 ");
            return encoder > 0 ? status.substring(0, encoder) : status;
        }
        String camera = "前置".equals(matcher.group(1)) ? "前置摄像头" : "后置摄像头";
        return camera + "  \u00b7  " + matcher.group(2) + "\u00d7" + matcher.group(3);
    }

    private void appendLog(String status) {
        log.addLast(clock.format(new Date()) + "  " + status);
        while (log.size() > STATUS_LINES) {
            log.removeFirst();
        }
        StringBuilder text = new StringBuilder();
        for (String line : log) {
            if (text.length() > 0) {
                text.append('\n');
            }
            text.append(line);
        }
        statusView.setText(text);
        logScroll.post(() -> logScroll.fullScroll(View.FOCUS_DOWN));
    }
}
