package app.tabula;

import android.app.Activity;
import android.graphics.Color;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.util.SparseArray;
import android.view.Display;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.widget.FrameLayout;
import android.widget.TextView;

import java.nio.ByteBuffer;

public class MainActivity extends Activity implements SurfaceHolder.Callback, StreamClient.Listener {

    // pen actions / buttons, see docs/PROTOCOL.md
    private static final int PEN_HOVER = 0, PEN_DOWN = 1, PEN_MOVE = 2, PEN_UP = 3, PEN_LEAVE = 4;
    private static final int PB_BARREL = 1, PB_ERASER = 2;
    private static final int T_DOWN = 1, T_MOVE = 2, T_UP = 3;
    private static final int PEN_MSG_LEN = 2 + 6 * 4 + 8;

    /** Hover-exit is delayed this long so pen touchdown (exit → down) doesn't flicker out of range. */
    private static final long LEAVE_DELAY_MS = 120;
    /** Finger input is ignored while the pen is near the screen and this long after (palm rejection). */
    private static final long PALM_REJECT_MS = 400;

    private SurfaceView surfaceView;
    private CursorOverlay cursor;
    private InkPreview ink;
    private Settings settings;
    private android.widget.Button settingsButton;
    private int screenW, screenH, displayHz;
    private TextView status;
    private StreamClient client;
    private final Handler ui = new Handler(Looper.getMainLooper());

    private boolean penInRange;
    /** True between a pen touchdown sent to the PC and its lift, so a lost lift can be detected and sent. */
    private boolean penDown;
    private long penLeftAt;
    private float lastPenX, lastPenY;
    private final Runnable penLeave = () -> {
        penInRange = false;
        penDown = false; // the PC lifts a pen that is still down when it leaves
        penLeftAt = SystemClock.uptimeMillis();
        sendSinglePen(PEN_LEAVE, 0, lastPenX, lastPenY, 0, 0, 0, 0, System.nanoTime());
    };

    /** Android pointer id -> last normalised position, for fingers currently down. */
    private final SparseArray<float[]> activeTouches = new SparseArray<>();

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        // Pen and touch go straight to the socket from the UI thread (StreamClient.sendInput): allow that.
        android.os.StrictMode.setThreadPolicy(new android.os.StrictMode.ThreadPolicy.Builder(android.os.StrictMode.getThreadPolicy()).permitNetwork().build());
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        WindowManager.LayoutParams lp = getWindow().getAttributes();
        lp.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_ALWAYS;
        // Ask for the highest refresh mode the panel offers.
        Display d = getDisplay();
        if (d != null) {
            Display.Mode best = d.getMode();
            for (Display.Mode m : d.getSupportedModes())
                if (m.getRefreshRate() > best.getRefreshRate()) best = m;
            lp.preferredDisplayModeId = best.getModeId();
        }
        getWindow().setAttributes(lp);
        getWindow().setDecorFitsSystemWindows(false);

        FrameLayout root = new FrameLayout(this);
        root.setBackgroundColor(Color.BLACK);

        surfaceView = new SurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        root.addView(surfaceView, new FrameLayout.LayoutParams(-1, -1));

        cursor = new CursorOverlay(this);
        root.addView(cursor, new FrameLayout.LayoutParams(-1, -1));

        settings = new Settings(this);
        ink = new InkPreview(this);
        root.addView(ink, new FrameLayout.LayoutParams(-1, -1));

        status = new TextView(this);
        status.setTextColor(0xFFB0B0B0);
        status.setTextSize(20);
        status.setGravity(Gravity.CENTER);
        root.addView(status, new FrameLayout.LayoutParams(-1, -1));

        settingsButton = new android.widget.Button(this);
        settingsButton.setText("Settings");
        settingsButton.setOnClickListener(b -> openSettings());
        FrameLayout.LayoutParams blp = new FrameLayout.LayoutParams(-2, -2, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        blp.bottomMargin = (int) (48 * getResources().getDisplayMetrics().density);
        root.addView(settingsButton, blp);
        applyLocalSettings();

        setContentView(root);

        // Deliver stylus/touch samples as soon as they arrive instead of once per vsync.
        root.requestUnbufferedDispatch(InputDevice.SOURCE_CLASS_POINTER);
        inputView = root;
    }

    private View inputView;

    // While streaming, input is taken at the Activity level so overlay views can never swallow it. While idle
    // (waiting for the PC) touches go to the views as usual, or the Settings button could never be tapped.
    @Override
    public boolean dispatchTouchEvent(MotionEvent ev) {
        StreamClient c = client;
        if (c == null || !c.isConnected()) return super.dispatchTouchEvent(ev);
        onMotion(inputView, ev);
        return true;
    }

    @Override
    public boolean dispatchGenericMotionEvent(MotionEvent ev) {
        if (ev.isFromSource(InputDevice.SOURCE_CLASS_POINTER)) {
            onMotion(inputView, ev);
            return true;
        }
        return super.dispatchGenericMotionEvent(ev);
    }

    // Volume down toggles the local ink preview (the PC never sees this key).
    @Override
    public boolean onKeyDown(int keyCode, android.view.KeyEvent event) {
        if (keyCode == android.view.KeyEvent.KEYCODE_VOLUME_UP) {
            event.startTracking();  // long press opens the settings
            return true;
        }
        if (keyCode == android.view.KeyEvent.KEYCODE_VOLUME_DOWN) {
            if (event.getRepeatCount() == 0) {
                boolean on = !ink.isOn();
                ink.setEnabled2(on);
                settings.putBool("inkPreview", on);
                android.widget.Toast.makeText(this, on ? "Ink preview on" : "Ink preview off",
                        android.widget.Toast.LENGTH_SHORT).show();
            }
            return true;
        }
        return super.onKeyDown(keyCode, event);
    }

    @Override
    public boolean onKeyLongPress(int keyCode, android.view.KeyEvent event) {
        if (keyCode == android.view.KeyEvent.KEYCODE_VOLUME_UP) {
            openSettings();
            return true;
        }
        return super.onKeyLongPress(keyCode, event);
    }

    private void openSettings() {
        if (screenW == 0) {  // surface not created yet
            android.util.DisplayMetrics m = getResources().getDisplayMetrics();
            screenW = Math.max(m.widthPixels, m.heightPixels);
            screenH = Math.min(m.widthPixels, m.heightPixels);
            Display d = getDisplay();
            displayHz = d != null ? Math.round(d.getRefreshRate()) : 60;
        }
        SettingsDialog.show(this, settings, screenW, screenH, displayHz, new SettingsDialog.Callbacks() {
            @Override public void onLocalSettingsChanged() { applyLocalSettings(); }
            @Override public void onStreamSettingsChanged() {
                StreamClient c = client;
                if (c != null) c.reconnect();
            }
        });
    }

    private void applyLocalSettings() {
        ink.setEnabled2(settings.inkPreview());
        if (settings.penOnly()) liftAllTouches();
        if (getWindow().peekDecorView() != null) hideSystemBars();
    }

    @Override
    public boolean onKeyUp(int keyCode, android.view.KeyEvent event) {
        if (keyCode == android.view.KeyEvent.KEYCODE_VOLUME_DOWN || keyCode == android.view.KeyEvent.KEYCODE_VOLUME_UP)
            return true;
        return super.onKeyUp(keyCode, event);
    }

    @Override
    protected void onResume() {
        super.onResume();
        hideSystemBars();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) hideSystemBars();
    }

    private void hideSystemBars() {
        WindowInsetsController c = getWindow().getInsetsController();
        if (c != null) {
            c.hide(WindowInsets.Type.systemBars());
            c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        }
    }

    // ------------------------------------------------------------------ surface lifecycle

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        Surface s = holder.getSurface();
        Display d = getDisplay();
        float hz = d != null ? d.getRefreshRate() : 60f;
        try {
            s.setFrameRate(hz, Surface.FRAME_RATE_COMPATIBILITY_FIXED_SOURCE);
        } catch (Exception ignored) { }
        int w = surfaceView.getWidth(), h = surfaceView.getHeight();
        if (w == 0 || h == 0) {
            w = getResources().getDisplayMetrics().widthPixels;
            h = getResources().getDisplayMetrics().heightPixels;
        }
        screenW = Math.max(w, h);
        screenH = Math.min(w, h);
        displayHz = Math.round(hz);
        client = new StreamClient(s, screenW, screenH, displayHz, settings, this);
        client.start();
    }

    @Override public void surfaceChanged(SurfaceHolder holder, int format, int w, int h) { }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        if (client != null) {
            client.stop();
            client = null;
        }
    }

    // ------------------------------------------------------------------ StreamClient.Listener

    @Override
    public void onStatus(String text, boolean connected) {
        ui.post(() -> {
            status.setText(text);
            status.setVisibility(connected ? View.GONE : View.VISIBLE);
            settingsButton.setVisibility(connected ? View.GONE : View.VISIBLE);
            if (!connected) cursor.setPos(0, 0, false);
        });
    }

    @Override public void onVideoSize(int w, int h) { ui.post(() -> cursor.setVideoSize(w, h)); }
    @Override public void onCursorPos(int x, int y, boolean vis) { ui.post(() -> cursor.setPos(x, y, vis)); }
    @Override public void onCursorShape(int w, int h, int hx, int hy, int[] argb) {
        ui.post(() -> cursor.setShape(w, h, hx, hy, argb));
    }

    // ------------------------------------------------------------------ input

    /**
     * One MotionEvent can carry the pen and fingers (e.g. a resting palm) at once, so the pen is found by tool
     * type rather than assumed to be pointer 0, and fingers are handled separately from the same event.
     */
    private void onMotion(View v, MotionEvent ev) {
        StreamClient c = client;
        if (c == null || !c.isConnected()) return;
        int pen = -1;
        boolean fingers = false;
        for (int i = 0; i < ev.getPointerCount(); i++) {
            int tool = ev.getToolType(i);
            if (pen < 0 && (tool == MotionEvent.TOOL_TYPE_STYLUS || tool == MotionEvent.TOOL_TYPE_ERASER)) pen = i;
            else if (tool == MotionEvent.TOOL_TYPE_FINGER) fingers = true;
        }
        if (pen >= 0) {
            onPen(v, ev, pen);
        } else if (penDown) {
            // The pen is no longer part of the gesture but its lift never arrived: release it.
            penDown = false;
            ink.endStroke();
            sendSinglePen(PEN_UP, 0, lastPenX, lastPenY, 0, 0, 0, 0, System.nanoTime());
        }
        if (fingers && !settings.penOnly()) onTouch(v, ev);
    }

    private void onPen(View v, MotionEvent ev, int p) {
        int action;
        boolean penIsActor = ev.getActionIndex() == p;
        switch (ev.getActionMasked()) {
            case MotionEvent.ACTION_HOVER_ENTER:
            case MotionEvent.ACTION_HOVER_MOVE:
                action = PEN_HOVER;
                break;
            case MotionEvent.ACTION_HOVER_EXIT:
                ui.removeCallbacks(penLeave);
                ui.postDelayed(penLeave, LEAVE_DELAY_MS);
                return;
            case MotionEvent.ACTION_DOWN:
                action = PEN_DOWN;
                break;
            case MotionEvent.ACTION_POINTER_DOWN:
                // Pen touching down while a finger/palm is already on the screen, or a finger joining the pen.
                action = penIsActor || !penDown ? PEN_DOWN : PEN_MOVE;
                break;
            case MotionEvent.ACTION_MOVE:
                action = penDown ? PEN_MOVE : PEN_DOWN;
                break;
            case MotionEvent.ACTION_POINTER_UP:
                // Pen lifting while a finger/palm stays down (previously dropped, leaving the pen stuck down).
                if (!penIsActor) {
                    if (!penDown) return;
                    action = PEN_MOVE;
                } else {
                    action = PEN_UP;
                }
                break;
            case MotionEvent.ACTION_UP:
            case MotionEvent.ACTION_CANCEL:
                action = PEN_UP;
                break;
            default:
                return;
        }
        if (action == PEN_HOVER && penDown) {
            // Hovering means the pen is off the glass; make sure the PC saw it lift.
            sendSinglePen(PEN_UP, 0, lastPenX, lastPenY, 0, 0, 0, 0, System.nanoTime());
            ink.endStroke();
        }
        penDown = action == PEN_DOWN || action == PEN_MOVE;
        ui.removeCallbacks(penLeave);
        if (!penInRange) {
            penInRange = true;
            liftAllTouches(); // pen arrived: drop any palm contacts
        }

        int buttons = 0;
        if ((ev.getButtonState() & MotionEvent.BUTTON_STYLUS_PRIMARY) != 0) buttons |= PB_BARREL;
        if (ev.getToolType(p) == MotionEvent.TOOL_TYPE_ERASER) buttons |= PB_ERASER;

        // Local ink preview: contact samples (incl. the batched history) drawn under the nib right away.
        boolean eraser = (buttons & PB_ERASER) != 0 || (buttons & PB_BARREL) != 0;
        if ((action == PEN_DOWN || action == PEN_MOVE) && !eraser) {
            for (int i = 0; i < ev.getHistorySize(); i++)
                ink.add(ev.getHistoricalX(p, i), ev.getHistoricalY(p, i), ev.getHistoricalPressure(p, i),
                        ev.getHistoricalEventTimeNanos(i));
            ink.add(ev.getX(p), ev.getY(p), ev.getPressure(p), ev.getEventTimeNanos());
            ink.frameUpdated();
        } else if (action == PEN_UP) {
            ink.endStroke();
        }

        float w = v.getWidth(), h = v.getHeight();
        int am = ev.getActionMasked();
        boolean useHistory = am == MotionEvent.ACTION_MOVE || am == MotionEvent.ACTION_HOVER_MOVE;
        int hist = useHistory && (action == PEN_HOVER || action == PEN_MOVE) ? ev.getHistorySize() : 0;
        ByteBuffer b = ByteBuffer.allocate((hist + 1) * (5 + PEN_MSG_LEN)).order(java.nio.ByteOrder.LITTLE_ENDIAN);
        for (int i = 0; i < hist; i++) {
            putPen(b, action, buttons,
                    ev.getHistoricalX(p, i) / w, ev.getHistoricalY(p, i) / h,
                    ev.getHistoricalPressure(p, i),
                    ev.getHistoricalAxisValue(MotionEvent.AXIS_TILT, p, i),
                    ev.getHistoricalAxisValue(MotionEvent.AXIS_ORIENTATION, p, i),
                    ev.getHistoricalEventTimeNanos(i));
        }
        lastPenX = ev.getX(p) / w;
        lastPenY = ev.getY(p) / h;
        putPen(b, action, buttons, lastPenX, lastPenY,
                action == PEN_UP ? 0f : ev.getPressure(p),
                ev.getAxisValue(MotionEvent.AXIS_TILT, p),
                ev.getAxisValue(MotionEvent.AXIS_ORIENTATION, p),
                ev.getEventTimeNanos());
        client.sendInput(b.array());
    }

    private void sendSinglePen(int action, int buttons, float x, float y, float p, float tilt, float orient,
                               float unused, long tNs) {
        StreamClient c = client;
        if (c == null) return;
        ByteBuffer b = ByteBuffer.allocate(5 + PEN_MSG_LEN).order(java.nio.ByteOrder.LITTLE_ENDIAN);
        putPen(b, action, buttons, x, y, p, tilt, orient, tNs);
        c.sendInput(b.array());
    }

    /**
     * Android gives tilt as the angle from the screen normal plus an orientation. Windows wants separate
     * X/Y tilt angles, positive when the top of the pen leans right (X) or toward the user (Y).
     * Verified on a Galaxy Tab S8+ with a right-handed grip (Krita tablet tester): the orientation
     * points opposite to the pen's top, so both components are negated relative to the naive formula.
     */
    private static void putPen(ByteBuffer b, int action, int buttons, float x, float y, float pressure,
                               float tilt, float orient, long tNs) {
        double t = Math.tan(Math.min(Math.abs(tilt), 1.53));
        float tx = (float) Math.toDegrees(Math.atan(-Math.sin(orient) * t));
        float ty = (float) Math.toDegrees(Math.atan(Math.cos(orient) * t));
        b.put((byte) StreamClient.C_PEN).putInt(PEN_MSG_LEN);
        b.put((byte) action).put((byte) buttons);
        b.putFloat(clamp01(x)).putFloat(clamp01(y)).putFloat(clamp01(pressure));
        b.putFloat(tx).putFloat(ty).putFloat((float) Math.toDegrees(orient));
        b.putLong(tNs);
    }

    private void onTouch(View v, MotionEvent ev) {
        int am = ev.getActionMasked();
        // Palm rejection (always on; Samsung's firmware already filters most palms while the pen is near).
        boolean palmWindow = penInRange || SystemClock.uptimeMillis() - penLeftAt < PALM_REJECT_MS;
        if (palmWindow && activeTouches.size() == 0) return;

        float w = v.getWidth(), h = v.getHeight();
        int ai = ev.getActionIndex();
        int n = ev.getPointerCount();
        ByteBuffer b = ByteBuffer.allocate(5 + 1 + n * 13).order(java.nio.ByteOrder.LITTLE_ENDIAN);
        b.put((byte) StreamClient.C_TOUCH).putInt(1 + n * 13);
        int countPos = b.position();
        b.put((byte) 0);
        int count = 0;
        for (int i = 0; i < n; i++) {
            if (ev.getToolType(i) != MotionEvent.TOOL_TYPE_FINGER) continue;
            int id = ev.getPointerId(i);
            int state = T_MOVE;
            if ((am == MotionEvent.ACTION_DOWN || am == MotionEvent.ACTION_POINTER_DOWN) && i == ai) state = T_DOWN;
            if ((am == MotionEvent.ACTION_UP || am == MotionEvent.ACTION_POINTER_UP) && i == ai) state = T_UP;
            if (am == MotionEvent.ACTION_CANCEL) state = T_UP;
            if (state != T_DOWN && activeTouches.get(id) == null) continue; // not tracked (e.g. rejected)
            if (state == T_DOWN && palmWindow) continue;
            float x = clamp01(ev.getX(i) / w), y = clamp01(ev.getY(i) / h);
            if (state == T_UP) activeTouches.remove(id); else activeTouches.put(id, new float[]{x, y});
            b.putInt(id).put((byte) state).putFloat(x).putFloat(y);
            count++;
        }
        if (count == 0) return;
        b.put(countPos, (byte) count);
        sendTouchBuffer(b, count);
    }

    private void liftAllTouches() {
        int n = activeTouches.size();
        if (n == 0) return;
        ByteBuffer b = ByteBuffer.allocate(5 + 1 + n * 13).order(java.nio.ByteOrder.LITTLE_ENDIAN);
        b.put((byte) StreamClient.C_TOUCH).putInt(1 + n * 13).put((byte) n);
        for (int i = 0; i < n; i++) {
            float[] p = activeTouches.valueAt(i);
            b.putInt(activeTouches.keyAt(i)).put((byte) T_UP).putFloat(p[0]).putFloat(p[1]);
        }
        activeTouches.clear();
        sendTouchBuffer(b, n);
    }

    private void sendTouchBuffer(ByteBuffer b, int count) {
        int payload = 1 + count * 13;
        b.putInt(1, payload);
        byte[] out = new byte[5 + payload];
        System.arraycopy(b.array(), 0, out, 0, out.length);
        StreamClient c = client;
        if (c != null) c.sendInput(out);
    }

    private static float clamp01(float v) { return v < 0 ? 0 : (v > 1 ? 1 : v); }
}
