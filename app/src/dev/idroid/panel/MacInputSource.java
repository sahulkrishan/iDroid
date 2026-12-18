// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import android.os.Handler;
import android.os.Looper;

import java.io.File;
import java.io.IOException;
import java.util.function.Consumer;

/** Hold a temporary Mac input source while the Android keyboard is open. IME text goes over HID. */
final class MacInputSource {
    private final Handler ui = new Handler(Looper.getMainLooper());
    private volatile HostSocket client;
    private volatile boolean closed;

    static HostSocket connect(File home) throws IOException {
        return HostSocket.connect(new File(home, "root/Users/darwin/Library/.idroid-input"));
    }

    void start(File home, Consumer<Boolean> state) {
        new Thread(() -> {
            try (HostSocket socket = connect(home)) {
                client = socket;
                if (closed) return;
                socket.setSoTimeout(3000);
                socket.getOutputStream().write('U');
                if (socket.getInputStream().read() != 'U') return;
                socket.setSoTimeout(0);
                ui.post(() -> { if (!closed) state.accept(true); });
                // EOF also tells us if the user switched layouts in macOS.
                socket.getInputStream().read();
            } catch (IOException ignored) {
                // No Aqua session yet, an older guest, or the session ended.
            } finally {
                client = null;
                ui.post(() -> { if (!closed) state.accept(false); });
            }
        }, "Mac input source").start();
    }

    void close() {
        closed = true;
        HostSocket socket = client;
        if (socket != null) {
            try { socket.close(); } catch (IOException ignored) { }
        }
    }
}
