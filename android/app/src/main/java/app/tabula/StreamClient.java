package app.tabula;

import android.media.MediaCodec;
import android.media.MediaFormat;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Process;
import android.os.SystemClock;
import android.util.Log;
import android.view.Surface;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.util.concurrent.TimeUnit;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.ArrayDeque;
import java.util.Arrays;
import java.util.Locale;
import java.util.concurrent.LinkedBlockingQueue;

/**
 * Owns the TCP connection to the PC host and the hardware video decoder.
 * See docs/PROTOCOL.md for the message format.
 */
final class StreamClient {
    static final String TAG = "Tabula";
    static final int PORT = 47800;         // adb tunnel: we connect to 127.0.0.1:PORT, adb forwards to the PC
    static final int DIRECT_PORT = 47801;  // USB network (rooted setup): the PC connects to us
    static final int VERSION = 2;  // v2: HELLO carries the stream settings

    // host -> tablet
    static final int H_CONFIG = 0x01, H_VIDEO = 0x02, H_CURSOR_POS = 0x03, H_CURSOR_SHAPE = 0x04, H_PONG = 0x05;
    // tablet -> host
    static final int C_HELLO = 0x10, C_PEN = 0x11, C_TOUCH = 0x12, C_KEYFRAME = 0x13, C_PING = 0x14, C_STATS = 0x15, C_CLOCK = 0x16;

    interface Listener {
        void onStatus(String text, boolean connected);
        void onVideoSize(int w, int h);
        void onCursorPos(int x, int y, boolean visible);
        void onCursorShape(int w, int h, int hotX, int hotY, int[] argb);
    }

    private final Surface surface;
    private final Listener listener;
    private final int screenW, screenH, refreshHz;
    private final Settings settings;

    private volatile boolean running;
    private volatile boolean connected;
    private Thread netThread;
    private Thread acceptThread;
    private volatile ServerSocket server;
    private final LinkedBlockingQueue<Socket> directQueue = new LinkedBlockingQueue<>();
    private volatile Socket socket;
    private final LinkedBlockingQueue<byte[]> outQueue = new LinkedBlockingQueue<>();

    private volatile MediaCodec decoder;
    private volatile int framesRendered;
    private volatile long lastRttNs;

    // ---- latency measurement (all relative to when Windows presented the frame on the host)
    // hostUs ~= tabletNanoTime/1000 + clockOffsetUs, estimated from the lowest-RTT ping of the last few.
    private volatile long clockOffsetUs;
    private volatile boolean clockValid;
    private final long[] pingRtt = new long[8];
    private final long[] pingOffset = new long[8];
    private int pingIdx;
    // The decoder's frame-rendered callback on this device only echoes timestamps, so on-screen time is not
    // measured: it is "decoded" plus at most one display refresh.
    private final Stat arriveMs = new Stat(), decodedMs = new Stat();
    private volatile int inputDrops;
    static final int VF_INK_MARK = 0x10;
    /** Host ink test: pts of marked frames -> tablet event time of the pen touchdown they first show. */
    private final java.util.concurrent.ConcurrentHashMap<Long, Long> inkTaps = new java.util.concurrent.ConcurrentHashMap<>();
    private long lastArrivalNs, lastPtsUs;

    /** Collects samples; reset when reported. */
    static final class Stat {
        private double[] v = new double[512];
        private int n;
        synchronized void add(double x) {
            if (n == v.length) v = Arrays.copyOf(v, n * 2);
            v[n++] = x;
        }
        synchronized String takeSummary() {
            if (n == 0) return "-";
            double[] a = Arrays.copyOf(v, n);
            n = 0;
            Arrays.sort(a);
            double sum = 0;
            for (double x : a) sum += x;
            return String.format(Locale.US, "%.1f/%.1f/%.1f", sum / a.length, a[(int) (a.length * 0.95)],
                    a[a.length - 1]);
        }
    }

    private double sinceHostPresentMs(long tabletNanos, long ptsUs) {
        return (tabletNanos / 1000 + clockOffsetUs - ptsUs) / 1000.0;
    }

    StreamClient(Surface surface, int screenW, int screenH, int refreshHz, Settings settings, Listener listener) {
        this.surface = surface;
        this.settings = settings;
        this.screenW = screenW;
        this.screenH = screenH;
        this.refreshHz = refreshHz;
        this.listener = listener;
    }

    void start() {
        running = true;
        netThread = new Thread(this::netLoop, "td-net");
        netThread.setPriority(Thread.MAX_PRIORITY);
        netThread.start();
        acceptThread = new Thread(this::acceptLoop, "td-accept");
        acceptThread.start();
    }

    /**
     * True only for the PC on the USB cable: the host connects from its IPv6 link-local address on the USB network
     * interface (RNDIS/NCM: named rndis*, usb* or ncm* on Android). The listener itself is bound to all interfaces
     * because the USB one only appears once the host has switched the tablet's USB mode.
     */
    private static boolean fromUsbLink(Socket s) {
        java.net.InetAddress a = s.getInetAddress();
        if (!(a instanceof java.net.Inet6Address) || !a.isLinkLocalAddress()) return false;
        java.net.Inet6Address a6 = (java.net.Inet6Address) a;
        java.net.NetworkInterface ni = a6.getScopedInterface();
        try {
            if (ni == null && a6.getScopeId() != 0) ni = java.net.NetworkInterface.getByIndex(a6.getScopeId());
        } catch (java.net.SocketException e) {
            return false;
        }
        if (ni == null) return false;
        String n = ni.getName();
        return n.startsWith("rndis") || n.startsWith("usb") || n.startsWith("ncm");
    }

    /** Direct connections from the PC over the USB network. A new one replaces the current session. */
    private void acceptLoop() {
        while (running) {
            try (ServerSocket ss = new ServerSocket()) {
                ss.setReuseAddress(true);
                ss.bind(new InetSocketAddress(DIRECT_PORT));
                server = ss;
                while (running) {
                    Socket s = ss.accept();
                    if (!fromUsbLink(s)) {
                        // Anything else (Wi-Fi, mobile data, ...) could otherwise take over the session: show its
                        // own picture and receive the pen and touch input.
                        Log.w(TAG, "refused connection from " + s.getRemoteSocketAddress() + " (not the USB link)");
                        try { s.close(); } catch (IOException ignored) { }
                        continue;
                    }
                    s.setTcpNoDelay(true);
                    s.setReceiveBufferSize(4 << 20);
                    s.setSendBufferSize(256 << 10);
                    Log.i(TAG, "direct connection from " + s.getRemoteSocketAddress());
                    Socket old;
                    while ((old = directQueue.poll()) != null) try { old.close(); } catch (IOException ignored) { }
                    Socket current = socket;
                    directQueue.offer(s);
                    // End the current session (or adb connect attempt) so netLoop picks this one up.
                    if (current != null) try { current.close(); } catch (IOException ignored) { }
                }
            } catch (IOException e) {
                if (running) {
                    Log.w(TAG, "direct listener: " + e);
                    SystemClock.sleep(1000);
                }
            }
        }
    }

    void stop() {
        running = false;
        ServerSocket ss = server;
        if (ss != null) try { ss.close(); } catch (IOException ignored) { }
        closeSocket();
        if (netThread != null) {
            netThread.interrupt();
            try { netThread.join(2000); } catch (InterruptedException ignored) { }
        }
        releaseDecoder();
    }

    boolean isConnected() { return connected; }

    /** Ends the current session; the PC reconnects (USB network) or we do (adb tunnel), with fresh settings. */
    void reconnect() {
        Socket s = socket;
        if (s != null) try { s.close(); } catch (IOException ignored) { }
    }

    /** Queue a fully built message (header included) for sending. Safe from any thread. */
    void send(byte[] msg) {
        if (connected) outQueue.offer(msg);
    }

    /**
     * Pen and touch: written to the socket right here on the input thread. Handing them to the writer thread cost
     * ~1.2 ms per event (measured on the Tab S8+); the messages are tiny, so the write itself doesn't block.
     */
    void sendInput(byte[] msg) {
        OutputStream os = out;
        if (os == null || !connected) {
            send(msg);
            return;
        }
        try {
            synchronized (writeLock) {
                os.write(msg);
                os.flush();
            }
        } catch (IOException e) {
            Log.i(TAG, "input write: " + e);
            closeSocket();
        }
    }
    private final Object writeLock = new Object();
    private volatile OutputStream out;

    /** Allocates a message with its 5-byte header filled in; payload starts at position 5. */
    static ByteBuffer newMessage(int type, int payloadLen) {
        ByteBuffer b = ByteBuffer.allocate(5 + payloadLen).order(ByteOrder.LITTLE_ENDIAN);
        b.put((byte) type).putInt(payloadLen);
        return b;
    }

    void requestKeyframe() { send(newMessage(C_KEYFRAME, 0).array()); }

    // ------------------------------------------------------------------ network

    private void netLoop() {
        while (running) {
            Socket s = directQueue.poll();
            try {
                if (s == null) {
                    // No direct connection waiting: try the adb tunnel.
                    listener.onStatus("Waiting for PC host on USB…\n(start Tabula on the PC)", false);
                    s = new Socket();
                    s.setTcpNoDelay(true);
                    s.setReceiveBufferSize(4 << 20);
                    s.setSendBufferSize(256 << 10);
                    socket = s;
                    s.connect(new InetSocketAddress("127.0.0.1", PORT), 1000);
                }
                socket = s;
                runSession(s);
            } catch (IOException e) {
                if (running) Log.i(TAG, "connection ended: " + e);
            } finally {
                connected = false;
                if (s != null) try { s.close(); } catch (IOException ignored) { }
                if (socket == s) socket = null;
                releaseDecoder();
            }
            // Wait a little before retrying, but wake up at once for a direct connection.
            if (running && directQueue.isEmpty()) {
                try {
                    Socket d = directQueue.poll(500, TimeUnit.MILLISECONDS);
                    if (d != null) directQueue.offer(d);
                } catch (InterruptedException ignored) { }
            }
        }
    }

    private void runSession(Socket s) throws IOException {
        outQueue.clear();
        connected = true;
        listener.onStatus("Connected", true);

        Thread writer = new Thread(() -> writerLoop(s), "td-writer");
        writer.setPriority(Thread.MAX_PRIORITY);
        writer.start();
        Thread pinger = new Thread(this::pingLoop, "td-ping");
        pinger.start();

        byte[] name = settings.deviceName.getBytes(java.nio.charset.StandardCharsets.UTF_8);
        if (name.length > 200) name = java.util.Arrays.copyOf(name, 200);
        ByteBuffer hello = newMessage(C_HELLO, 36 + 2 + name.length);
        hello.putInt(VERSION).putInt(screenW).putInt(screenH).putInt(refreshHz);
        hello.putInt(settings.codec()).putInt(settings.fps()).putInt(settings.bitrateKbps()).putInt(settings.scalePct());
        hello.putInt(Settings.canDecodeHevc() ? 1 : 0);  // capability bits
        hello.putShort((short) name.length).put(name);    // shown in the PC's tray
        send(hello.array());

        try {
            readLoop(new DataInputStream(new BufferedInputStream(s.getInputStream(), 1 << 18)));
        } finally {
            connected = false;
            writer.interrupt();
            pinger.interrupt();
        }
    }

    private void writerLoop(Socket s) {
        try {
            OutputStream os = new BufferedOutputStream(s.getOutputStream(), 64 << 10);
            out = os;
            while (running && connected) {
                byte[] m = outQueue.take();
                synchronized (writeLock) {
                    os.write(m);
                    // Coalesce whatever else is already queued into the same write.
                    byte[] more;
                    while ((more = outQueue.poll()) != null) os.write(more);
                    os.flush();
                }
            }
        } catch (InterruptedException ignored) {
        } catch (IOException e) {
            Log.i(TAG, "writer: " + e);
            closeSocket();
        } finally {
            out = null;
        }
    }

    private void pingLoop() {
        long lastFrames = framesRendered;
        long lastT = SystemClock.elapsedRealtime();
        int tick = 0;
        try {
            while (running && connected) {
                Thread.sleep(250);
                ByteBuffer p = newMessage(C_PING, 8);
                p.putLong(System.nanoTime());
                send(p.array());
                if (++tick % 8 != 0) continue;  // report every 2 s
                long now = SystemClock.elapsedRealtime();
                long f = framesRendered;
                String line = String.format(Locale.US,
                        "%.1f fps shown, rtt %.2f ms, since host present (avg/p95/max ms): arrived %s, decoded %s, "
                                + "input drops %d%s",
                        (f - lastFrames) * 1000.0 / (now - lastT), lastRttNs / 1e6, arriveMs.takeSummary(),
                        decodedMs.takeSummary(), inputDrops,
                        clockValid ? "" : " (clock not synced)");
                Log.d(TAG, line);
                byte[] txt = line.getBytes(java.nio.charset.StandardCharsets.UTF_8);
                ByteBuffer m = newMessage(C_STATS, txt.length);
                m.put(txt);
                send(m.array());
                lastFrames = f;
                lastT = now;
            }
        } catch (InterruptedException ignored) { }
    }

    private void readLoop(DataInputStream in) throws IOException {
        byte[] hdr = new byte[5];
        byte[] buf = new byte[1 << 20];
        while (running) {
            in.readFully(hdr);
            int type = hdr[0] & 0xff;
            int len = (hdr[1] & 0xff) | ((hdr[2] & 0xff) << 8) | ((hdr[3] & 0xff) << 16) | ((hdr[4] & 0xff) << 24);
            if (len < 0 || len > (64 << 20)) throw new IOException("bad message length " + len);
            if (buf.length < len) buf = new byte[Math.max(len, buf.length * 2)];
            in.readFully(buf, 0, len);
            ByteBuffer b = ByteBuffer.wrap(buf, 0, len).order(ByteOrder.LITTLE_ENDIAN);

            switch (type) {
                case H_CONFIG: {
                    int w = b.getInt(), h = b.getInt(), codec = b.getInt();
                    configureDecoder(w, h, codec);
                    listener.onVideoSize(w, h);
                    break;
                }
                case H_VIDEO: {
                    int flags = b.get() & 0xff;
                    long ptsUs = b.getLong();
                    long nowNs = System.nanoTime();
                    if (clockValid) {
                        double ms = sinceHostPresentMs(nowNs, ptsUs);
                        arriveMs.add(ms);
                        if (ms > 30)  // diagnostic: what do late frames look like?
                            Log.i(TAG, String.format(Locale.US, "late frame: %.1f ms, %d bytes, flags %d, %.1f ms since prev "
                                    + "arrival, pts step %.1f ms", ms, len - 9, flags, (nowNs - lastArrivalNs) / 1e6,
                                    (ptsUs - lastPtsUs) / 1000.0));
                    }
                    lastArrivalNs = nowNs;
                    lastPtsUs = ptsUs;
                    int vhdr = 9;
                    if ((flags & VF_INK_MARK) != 0) {  // host ink test: this frame first shows a pen touchdown
                        inkTaps.put(ptsUs, b.getLong());
                        vhdr = 17;
                    }
                    feedDecoder(buf, vhdr, len - vhdr, flags, ptsUs);
                    break;
                }
                case H_CURSOR_POS: {
                    int x = b.getInt(), y = b.getInt();
                    boolean vis = b.get() != 0;
                    listener.onCursorPos(x, y, vis);
                    break;
                }
                case H_CURSOR_SHAPE: {
                    int w = b.getInt(), h = b.getInt(), hx = b.getInt(), hy = b.getInt();
                    if (w > 0 && h > 0 && w * h * 4 <= len - 16) {
                        int[] px = new int[w * h];
                        b.asIntBuffer().get(px);
                        listener.onCursorShape(w, h, hx, hy, px);
                    }
                    break;
                }
                case H_PONG: {
                    long t1 = System.nanoTime();
                    long t0 = b.getLong();
                    lastRttNs = t1 - t0;
                    if (len >= 16) {
                        long hostUs = b.getLong();
                        pingRtt[pingIdx] = t1 - t0;
                        pingOffset[pingIdx] = hostUs - (t0 + t1) / 2000;
                        pingIdx = (pingIdx + 1) % pingRtt.length;
                        int best = -1;
                        for (int i = 0; i < pingRtt.length; i++)
                            if (pingRtt[i] > 0 && (best < 0 || pingRtt[i] < pingRtt[best])) best = i;
                        clockOffsetUs = pingOffset[best];
                        clockValid = true;
                        // Tell the host too, so it can time our pen samples (host_us = tablet_ns / 1000 + offset).
                        ByteBuffer c = newMessage(C_CLOCK, 8);
                        c.putLong(clockOffsetUs);
                        send(c.array());
                    }
                    break;
                }
                default:
                    Log.w(TAG, "unknown message type " + type);
            }
        }
    }

    private void closeSocket() {
        Socket s = socket;
        socket = null;
        if (s != null) try { s.close(); } catch (IOException ignored) { }
    }

    // ------------------------------------------------------------------ decoder

    // Asynchronous decoding: the network thread never waits for the decoder. A frame goes straight into a free
    // input buffer, or waits in `pending` until the decoder hands one back (callbacks on decodeThread).
    private static final int MAX_PENDING = 4;
    private final Object decLock = new Object();
    private final ArrayDeque<Integer> freeInputs = new ArrayDeque<>();
    private final ArrayDeque<Frame> pending = new ArrayDeque<>();
    private boolean waitForKey;  // after an overflow, skip frames until the next keyframe
    private HandlerThread decodeThread;
    private Handler decodeHandler;

    private static final class Frame {
        final byte[] data; final int flags; final long ptsUs;
        Frame(byte[] d, int f, long p) { data = d; flags = f; ptsUs = p; }
    }

    private void configureDecoder(int w, int h, int codec) throws IOException {
        releaseDecoder();
        String mime = codec == 1 ? MediaFormat.MIMETYPE_VIDEO_HEVC : MediaFormat.MIMETYPE_VIDEO_AVC;
        MediaFormat fmt = MediaFormat.createVideoFormat(mime, w, h);
        fmt.setInteger(MediaFormat.KEY_LOW_LATENCY, 1);
        fmt.setInteger(MediaFormat.KEY_PRIORITY, 0);              // realtime
        fmt.setInteger(MediaFormat.KEY_OPERATING_RATE, Short.MAX_VALUE);
        fmt.setInteger(MediaFormat.KEY_MAX_INPUT_SIZE, Math.max(w * h, 1 << 20));
        // Qualcomm vendor extensions: output frames in decode order, no reordering delay.
        fmt.setInteger("vendor.qti-ext-dec-low-latency.enable", 1);
        fmt.setInteger("vendor.qti-ext-dec-picture-order.enable", 1);

        if (decodeThread == null) {
            decodeThread = new HandlerThread("td-decode", Process.THREAD_PRIORITY_URGENT_DISPLAY);
            decodeThread.start();
            decodeHandler = new Handler(decodeThread.getLooper());
        }
        MediaCodec dec = MediaCodec.createDecoderByType(mime);
        dec.setCallback(new MediaCodec.Callback() {
            @Override public void onInputBufferAvailable(MediaCodec c, int idx) {
                synchronized (decLock) {
                    if (c != decoder) return;
                    Frame f = pending.poll();
                    if (f != null) queueFrame(c, idx, f.data, 0, f.data.length, f.flags, f.ptsUs);
                    else freeInputs.add(idx);
                }
            }
            @Override public void onOutputBufferAvailable(MediaCodec c, int idx, MediaCodec.BufferInfo info) {
                if (c != decoder) return;
                if (clockValid) decodedMs.add(sinceHostPresentMs(System.nanoTime(), info.presentationTimeUs));
                Long tapNs = inkTaps.isEmpty() ? null : inkTaps.remove(info.presentationTimeUs);
                try {
                    c.releaseOutputBuffer(idx, true);  // render now; no pacing on our side
                    framesRendered++;
                    // Host ink test: pen touchdown event -> the frame showing it handed to the display. Paired with
                    // SurfaceFlinger's present times (dumpsys SurfaceFlinger --latency) for pen -> on screen.
                    if (tapNs != null)
                        Log.i("TabulaInk", "tap " + tapNs + " released " + System.nanoTime());
                } catch (IllegalStateException ignored) { }
            }
            @Override public void onError(MediaCodec c, MediaCodec.CodecException e) {
                Log.w(TAG, "decoder error: " + e);
                requestKeyframe();
            }
            @Override public void onOutputFormatChanged(MediaCodec c, MediaFormat f) {
                Log.i(TAG, "output format " + f);
            }
        }, decodeHandler);
        dec.configure(fmt, surface, null, 0);
        synchronized (decLock) {
            freeInputs.clear();
            pending.clear();
            waitForKey = false;
            decoder = dec;
        }
        dec.start();
        Log.i(TAG, "decoder " + dec.getName() + " " + w + "x" + h + " " + mime + " (async)");
    }

    /** Called on the network thread; never blocks. */
    private void feedDecoder(byte[] data, int off, int len, int flags, long ptsUs) {
        synchronized (decLock) {
            MediaCodec dec = decoder;
            if (dec == null) return;
            boolean key = (flags & 3) != 0;
            if (waitForKey && !key) return;
            waitForKey = false;
            Integer idx = pending.isEmpty() ? freeInputs.poll() : null;
            if (idx != null) {
                queueFrame(dec, idx, data, off, len, flags, ptsUs);
                return;
            }
            if (pending.size() >= MAX_PENDING) {
                // The decoder fell behind: drop everything queued and restart from a keyframe instead of
                // letting latency pile up.
                inputDrops += pending.size() + 1;
                pending.clear();
                if (!key) {
                    waitForKey = true;
                    requestKeyframe();
                    return;
                }
            }
            byte[] copy = new byte[len];
            System.arraycopy(data, off, copy, 0, len);
            pending.add(new Frame(copy, flags, ptsUs));
        }
    }

    // Must hold decLock.
    private void queueFrame(MediaCodec dec, int idx, byte[] data, int off, int len, int flags, long ptsUs) {
        try {
            ByteBuffer ib = dec.getInputBuffer(idx);
            ib.clear();
            ib.put(data, off, len);
            int f = 0;
            if ((flags & 2) != 0) f |= MediaCodec.BUFFER_FLAG_CODEC_CONFIG;
            if ((flags & 1) != 0) f |= MediaCodec.BUFFER_FLAG_KEY_FRAME;
            dec.queueInputBuffer(idx, 0, len, ptsUs, f);
        } catch (IllegalStateException e) {
            Log.w(TAG, "feed: " + e);
            requestKeyframe();
        }
    }

    private void releaseDecoder() {
        MediaCodec dec;
        synchronized (decLock) {
            dec = decoder;
            decoder = null;
            freeInputs.clear();
            pending.clear();
        }
        if (dec != null) {
            try { dec.stop(); } catch (Exception ignored) { }
            dec.release();
        }
    }
}
