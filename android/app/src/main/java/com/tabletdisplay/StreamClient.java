package com.tabletdisplay;

import android.media.MediaCodec;
import android.media.MediaFormat;
import android.os.SystemClock;
import android.util.Log;
import android.view.Surface;

import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.DataInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.concurrent.LinkedBlockingQueue;

/**
 * Owns the TCP connection to the PC host and the hardware video decoder.
 * See PROTOCOL.md in the repository root for the message format.
 */
final class StreamClient {
    static final String TAG = "TabletDisplay";
    static final int PORT = 47800;
    static final int VERSION = 1;

    // host -> tablet
    static final int H_CONFIG = 0x01, H_VIDEO = 0x02, H_CURSOR_POS = 0x03, H_CURSOR_SHAPE = 0x04, H_PONG = 0x05;
    // tablet -> host
    static final int C_HELLO = 0x10, C_PEN = 0x11, C_TOUCH = 0x12, C_KEYFRAME = 0x13, C_PING = 0x14;

    interface Listener {
        void onStatus(String text, boolean connected);
        void onVideoSize(int w, int h);
        void onCursorPos(int x, int y, boolean visible);
        void onCursorShape(int w, int h, int hotX, int hotY, int[] argb);
    }

    private final Surface surface;
    private final Listener listener;
    private final int screenW, screenH, refreshHz;

    private volatile boolean running;
    private volatile boolean connected;
    private Thread netThread;
    private volatile Socket socket;
    private final LinkedBlockingQueue<byte[]> outQueue = new LinkedBlockingQueue<>();

    private MediaCodec decoder;
    private Thread outputThread;
    private volatile int framesRendered;
    private volatile long lastRttNs;

    StreamClient(Surface surface, int screenW, int screenH, int refreshHz, Listener listener) {
        this.surface = surface;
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
    }

    void stop() {
        running = false;
        closeSocket();
        if (netThread != null) {
            netThread.interrupt();
            try { netThread.join(2000); } catch (InterruptedException ignored) { }
        }
        releaseDecoder();
    }

    boolean isConnected() { return connected; }

    /** Queue a fully built message (header included) for sending. Safe from any thread. */
    void send(byte[] msg) {
        if (connected) outQueue.offer(msg);
    }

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
            Socket s = new Socket();
            try {
                listener.onStatus("Waiting for PC host on USB…\n(run tabletdisplay.exe on the PC)", false);
                s.setTcpNoDelay(true);
                s.setReceiveBufferSize(4 << 20);
                s.setSendBufferSize(256 << 10);
                s.connect(new InetSocketAddress("127.0.0.1", PORT), 1000);
                socket = s;
                runSession(s);
            } catch (IOException e) {
                if (running) Log.i(TAG, "connection ended: " + e);
            } finally {
                connected = false;
                closeSocket();
                releaseDecoder();
            }
            if (running) SystemClock.sleep(500);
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

        ByteBuffer hello = newMessage(C_HELLO, 16);
        hello.putInt(VERSION).putInt(screenW).putInt(screenH).putInt(refreshHz);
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
            while (running && connected) {
                byte[] m = outQueue.take();
                os.write(m);
                // Coalesce whatever else is already queued into the same write.
                byte[] more;
                while ((more = outQueue.poll()) != null) os.write(more);
                os.flush();
            }
        } catch (InterruptedException ignored) {
        } catch (IOException e) {
            Log.i(TAG, "writer: " + e);
            closeSocket();
        }
    }

    private void pingLoop() {
        long lastFrames = framesRendered;
        long lastT = SystemClock.elapsedRealtime();
        try {
            while (running && connected) {
                Thread.sleep(1000);
                ByteBuffer p = newMessage(C_PING, 8);
                p.putLong(System.nanoTime());
                send(p.array());
                long now = SystemClock.elapsedRealtime();
                long f = framesRendered;
                Log.d(TAG, String.format("stats: %.1f fps, rtt %.2f ms",
                        (f - lastFrames) * 1000.0 / (now - lastT), lastRttNs / 1e6));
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
                    feedDecoder(buf, 9, len - 9, flags, ptsUs);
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
                    lastRttNs = System.nanoTime() - b.getLong();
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

        MediaCodec dec = MediaCodec.createDecoderByType(mime);
        dec.configure(fmt, surface, null, 0);
        dec.start();
        Log.i(TAG, "decoder " + dec.getName() + " " + w + "x" + h + " " + mime);
        decoder = dec;

        outputThread = new Thread(() -> outputLoop(dec), "td-decode-out");
        outputThread.setPriority(Thread.MAX_PRIORITY);
        outputThread.start();
    }

    private void feedDecoder(byte[] data, int off, int len, int flags, long ptsUs) {
        MediaCodec dec = decoder;
        if (dec == null) return;
        try {
            int idx = dec.dequeueInputBuffer(100_000);
            if (idx < 0) {
                Log.w(TAG, "decoder input full, dropping frame");
                requestKeyframe();
                return;
            }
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

    private void outputLoop(MediaCodec dec) {
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        while (running && decoder == dec) {
            try {
                int idx = dec.dequeueOutputBuffer(info, 50_000);
                if (idx >= 0) {
                    // Render immediately; we never hold frames back for vsync pacing.
                    dec.releaseOutputBuffer(idx, true);
                    framesRendered++;
                } else if (idx == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    Log.i(TAG, "output format " + dec.getOutputFormat());
                }
            } catch (IllegalStateException e) {
                break;
            }
        }
    }

    private void releaseDecoder() {
        MediaCodec dec = decoder;
        decoder = null;
        if (outputThread != null) {
            try { outputThread.join(500); } catch (InterruptedException ignored) { }
            outputThread = null;
        }
        if (dec != null) {
            try { dec.stop(); } catch (Exception ignored) { }
            dec.release();
        }
    }
}
