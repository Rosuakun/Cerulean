package dev.lgpe.port;

import android.content.Context;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Properties;

/**
 * What the setup is doing, for the screens: files/setup/status.properties, written by SetupService (its own process)
 * every half second and at the end, read by SetupActivity and the picker. A file, not a binding: it outlives either
 * side (the screen turning, the app switched away and back, the picker started again) and a setup that died shows as
 * one whose heartbeat stopped.
 */
final class SetupStatus {
    // runtime/gamesetup.h's SETUP_* (the native setup's states and results): keep in step with it
    static final int LOOKING = 1, COPYING = 2, IMAGE = 3, READING = 4, COMPILING = 5, FINISHING = 6, UNPACKING = 7,
                     SHADERS = 8, DONE = 9, FAIL_STOPPED = 18;
    // the service's own steps before the native setup runs
    static final int PREPARING = -1, FAILED = -2;
    private static final long HEARTBEAT_MS = 2000, STALE_MS = 20000;

    boolean running;       // the service is working on it
    boolean seen = true;   // the result was shown (a new result waits for the setup screen)
    long heartbeat, started, finished;
    int state;             // PREPARING, a SETUP_* while it runs, the result once finished
    float progress;        // 0..1
    String step = "";      // the service's own words for a step that isn't the native setup's
    String message = "";   // what went wrong (or, with DONE, a note: the shader precompile didn't finish)
    String title = "";     // the title the setup is for (picked in the picker; the game found, once known)
    String mode = "";      // "package", "folder" or "update" (an installed game: its code, its shaders)

    static File file(Context c) { return new File(new File(c.getFilesDir(), "setup"), "status.properties"); }
    static File log(Context c) { return new File(new File(c.getFilesDir(), "setup"), "setup.log"); }

    static SetupStatus read(Context c) {
        SetupStatus s = new SetupStatus();
        Properties p = new Properties();
        try (InputStream in = new FileInputStream(file(c))) {
            p.load(in);
        } catch (IOException e) {
            return s;
        }
        s.running = Boolean.parseBoolean(p.getProperty("running"));
        s.seen = Boolean.parseBoolean(p.getProperty("seen", "true"));
        s.heartbeat = parseLong(p.getProperty("heartbeat"));
        s.started = parseLong(p.getProperty("started"));
        s.finished = parseLong(p.getProperty("finished"));
        s.state = (int) parseLong(p.getProperty("state"));
        try { s.progress = Float.parseFloat(p.getProperty("progress", "0")); } catch (NumberFormatException e) { s.progress = 0; }
        s.step = p.getProperty("step", "");
        s.message = p.getProperty("message", "");
        s.title = p.getProperty("title", "");
        s.mode = p.getProperty("mode", "");
        return s;
    }

    /** Atomically (a temporary file renamed over it): a reader never sees half of one. */
    synchronized void write(Context c) {
        File f = file(c), tmp = new File(f.getPath() + ".tmp");
        f.getParentFile().mkdirs();
        Properties p = new Properties();
        p.setProperty("running", Boolean.toString(running));
        p.setProperty("seen", Boolean.toString(seen));
        p.setProperty("heartbeat", Long.toString(heartbeat));
        p.setProperty("started", Long.toString(started));
        p.setProperty("finished", Long.toString(finished));
        p.setProperty("state", Integer.toString(state));
        p.setProperty("progress", Float.toString(progress));
        p.setProperty("step", step);
        p.setProperty("message", message);
        p.setProperty("title", title);
        p.setProperty("mode", mode);
        try (OutputStream out = new FileOutputStream(tmp)) {
            p.store(out, null);
        } catch (IOException e) {
            return;
        }
        if (!tmp.renameTo(f)) tmp.delete();
    }

    /** Working, and its process alive (a heartbeat in the last few seconds). */
    boolean alive() { return running && System.currentTimeMillis() - heartbeat < STALE_MS; }

    /** It was working when its process went away (killed, or crashed). */
    boolean died() { return running && !alive(); }

    static long heartbeatMs() { return HEARTBEAT_MS; }

    boolean succeeded() { return !running && state == DONE; }

    /** The line for what it's doing now. */
    String stepText() {
        if (state == PREPARING) return step.isEmpty() ? "Getting ready…" : step;
        switch (state) {
            case LOOKING: return "Looking at the game files…";
            case COPYING: return "Copying the game files…";
            case IMAGE: return "Building the game data image…";
            case UNPACKING: return "Unpacking the game…";
            case READING: return "Reading the game code…";
            case COMPILING: return "Recompiling the game code for this device…";
            case FINISHING: return "Finishing…";
            case SHADERS: return "Precompiling shaders…";
            default: return step.isEmpty() ? "Working…" : step;
        }
    }

    private static long parseLong(String s) {
        try { return s != null ? Long.parseLong(s) : 0; } catch (NumberFormatException e) { return 0; }
    }
}
