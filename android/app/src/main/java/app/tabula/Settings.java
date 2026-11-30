package app.tabula;

import android.content.Context;
import android.content.SharedPreferences;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.media.MediaFormat;

/**
 * User settings, stored on the device. Stream settings are sent to the PC in HELLO (the PC applies them);
 * the others only affect this app.
 */
final class Settings {
    static final int CODEC_AUTO = 0, CODEC_H264 = 1, CODEC_HEVC = 2;
    static final int[] BITRATES_KBPS = {20000, 40000, 60000};
    static final int[] SCALES = {100, 75, 50};

    private final SharedPreferences p;
    /** The name the user gave this device (Settings > About), shown in the PC's tray; model as fallback. */
    final String deviceName;

    Settings(Context c) {
        p = c.getSharedPreferences("tabula", Context.MODE_PRIVATE);
        String n = android.provider.Settings.Global.getString(c.getContentResolver(),
                android.provider.Settings.Global.DEVICE_NAME);
        deviceName = n != null && !n.isEmpty() ? n : android.os.Build.MODEL;
    }

    // ---- stream (sent to the PC; changing one reconnects)
    int codec() { return p.getInt("codec", CODEC_AUTO); }
    int fps() { return p.getInt("fps", 0); }                  // 0 = the display's refresh rate
    int bitrateKbps() { return p.getInt("bitrateKbps", 40000); }
    int scalePct() { return p.getInt("scalePct", 100); }

    // ---- local
    boolean inkPreview() { return p.getBoolean("inkPreview", false); }
    boolean penOnly() { return p.getBoolean("penOnly", false); }

    void putInt(String key, int v) { p.edit().putInt(key, v).apply(); }
    void putBool(String key, boolean v) { p.edit().putBoolean(key, v).apply(); }

    /** The settings that need a new session when they change. */
    String streamKey() { return codec() + "/" + fps() + "/" + bitrateKbps() + "/" + scalePct(); }

    private static Boolean hevc;

    /** True if the device has a hardware HEVC decoder. */
    static synchronized boolean canDecodeHevc() {
        if (hevc == null) {
            boolean found = false;
            for (MediaCodecInfo ci : new MediaCodecList(MediaCodecList.REGULAR_CODECS).getCodecInfos()) {
                if (ci.isEncoder() || !ci.isHardwareAccelerated()) continue;
                for (String t : ci.getSupportedTypes())
                    if (t.equalsIgnoreCase(MediaFormat.MIMETYPE_VIDEO_HEVC)) found = true;
            }
            hevc = found;
        }
        return hevc;
    }
}
