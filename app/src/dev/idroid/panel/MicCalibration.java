// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.content.SharedPreferences;
import android.net.Uri;

import java.io.BufferedReader;
import java.io.ByteArrayInputStream;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.Collections;
import java.util.List;
import java.util.Locale;

/**
 * Microphone routing preferences and acoustic frequency-response calibration table loader
 * for measurement mics (UMIK-1, Dayton iMM-6C, REW .txt/.cal/.csv files).
 */
final class MicCalibration {
    static final String PREFS = "idroid_mic";
    static final String KEY_MIC_PREF = "mic_pref";
    static final String KEY_CAL_ENABLED = "cal_enabled";
    static final String KEY_CAL_DIR = "cal_direction";
    static final String KEY_CAL_NAME = "cal_filename";
    static final String KEY_CAL_SUMMARY = "cal_summary";

    static final String MIC_AUTO_USB = "auto_usb";
    static final String MIC_BUILTIN = "builtin";
    static final String DIR_INVERT = "invert";
    static final String DIR_DIRECT = "direct";

    static final double MIN_FREQ_HZ = 20.0;
    static final double MAX_FREQ_HZ = 24000.0;
    static final double MAX_GAIN_DB = 24.0;

    static final class Point implements Comparable<Point> {
        final double freqHz;
        final double gainDb;

        Point(double freqHz, double gainDb) {
            this.freqHz = freqHz;
            this.gainDb = gainDb;
        }

        @Override
        public int compareTo(Point o) {
            return Double.compare(this.freqHz, o.freqHz);
        }
    }

    static final class Table {
        final double[] freqHz;
        final double[] logFreq;
        final double[] gainDb;

        Table(double[] freqHz, double[] gainDb) {
            this.freqHz = freqHz;
            this.gainDb = gainDb;
            this.logFreq = new double[freqHz.length];
            for (int i = 0; i < freqHz.length; i++) {
                this.logFreq[i] = Math.log(freqHz[i]);
            }
        }

        int size() { return freqHz.length; }
        double minFreq() { return freqHz[0]; }
        double maxFreq() { return freqHz[freqHz.length - 1]; }

        /** Log-frequency linear interpolation over [20 Hz, 24000 Hz] with flat end extrapolation. */
        double gainDbAt(double f, boolean invert) {
            double clamped = Math.max(MIN_FREQ_HZ, Math.min(MAX_FREQ_HZ, f));
            double lf = Math.log(clamped);
            double db;
            int n = freqHz.length;
            if (clamped <= freqHz[0]) {
                db = gainDb[0];
            } else if (clamped >= freqHz[n - 1]) {
                db = gainDb[n - 1];
            } else {
                int lo = 0;
                int hi = n - 1;
                while (hi - lo > 1) {
                    int mid = (lo + hi) >>> 1;
                    if (freqHz[mid] <= clamped) lo = mid;
                    else hi = mid;
                }
                double span = logFreq[hi] - logFreq[lo];
                double t = span > 0.0 ? (lf - logFreq[lo]) / span : 0.0;
                db = gainDb[lo] + t * (gainDb[hi] - gainDb[lo]);
            }
            return invert ? -db : db;
        }
    }

    private MicCalibration() { }

    static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences(PREFS, Context.MODE_PRIVATE);
    }

    static String micPref(Context c) {
        return prefs(c).getString(KEY_MIC_PREF, MIC_AUTO_USB);
    }

    static void setMicPref(Context c, String value) {
        prefs(c).edit().putString(KEY_MIC_PREF, value).apply();
    }

    static boolean isEnabled(Context c) {
        return prefs(c).getBoolean(KEY_CAL_ENABLED, false);
    }

    static void setEnabled(Context c, boolean enabled) {
        prefs(c).edit().putBoolean(KEY_CAL_ENABLED, enabled).apply();
    }

    static boolean isInvert(Context c) {
        return !DIR_DIRECT.equals(prefs(c).getString(KEY_CAL_DIR, DIR_INVERT));
    }

    static void setDirection(Context c, String dir) {
        prefs(c).edit().putString(KEY_CAL_DIR, DIR_DIRECT.equals(dir) ? DIR_DIRECT : DIR_INVERT).apply();
    }

    static String summary(Context c) {
        if (!calibrationFile(c).isFile()) return null;
        return prefs(c).getString(KEY_CAL_SUMMARY, null);
    }

    static File calibrationFile(Context c) {
        return new File(c.getFilesDir(), "mic_calibration.txt");
    }

    static Table parse(InputStream in) throws IOException {
        List<Point> points = new ArrayList<>();
        try (BufferedReader br = new BufferedReader(new InputStreamReader(in, StandardCharsets.UTF_8))) {
            String line;
            while ((line = br.readLine()) != null) {
                String trimmed = line.trim();
                if (trimmed.isEmpty()) continue;
                if (trimmed.startsWith("*") || trimmed.startsWith("#") ||
                        trimmed.startsWith(";") || trimmed.startsWith("//")) continue;
                String[] parts = trimmed.split("[,\\s]+");
                if (parts.length < 2) continue;
                try {
                    double freq = Double.parseDouble(parts[0]);
                    double db = Double.parseDouble(parts[1]);
                    if (!Double.isFinite(freq) || !Double.isFinite(db) || freq <= 0.0) continue;
                    double clampedDb = Math.max(-MAX_GAIN_DB, Math.min(MAX_GAIN_DB, db));
                    points.add(new Point(freq, clampedDb));
                } catch (NumberFormatException ignored) {
                    // Skip text headers such as "Sens Factor =..." or "Freq(Hz) SPL(dB)".
                }
            }
        }
        if (points.size() < 2) {
            throw new IOException("Calibration file must contain at least 2 frequency/dB rows");
        }
        Collections.sort(points);
        List<Point> dedup = new ArrayList<>(points.size());
        for (Point p : points) {
            if (!dedup.isEmpty() && Math.abs(dedup.get(dedup.size() - 1).freqHz - p.freqHz) < 1e-6) {
                dedup.set(dedup.size() - 1, p);
            } else {
                dedup.add(p);
            }
        }
        if (dedup.size() < 2) {
            throw new IOException("Calibration file must contain at least 2 distinct frequencies");
        }
        double[] freqs = new double[dedup.size()];
        double[] dbs = new double[dedup.size()];
        for (int i = 0; i < dedup.size(); i++) {
            freqs[i] = dedup.get(i).freqHz;
            dbs[i] = dedup.get(i).gainDb;
        }
        return new Table(freqs, dbs);
    }

    static String importFromUri(Context c, Uri uri, String displayName) throws IOException {
        byte[] raw;
        try (InputStream in = c.getContentResolver().openInputStream(uri)) {
            if (in == null) throw new IOException("Cannot open selected file");
            ByteArrayOutputStream bos = new ByteArrayOutputStream();
            byte[] buf = new byte[4096];
            int r;
            int total = 0;
            while ((r = in.read(buf)) != -1) {
                total += r;
                if (total > (4 << 20)) throw new IOException("Calibration file too large");
                bos.write(buf, 0, r);
            }
            raw = bos.toByteArray();
        }
        Table parsed = parse(new ByteArrayInputStream(raw));
        File dest = calibrationFile(c);
        File tmp = new File(c.getFilesDir(), "mic_calibration.tmp");
        try (FileOutputStream fos = new FileOutputStream(tmp)) {
            fos.write(raw);
            fos.flush();
        }
        if (!tmp.renameTo(dest)) {
            try (FileOutputStream fos = new FileOutputStream(dest)) {
                fos.write(raw);
            }
            tmp.delete();
        }
        String name = (displayName != null && !displayName.isEmpty()) ? displayName : "mic_calibration.txt";
        String sum = String.format(Locale.US, "%s (%d pts, %s - %s)",
                name, parsed.size(), formatHz(parsed.minFreq()), formatHz(parsed.maxFreq()));
        prefs(c).edit()
                .putString(KEY_CAL_NAME, name)
                .putString(KEY_CAL_SUMMARY, sum)
                .apply();
        return sum;
    }

    static void clear(Context c) {
        calibrationFile(c).delete();
        prefs(c).edit().remove(KEY_CAL_NAME).remove(KEY_CAL_SUMMARY).apply();
    }

    static Table load(Context c) {
        File f = calibrationFile(c);
        if (!f.isFile()) return null;
        try (FileInputStream fis = new FileInputStream(f)) {
            return parse(fis);
        } catch (IOException e) {
            return null;
        }
    }

    private static String formatHz(double hz) {
        if (hz >= 1000.0) {
            double khz = hz / 1000.0;
            return (Math.abs(khz - Math.rint(khz)) < 0.05)
                    ? String.format(Locale.US, "%.0f kHz", khz)
                    : String.format(Locale.US, "%.1f kHz", khz);
        }
        return String.format(Locale.US, "%.0f Hz", hz);
    }
}
