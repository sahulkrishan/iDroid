// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;

/**
 * Real-time linear-phase 512-tap FIR equalizer (1024-pt radix-2 FFT/IFFT overlap-add at 48 kHz)
 * applying microphone calibration compensation curves with zero external dependencies.
 */
final class MicCalibrationFilter {
    private static final int SAMPLE_RATE = 48000;
    private static final int TAPS = 512;
    private static final int FFT_SIZE = 1024;
    private static final int HOP = 512;

    private static final class KernelData {
        final float[] specRe;
        final float[] specIm;

        KernelData(float[] specRe, float[] specIm) {
            this.specRe = specRe;
            this.specIm = specIm;
        }
    }

    private volatile KernelData active;
    private final float[] blockIn = new float[HOP];
    private final short[] blockOut = new short[HOP];
    private final float[] overlap = new float[TAPS - 1];
    private final double[] fftRe = new double[FFT_SIZE];
    private final double[] fftIm = new double[FFT_SIZE];
    private int blockFill;

    void reload(Context c) {
        if (!MicCalibration.isEnabled(c)) {
            active = null;
            return;
        }
        MicCalibration.Table table = MicCalibration.load(c);
        if (table == null) {
            active = null;
            return;
        }
        active = buildKernel(table, MicCalibration.isInvert(c));
    }

    void resetState() {
        blockFill = 0;
        java.util.Arrays.fill(blockOut, (short) 0);
        java.util.Arrays.fill(overlap, 0f);
    }

    void processInPlace(short[] pcm, int count) {
        KernelData k = active;
        if (k == null || count <= 0) return;

        for (int i = 0; i < count; i++) {
            blockIn[blockFill] = pcm[i] / 32768.0f;
            pcm[i] = blockOut[blockFill];
            if (++blockFill == HOP) {
                convolveBlock(k, blockOut);
                blockFill = 0;
            }
        }
    }

    private void convolveBlock(KernelData k, short[] dstPcm) {
        for (int n = 0; n < HOP; n++) {
            fftRe[n] = blockIn[n];
            fftIm[n] = 0.0;
        }
        for (int n = HOP; n < FFT_SIZE; n++) {
            fftRe[n] = 0.0;
            fftIm[n] = 0.0;
        }
        fft(fftRe, fftIm, false);
        for (int n = 0; n < FFT_SIZE; n++) {
            double ar = fftRe[n];
            double ai = fftIm[n];
            double br = k.specRe[n];
            double bi = k.specIm[n];
            fftRe[n] = ar * br - ai * bi;
            fftIm[n] = ar * bi + ai * br;
        }
        fft(fftRe, fftIm, true);

        int tail = TAPS - 1;
        for (int n = 0; n < HOP; n++) {
            double y = fftRe[n] + (n < tail ? overlap[n] : 0.0);
            int s = (int) Math.round(y * 32768.0);
            if (s > 32767) s = 32767;
            else if (s < -32768) s = -32768;
            dstPcm[n] = (short) s;
        }
        // Shift remaining convolution tail into overlap[0..tail-1].
        for (int n = 0; n < tail; n++) {
            double prev = (n + HOP < tail) ? overlap[n + HOP] : 0.0;
            overlap[n] = (float) (fftRe[HOP + n] + prev);
        }
    }

    private static KernelData buildKernel(MicCalibration.Table table, boolean invert) {
        double[] magRe = new double[FFT_SIZE];
        double[] magIm = new double[FFT_SIZE];
        double peakMag = 1.0;
        for (int k = 0; k <= FFT_SIZE / 2; k++) {
            double freq = k * (double) SAMPLE_RATE / FFT_SIZE;
            double db = table.gainDbAt(freq, invert);
            double lin = Math.pow(10.0, db / 20.0);
            if (lin > peakMag) peakMag = lin;
            magRe[k] = lin;
            if (k > 0 && k < FFT_SIZE / 2) magRe[FFT_SIZE - k] = lin;
        }
        fft(magRe, magIm, true);

        double headroom = peakMag > 16.0 ? (16.0 / peakMag) : 1.0;
        double[] hRe = new double[FFT_SIZE];
        double[] hIm = new double[FFT_SIZE];
        int half = TAPS / 2;
        for (int m = 0; m < TAPS; m++) {
            int src = (m - half + FFT_SIZE) % FFT_SIZE;
            double w = 0.5 * (1.0 - Math.cos(2.0 * Math.PI * m / (TAPS - 1)));
            hRe[m] = magRe[src] * w * headroom;
        }
        fft(hRe, hIm, false);

        float[] sr = new float[FFT_SIZE];
        float[] si = new float[FFT_SIZE];
        for (int n = 0; n < FFT_SIZE; n++) {
            sr[n] = (float) hRe[n];
            si[n] = (float) hIm[n];
        }
        return new KernelData(sr, si);
    }

    private static void fft(double[] re, double[] im, boolean inverse) {
        int n = re.length;
        for (int i = 1, j = 0; i < n; i++) {
            int bit = n >>> 1;
            for (; (j & bit) != 0; bit >>>= 1) j ^= bit;
            j ^= bit;
            if (i < j) {
                double tr = re[i]; re[i] = re[j]; re[j] = tr;
                double ti = im[i]; im[i] = im[j]; im[j] = ti;
            }
        }
        double dir = inverse ? 1.0 : -1.0;
        for (int len = 2; len <= n; len <<= 1) {
            double ang = dir * 2.0 * Math.PI / len;
            double wlenRe = Math.cos(ang);
            double wlenIm = Math.sin(ang);
            int half = len >>> 1;
            for (int i = 0; i < n; i += len) {
                double wRe = 1.0;
                double wIm = 0.0;
                for (int j = 0; j < half; j++) {
                    int u = i + j;
                    int v = u + half;
                    double tRe = re[v] * wRe - im[v] * wIm;
                    double tIm = re[v] * wIm + im[v] * wRe;
                    re[v] = re[u] - tRe;
                    im[v] = im[u] - tIm;
                    re[u] += tRe;
                    im[u] += tIm;
                    double nextRe = wRe * wlenRe - wIm * wlenIm;
                    wIm = wRe * wlenIm + wIm * wlenRe;
                    wRe = nextRe;
                }
            }
        }
        if (inverse) {
            for (int i = 0; i < n; i++) {
                re[i] /= n;
                im[i] /= n;
            }
        }
    }
}
