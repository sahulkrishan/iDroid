// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.os.Process;
import android.os.SystemClock;

import java.io.DataInputStream;
import java.io.File;
import java.io.IOException;
import java.io.OutputStream;
import java.lang.ref.WeakReference;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The client end of ikernel's panel link (kernel/hostlink.h): frames, the panel's power
 * state and the motion sensors iOS wants come in, touches, button changes and the sensors'
 * samples (MotionSensors) go out. Reconnects for as long as it runs.
 */
final class PanelLink {
    private static final int FRAME = 0x42464449;  // 'IDFB'
    static final int POWER = 0x57504449;  // 'IDPW': also the first thing a server sends
    private static final int TOUCH = 0x43544449;  // 'IDTC'
    private static final int TRACKPAD = 0x50544449;  // 'IDTP'
    private static final int POINTER = 0x54504449;  // 'IDPT'
    private static final int KEY = 0x594B4449;    // 'IDKY'
    private static final int KEYBOARD = 0x424B4449; // 'IDKB'
    private static final int KEYBOARD_KEY = 0x4b4b4449; // 'IDKK'
    private static final int KEYBOARD_LEDS = 0x4C4B4449; // 'IDKL'
    private static final int WHEEL = 0x52434449;  // 'IDCR'
    private static final int NO_PICTURES = 0x504E4449;  // 'IDNP'
    private static final int SENSOR_RATE = 0x52534449;  // 'IDSR'
    private static final int SENSOR = 0x4E534449;       // 'IDSN'
    private static final int DEVICE_MOTION = 0x4D444449;  // 'IDDM'
    private static final int CURSOR_OPT_IN = 0x55434449;  // 'IDCU'
    private static final int CURSOR_IMAGE = 0x42434449;   // 'IDCB'
    private static final int CURSOR_POS = 0x50434449;     // 'IDCP'
    private static final int STYLUS_ATTR = 0x41504449;    // 'IDPA'
    private static final int STYLUS = 0x4E504449;         // 'IDPN'
    private static final int GAMEPAD_DEVICE = 0x44474449; // 'IDGD'
    private static final int GAMEPAD = 0x50474449;        // 'IDGP'
    private static final int MOUSE_DEVICE = 0x444D4449;   // 'IDMD'
    private static final int MOUSE_REPORT = 0x524D4449;   // 'IDMR'
    private static final int GAMEPAD_LIGHTS = 0x4c474449; // 'IDGL'
    private static final int GAMEPAD_MOTOR = 0x56474449;  // 'IDGV'
    private static final int GAMEPAD_SENSOR = 0x53474449; // 'IDGS'
    private static final int GAMEPAD_TOUCH = 0x54474449;  // 'IDGT'
    private static final int GAMEPAD_COLOR = 0x43474449;  // 'IDGC'
    private static final int GAMEPAD_ENABLE = 0x45474449; // 'IDGE'
    volatile int panelOrientation = 1;

    static final int DOWN = 0, MOVE = 1, UP = 2, CANCEL = 3;
    static final int STYLUS_HOVER_ENTER = 0, STYLUS_HOVER_MOVE = 1, STYLUS_HOVER_EXIT = 2,
            STYLUS_DOWN = 3, STYLUS_MOVE = 4, STYLUS_UP = 5, STYLUS_CANCEL = 6;
    static final int STYLUS_FLAG_IN_RANGE = 1, STYLUS_FLAG_TOUCH = 2,
            STYLUS_FLAG_ERASER = 4, STYLUS_FLAG_BARREL = 8;
    static final int POINTER_ABSOLUTE = 1;
    /** HID usage pages. */
    static final int PAGE_KEYBOARD = 0x07, PAGE_CONSUMER = 0x0C;
    static final int USAGE_RETURN = 0x28;  // Keyboard Return (Enter)
    /** HID consumer page usages of the phone's buttons. */
    static final int USAGE_POWER = VolumeKeys.POWER;
    /** A watch's Digital Crown, pressed (a phone's Home button). */
    static final int USAGE_HOME = 0x40;
    // Media keys of the consumer page (HID Usage Tables, 15).
    static final int USAGE_PLAY = 0xB0, USAGE_PAUSE = 0xB1, USAGE_NEXT = 0xB5, USAGE_PREVIOUS = 0xB6,
            USAGE_PLAY_PAUSE = 0xCD, USAGE_MUTE = 0xE2;

    interface Listener {
        /** A frame: width * height RGBA pixels, valid until return. True if the bitmap path used it. */
        boolean onFrame(int width, int height, ByteBuffer pixels);
        /** Power and maximum refresh rate from the same display notification. */
        void onPower(PanelLink source, boolean on, int hz);
        void onBrightness(PanelLink source, int percent);
        void onConnection(PanelLink source, int connection); // zero when disconnected
        default void onCursorImage(int width, int height, ByteBuffer pixels) {}
        default void onCursorPos(int x, int y, int w, int h, int panelW, int panelH, boolean visible) {}
    }

    private final Listener listener;
    final Gamepad gamepad;
    private final android.content.Context context;
    private MotionSensors sensors;
    private volatile int displayQuarterTurns;
    private final PanelOutbox outbox = new PanelOutbox();
    private final PanelOutput outgoing = outbox.input;
    private long macTextUntil;
    private int connection;
    private boolean inputReady;  // UI thread has reset its input state for this connection
    private volatile boolean running = true;
    private boolean started;
    private File path;
    private volatile HostSocket socket;
    private OutputStream output;
    private boolean firstTouch;
    private volatile boolean ringer = true;  // the ring/silent switch: at ring (ringer())
    private volatile boolean ringerSet;      // true once ringer() has recorded the phone's mode
    final Keyboard keyboard = new Keyboard(this);
    private Thread reader, writer;

    PanelLink(Listener listener, android.content.Context context, Gamepad gamepad) {
        this.listener = listener;
        this.context = context;
        this.gamepad = gamepad;
        gamepad.bind(this);
    }

    /** The socket a system serves the link on, beside the device's root (--panel-socket). */
    static File socketPath(android.content.Context c) {
        return new File(Kernel.home(c), "panel.sock");
    }

    synchronized void start(File path) {
        if (!running || started || path == null) return;
        this.path = path;
        started = true;
        sensors = new MotionSensors(context, this);
        sensors.setDisplayQuarterTurns(displayQuarterTurns);
        reader = new Thread(this::readLoop, "panel-link-in");
        writer = new Thread(this::writeLoop, "panel-link-out");
        reader.start();
        writer.start();
    }

    void refreshDisplayRotation() {
        MotionSensors ms;
        synchronized (this) { ms = sensors; }
        if (ms != null) ms.refreshDisplayRotation();
    }

    /** True once the activity has retired this link, not on a temporary disconnect. */
    boolean stopped() {
        return !running;
    }

    void stop() {
        HostSocket s;
        Thread r, w;
        MotionSensors ms;
        synchronized (this) {
            running = false;
            inputReady = false;
            s = socket;
            r = reader;
            w = writer;
            ms = sensors;
        }
        if (s != null && w != null && w.isAlive() && w != Thread.currentThread()) {
            synchronized (this) { notifyAll(); }
            try { w.join(100); } catch (InterruptedException e) { Thread.currentThread().interrupt(); }
        }
        if (s != null) {
            try { s.close(); } catch (IOException ignored) { }
        }
        if (r != null) r.interrupt();
        if (w != null) w.interrupt();
        if (ms != null) ms.quit();
    }

    synchronized boolean beginInput(int generation) {
        if (!running || socket == null || generation != connection) return false;
        inputReady = true;
        return true;
    }

    /**
     * A touch change that happened at `nanos` of the monotonic clock (a MotionEvent's time);
     * 0: now, as the server gets it.
     */
    synchronized void touch(long nanos, int finger, int phase, float x, float y, boolean trackpad) {
        if (!inputReady) return;
        // iOS can miss the first orientation during startup. Without a fresh sample,
        // AssistiveTouch can wait for the phone to turn before opening its menu.
        if (!trackpad && firstTouch && phase == DOWN) {
            firstTouch = false;
            sensors.refreshOrientation();
        }
        sample(nanos, trackpad ? TRACKPAD : TOUCH).putInt(finger).putInt(phase).putFloat(x).putFloat(y);
    }

    /** An Apple Pencil stylus pose and sample (hostlink.h), taken at `nanos` of the monotonic clock. */
    synchronized void stylus(long nanos, int phase, int flags, float x, float y,
                float pressure, float tiltRad, float azimuthRad) {
        if (!inputReady) return;
        sample(nanos, STYLUS_ATTR).putFloat(pressure).putFloat(tiltRad).putFloat(azimuthRad).putInt(flags)
                .putInt(STYLUS).putInt(phase).putInt(flags).putFloat(x).putFloat(y);
    }

    /** Syncs iOS's device orientation sensor with Android's display rotation (0..3). */
    void setDisplayQuarterTurns(int quarterTurns) {
        displayQuarterTurns = quarterTurns & 3;
        MotionSensors ms;
        synchronized (this) { ms = sensors; }
        if (ms != null) ms.setDisplayQuarterTurns(displayQuarterTurns);
    }

    /** Re-emits the current display orientation once iOS's Home Screen is up. */
    void resyncOrientation() {
        MotionSensors ms;
        synchronized (this) { ms = sensors; }
        if (ms != null) ms.resyncOrientation();
    }
    /** Pointer movement (relative pixels, or normalized 0..1 with POINTER_ABSOLUTE) and button mask. */
    synchronized void pointer(long nanos, int buttons, int flags, float x, float y) {
        if (!inputReady) return;
        sample(nanos, POINTER).putInt(buttons).putInt(flags).putFloat(x).putFloat(y);
    }

    /** A motion sensor's sample (MotionSensors), taken at `nanos` of the monotonic clock. */
    synchronized void sensor(long nanos, int sensor, float x, float y, float z) {
        if (sensor == MotionSensors.ORIENTATION && x >= 1 && x <= 4) panelOrientation = (int) x;
        // A stalled writer must not build a backlog of samples ahead of touches. The
        // orientation is sent only when it changes: never left out.
        if (!running || socket == null) return;
        boolean priority = sensor == MotionSensors.ORIENTATION;
        if (!priority && outbox.full()) return;
        (priority ? sample(nanos, SENSOR) : motionSample(nanos, SENSOR))
                .putInt(sensor).putFloat(x).putFloat(y).putFloat(z);
    }

    /** Device motion: attitude x, y, z, w, rotation rate, user acceleration (hostlink.h). */
    synchronized void deviceMotion(long nanos, float[] m) {
        if (!running || socket == null || outbox.full()) return;
        ByteBuffer b = motionSample(nanos, DEVICE_MOTION);
        for (float v : m) b.putFloat(v);
        b.putInt(0);
    }

    // Callers hold the link lock until the whole sample is in the buffer.
    private ByteBuffer motionSample(long nanos, int magic) {
        if (outbox.isEmpty()) notifyAll();
        return outbox.sensor(nanos, magic);
    }

    private ByteBuffer sample(long nanos, int magic) {
        if (outgoing.size() == 0) notifyAll();
        return outgoing.sample(nanos, magic);
    }

    void key(int usage, boolean down) {
        hidKey(PAGE_CONSUMER, usage, down);
    }

    /** Sends a HID key press/release on any usage page (0x07 keyboard, 0x0C consumer). */
    synchronized void hidKey(int page, int usage, boolean down) {
        if (!running || socket == null) return;
        packet(KEY).putInt(page).putInt(usage).putInt(down ? 1 : 0).putInt(0);
    }

    // One outbox entry: a reconnect or batch boundary must not split the two key records.
    void keyPair(int page, int first, boolean firstDown, int second, boolean secondDown) {
        ByteBuffer pair = ByteBuffer.allocate(40).order(ByteOrder.LITTLE_ENDIAN);
        pair.putInt(KEY).putInt(page).putInt(first).putInt(firstDown ? 1 : 0).putInt(0);
        pair.putInt(KEY).putInt(page).putInt(second).putInt(secondDown ? 1 : 0).putInt(0);
        send(pair);
    }

    void tapReturn() {
        keyPair(PAGE_KEYBOARD, USAGE_RETURN, true, USAGE_RETURN, false);
    }

    /** A complete IME commit or nothing. Never split the chord for a code point. */
    synchronized boolean macText(String text) {
        // CRLF is one line break. Check the queue limit after normalizing it.
        if (text.length() > 512 || !MacKeyMap.canTypeText(text)) return false;
        text = text.replace("\r\n", "\n");
        if (!running || socket == null) return false;
        if (text.length() > 256 - outgoing.textPending()) return false;
        if (outgoing.size() == 0) notifyAll();
        for (int i = 0; i < text.length(); i++) {
            int[] keys = MacKeyMap.textKeys(text.charAt(i));
            ByteBuffer packet = ByteBuffer.allocate(keys.length * 20).order(ByteOrder.LITTLE_ENDIAN);
            for (int k : keys)
                packet.putInt(KEY).putInt(PAGE_KEYBOARD).putInt(Math.abs(k)).putInt(k > 0 ? 1 : 0).putInt(0);
            outgoing.text(packet.array(), keys[0] == MacKeyMap.HID_LALT);
        }
        return true;
    }

    synchronized boolean macTextBusy() {
        return outgoing.textPending() != 0 || SystemClock.uptimeMillis() < macTextUntil;
    }

    synchronized void cancelMacText() {
        outgoing.cancelText();
    }

    /** The ring/silent switch's position: at ring, or at silent. Each new server is told it. */
    void ringer(boolean ring) {
        if (ringerSet && ringer == ring) return;
        ringer = ring;
        ringerSet = true;
        sendRinger();
    }

    private void sendRinger() {  // the telephony page's Ringer key, down at ring
        hidKey(0x0B, 0x2E, ringer);
    }

    synchronized void keyboardKey(long nanos, int slot, int page, int usage, boolean down) {
        if (!running || socket == null) return;
        sample(nanos, KEYBOARD_KEY).putInt(slot).putInt(page).putInt(usage).putInt(down ? 1 : 0);
    }

    synchronized void gamepadDevice(int slot, int vendor, int product, String name, String uuid, int flags) {
        if (socket != null) send(devicePacket(GAMEPAD_DEVICE, slot, vendor, product, flags, uuid, name));
    }

    synchronized void keyboardDevice(int slot, android.view.InputDevice device, String uuid, int flags) {
        if (socket == null) return;
        send(devicePacket(KEYBOARD, slot, device == null ? 0 : device.getVendorId(),
                device == null ? 0 : device.getProductId(), flags, uuid, device == null ? null : device.getName()));
    }

    synchronized void mouseDevice(int slot, MouseState.Device device) {
        if (!inputReady) return;
        send(device == null ? devicePacket(MOUSE_DEVICE, slot, 0, 0, 0, null, null)
                : devicePacket(MOUSE_DEVICE, slot, device.vendor, device.product, device.flags(), device.uuid, device.name));
    }

    private static ByteBuffer devicePacket(int magic, int slot, int vendor, int product, int flags, String uuid, String name) {
        ByteBuffer b = ByteBuffer.allocate(188).order(ByteOrder.LITTLE_ENDIAN).putInt(magic).putInt(slot);
        if (name != null) {
            b.putInt(vendor).putInt(product).putInt(flags);
            b.put(uuid.getBytes(java.nio.charset.StandardCharsets.US_ASCII));
            b.position(60);
            b.limit(187); // leave a NUL and do not split a multibyte character
            java.nio.charset.StandardCharsets.UTF_8.newEncoder().encode(java.nio.CharBuffer.wrap(name), b, true);
        }
        return b;
    }

    /**
     * A game controller's state (hostlink.h's 'IDGP'): slot in the high byte of buttons,
     * then the sticks' x and y (-1..1, y positive up) and the triggers (0..1).
     */
    synchronized void gamepad(long nanos, int slot, int buttons, float lx, float ly, float rx, float ry, float lt, float rt) {
        if (!running || socket == null) return;
        sample(nanos, GAMEPAD).putInt(slot << 24 | buttons)
                .putFloat(lx).putFloat(ly).putFloat(rx).putFloat(ry).putFloat(lt).putFloat(rt);
    }

    synchronized void gamepadSensor(long nanos, int slot, int sensor, float x, float y, float z) {
        if (!running || socket == null || outgoing.size() > 8) return;
        sample(nanos, GAMEPAD_SENSOR).putInt(slot << 24 | sensor).putFloat(x).putFloat(y).putFloat(z);
    }

    synchronized void gamepadTouch(long nanos, int slot, int contacts, float x, float y, float x2, float y2) {
        if (!running || socket == null) return;
        sample(nanos, GAMEPAD_TOUCH).putInt(slot << 24 | contacts).putFloat(x).putFloat(y).putFloat(x2).putFloat(y2);
    }

    /** A wheel's turn (a watch's Digital Crown), in a scroll event's units. */
    void wheel(float turn) {
        wheel(turn, 0f);
    }

    synchronized void wheel(float dy, float dx) {
        if (!running || socket == null) return;
        packet(WHEEL).putFloat(dy).putFloat(dx).putInt(0).putInt(0);
    }

    synchronized void mouseReport(long nanos, int slot, int buttons, float dx, float dy, float sx, float sy) {
        if (!inputReady) return;
        if (outgoing.size() == 0) notifyAll();
        outgoing.mouse(nanos, MOUSE_REPORT, slot, buttons, dx, dy, sx, sy);
    }

    private ByteBuffer packet(int magic) {
        if (outgoing.size() == 0) notifyAll();
        return outgoing.packet(magic);
    }

    private synchronized void send(ByteBuffer packet) {
        if (socket == null || !running) return;
        if (outgoing.size() == 0) notifyAll();
        outgoing.add(packet.array());
    }

    // Keep the staging buffer across software frames. On GPU handoff it can go:
    // any late packets (including the first on reconnect) reuse it only until GC.
    private volatile ByteBuffer frameBuffer;
    private WeakReference<ByteBuffer> spare = new WeakReference<>(null);

    void releaseFrameBuffer() {
        frameBuffer = null;
    }

    private void readFrame(DataInputStream in, int width, int height) throws IOException {
        int size = width * height * 4;
        ByteBuffer pixels = frameBuffer;
        if (pixels == null) pixels = spare.get();
        if (pixels == null || pixels.capacity() != size) {
            pixels = ByteBuffer.allocate(size);
            spare = new WeakReference<>(pixels);
        }
        // Only the reader touches the bytes. Publish before the callback so a
        // concurrent handoff can drop the cache without interrupting this read.
        frameBuffer = pixels;
        in.readFully(pixels.array(), 0, size);
        if (!running) return;
        pixels.rewind();
        if (!listener.onFrame(width, height, pixels)) releaseFrameBuffer();
    }

    private void readLoop() {
        ByteBuffer cursorPixels = null;
        byte[] header = new byte[16];
        int attempt = 0;
        while (running) {
            boolean notified = false;
            try (HostSocket s = HostSocket.connect(path)) {
                OutputStream out = s.getOutputStream();
                attempt = 0;
                synchronized (this) {
                    if (!running) break;
                    connection++;
                    firstTouch = true;
                    socket = s;
                    output = out;
                    // The pictures the GPU's host shows come as its buffers (DisplayLink), not here.
                    if (DisplayLink.LOADED) packet(NO_PICTURES).putInt(1).putInt(0).putInt(0).putInt(0);
                    packet(CURSOR_OPT_IN).putInt(1).putInt(0).putInt(0).putInt(0);
                }
                sendRinger();
                sensors.seedHostOrientation();
                keyboard.connected();
                gamepad.connected(this);
                listener.onConnection(this, connection);
                notified = true;
                DataInputStream in = new DataInputStream(s.getInputStream());
                int power = -1, rate = -1, percent = -1;
                while (running) {
                    in.readFully(header);
                    // stop() can retire this reader during a read. Don't allocate a
                    // picture for a retired link, or dispatch pixels it just finished.
                    if (!running) return;
                    ByteBuffer h = ByteBuffer.wrap(header).order(ByteOrder.LITTLE_ENDIAN);
                    int magic = h.getInt(), a = h.getInt(), b = h.getInt(), c = h.getInt();
                    if (magic == POWER) {
                        if (a != power || b != rate) {
                            power = a;
                            rate = b;
                            listener.onPower(this, a != 0, b);
                        }
                        int level = c > 0 && c <= 65537 ? ((c - 1) * 100 + 32768) / 65536 : -1;
                        if (level != percent) {
                            percent = level;
                            listener.onBrightness(this, level);
                        }
                    } else if (magic == KEYBOARD_LEDS) {
                        keyboard.leds(a, b);
                    } else if (magic == GAMEPAD_LIGHTS) {
                        gamepad.playerLights(this, c, a);
                    } else if (magic == GAMEPAD_COLOR) {
                        gamepad.color(this, c, a);
                    } else if (magic == GAMEPAD_ENABLE) {
                        gamepad.motionEnabled(this, c, a != 0);
                    } else if (magic == GAMEPAD_MOTOR) {
                        gamepad.vibrate(this, c, a, b);
                    } else if (magic == SENSOR_RATE) {
                        sensors.rate(a, b);
                    } else if (magic == FRAME && a > 0 && b > 0 && a <= 8192 && b <= 8192) {
                        readFrame(in, a, b);
                    } else if (magic == CURSOR_IMAGE && a > 0 && b > 0 && a <= 1024 && b <= 1024) {
                        int size = a * b * 4;
                        if (cursorPixels == null || cursorPixels.capacity() != size) {
                            cursorPixels = ByteBuffer.allocate(size);
                        }
                        in.readFully(cursorPixels.array(), 0, size);
                        if (!running) return;
                        cursorPixels.rewind();
                        listener.onCursorImage(a, b, cursorPixels);
                    } else if (magic == CURSOR_POS) {
                        int x = (short) (a & 0xFFFF);
                        int y = (short) ((a >>> 16) & 0xFFFF);
                        int w = b & 0xFFFF;
                        int hPx = (b >>> 16) & 0xFFFF;
                        int panelW = c & 0xFFFF;
                        int panelH = (c >>> 16) & 0x7FFF;
                        boolean visible = (c & 0x80000000) != 0;
                        listener.onCursorPos(x, y, w, hPx, panelW, panelH, visible);
                    } else {
                        throw new IOException("unexpected message " + Integer.toHexString(magic));
                    }
                }
            } catch (IOException e) {
                // Not running yet, or gone: try again.
            } finally {
                releaseFrameBuffer();
                sensors.off();
                synchronized (this) {
                    socket = null;
                    output = null;
                    outbox.reset();
                    inputReady = false;
                }
                keyboard.disconnected();
                gamepad.disconnected(this);
                if (notified) listener.onConnection(this, 0);
            }
            try {
                Thread.sleep(BootWait.retryDelayMs(attempt++, 500));
            } catch (InterruptedException e) {
                return;
            }
        }
    }

    private void writeLoop() {
        try {
            Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_DISPLAY);
        } catch (SecurityException | IllegalArgumentException ignored) {
        }
        PanelOutput.Batch batch = null;
        PanelOutput source = null;
        long lastInput = 0;
        PanelOutbox.Text previous = PanelOutbox.Text.NONE;
        while (true) {
            boolean input = false;
            PanelOutbox.Text text = PanelOutbox.Text.NONE;
            try {
                // Dequeue and select the socket together. A reconnect in between
                // must never deliver the old link's button or touch to a new peer.
                OutputStream out;
                synchronized (this) {
                    if (batch != null) {
                        source.recycle(batch);
                        batch = null;
                    }
                    while (running && outbox.isEmpty()) wait();
                    if (outbox.isEmpty()) return;
                    // Wait before dequeue so focus loss can still cancel the text.
                    PanelOutbox.Text next = outgoing.nextText();
                    int gap = next.delayFrom(previous);
                    if (outgoing.size() != 0 && gap != 0) {
                        long delay = lastInput + gap - SystemClock.uptimeMillis();
                        if (delay > 0) {
                            wait(delay);
                            continue;
                        }
                    }
                    source = outbox.next();
                    input = source == outgoing;
                    text = next;
                    batch = source.removeFirst();
                    out = output;
                    // Don't switch the layout back while the final chord is in flight.
                    if (text != PanelOutbox.Text.NONE) macTextUntil = Long.MAX_VALUE;
                }
                batch.writeTo(out);  // unbuffered socket; never wait to fill a batch
                if (input) {
                    previous = text;
                    lastInput = SystemClock.uptimeMillis();
                }
            } catch (InterruptedException e) {
                return;
            } catch (IOException e) {
                if (!running) return;
                // The reader notices the broken connection and reconnects.
            } finally {
                if (text != PanelOutbox.Text.NONE) {
                    synchronized (this) { macTextUntil = SystemClock.uptimeMillis() + 240; }
                }
            }
        }
    }
}
