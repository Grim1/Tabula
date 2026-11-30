package com.tabletdisplay;

import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.view.View;

/**
 * Local "ink preview": draws the last few dozen milliseconds of a pen stroke straight under the nib, so ink
 * appears immediately instead of after the PC's round trip. Each piece fades out over {@link #TRAIL_MS}, by
 * which time the real ink from the PC has arrived in the video underneath.
 *
 * It can't know the PC app's brush, so it draws a thin neutral line; toggle with the volume-down key.
 */
final class InkPreview extends View {
    /** How long a piece of the preview stays visible (≈ pen-to-ink round trip with a typical app). */
    static final long TRAIL_MS = 60;
    private static final int MAX = 1024;

    private final float[] xs = new float[MAX], ys = new float[MAX], ps = new float[MAX];
    private final long[] ts = new long[MAX];
    private final boolean[] breaks = new boolean[MAX];  // true = no line from the previous point to this one
    private int head, count;
    private boolean nextIsBreak = true;
    private boolean enabled = true;
    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final float baseWidth;

    InkPreview(Context c) {
        super(c);
        paint.setStyle(Paint.Style.STROKE);
        paint.setStrokeCap(Paint.Cap.ROUND);
        baseWidth = c.getResources().getDisplayMetrics().density;  // ~1 dp
        setWillNotDraw(false);
    }

    void setEnabled2(boolean on) {
        enabled = on;
        count = 0;
        invalidate();
    }

    boolean isOn() { return enabled; }

    /** A pen contact sample in view pixels; tNs on the System.nanoTime() clock. UI thread only. */
    void add(float x, float y, float pressure, long tNs) {
        if (!enabled) return;
        int i = (head + count) % MAX;
        if (count == MAX) head = (head + 1) % MAX; else count++;
        xs[i] = x;
        ys[i] = y;
        ps[i] = pressure;
        ts[i] = tNs;
        breaks[i] = nextIsBreak;
        nextIsBreak = false;
    }

    /** Pen lifted: the next sample starts a new stroke. */
    void endStroke() {
        nextIsBreak = true;
        invalidate();
    }

    void frameUpdated() {
        if (enabled && count > 0) postInvalidateOnAnimation();
    }

    @Override
    protected void onDraw(Canvas canvas) {
        if (!enabled || count == 0) return;
        long now = System.nanoTime();
        long trailNs = TRAIL_MS * 1_000_000L;
        // Drop points that have fully faded.
        while (count > 0 && now - ts[head] > trailNs) {
            head = (head + 1) % MAX;
            count--;
            if (count > 0) breaks[head] = true;
        }
        for (int k = 1; k < count; k++) {
            int i = (head + k) % MAX, j = (head + k - 1) % MAX;
            if (breaks[i]) continue;
            float age = (now - ts[i]) / (float) trailNs;
            int alpha = (int) (200 * Math.max(0f, 1f - age));
            paint.setColor((alpha << 24) | 0x707070);
            paint.setStrokeWidth(baseWidth * (1f + 2.5f * Math.min(1f, ps[i])));
            canvas.drawLine(xs[j], ys[j], xs[i], ys[i], paint);
        }
        if (count > 0) postInvalidateOnAnimation();
    }
}
