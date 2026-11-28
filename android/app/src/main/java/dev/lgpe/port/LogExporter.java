package dev.lgpe.port;

import android.app.Activity;
import android.app.ActivityManager;
import android.app.AlertDialog;
import android.app.ApplicationExitInfo;
import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.MediaStore;
import android.widget.Toast;

import java.io.BufferedReader;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.FileReader;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.function.Consumer;

/**
 * The runtime's log (files/lasrecomp.log, runtime/platform/linux.c plat_init) saved to Download/lgpe_logs, so a bug
 * report can come with it: from the sidebar ("Save diagnostic log"), or offered on the start after a crash or an ANR.
 * MediaStore needs no storage permission (minSdk 33). Nothing is uploaded.
 *
 * A fault is the runtime's crash_report.txt (plat_fatal_notice: its crash handler and FATAL) or the system's record
 * of the game process ending in a crash or an ANR (ApplicationExitInfo). A quit, a swipe-away and the sidebar's
 * process restart are neither. Each fault is offered once (files/fault_asked holds the newest one handled).
 */
final class LogExporter {
    static final String FOLDER = "lgpe_logs";
    private static final String MARKER = "crash_report.txt", STASH = "fault_log.txt", TRACE = "fault_trace.txt",
                                ASKED = "fault_asked";
    // A log larger than this keeps its start and its end (a runaway log once reached 5 GB, runtime/dispatch.c)
    private static final long MAX_LOG = 16L << 20, HEAD = 2L << 20;
    private static final int MAX_TRACE = 1 << 20;

    private LogExporter() { }

    static File logPath(Context c) { return new File(c.getFilesDir(), "lasrecomp.log"); }

    /**
     * Before the runtime starts (it truncates the log): when the last run ended in a fault not offered yet, its log
     * is moved to files/fault_log.txt and the reason is returned, else null.
     */
    static String stashPreviousFault(Context c) {
        File dir = c.getFilesDir(), marker = new File(dir, MARKER);
        long asked = readLong(new File(dir, ASKED)), id = 0;
        String reason = null;
        if (marker.isFile() && marker.lastModified() > asked) {
            id = marker.lastModified();
            reason = firstLine(marker);
        }
        marker.delete();
        ApplicationExitInfo exit = lastGameExit(c);
        byte[] trace = null;
        if (exit != null && exit.getTimestamp() > asked && isFault(exit)) {
            id = Math.max(id, exit.getTimestamp());
            String why = describe(exit);
            reason = reason == null ? why : reason + "\n" + why;
            if (exit.getReason() == ApplicationExitInfo.REASON_ANR) trace = readTrace(exit);
        }
        if (id == 0) return null;
        if (exit != null) id = Math.max(id, exit.getTimestamp());  // (the marker's crash, recorded a moment later)
        writeText(new File(dir, ASKED), Long.toString(id));
        File stash = new File(dir, STASH), traceFile = new File(dir, TRACE);
        stash.delete();
        traceFile.delete();
        File log = logPath(c);  // (none: a crash before the runtime's log began; the dialog still comes)
        if (log.isFile() && !log.renameTo(stash)) return null;
        if (trace != null) {
            try (OutputStream o = new FileOutputStream(traceFile)) { o.write(trace); } catch (IOException ignored) { }
        }
        return reason;
    }

    /** The dialog for a stashed fault: Save log exports it; either answer removes the stash. */
    static AlertDialog askToSave(Activity a, String reason) {
        File dir = a.getFilesDir(), stash = new File(dir, STASH), trace = new File(dir, TRACE);
        return new AlertDialog.Builder(a)
            .setTitle("Cerulean closed unexpectedly")
            .setMessage("Last time the game crashed or stopped responding. Save its log to Download/" + FOLDER
                        + " so you can send it with a bug report?")
            .setPositiveButton("Save log", (d, w) -> export(a, stash, trace.isFile() ? trace : null, "crash",
                                                            reason, null, message -> {
                stash.delete();
                trace.delete();
            }))
            .setNegativeButton("No thanks", (d, w) -> { stash.delete(); trace.delete(); })
            .setCancelable(false)
            .create();
    }

    /**
     * On a thread of its own: header + log (+ an ANR trace) to Download/lgpe_logs/lgpe_<prefix>_<time>.txt, then a
     * toast on the UI thread. done (optional) gets the toast's text, on the UI thread.
     */
    static void export(Activity a, File log, File trace, String prefix, String reason, String extraHeader,
                       Consumer<String> done) {
        Context app = a.getApplicationContext();
        new Thread(() -> {
            String stamp = new SimpleDateFormat("yyyy-MM-dd_HHmmss", Locale.ROOT).format(new Date());
            String name = "lgpe_" + prefix + "_" + stamp + ".txt";
            String message;
            try {
                write(app, name, header(app, reason, extraHeader), log, trace);
                message = "Log saved to Download/" + FOLDER + "/" + name;
            } catch (Exception e) {
                message = "Could not save the log: " + e.getMessage();
            }
            String m = message;
            a.runOnUiThread(() -> {
                Toast.makeText(app, m, Toast.LENGTH_LONG).show();
                if (done != null) done.accept(m);
            });
        }, "lgpe-logexport").start();
    }

    // ------------------------------------------------------------------ writing

    private static void write(Context c, String name, String header, File log, File trace) throws IOException {
        ContentValues v = new ContentValues();
        v.put(MediaStore.MediaColumns.DISPLAY_NAME, name);
        v.put(MediaStore.MediaColumns.MIME_TYPE, "text/plain");
        v.put(MediaStore.MediaColumns.RELATIVE_PATH, Environment.DIRECTORY_DOWNLOADS + "/" + FOLDER);
        v.put(MediaStore.MediaColumns.IS_PENDING, 1);
        ContentResolver cr = c.getContentResolver();
        Uri uri = cr.insert(MediaStore.Downloads.EXTERNAL_CONTENT_URI, v);
        if (uri == null) throw new IOException("Downloads is unavailable");
        try {
            try (OutputStream o = cr.openOutputStream(uri, "w")) {
                if (o == null) throw new IOException("Downloads is unavailable");
                o.write(header.getBytes(StandardCharsets.UTF_8));
                copyLog(log, o);
                if (trace != null && trace.isFile()) {
                    o.write("\n\n---------------- ANR trace (Android) ----------------\n".getBytes(StandardCharsets.UTF_8));
                    copyRange(trace, 0, trace.length(), o);
                }
            }
            v.clear();
            v.put(MediaStore.MediaColumns.IS_PENDING, 0);
            cr.update(uri, v, null, null);
        } catch (IOException | RuntimeException e) {
            cr.delete(uri, null, null);
            throw e;
        }
    }

    private static void copyLog(File log, OutputStream o) throws IOException {
        if (log == null || !log.isFile()) {
            o.write("(no log file)\n".getBytes(StandardCharsets.UTF_8));
            return;
        }
        long size = log.length();  // (the runtime may still be writing: up to here)
        if (size <= MAX_LOG) { copyRange(log, 0, size, o); return; }
        long tail = MAX_LOG - HEAD;
        copyRange(log, 0, HEAD, o);
        o.write(String.format(Locale.ROOT, "\n\n[... %d bytes of the log left out ...]\n\n", size - HEAD - tail)
                .getBytes(StandardCharsets.UTF_8));
        copyRange(log, size - tail, tail, o);
    }

    private static void copyRange(File f, long from, long length, OutputStream o) throws IOException {
        try (RandomAccessFile r = new RandomAccessFile(f, "r")) {
            r.seek(from);
            byte[] buf = new byte[1 << 16];
            while (length > 0) {
                int n = r.read(buf, 0, (int) Math.min(buf.length, length));
                if (n <= 0) break;
                o.write(buf, 0, n);
                length -= n;
            }
        }
    }

    private static String header(Context c, String reason, String extra) {
        StringBuilder s = new StringBuilder();
        s.append("Cerulean diagnostic log\n");
        s.append("Saved: ").append(new SimpleDateFormat("yyyy-MM-dd HH:mm:ss Z", Locale.ROOT).format(new Date())).append('\n');
        if (reason != null) s.append("Reason: ").append(reason.replace("\n", "\n        ")).append('\n');
        try {
            android.content.pm.PackageInfo p = c.getPackageManager().getPackageInfo(c.getPackageName(), 0);
            s.append("App: ").append(p.versionName).append(" (").append(p.getLongVersionCode()).append(")\n");
        } catch (Exception ignored) { }
        s.append("Device: ").append(Build.MANUFACTURER).append(' ').append(Build.MODEL)
         .append(" (").append(Build.DEVICE).append(")\n");
        s.append("SoC: ").append(Build.SOC_MANUFACTURER).append(' ').append(Build.SOC_MODEL).append('\n');
        s.append("Android: ").append(Build.VERSION.RELEASE).append(" (API ").append(Build.VERSION.SDK_INT).append(")\n");
        if (extra != null && !extra.isEmpty()) s.append(extra).append('\n');
        s.append("------------------------------------------------------------\n");
        return s.toString();
    }

    // ------------------------------------------------------------------ the last run

    /** The game process's (":game") newest exit the system recorded, or null. */
    private static ApplicationExitInfo lastGameExit(Context c) {
        try {
            ActivityManager am = c.getSystemService(ActivityManager.class);
            List<ApplicationExitInfo> list = am.getHistoricalProcessExitReasons(c.getPackageName(), 0, 16);
            for (ApplicationExitInfo e : list) {  // (newest first)
                String p = e.getProcessName();
                if (p != null && p.endsWith(":game")) return e;
            }
        } catch (RuntimeException ignored) { }
        return null;
    }

    private static boolean isFault(ApplicationExitInfo e) {
        int r = e.getReason();
        return r == ApplicationExitInfo.REASON_CRASH || r == ApplicationExitInfo.REASON_CRASH_NATIVE
               || r == ApplicationExitInfo.REASON_ANR || fatalSignal(e);
    }

    // The runtime's crash handler ends in abort() and the system records that as SIGNALED with status 6, not as
    // CRASH_NATIVE. SIGKILL (the sidebar's process restart, the low-memory killer) is not a fault.
    private static boolean fatalSignal(ApplicationExitInfo e) {
        if (e.getReason() != ApplicationExitInfo.REASON_SIGNALED) return false;
        int s = e.getStatus();
        return s == 4 || s == 6 || s == 7 || s == 8 || s == 11;  // ILL ABRT BUS FPE SEGV
    }

    private static String describe(ApplicationExitInfo e) {
        String what;
        switch (e.getReason()) {
            case ApplicationExitInfo.REASON_ANR: what = "stopped responding (ANR)"; break;
            case ApplicationExitInfo.REASON_CRASH_NATIVE:
            case ApplicationExitInfo.REASON_SIGNALED: what = "native crash, signal " + e.getStatus(); break;
            default: what = "crash (Java)"; break;
        }
        String when = new SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.ROOT).format(new Date(e.getTimestamp()));
        String d = e.getDescription();
        return "Android: " + what + " at " + when + (d != null && !d.isEmpty() ? ": " + d : "");
    }

    private static byte[] readTrace(ApplicationExitInfo e) {
        try (InputStream in = e.getTraceInputStream()) {
            if (in == null) return null;
            byte[] buf = new byte[MAX_TRACE];
            int n = 0, r;
            while (n < buf.length && (r = in.read(buf, n, buf.length - n)) > 0) n += r;
            return java.util.Arrays.copyOf(buf, n);
        } catch (IOException | RuntimeException ignored) {
            return null;
        }
    }

    // ------------------------------------------------------------------ small files

    private static String firstLine(File f) {
        try (BufferedReader r = new BufferedReader(new FileReader(f))) {
            String l = r.readLine();
            return l != null && !l.trim().isEmpty() ? l.trim() : "The game stopped because of an error.";
        } catch (IOException e) {
            return "The game stopped because of an error.";
        }
    }

    private static long readLong(File f) {
        try (InputStream in = new FileInputStream(f)) {
            byte[] b = new byte[32];
            int n = in.read(b);
            return n > 0 ? Long.parseLong(new String(b, 0, n, StandardCharsets.US_ASCII).trim()) : 0;
        } catch (IOException | NumberFormatException e) {
            return 0;
        }
    }

    private static void writeText(File f, String text) {
        try (OutputStream o = new FileOutputStream(f)) {
            o.write(text.getBytes(StandardCharsets.UTF_8));
        } catch (IOException ignored) { }
    }
}
