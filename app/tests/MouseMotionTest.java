// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.view.InputDevice;
import android.view.MotionEvent;

/** Run with app_process, with the panel classes on the class path. Uses Android's
 * real MotionEvent history and axis packing; does not inject anything into a window. */
public final class MouseMotionTest {
    private static MotionEvent.PointerCoords coords(float x, float y, float rx, float ry) {
        MotionEvent.PointerCoords p = new MotionEvent.PointerCoords();
        p.x = x;
        p.y = y;
        p.setAxisValue(MotionEvent.AXIS_RELATIVE_X, rx);
        p.setAxisValue(MotionEvent.AXIS_RELATIVE_Y, ry);
        return p;
    }

    private static MotionEvent event(int source, int action, int buttons, MotionEvent.PointerCoords sample) {
        MotionEvent.PointerProperties p = new MotionEvent.PointerProperties();
        p.id = 0;
        p.toolType = MotionEvent.TOOL_TYPE_MOUSE;
        return MotionEvent.obtain(100, 101, action, 1, new MotionEvent.PointerProperties[] {p},
                new MotionEvent.PointerCoords[] {sample}, 0, buttons, 1, 1, 9, 0, source, 0);
    }

    public static void main(String[] args) {
        MouseStateTest t = new MouseStateTest(MouseStateTest.device(8), MouseStateTest.device(9));
        MotionEvent batch = event(InputDevice.SOURCE_MOUSE_RELATIVE, MotionEvent.ACTION_MOVE, 17,
                coords(999, 800, 1.25f, -.25f));
        batch.addBatch(102, new MotionEvent.PointerCoords[] {coords(999, 800, -.75f, .5f)}, 0);
        batch.addBatch(104, new MotionEvent.PointerCoords[] {coords(999, 800, .125f, .25f)}, 0);
        if (!Mouse.motion(batch)) throw new AssertionError("relative mouse event");
        Mouse.samples(t.mouse, t.mouse.slot(batch.getDeviceId()), batch, true, 3);
        batch.recycle();
        t.expect("1 buttons 17 at 101000000 move 0.25,1.25", "1 buttons 17 at 102000000 move -0.5,-0.75",
                "1 buttons 17 at 104000000 move -0.25,0.125");

        MotionEvent.PointerCoords axes = coords(999, 800, .125f, 0);
        axes.setAxisValue(MotionEvent.AXIS_HSCROLL, -.125f);
        axes.setAxisValue(MotionEvent.AXIS_VSCROLL, .0625f);
        MotionEvent wheel = event(InputDevice.SOURCE_MOUSE, MotionEvent.ACTION_SCROLL, 17, axes);
        Mouse.samples(t.mouse, t.mouse.slot(wheel.getDeviceId()), wheel, false, 1);
        wheel.recycle();
        t.expect("1 buttons 17 at 101000000 scroll -0.125,0.0625");
        System.out.println("MouseMotionTest: ok");
    }
}
