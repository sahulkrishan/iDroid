// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.util.concurrent.TimeUnit;

public class BootWaitTest {
    private static final class Child extends Process {
        int waits;
        int exitAt = Integer.MAX_VALUE;
        boolean interrupt;

        public boolean waitFor(long amount, TimeUnit unit) throws InterruptedException {
            if (interrupt) throw new InterruptedException();
            long ns = unit.toNanos(amount);
            if (ns <= 0 || ns > TimeUnit.MILLISECONDS.toNanos(Math.min(8 << Math.min(waits, 4), 100)))
                throw new AssertionError("unexpected poll interval " + ns);
            return ++waits >= exitAt;
        }

        public boolean isAlive() { return waits < exitAt; }
        public int exitValue() { throw new AssertionError(); }
        public int waitFor() { throw new AssertionError("unbounded wait"); }
        public void destroy() { throw new AssertionError("caller owns the child"); }
        public java.io.OutputStream getOutputStream() { throw new AssertionError(); }
        public java.io.InputStream getInputStream() { throw new AssertionError(); }
        public java.io.InputStream getErrorStream() { throw new AssertionError(); }
    }

    public static void main(String[] args) throws InterruptedException {
        Child helper = new Child();
        helper.exitAt = 6;
        if (!BootWait.exited(helper, 30) || helper.waits != 6) throw new AssertionError();
        Child host = new Child();
        if (!BootWait.await(host, 15, () -> host.waits == 2) || host.waits != 2) throw new AssertionError();
        host.exitAt = 3;
        if (BootWait.await(host, 15, () -> host.waits >= 3)) throw new AssertionError("host exited");
        if (BootWait.await(host, 15, () -> true)) throw new AssertionError("stale readiness");
        Child slow = new Child();
        if (BootWait.exited(slow, 0) || slow.waits != 0) throw new AssertionError("expired");
        slow.interrupt = true;
        try {
            BootWait.exited(slow, 30);
            throw new AssertionError("interruption lost");
        } catch (InterruptedException expected) { }

        long[] expected1000 = {10, 20, 40, 80, 160, 320, 640, 1000, 1000};
        for (int i = 0; i < expected1000.length; i++) {
            if (BootWait.retryDelayMs(i, 1000) != expected1000[i])
                throw new AssertionError("retryDelayMs(" + i + ", 1000)");
        }
        long[] expected500 = {10, 20, 40, 80, 160, 320, 500, 500};
        for (int i = 0; i < expected500.length; i++) {
            if (BootWait.retryDelayMs(i, 500) != expected500[i])
                throw new AssertionError("retryDelayMs(" + i + ", 500)");
        }
        if (BootWait.retryDelayMs(-1, 500) != 10) throw new AssertionError("negative attempt");
        if (BootWait.retryDelayMs(100, 500) != 500) throw new AssertionError("large attempt");
        if (BootWait.retryDelayMs(0, 5) != 5) throw new AssertionError("small max");
        if (BootWait.retryDelayMs(0, 0) != 0) throw new AssertionError("zero max");

        // joinUninterruptibly waits for worker completion even across interrupts and restores interrupt status.
        java.util.concurrent.atomic.AtomicBoolean done = new java.util.concurrent.atomic.AtomicBoolean(false);
        Thread normal = new Thread(() -> done.set(true));
        normal.start();
        BootWait.joinUninterruptibly(normal);
        if (!done.get() || normal.isAlive() || Thread.currentThread().isInterrupted())
            throw new AssertionError("normal joinUninterruptibly failed");

        done.set(false);
        java.util.concurrent.CountDownLatch started = new java.util.concurrent.CountDownLatch(1);
        Thread slowWorker = new Thread(() -> {
            started.countDown();
            try {
                Thread.sleep(60);
            } catch (InterruptedException ignored) { }
            done.set(true);
        });
        slowWorker.start();
        started.await();
        Thread caller = Thread.currentThread();
        Thread interrupter = new Thread(() -> {
            try {
                Thread.sleep(15);
            } catch (InterruptedException ignored) { }
            caller.interrupt();
        });
        interrupter.start();
        // Pre-set interrupt flag as well to exercise multiple InterruptedExceptions.
        caller.interrupt();
        BootWait.joinUninterruptibly(slowWorker);
        if (!done.get() || slowWorker.isAlive())
            throw new AssertionError("joinUninterruptibly returned before worker finished");
        if (!Thread.interrupted())
            throw new AssertionError("joinUninterruptibly did not restore interrupt status");
        interrupter.join();
    }
}
