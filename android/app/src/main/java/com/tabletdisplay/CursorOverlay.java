package com.tabletdisplay;

import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.RectF;
import android.view.View;

/** Draws the PC's mouse cursor on top of the video (desktop duplication delivers it separately). */
final class CursorOverlay extends View {
    private Bitmap shape;
    private int hotX, hotY;
    private int x, y;
    private boolean visible;
    private int videoW = 1, videoH = 1;
    private final Paint paint = new Paint(Paint.FILTER_BITMAP_FLAG);
    private final RectF dst = new RectF();

    CursorOverlay(Context c) {
        super(c);
        setWillNotDraw(false);
    }

    void setVideoSize(int w, int h) {
        videoW = Math.max(1, w);
        videoH = Math.max(1, h);
        invalidate();
    }

    void setPos(int x, int y, boolean visible) {
        if (x == this.x && y == this.y && visible == this.visible) return;
        this.x = x;
        this.y = y;
        this.visible = visible;
        invalidate();
    }

    void setShape(int w, int h, int hotX, int hotY, int[] argb) {
        shape = Bitmap.createBitmap(argb, w, h, Bitmap.Config.ARGB_8888);
        this.hotX = hotX;
        this.hotY = hotY;
        invalidate();
    }

    @Override
    protected void onDraw(Canvas c) {
        if (!visible || shape == null) return;
        float sx = getWidth() / (float) videoW, sy = getHeight() / (float) videoH;
        float left = (x - hotX) * sx, top = (y - hotY) * sy;
        dst.set(left, top, left + shape.getWidth() * sx, top + shape.getHeight() * sy);
        c.drawBitmap(shape, null, dst, paint);
    }
}
