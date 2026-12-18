// SPDX-License-Identifier: GPL-3.0-or-later
package dev.idroid.panel;

import java.io.File;
import java.io.IOException;

/**
 * The shaders gpu-host keeps for compiling ahead of their first use (reims-vgpu's
 * graphics/precompile.rs), in a directory the GPU cache wipe leaves alone.
 */
final class ShaderPrecompile {
    static final String ENV = "REIMS_VGPU_PRECOMPILE";

    private ShaderPrecompile() {}

    static File dir(File gpuDir) {
        return new File(gpuDir, "precompile");
    }

    /** Asks gpu-host to compile every kept shader again, at its next start or now if it runs. */
    static void start(File dir) {
        dir.mkdirs();
        try {
            new File(dir, "force").createNewFile();
        } catch (IOException ignored) {
            // The shaders then compile at their first use, as without this.
        }
    }
}
