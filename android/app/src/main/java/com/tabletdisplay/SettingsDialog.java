package com.tabletdisplay;

import android.app.Activity;
import android.app.AlertDialog;
import android.graphics.Typeface;
import android.view.View;
import android.widget.CompoundButton;
import android.widget.LinearLayout;
import android.widget.RadioButton;
import android.widget.RadioGroup;
import android.widget.ScrollView;
import android.widget.Switch;
import android.widget.TextView;

/** Settings screen. Local settings apply at once; stream settings reconnect when the dialog closes. */
final class SettingsDialog {
    interface Callbacks {
        void onLocalSettingsChanged();
        void onStreamSettingsChanged();
    }

    static void show(Activity a, Settings s, int screenW, int screenH, int displayHz, Callbacks cb) {
        final String streamBefore = s.streamKey();
        float dp = a.getResources().getDisplayMetrics().density;
        LinearLayout col = new LinearLayout(a);
        col.setOrientation(LinearLayout.VERTICAL);
        int pad = (int) (24 * dp);
        col.setPadding(pad, (int) (8 * dp), pad, (int) (8 * dp));

        // ---- stream
        header(a, col, "Stream", "Changing these reconnects for a moment.", dp);

        boolean hevcOk = Settings.canDecodeHevc();
        radio(a, col, "Codec", new String[]{
                hevcOk ? "Auto (HEVC)" : "Auto (H.264)", "H.264", hevcOk ? "HEVC" : "HEVC (not supported)"},
                s.codec(), i -> s.putInt("codec", i), hevcOk ? null : new int[]{2}, dp);

        radio(a, col, "Refresh rate", new String[]{"Native (" + displayHz + " Hz)", "60 Hz"},
                s.fps() == 60 ? 1 : 0, i -> s.putInt("fps", i == 1 ? 60 : 0), displayHz <= 60 ? new int[]{1} : null, dp);

        String[] q = new String[Settings.BITRATES_KBPS.length];
        String[] qn = {"Low", "Standard", "High"};
        int qi = 1;
        for (int i = 0; i < q.length; i++) {
            q[i] = qn[i] + " (" + Settings.BITRATES_KBPS[i] / 1000 + " Mbit/s)";
            if (Settings.BITRATES_KBPS[i] == s.bitrateKbps()) qi = i;
        }
        radio(a, col, "Quality", q, qi, i -> s.putInt("bitrateKbps", Settings.BITRATES_KBPS[i]), null, dp);

        String[] r = new String[Settings.SCALES.length];
        int ri = 0;
        for (int i = 0; i < r.length; i++) {
            int pct = Settings.SCALES[i];
            r[i] = pct + "% (" + (screenW * pct / 100 / 8 * 8) + "×" + (screenH * pct / 100 / 2 * 2) + ")";
            if (pct == s.scalePct()) ri = i;
        }
        radio(a, col, "Resolution", r, ri, i -> s.putInt("scalePct", Settings.SCALES[i]), null, dp);
        note(a, col, "Lower resolution: larger text and icons on the PC, less work to stream.", dp);

        // ---- pen & touch
        header(a, col, "Pen & touch", null, dp);
        toggle(a, col, "Pen only", "Ignore finger touches; only the S Pen controls the PC.", s.penOnly(),
                v -> { s.putBool("penOnly", v); cb.onLocalSettingsChanged(); }, dp);
        toggle(a, col, "Palm rejection", "Ignore fingers while the pen is near the screen.", s.palmRejection(),
                v -> { s.putBool("palmRejection", v); cb.onLocalSettingsChanged(); }, dp);
        toggle(a, col, "Ink preview", "Draw fresh pen strokes locally until the PC's ink arrives. "
                        + "Volume down toggles it.", s.inkPreview(),
                v -> { s.putBool("inkPreview", v); cb.onLocalSettingsChanged(); }, dp);
        toggle(a, col, "Show mouse cursor", null, s.showCursor(),
                v -> { s.putBool("showCursor", v); cb.onLocalSettingsChanged(); }, dp);

        header(a, col, "Shortcuts", null, dp);
        note(a, col, "Hold volume up: open these settings\nVolume down: ink preview on/off", dp);

        ScrollView sv = new ScrollView(a);
        sv.addView(col);
        AlertDialog dlg = new AlertDialog.Builder(a, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setTitle("Tablet Display settings")
                .setView(sv)
                .setPositiveButton("Done", null)
                .setOnDismissListener(d -> {
                    if (!s.streamKey().equals(streamBefore)) cb.onStreamSettingsChanged();
                })
                .show();
        // The default dialog width is too narrow for a row of three choices.
        int screenWpx = a.getResources().getDisplayMetrics().widthPixels;
        int width = Math.min((int) (screenWpx * 0.85f), (int) (760 * dp));
        if (dlg.getWindow() != null) dlg.getWindow().setLayout(width, android.view.ViewGroup.LayoutParams.WRAP_CONTENT);
    }

    // ------------------------------------------------------------------ small builders

    interface IntSink { void set(int i); }
    interface BoolSink { void set(boolean b); }

    private static void header(Activity a, LinearLayout col, String title, String sub, float dp) {
        TextView t = new TextView(a);
        t.setText(title);
        t.setTextSize(18);
        t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setPadding(0, (int) (16 * dp), 0, (int) (2 * dp));
        col.addView(t);
        if (sub != null) note(a, col, sub, dp);
    }

    private static void note(Activity a, LinearLayout col, String text, float dp) {
        TextView t = new TextView(a);
        t.setText(text);
        t.setTextSize(13);
        t.setAlpha(0.7f);
        t.setPadding(0, 0, 0, (int) (6 * dp));
        col.addView(t);
    }

    private static void radio(Activity a, LinearLayout col, String label, String[] items, int selected, IntSink sink,
                              int[] disabled, float dp) {
        TextView l = new TextView(a);
        l.setText(label);
        l.setTextSize(15);
        l.setPadding(0, (int) (8 * dp), 0, 0);
        col.addView(l);
        RadioGroup g = new RadioGroup(a);
        g.setOrientation(LinearLayout.HORIZONTAL);
        for (int i = 0; i < items.length; i++) {
            RadioButton b = new RadioButton(a);
            b.setText(items[i]);
            b.setId(View.generateViewId());
            b.setPadding(0, 0, (int) (16 * dp), 0);
            if (disabled != null) for (int d : disabled) if (d == i) b.setEnabled(false);
            g.addView(b);
            if (i == selected) b.setChecked(true);
            final int idx = i;
            b.setOnCheckedChangeListener((CompoundButton cb, boolean on) -> { if (on) sink.set(idx); });
        }
        col.addView(g);
    }

    private static void toggle(Activity a, LinearLayout col, String label, String desc, boolean on, BoolSink sink,
                               float dp) {
        Switch sw = new Switch(a);
        sw.setText(label);
        sw.setTextSize(15);
        sw.setChecked(on);
        sw.setPadding(0, (int) (10 * dp), 0, 0);
        sw.setOnCheckedChangeListener((b, v) -> sink.set(v));
        col.addView(sw);
        if (desc != null) note(a, col, desc, dp);
    }
}
