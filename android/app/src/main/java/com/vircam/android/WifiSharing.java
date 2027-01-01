package com.vircam.android;

import android.content.Context;
import android.content.SharedPreferences;

import java.net.Inet4Address;
import java.net.InetAddress;
import java.net.NetworkInterface;
import java.net.SocketException;
import java.security.SecureRandom;
import java.util.Enumeration;
import java.util.Locale;

/**
 * Same-Wi-Fi transport (see pc/common/protocol.h kWifiPort): an explicit opt-in switch, a pairing
 * token that the PC must send before it gets the camera stream, and helpers for the phone's local
 * Wi-Fi address. Kept in its own preferences file so the camera settings sync is untouched.
 */
final class WifiSharing {
    /** TCP port on the phone's Wi-Fi / Wi-Fi-hotspot interface; matches protocol::kWifiPort. */
    static final int PORT = 17398;
    /** UDP port answering PC discovery probes; matches protocol::kWifiDiscoveryPort. */
    static final int DISCOVERY_PORT = 17399;
    static final String DISCOVERY_REQUEST = "VIRCAM_DISCOVER";
    static final String DISCOVERY_REPLY = "VIRCAM1";
    private static final String PREFS = "vircam_wifi";
    private static final String KEY_ENABLED = "enabled";
    private static final String KEY_TOKEN = "token";
    /** Unambiguous alphabet (no 0/O/1/I) so the code can be read off the phone and typed. */
    private static final String ALPHABET = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    private static final int TOKEN_LENGTH = 8;

    private WifiSharing() {
    }

    static boolean isEnabled(Context context) {
        return context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).getBoolean(KEY_ENABLED, false);
    }

    static void setEnabled(Context context, boolean enabled) {
        context.getSharedPreferences(PREFS, Context.MODE_PRIVATE).edit().putBoolean(KEY_ENABLED, enabled).apply();
    }

    /** The pairing code shown on the phone; generated once and remembered across restarts. */
    static String token(Context context) {
        SharedPreferences prefs = context.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
        String token = prefs.getString(KEY_TOKEN, "");
        if (token == null || token.length() != TOKEN_LENGTH) {
            token = generateToken();
            prefs.edit().putString(KEY_TOKEN, token).apply();
        }
        return token;
    }

    private static String generateToken() {
        SecureRandom random = new SecureRandom();
        StringBuilder text = new StringBuilder(TOKEN_LENGTH);
        for (int i = 0; i < TOKEN_LENGTH; i++) {
            text.append(ALPHABET.charAt(random.nextInt(ALPHABET.length())));
        }
        return text.toString();
    }

    /** The phone's IPv4 address on its Wi-Fi or Wi-Fi hotspot interface, or null when unavailable. */
    static String localAddress() {
        try {
            Enumeration<NetworkInterface> interfaces = NetworkInterface.getNetworkInterfaces();
            while (interfaces != null && interfaces.hasMoreElements()) {
                NetworkInterface iface = interfaces.nextElement();
                if (!iface.isUp() || iface.isLoopback()) {
                    continue;
                }
                String name = iface.getName().toLowerCase(Locale.ROOT);
                if (!name.startsWith("wlan") && !name.startsWith("wifi")
                        && !name.startsWith("swlan") && !name.startsWith("ap")) {
                    continue;
                }
                for (Enumeration<InetAddress> addresses = iface.getInetAddresses(); addresses.hasMoreElements(); ) {
                    InetAddress address = addresses.nextElement();
                    if (address instanceof Inet4Address) {
                        return address.getHostAddress();
                    }
                }
            }
        } catch (SocketException ignored) {
            // no usable Wi-Fi interface
        }
        return null;
    }
}
