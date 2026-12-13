// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.os.PowerManager;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.File;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.net.Socket;

/**
 * iOS on this device: ikernel (the native library libikernel.so of this package, an
 * executable) running the firmware in the app's data directory, launchd first. Its
 * processes are children of the app's process and share its identity and sandbox. So is
 * the GPU's host (Gpu), started before them where the device has a GPU for it.
 */
final class Kernel {
    private static final String TAG = "iDroid";
    private static final long PANEL_GONE_MS = 5000;  // for a killed system's panel link to close
    /**
     * The port of the running system's panel link; the speaker's is the one after it.
     * PanelLink.PORT, unless another program had that pair when the system was booted (#114).
     */
    static volatile int panelPort = PanelLink.PORT;
    static volatile BootStats stats;
    private static Process process;  // the first ikernel process (launchd), if this app process started it
    private static volatile int generation;  // one more for each boot, to tell a watcher its boot is gone
    private static final Object bootLock = new Object();  // a boot beginning and a watcher reporting do not cross

    enum State { NO_FIRMWARE, RUNNING, FAILED }

    private Kernel() { }

    /** The directory of the device the app is now (Device): files/ for the phone. */
    static File home(Context c) {
        return Device.current(c).home(c);
    }

    /** Is the firmware's root file system in place (scripts/demo.sh puts it there)? */
    static boolean hasFirmware(Context c) {
        return new File(home(c), "root/sbin/launchd").exists();
    }

    /** Boots iOS unless it is running already (from this or an earlier app process). */
    static synchronized State boot(Context c) {
        if (!hasFirmware(c)) return State.NO_FIRMWARE;
        if (process != null && process.isAlive()) return State.RUNNING;
        ExitReport.finish();
        NetworkLink.start(c, home(c));
        panelPort = savedPort(c);  // of a system an earlier app process booted
        if (panelAnswers()) return State.RUNNING;
        synchronized (bootLock) {
            killAll();  // what is left of a boot that no longer serves the panel
            ++generation;  // a watcher of the last boot's end belongs to that one, not this
        }
        BootStats boot = new BootStats(android.os.SystemClock.elapsedRealtime(), DisplayLink.frames());
        stats = boot;
        File home = home(c);
        java.util.List<String> extra = lines(new File(home, "ikernel.args"));
        Integer override = overridePort(extra);
        int port = override != null ? override : freePorts();
        HomeReady.forget(c);  // the new system says again when its Home Screen is up
        String ikernel = c.getApplicationInfo().nativeLibraryDir + "/libikernel.so";
        java.util.List<String> cmd = new java.util.ArrayList<>();
        cmd.add(ikernel);
        cmd.add("--root");
        cmd.add(new File(home, "root").getPath());
        cmd.add("--battery-socket");
        cmd.add(BatteryLink.socketPath(c).getPath());
        cmd.add("--wifi-socket");
        cmd.add(WifiLink.socketPath(c).getPath());
        cmd.add("--torch-socket");
        cmd.add(TorchLink.socketPath(c).getPath());
        GuestFiles.install(c, new File(home, "root"));  // the speaker's driver, the app installer, an 8-bit framebuffer
        // Hardware rendering, where the GPU's host starts.
        Device device = Device.current(c);
        PhoneDisplay display = null;
        if (device == Device.PHONE) {
            android.content.SharedPreferences prefs = c.getSharedPreferences(PhoneDisplay.PREFS, Context.MODE_PRIVATE);
            int quality = prefs.getInt(PhoneDisplay.SCALE, 3);
            // 只在启动时读取一次，保证内核与 GPU 使用同一个分辨率。
            PowerManager power = quality == PhoneDisplay.AUTO ? c.getSystemService(PowerManager.class) : null;
            try {
                display = new PhoneDisplay(prefs.getInt(PhoneDisplay.WIDTH, 390), quality,
                        power != null && power.isPowerSaveMode()).effective(extra);
            } catch (IllegalArgumentException e) {
                return launchFailed(c, boot, "Invalid phone display option", e);
            }
            if (display != null && !extra.contains("--phone-display")) {
                cmd.add("--phone-display");
                cmd.add(display.spec());
            }
        } else if (device == Device.MAC) {
            int[] geom = Device.macPanelGeometry(c);
            cmd.add("--panel");
            cmd.add(geom[0] + "x" + geom[1] + "@" + geom[2]);
            cmd.add("--touch-rotate");
            cmd.add("0");
        }
        java.util.List<String> gpu = Gpu.start(c, home, display);
        cmd.addAll(gpu);
        if (gpu.isEmpty()) {
            // Drawn on the CPU there are no GPU options, --refresh included: Settings' refresh
            // rate is passed here, so that it holds for either way of drawing.
            int limited = Gpu.limitedRate(c);
            if (limited > 0) {
                cmd.add("--refresh");
                cmd.add(String.valueOf(limited));
            }
        }
        if (device.ios() && gpu.isEmpty()) {
            // Drawn on the CPU, going Home from an app can abort backboardd ("found !=
            // slist->end ()", push_surface, ogl-context.cpp, under
            // CA::OGL::AsynchronousNode::retain_surface), and SpringBoard starts again. It
            // depends on timing: a Pixel 6 whose shared cache traps on few PAC instructions
            // aborts every time, the same phone kept busy does not. Without Core Animation's
            // asynchronous layers the path is not taken. Like the GPU's options this is a
            // --guest-env: one of ikernel's 16, not given to the programs --only leaves out,
            // and replaced by a later one of the same name in ikernel.args.
            cmd.add("--guest-env");
            cmd.add("CA_DISABLE_ASYNCHRONOUS=1");
        }
        if (override == null && port != PanelLink.PORT) {
            cmd.add("--panel-port");
            cmd.add(String.valueOf(port));
        }
        cmd.addAll(extra);
        boolean requestsGpu = BootStats.requestsGpu(cmd);
        if (device.ios()) Locales.apply(c, new File(home, "root"));  // Android's languages, region, clock format
        java.util.List<String> program = lines(new File(home, "ikernel.run"));
        if (program.isEmpty()) cmd.add("/sbin/launchd"); else cmd.addAll(program);
        File ended = new File(home, "ikernel.reboot");
        ended.delete();  // what an earlier system said as it ended
        final int thisBoot = generation;
        try {
            process = new ProcessBuilder(cmd)
                    .directory(home)
                    .redirectErrorStream(true)
                    .redirectOutput(new File(home, "ikernel.log"))
                    .start();
            synchronized (boot) {
                boot.launched = android.os.SystemClock.elapsedRealtime();
                boot.child = process;
                boot.gpu = requestsGpu;
            }
            ExitReport.watch(c, process);
            panelPort = port;
            savePort(c, port);
            Log.i(TAG, "booted: " + ikernel);
            watchEnd(c.getApplicationContext(), process, ended, thisBoot);
            return State.RUNNING;
        } catch (IOException e) {
            return launchFailed(c, boot, "cannot start ikernel", e);
        }
    }

    private static State launchFailed(Context c, BootStats boot, String reason, Exception e) {
        synchronized (boot) { boot.failed = true; }
        ExitReport.save(c, 0, 0, 0);
        Log.e(TAG, reason, e);
        return State.FAILED;
    }

    /**
     * Whether the system now running is the one this app process started: boot did not find
     * one already (another app process's, which outlives this one's watching).
     */
    static boolean started() {
        return process != null;
    }

    /** The boot this is: a watcher reports only while its own is still the latest. */
    static int generation() {
        return generation;
    }

    /** Reports on a boot that ended, unless a later one has begun meanwhile. */
    static void report(int boot, Runnable report) {
        synchronized (bootLock) {  // a boot cannot begin between the check and the report
            if (boot == generation) report.run();
        }
    }

    /**
     * Whether the system this app process started has ended: its first process, the one that
     * runs launchd. False while it runs, and when this process did not start it (a system
     * booted earlier, by another app process, still runs: boot found its panel).
     */
    static boolean ended() {
        Process p = process;  // one read: a device switch clears the field meanwhile
        return p != null && !p.isAlive();
    }

    /**
     * The last word the log has on why a boot ended: the guest process that trapped or was
     * signalled (ikernel writes "guest breakpoint", or launchd "exits, status"), a panic, an
     * abort. Null when the end of the log says nothing of the kind. Only the end: a boot that
     * fails writes the reason last, and the log of a long run is large (64 KiB read).
     */
    static String why(Context c) {
        File log = new File(home(c), "ikernel.log");
        final int tail = 64 * 1024;
        try (java.io.RandomAccessFile f = new java.io.RandomAccessFile(log, "r")) {
            long from = Math.max(0, f.length() - tail);
            f.seek(from);
            byte[] b = new byte[(int) (f.length() - from)];
            f.readFully(b);
            String[] lines = new String(b, java.nio.charset.StandardCharsets.UTF_8).split("\n");
            String recent = null;
            for (int i = lines.length - 1; i >= 0; i--) {
                String line = lines[i].trim();
                if (line.isEmpty()) continue;
                if (!(line.contains("guest breakpoint") || line.contains("exits, status")
                        || line.contains("panic") || line.contains("abort")))
                    continue;
                // The system's own end is launchd's: a daemon that aborted and was started again
                // before it says nothing of why this boot stopped.
                if (line.contains("launchd") || line.contains("pid 1 "))
                    return shorten(line);
                if (recent == null) recent = line;
            }
            // Nothing of launchd's: the last failure in the log, and said to be just that.
            return recent == null ? null : shorten("last log: " + recent);
        } catch (IOException e) {
            Log.w(TAG, "cannot read the end of " + log, e);
        }
        return null;
    }

    private static String shorten(String line) {
        return line.length() > 200 ? line.substring(0, 200) : line;
    }

    /**
     * For debugging, two files beside the root, absent normally, one argument per line:
     * ikernel.args, options for ikernel (tracing and the like), and ikernel.run, a guest
     * program and its arguments to run instead of launchd (a test, in the app's sandbox).
     * (A third, gpu-host.args, is the GPU's host's: Gpu.)
     */
    static java.util.List<String> lines(File f) {
        java.util.List<String> args = new java.util.ArrayList<>();
        if (!f.exists()) return args;
        try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(f))) {
            for (String line; (line = r.readLine()) != null; )
                if (!line.trim().isEmpty()) args.add(line.trim());
        } catch (IOException e) {
            Log.w(TAG, "cannot read " + f, e);
        }
        return args;
    }

    /**
     * Makes the app another device: the one that runs is powered off and the choice is kept,
     * both under boot's lock, so a boot asked for meanwhile (an activity that came back while
     * the switch ran) waits and then starts the new device, never the old one again, and
     * never takes the old one's last moments for the new one running.
     */
    static synchronized void switchTo(Context c, Device d) {
        if (process == null) panelPort = savedPort(c);
        BackgroundService.stop();
        ExitReport.finish();
        killAll();
        stats = null;
        process = null;
        // The processes are ending, not ended: until the old system's panel link is gone a
        // boot would take it for a running system of the new device and start nothing.
        long deadline = android.os.SystemClock.uptimeMillis() + PANEL_GONE_MS;
        while (panelAnswers() && android.os.SystemClock.uptimeMillis() < deadline)
            android.os.SystemClock.sleep(50);
        Device.select(c, d);
    }

    /** Finish a requested restart even if its activity goes away while the guest stops. */
    static synchronized void restartPhone(Context c) {
        if (Device.current(c) != Device.PHONE || !hasFirmware(c)) return;
        switchTo(c, Device.PHONE);
        boot(c);
    }

    /** What the activity on screen does when iOS ends itself (MainActivity). */
    interface EndListener {
        /** Called on no particular thread; the system is off and, for a restart, not yet booted. */
        void onEnd(boolean restart);
    }

    /** The activity on screen's, or null: then a restart boots here, and the next start shows it. */
    static volatile EndListener onEnd;

    /** launchd's exit status after reboot() (kernel/bsd_misc.cpp), when ikernel.reboot is missing. */
    private static final int HALT_STATUS = 'H', RESTART_STATUS = 'R';

    /**
     * iOS's shut down and restart (tiann/iDroid#264): launchd ends them with reboot(), which
     * ikernel answers by writing ikernel.reboot beside the root ("halt" or "restart"), and
     * ending launchd's process with status 'H' or 'R'. If the boot that started `p` is still
     * the latest, under the lock a boot and a watcher's report share, its end is taken as
     * intended: the marker is consumed, the boot's generation moves on (so the boot watcher
     * does not report it as a failure), and the system is shut down. Then the activity on
     * screen is told (onEnd): it closes for a shut down, and boots again and recreates its
     * links (new ports) for a restart.
     */
    private static void watchEnd(Context c, Process p, File ended, int boot) {
        Thread t = new Thread(() -> {
            try {
                p.waitFor();
            } catch (InterruptedException e) {
                return;
            }
            boolean restart;
            synchronized (bootLock) {
                if (boot != generation) return;  // a later boot owns the marker and the screen
                String how = null;
                try {
                    how = new String(java.nio.file.Files.readAllBytes(ended.toPath()),
                            java.nio.charset.StandardCharsets.US_ASCII).trim();
                } catch (IOException e) {
                    // none: the status says it, or the system ended otherwise
                }
                ended.delete();
                int status = p.exitValue();
                if ("restart".equals(how) || (how == null && status == RESTART_STATUS)) restart = true;
                else if ("halt".equals(how) || (how == null && status == HALT_STATUS)) restart = false;
                else return;  // killed, crashed, or stopped by the app: the boot watcher's to report
                ++generation;  // this boot's end is no failure
                Log.i(TAG, "iOS ended itself: " + (restart ? "restart" : "shut down"));
            }
            shutdown();
            EndListener l = onEnd;
            if (l != null) l.onEnd(restart);
            else if (restart) boot(c);
        }, "ikernel-end");
        t.setDaemon(true);
        t.start();
    }

    /** Powers the phone off: ends every guest process. */
    static synchronized void shutdown() {
        BackgroundService.stop();
        ExitReport.finish();
        TorchLink.turnOff();
        killAll();
        stats = null;
        process = null;
    }

    /**
     * Does a system serve the panel link? A connection alone does not say so: another
     * program may listen on the port (a Frida server's default is 27042, #114), and taken
     * for a running system it left the screen black with nothing booted. A panel sends its
     * power state, 'IDPW', to a client at once (kernel/hostlink.cpp, serve_client).
     */
    private static boolean panelAnswers() {
        int port = panelPort;
        if (port <= 0) return false;
        try (Socket s = new Socket()) {
            s.connect(new InetSocketAddress("127.0.0.1", port), 300);
            s.setSoTimeout(1000);
            byte[] magic = new byte[4];
            new java.io.DataInputStream(s.getInputStream()).readFully(magic);
            return java.nio.ByteBuffer.wrap(magic).order(java.nio.ByteOrder.LITTLE_ENDIAN).getInt()
                    == PanelLink.POWER;
        } catch (IOException e) {
            return false;
        }
    }

    /**
     * Effective `--panel-port` from ikernel.args (last value wins, matching kernel/main.cpp),
     * or null when absent. Preserves 0 (disabled).
     */
    private static Integer overridePort(java.util.List<String> args) {
        Integer port = null;
        for (int i = 0; i < args.size(); i++) {
            String arg = args.get(i);
            if (!arg.startsWith("-")) break;
            if ("--panel-port".equals(arg) && i + 1 < args.size()) {
                try {
                    int p = Integer.parseInt(args.get(++i));
                    port = p > 0 && p < 65535 ? p : 0;
                } catch (NumberFormatException e) {
                    port = 0;
                }
            } else if (i + 1 < args.size()) {
                i++;  // every ikernel option takes one value
            }
        }
        return port;
    }

    /**
     * The port for a boot's panel link: PanelLink.PORT where it and the one after it (the
     * speaker's) can be bound, else the first such pair after them. The system killAll just
     * ended may hold its sockets a moment longer, so the usual pair is given a second.
     */
    private static int freePorts() {
        long deadline = android.os.SystemClock.uptimeMillis() + 1000;
        while (!canBind(PanelLink.PORT) || !canBind(PanelLink.PORT + 1)) {
            if (android.os.SystemClock.uptimeMillis() < deadline) {
                android.os.SystemClock.sleep(50);
                continue;
            }
            for (int port = PanelLink.PORT + 2; port < PanelLink.PORT + 34; port += 2) {
                if (canBind(port) && canBind(port + 1)) {
                    Log.w(TAG, "another program has port " + PanelLink.PORT + ": the panel link on " + port);
                    return port;
                }
            }
            break;  // none: as before, and ikernel.log says that it cannot listen
        }
        return PanelLink.PORT;
    }

    private static boolean canBind(int port) {
        try (java.net.ServerSocket s = new java.net.ServerSocket()) {
            s.setReuseAddress(true);  // as ikernel binds it (SO_REUSEADDR)
            s.bind(new InetSocketAddress("127.0.0.1", port));
            return true;
        } catch (IOException e) {
            return false;
        }
    }

    /** The port the device's running system was booted with: kept for a later app process. */
    private static File portFile(Context c) {
        return new File(home(c), "panel.port");
    }

    private static int savedPort(Context c) {
        java.util.List<String> saved = lines(portFile(c));
        try {
            int port = saved.isEmpty() ? PanelLink.PORT : Integer.parseInt(saved.get(0));
            return port >= 0 && port < 65535 ? port : PanelLink.PORT;
        } catch (NumberFormatException e) {
            return PanelLink.PORT;
        }
    }

    private static void savePort(Context c, int port) {
        File f = portFile(c);
        if (port == PanelLink.PORT) {
            f.delete();
            return;
        }
        try (java.io.FileWriter w = new java.io.FileWriter(f)) {
            w.write(port + "\n");
        } catch (IOException e) {
            Log.w(TAG, "cannot keep the panel link's port", e);
        }
    }

    /**
     * Every guest process is an ikernel process of this app (others are not visible in
     * /proc); the GPU's host and its helpers go with them.
     */
    /**
     * Ends what a boot left: iOS's processes at once, then the GPU's host with SIGTERM, which it
     * takes as a quiesce, writing its pipeline cache, so the next boot does not compile again what
     * this one did (seconds of stalls on a driver whose creates are slow). A host that has not
     * ended in HOST_EXIT_MS is killed. Not on the main thread: boot's callers run it on their own.
     */
    private static void killAll() {
        long began = android.os.SystemClock.uptimeMillis();
        File[] entries = new File("/proc").listFiles();
        if (entries == null) return;
        int self = android.os.Process.myPid();
        int uid = android.os.Process.myUid();
        int mine = 0;
        java.util.List<Integer> hosts = new java.util.ArrayList<>();
        for (File e : entries) {
            int pid;
            try {
                pid = Integer.parseInt(e.getName());
            } catch (NumberFormatException x) {
                continue;
            }
            if (pid == self) continue;
            // A phone's /proc holds a thousand entries and most are other apps' processes: their
            // exe cannot be read (EACCES), so a readlink at each is a refused permission check,
            // and on a phone that is most of what this scan costs (AGENTS.md: seconds). The
            // owner of the directory is the process's uid: one stat, which never looks at the
            // exe, tells whose it is, and only this app's - ikernel's, the GPU host's - go on.
            try {
                if (Os.stat(e.getPath()).st_uid != uid) continue;
            } catch (ErrnoException x) {
                continue;
            }
            ++mine;
            try {
                String exe = Os.readlink("/proc/" + pid + "/exe");
                if (exe.endsWith("/libikernel.so")) {
                    android.os.Process.killProcess(pid);
                } else if (exe.endsWith("/" + Gpu.HOST)) {
                    hosts.add(pid);
                } else {
                    for (String program : Gpu.PROGRAMS)
                        if (exe.endsWith("/" + program)) android.os.Process.killProcess(pid);
                }
            } catch (ErrnoException x) {
                // not ours, or gone
            }
        }
        // What the scan cost, for a bug report: a phone's /proc is a thousand entries and this
        // used to readlink at nearly every one (AGENTS.md: seconds), so the number says whether
        // the uid check is doing what it is there for. Before the wait below, which is the GPU
        // host's time, not the scan's.
        Log.i(TAG, "killAll: " + entries.length + " entries, " + mine + " ours, "
                + (android.os.SystemClock.uptimeMillis() - began) + " ms");
        for (int pid : hosts) {
            try {
                Os.kill(pid, android.system.OsConstants.SIGTERM);
            } catch (ErrnoException x) {
                // gone
            }
        }
        long deadline = android.os.SystemClock.uptimeMillis() + HOST_EXIT_MS;
        for (int pid : hosts) {
            while (new File("/proc/" + pid).exists() && android.os.SystemClock.uptimeMillis() < deadline) {
                try {
                    Thread.sleep(50);
                } catch (InterruptedException x) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
            if (new File("/proc/" + pid).exists()) android.os.Process.killProcess(pid);
        }
    }

    /**
     * How long the GPU's host may take to write its caches and end (killAll): past its own quiesce
     * deadline (2.5 s, gpu-host.cpp's exit_on_sigterm), so that a quiesce that takes its whole
     * time still reaches the last write.
     */
    private static final long HOST_EXIT_MS = 3000;
}
