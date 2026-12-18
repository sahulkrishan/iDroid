// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

/**
 * SBC frames negotiated by the virtual audio sink. A2DP 1.4.1, Appendix B.
 * Stereo or joint stereo, 16 blocks, 8 subbands, loudness, 44.1 or 48 kHz.
 */
final class BluetoothSbc {
    // B.8, Table 8.24. Fold the -8 synthesis gain into the prototype.
    private static final float[] WINDOW = {
            0.000000000f, -0.001252603f, -0.002746051f, -0.004436962f, -0.006591356f, -0.009119401f, -0.011811214f, -0.014269738f,
            -0.016094603f, -0.016829759f, -0.015956364f, -0.012932503f, -0.007217236f, 0.001430443f, 0.013197848f, 0.027977396f,
            -0.045275958f, -0.064235293f, -0.083667554f, -0.101977868f, -0.117220210f, -0.127236482f, -0.129766777f, -0.122547285f,
            -0.103497445f, -0.070860603f, -0.023392675f, 0.039326242f, 0.117123261f, 0.208879002f, 0.312601105f, 0.425498426f,
            -0.543991545f, -0.663878062f, -0.780603134f, -0.889573512f, -0.986116384f, -1.066115320f, -1.126028040f, -1.163118776f,
            -1.175640544f, -1.163118776f, -1.126028040f, -1.066115320f, -0.986116384f, -0.889573512f, -0.780603134f, -0.663878062f,
            0.543991545f, 0.425498426f, 0.312601105f, 0.208879002f, 0.117123261f, 0.039326242f, -0.023392675f, -0.070860603f,
            -0.103497445f, -0.122547285f, -0.129766777f, -0.127236482f, -0.117220210f, -0.101977868f, -0.083667554f, -0.064235293f,
            0.045275958f, 0.027977396f, 0.013197848f, 0.001430443f, -0.007217236f, -0.012932503f, -0.015956364f, -0.016829759f,
            -0.016094603f, -0.014269738f, -0.011811214f, -0.009119401f, -0.006591356f, -0.004436962f, -0.002746051f, -0.001252603f
    };
    private static final float[][] MATRIX = new float[16][8];
    static {
        for (int i = 0; i < 16; ++i)
            for (int k = 0; k < 8; ++k)
                MATRIX[i][k] = (float) Math.cos(Math.PI * (i + 4) * (k + 0.5) / 8);
    }

    private final int format, minPool, maxPool;
    private final int[] scale = new int[16], bits = new int[16], need = new int[16];
    private final float[] samples = new float[16];
    private final float[][] history = new float[2][160];

    BluetoothSbc(int rate, boolean joint, int minPool, int maxPool) {
        format = (rate == 44100 ? 0xb9 : 0xf9) | (joint ? 4 : 0);
        this.minPool = minPool;
        this.maxPool = maxPool;
    }

    private static int crc(int value, int octet) {
        value ^= octet;
        for (int i = 0; i < 8; ++i) value = (value << 1) ^ ((value & 128) != 0 ? 0x1d : 0);
        return value & 255;
    }

    // B.6.3. Share one bitpool across both channels. A new subband
    // needs two bits before it can take part in one-bit increments.
    private void allocate(int pool) {
        int threshold = 0;
        for (int i = 0; i < 16; ++i) {
            int band = i % 8;
            int loudness = scale[i] + (band == 0 ? 4 : band > 5 ? 5 - band : 0);
            need[i] = scale[i] == 0 ? -5 : loudness > 0 ? loudness / 2 : loudness;
            threshold = Math.max(threshold, need[i]);
        }
        int left;
        while (true) {
            int total = 0;
            for (int n : need) if (n >= threshold + 1) total += Math.min(16, n - threshold + 1);
            if (total > pool) break;
            --threshold;
        }
        left = pool;
        for (int i = 0; i < 16; ++i) {
            bits[i] = need[i] < threshold + 2 ? 0 : Math.min(16, need[i] - threshold);
            left -= bits[i];
        }
        for (int pass = 0; pass < 2; ++pass) {
            for (int j = 0; j < 16 && left > 0; ++j) {
                int i = j / 2 + (j % 2) * 8;
                if (bits[i] == 16) continue;
                if (pass != 0 || bits[i] != 0) {
                    ++bits[i];
                    --left;
                } else if (left >= 2 && need[i] == threshold + 1) {
                    bits[i] = 2;
                    left -= 2;
                }
            }
        }
    }

    // B.6.6. Each block advances the polyphase filter by sixteen values.
    private void synthesize(int channel, short[] pcm, int at) {
        float[] v = history[channel];
        System.arraycopy(v, 0, v, 16, 144);
        for (int i = 0; i < 16; ++i) {
            float sum = 0;
            for (int k = 0; k < 8; ++k) sum += MATRIX[i][k] * samples[8 * channel + k];
            v[i] = sum;
        }
        for (int i = 0; i < 8; ++i) {
            float sum = 0;
            for (int k = i; k < 80; k += 16)
                sum += WINDOW[k] * v[2 * k - i] + WINDOW[k + 8] * v[2 * k - i + 24];
            pcm[at + 2 * i + channel] = (short) Math.max(-32768, Math.min(32767, Math.round(sum)));
        }
    }

    // Decode one complete frame to 128 interleaved stereo samples.
    // Check the header and CRC before updating filter history.
    int decode(byte[] data, int pos, short[] pcm, int at) {
        boolean joint = (format & 4) != 0;
        int header = joint ? 13 : 12;
        if (pos < 0 || pos > data.length - header || data[pos] != (byte) 0x9c
                || (data[pos + 1] & 255) != format || at < 0 || at > pcm.length - 256) return -1;
        int pool = data[pos + 2] & 255;
        int end = pos + header + 2 * pool;
        if (pool < minPool || pool > maxPool || end > data.length) return -1;
        int checksum = crc(crc(15, format), pool);
        for (int i = pos + 4; i < pos + header; ++i) checksum = crc(checksum, data[i] & 255);
        if (checksum != (data[pos + 3] & 255)) return -1;
        int mask = joint ? data[pos + 4] & 0xfe : 0;
        pos += header;
        for (int i = 0; i < 8; ++i) {
            int octet = data[pos - 8 + i] & 255;
            scale[2 * i] = octet >> 4;
            scale[2 * i + 1] = octet & 15;
        }
        allocate(pool);
        int buffer = 0, count = 0;
        for (int block = 0; block < 16; ++block) {
            for (int i = 0; i < 16; ++i) {
                int width = bits[i];
                if (width == 0) {
                    samples[i] = 0;
                    continue;
                }
                while (count < width) {
                    if (pos >= end) return -1;
                    buffer = (buffer << 8) | (data[pos++] & 255);
                    count += 8;
                }
                count -= width;
                int levels = (1 << width) - 1;
                int raw = (buffer >>> count) & levels;
                samples[i] = (1 << (scale[i] + 1)) * ((2 * raw + 1f) / levels - 1);
            }
            for (int i = 0; i < 7; ++i) {
                if ((mask & (128 >> i)) == 0) continue;
                float side = samples[i + 8];
                samples[i + 8] = samples[i] - side;
                samples[i] += side;
            }
            synthesize(0, pcm, at);
            synthesize(1, pcm, at);
            at += 16;
        }
        return end;
    }
}
