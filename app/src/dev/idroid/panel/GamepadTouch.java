// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/** A touchpad's two axes per finger. Android may reorder pointer indices on every sample. */
final class GamepadTouch {
    private final float minX, minY;
    private final double scaleX, scaleY;
    private final int[] ids = {-1, -1};
    final float[] x = new float[2], y = new float[2];
    boolean key, button;
    private boolean moved;
    private int sent;

    GamepadTouch(float minX, float maxX, float minY, float maxY) {
        this.minX = minX;
        this.minY = minY;
        scaleX = 2.0 / (maxX - minX);
        scaleY = 2.0 / (maxY - minY);
    }

    void position(int id, float rawX, float rawY) {
        if (!Float.isFinite(rawX) || !Float.isFinite(rawY)) return;
        int i = ids[0] == id ? 0 : ids[1] == id ? 1 : ids[0] < 0 ? 0 : 1;
        if (ids[i] >= 0 && ids[i] != id) return;
        ids[i] = id;
        float nextX = (float) Math.max(-1, Math.min(1, (rawX - minX) * scaleX - 1));
        float nextY = (float) Math.max(-1, Math.min(1, 1 - (rawY - minY) * scaleY));
        moved |= x[i] != nextX || y[i] != nextY;
        x[i] = nextX;
        y[i] = nextY;
    }

    void lift(int id) {
        for (int i = 0; i < 2; ++i) if (ids[i] == id) {
            ids[i] = -1;
            x[i] = y[i] = 0;
        }
    }

    void liftAll() {
        lift(ids[0]);
        lift(ids[1]);
    }

    int mask() { return (ids[0] >= 0 ? 1 : 0) | (ids[1] >= 0 ? 2 : 0) | (key || button ? 4 : 0); }

    boolean changed() {
        int mask = mask();
        boolean change = moved || sent != mask;
        sent = mask;
        moved = false;
        return change;
    }

    boolean clear() {
        liftAll();
        key = button = false;
        return changed();
    }
}
