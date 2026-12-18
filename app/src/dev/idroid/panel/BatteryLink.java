// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.net.LocalSocket;
import android.net.LocalSocketAddress;
import android.os.BatteryManager;
import android.os.Build;

import java.io.IOException;
import java.io.OutputStream;
import java.io.File;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;

/**
 * The client end of ikernel's battery link (kernel/hostlink.h): Android's BatteryManager is
 * the phone's fuel gauge, and what it says becomes the battery iOS's powerd reads
 * (kernel/battery.h). The link is up with the panel's; this reconnects for as long as the
 * app process lives, since iOS goes on running in the background and the battery goes on
 * changing there.
 *
 * The same link carries location fixes from LocationLink via {@link #post}, tagged by their
 * magic. The latest record of each type goes over every new connection, the battery's first.
 */
final class BatteryLink {
    private static final int MAGIC = 0x54424449;  // 'IDBT'
    private static BatteryLink instance;

    private final Context app;
    private final Object lock = new Object();
    // The latest record of each type, by its magic (the battery's first), and the types whose
    // record is not yet sent over the connection there is; both under `lock`.
    private final java.util.LinkedHashMap<Integer, byte[]> last = new java.util.LinkedHashMap<>();
    private final java.util.LinkedHashSet<Integer> fresh = new java.util.LinkedHashSet<>();
    private LocalSocket socket;  // the connection, under `lock`
    private boolean started;
    private int pokeGen;         // bumped on boot to wake reconnect backoff immediately

    private BatteryLink(Context c) {
        app = c;
    }

    static File socketPath(Context c) {
        return socketPath(c, Device.current(c));
    }

    private static File socketPath(Context c, Device device) {
        return new File(device.home(c), "battery.sock");
    }

    static synchronized void start(Context c) {
        if (instance == null) instance = new BatteryLink(c.getApplicationContext());
        instance.begin();
    }

    /** Wakes any reconnect backoff immediately when a new ikernel process starts. */
    static void poke() {
        BatteryLink link;
        synchronized (BatteryLink.class) {
            link = instance;
        }
        if (link == null) return;
        synchronized (link.lock) {
            link.pokeGen++;
            link.lock.notifyAll();
        }
    }

    /** A record of another type (its magic first, little-endian; kernel/hostlink.h) for ikernel. */
    static void post(Context c, byte[] record) {
        BatteryLink link;
        synchronized (BatteryLink.class) {
            if (instance == null) instance = new BatteryLink(c.getApplicationContext());
            link = instance;
        }
        link.put(record);
    }

    private void put(byte[] record) {
        int magic = ByteBuffer.wrap(record).order(ByteOrder.LITTLE_ENDIAN).getInt(0);
        synchronized (lock) {
            byte[] was = last.get(magic);
            if (was != null && java.util.Arrays.equals(was, record)) return;
            last.put(magic, record);
            fresh.add(magic);
            lock.notifyAll();
        }
    }

    private void begin() {
        if (started) return;
        started = true;
        BroadcastReceiver receiver = new BroadcastReceiver() {
            @Override
            public void onReceive(Context context, Intent intent) {
                publish(intent);
            }
        };
        IntentFilter filter = new IntentFilter(Intent.ACTION_BATTERY_CHANGED);
        if (Build.VERSION.SDK_INT >= 33)
            app.registerReceiver(receiver, filter, Context.RECEIVER_NOT_EXPORTED);
        else
            app.registerReceiver(receiver, filter);
        // The sticky broadcast holds the state as it is now; registering gives it to no
        // receiver.
        Intent now = app.registerReceiver(null, filter);
        if (now != null) publish(now);
        new Thread(this::run, "battery-link").start();
    }

    /**
     * A watch is on a wrist, not on its charger, whatever this phone is plugged into: a watch
     * that charges goes to Nightstand mode whenever it is left alone. So the watch is told the
     * battery's level and that it discharges, unless Settings says it is on its charger (a file
     * `watch-on-charger` in the app's files).
     */
    static boolean watchOnCharger(Context c) {
        return new File(c.getFilesDir(), "watch-on-charger").exists();
    }

    static void setWatchOnCharger(Context c, boolean on) {
        File f = new File(c.getFilesDir(), "watch-on-charger");
        try {
            if (on) f.createNewFile(); else f.delete();
        } catch (java.io.IOException e) {
            android.util.Log.w("iDroid", "cannot keep the watch's charger setting", e);
        }
        synchronized (BatteryLink.class) {
            if (instance != null) instance.refreshBattery();
        }
    }

    private void refreshBattery() {
        synchronized (lock) {
            if (last.containsKey(MAGIC)) {
                fresh.add(MAGIC);
                lock.notifyAll();
            }
        }
    }

    /** One reading, as kernel/hostlink.h says: the values Android gives, little-endian. */
    private void publish(Intent i) {
        int level = i.getIntExtra(BatteryManager.EXTRA_LEVEL, -1);
        int scale = i.getIntExtra(BatteryManager.EXTRA_SCALE, 100);
        if (level < 0 || scale <= 0) return;
        int percent = Math.max(0, Math.min(100, level * 100 / scale));
        int status = i.getIntExtra(BatteryManager.EXTRA_STATUS, BatteryManager.BATTERY_STATUS_UNKNOWN);
        int plugged = i.getIntExtra(BatteryManager.EXTRA_PLUGGED, 0);
        BatteryManager bm = app.getSystemService(BatteryManager.class);
        // Microamperes, by the documentation; the sign is not the same from one vendor to
        // the next, the charging status is: into the battery while it charges, out otherwise.
        int microamps = bm.getIntProperty(BatteryManager.BATTERY_PROPERTY_CURRENT_NOW);
        int current = microamps == Integer.MIN_VALUE ? 0 : Math.abs(microamps / 1000);
        if (status != BatteryManager.BATTERY_STATUS_CHARGING) current = -current;
        int microampHours = bm.getIntProperty(BatteryManager.BATTERY_PROPERTY_CHARGE_COUNTER);
        int charge = microampHours == Integer.MIN_VALUE || microampHours <= 0 ? -1 : microampHours / 1000;
        int cycles = Build.VERSION.SDK_INT >= 34 ? i.getIntExtra(BatteryManager.EXTRA_CYCLE_COUNT, -1) : -1;
        ByteBuffer b = ByteBuffer.allocate(40).order(ByteOrder.LITTLE_ENDIAN);
        b.putInt(MAGIC);
        b.putInt(percent);
        b.putInt(status);
        b.putInt(plugged);
        b.putInt(i.getBooleanExtra(BatteryManager.EXTRA_PRESENT, true) ? 1 : 0);
        b.putInt(i.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, 0));
        b.putInt(i.getIntExtra(BatteryManager.EXTRA_VOLTAGE, 0));
        b.putInt(current);
        b.putInt(charge);
        b.putInt(cycles);
        put(b.array());
    }

    /**
     * Sends the latest report whenever there is a newer one, and over every new connection:
     * an iOS booted again in this app process has a new gauge, which reads nothing until
     * the first report, and must have it before its processes ask whether there is a battery.
     */
    private void run() {
        Device device = null;
        int attempt = 0;
        while (true) {
            java.io.ByteArrayOutputStream reports = new java.io.ByteArrayOutputStream();
            LocalSocket s;
            int seenPoke;
            synchronized (lock) {
                while (fresh.isEmpty()) {
                    try {
                        lock.wait();
                    } catch (InterruptedException e) {
                        return;
                    }
                }
                seenPoke = pokeGen;
                // The battery's first where it is among them (the map's order). Where the
                // phone is goes to an iOS only (iPhone, iPad): never to a watch or a Mac this
                // process connects to later, whose systems have no use for it.
                s = socket;
                if (s == null) device = Device.current(app);
                boolean ios = device.ios() && Device.current(app).ios();
                for (java.util.Map.Entry<Integer, byte[]> e : last.entrySet()) {
                    if (!fresh.contains(e.getKey())) continue;
                    if (e.getKey() == LocationLink.MAGIC && !ios) continue;
                    byte[] record = e.getValue();
                    if (e.getKey() == MAGIC && device == Device.WATCH && !watchOnCharger(app)) {
                        // Keep the cached Android reading intact for the next device.
                        record = record.clone();
                        ByteBuffer b = ByteBuffer.wrap(record).order(ByteOrder.LITTLE_ENDIAN);
                        b.putInt(8, BatteryManager.BATTERY_STATUS_DISCHARGING);
                        b.putInt(12, 0); // unplugged
                        b.putInt(28, -Math.abs(b.getInt(28))); // current flows out
                    }
                    reports.write(record, 0, record.length);
                }
                fresh.clear();
            }
            try {
                if (s == null) s = connect(device);
                OutputStream out = s.getOutputStream();
                reports.writeTo(out);
                out.flush();
                attempt = 0;
            } catch (IOException e) {
                lost(s);
                long delayMs = BootWait.retryDelayMs(attempt++, 1000);
                long deadline = System.nanoTime() + delayMs * 1_000_000L;
                synchronized (lock) {
                    while (pokeGen == seenPoke) {
                        long leftNs = deadline - System.nanoTime();
                        if (leftNs <= 0) break;
                        try {
                            lock.wait(leftNs / 1_000_000L, (int) (leftNs % 1_000_000L));
                        } catch (InterruptedException x) {
                            return;
                        }
                    }
                    if (pokeGen != seenPoke) attempt = 0;
                }
            }
        }
    }

    private LocalSocket connect(Device device) throws IOException {
        LocalSocket s = new LocalSocket();
        try {
            s.connect(new LocalSocketAddress(socketPath(app, device).getPath(), LocalSocketAddress.Namespace.FILESYSTEM));
            if (s.getPeerCredentials().getUid() != android.os.Process.myUid())
                throw new IOException("unexpected battery socket peer");
        } catch (IOException e) {
            s.close();
            throw e;
        }
        synchronized (lock) {
            socket = s;
        }
        // ikernel never writes: the end of the stream is the end of the system that served it
        // (a write to it would be lost without an error), and the next one is connected to.
        new Thread(() -> {
            try {
                while (s.getInputStream().read() >= 0) {
                }
            } catch (IOException ignored) {
            }
            lost(s);
        }, "battery-link-watch").start();
        return s;
    }

    /** The connection `s` (or none yet) is gone: the latest records go over the next. */
    private void lost(LocalSocket s) {
        synchronized (lock) {
            if (socket != s) return;  // an older one's
            socket = null;
            fresh.addAll(last.keySet());
            lock.notifyAll();
        }
        if (s != null) {
            try {
                s.close();
            } catch (IOException ignored) {
            }
        }
    }
}
