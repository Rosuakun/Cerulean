package dev.lgpe.port;

import android.app.ActivityManager;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.database.Cursor;
import android.net.Uri;
import android.os.IBinder;
import android.os.ParcelFileDescriptor;
import android.os.PowerManager;
import android.os.StatFs;
import android.provider.OpenableColumns;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * The on-device setup, in a process of its own (":setup") as a foreground service: it goes on while the player
 * switches apps or the screen turns off, and a crash in it leaves the picker standing. It prepares what the native
 * setup needs (the setup kit unpacked once per version, the picked files opened), runs it (runtime/gamesetup.c through
 * runtime/platform/android_setup.c) into files/games/.setup, then puts the result in place of the title's folder
 * (GameFolders.install). Progress and the result go to SetupStatus and the notification.
 *
 * Start: ACTION_START with EXTRA_MODE ("package": EXTRA_PACKAGE, EXTRA_KEYS, optional EXTRA_TITLE_KEYS; "folder":
 * EXTRA_FOLDER; "update": EXTRA_TITLE's installed folder brought up to date: its game code built again when it is
 * another version's, its shaders precompiled when a pass would add to the cache) and EXTRA_TITLE. The last step of
 * every setup precompiles the shaders. ACTION_CANCEL stops it.
 */
public final class SetupService extends Service {
    static final String ACTION_START = "dev.lgpe.port.setup.START", ACTION_CANCEL = "dev.lgpe.port.setup.CANCEL";
    static final String EXTRA_MODE = "mode", EXTRA_TITLE = "title", EXTRA_PACKAGE = "package", EXTRA_KEYS = "keys",
                        EXTRA_TITLE_KEYS = "titleKeys", EXTRA_FOLDER = "folder";
    private static final String CHANNEL = "setup";
    private static final int NOTE_ID = 0x5e70;
    // What a setup needs free on the games' storage besides the game data itself: the generated C, the objects and the
    // library while it builds (about 1.5 GB at the peak), and some room. A folder's size isn't known up front: the
    // game's data image is about 4.5 GB.
    private static final long BUILD_BYTES = 2500L << 20, GAME_BYTES = 4700L << 20;

    private static native int nativeRun(String log, String dataRoot, String kit, String dir, String installed,
                                        SafFolder folder, int packageFd, int keysFd, int titleKeysFd, int jobs);
    private static native int nativeState();
    private static native float nativeProgress();
    private static native void nativeCancel();
    private static native String nativeMessage();
    private static native String nativeGame(String exefs);

    private Thread worker;
    private volatile boolean cancelled, nativeLoaded, nativeRunning;
    private final SetupStatus status = new SetupStatus();

    @Override
    public IBinder onBind(Intent intent) { return null; }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String action = intent != null ? intent.getAction() : null;
        if (ACTION_CANCEL.equals(action)) {
            cancelled = true;
            if (nativeRunning) nativeCancel();
            if (worker == null) stopSelf();
            return START_NOT_STICKY;
        }
        if (!ACTION_START.equals(action) || worker != null) return START_NOT_STICKY;  // (one setup at a time)
        cancelled = false;
        channel();
        startForeground(NOTE_ID, notification("Getting ready…", -1, true), ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
        worker = new Thread(() -> work(intent), "lgpe-setup");
        worker.start();
        return START_NOT_STICKY;
    }

    // ------------------------------------------------------------------ the setup
    private void work(Intent in) {
        PowerManager.WakeLock wake = ((PowerManager) getSystemService(POWER_SERVICE))
            .newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "lgpe:setup");
        wake.acquire(4 * 60 * 60 * 1000L);  // (the compile runs with the screen off too; bounded all the same)
        String mode = in.getStringExtra(EXTRA_MODE), title = in.getStringExtra(EXTRA_TITLE);
        status.running = true;
        status.seen = false;
        status.started = System.currentTimeMillis();
        status.mode = mode != null ? mode : "";
        status.title = title != null ? title : "";
        status.message = "";
        say(SetupStatus.PREPARING, "Getting ready…", 0);
        Thread ticker = new Thread(this::tick, "lgpe-setup-status");
        ticker.start();
        File staging = null;
        try {
            GameFolders.recover(this);
            File games = GameFolders.gamesDir(this);
            if (games == null) throw new IOException("The game storage is unavailable.");
            if (!games.isDirectory() && !games.mkdirs()) throw new IOException("Can't create " + games);
            boolean rebuild = "update".equals(mode);
            File installed = rebuild ? new File(games, title) : null;
            if (!rebuild) {
                staging = new File(games, GameFolders.STAGING);
                GameFolders.deleteTree(this, staging);  // (an earlier setup's that didn't finish)
                if (!staging.mkdirs()) throw new IOException("Can't create " + staging);
            }
            checkSpace(games, in, mode);
            File kit = unpackKit();
            if (cancelled) throw new Stopped();

            // the inputs: descriptors the native side owns from here
            int packageFd = -1, keysFd = -1, titleKeysFd = -1;
            SafFolder folder = null;
            ContentResolver cr = getContentResolver();
            if ("package".equals(mode)) {
                packageFd = open(cr, in.getStringExtra(EXTRA_PACKAGE), "the game file");
                keysFd = open(cr, in.getStringExtra(EXTRA_KEYS), "prod.keys");
                if (in.getStringExtra(EXTRA_TITLE_KEYS) != null) titleKeysFd = open(cr, in.getStringExtra(EXTRA_TITLE_KEYS), "title.keys");
            } else if ("folder".equals(mode)) {
                folder = new SafFolder(cr, Uri.parse(in.getStringExtra(EXTRA_FOLDER)));
            } else if (!rebuild) {
                throw new IOException("Nothing to set up.");
            }
            System.loadLibrary("SDL3");  // (liblgpe's own dependency; its JNI_OnLoad only registers SDL's classes)
            System.loadLibrary("lgpe");
            nativeLoaded = true;
            nativeRunning = true;
            if (cancelled) nativeCancel();
            int result = nativeRun(SetupStatus.log(this).getPath(), getFilesDir().getPath(), kit.getPath(),
                                   staging != null ? staging.getPath() : null,
                                   installed != null ? installed.getPath() : null, folder, packageFd, keysFd,
                                   titleKeysFd, jobs());
            nativeRunning = false;
            if (result != SetupStatus.DONE) {
                String why = nativeMessage();
                throw result == SetupStatus.FAIL_STOPPED ? new Stopped() : new IOException(why == null || why.isEmpty()
                                                                                             ? "Setup failed." : why);
            }
            if (!rebuild) {
                String key = GameFolders.titleKey(nativeGame(new File(staging, "exefs").getPath()));
                if (key == null) throw new IOException("The game files aren't Let's Go, Pikachu! or Eevee!.");
                say(SetupStatus.PREPARING, "Installing…", 1);
                GameFolders.install(this, staging, key);
                staging = null;
                status.title = key;
            }
            GameFolders.markUpToDate(this, new File(games, status.title));
            String note = nativeMessage();
            finish(SetupStatus.DONE, note != null ? note : "");
        } catch (Stopped e) {
            finish(SetupStatus.FAIL_STOPPED, "Setup was stopped.");
        } catch (Throwable e) {
            android.util.Log.e("LGPE", "setup failed", e);
            String m = e.getMessage();
            finish(SetupStatus.FAILED, m != null && !m.isEmpty() ? m : e.toString());
        } finally {
            nativeRunning = false;
            if (staging != null) {
                try { GameFolders.deleteTree(this, staging); } catch (IOException ignored) { }
            }
            releaseUris(in);
            ticker.interrupt();
            if (wake.isHeld()) wake.release();
            done();
        }
    }

    private static final class Stopped extends Exception { }

    private void say(int state, String step, float progress) {
        status.state = state;
        status.step = step;
        status.progress = progress;
        status.heartbeat = System.currentTimeMillis();
        status.write(this);
    }

    private void finish(int result, String message) {
        status.running = false;
        status.state = result;
        status.message = message;
        status.finished = status.heartbeat = System.currentTimeMillis();
        status.write(this);
    }

    /** The status and the notification, every couple of seconds (the native state while it runs). */
    private void tick() {
        NotificationManager nm = getSystemService(NotificationManager.class);
        while (!Thread.currentThread().isInterrupted()) {
            if (nativeRunning) {
                if (cancelled) nativeCancel();  // (a cancel that came as the native setup was starting)
                int state = nativeState();
                if (state > 0 && state < SetupStatus.DONE) status.state = state;
                status.progress = nativeProgress();
            }
            status.heartbeat = System.currentTimeMillis();
            if (status.running) {
                status.write(this);
                nm.notify(NOTE_ID, notification(status.stepText(), status.progress, true));
            }
            try { Thread.sleep(SetupStatus.heartbeatMs()); } catch (InterruptedException e) { break; }
        }
    }

    private void done() {
        NotificationManager nm = getSystemService(NotificationManager.class);
        stopForeground(STOP_FOREGROUND_REMOVE);
        String text = status.state == SetupStatus.DONE ? "Ready to play." : status.state == SetupStatus.FAIL_STOPPED
                      ? "Setup was stopped." : "Setup failed: " + status.message;
        nm.notify(NOTE_ID, notification(text, -1, false));
        worker = null;
        stopSelf();
    }

    // ------------------------------------------------------------------ preparing
    private void checkSpace(File games, Intent in, String mode) throws IOException {
        long need = BUILD_BYTES;
        if ("package".equals(mode)) need += Math.max(GAME_BYTES, size(Uri.parse(in.getStringExtra(EXTRA_PACKAGE))));
        else if ("folder".equals(mode)) need += GAME_BYTES;
        long free = new StatFs(games.getPath()).getAvailableBytes();
        android.util.Log.i("LGPE", "setup: " + (free >> 20) + " MB free, about " + (need >> 20) + " MB needed");
        if (free < need)
            throw new IOException(String.format(Locale.ROOT, "Setup needs about %.1f GB free on this device; there are %.1f GB.",
                                                need / 1e9, free / 1e9));
    }

    private long size(Uri uri) {
        try (Cursor c = getContentResolver().query(uri, new String[] {OpenableColumns.SIZE}, null, null, null)) {
            if (c != null && c.moveToFirst() && !c.isNull(0)) return c.getLong(0);
        } catch (RuntimeException ignored) { }
        return 0;
    }

    private static int open(ContentResolver cr, String uri, String what) throws IOException {
        if (uri == null) throw new IOException("Pick " + what + " first.");
        try {
            ParcelFileDescriptor pfd = cr.openFileDescriptor(Uri.parse(uri), "r");
            if (pfd == null) throw new IOException(what + " can't be opened.");
            return pfd.detachFd();
        } catch (SecurityException | IllegalArgumentException e) {
            throw new IOException(what + " can't be opened (pick it again).", e);
        }
    }

    private void releaseUris(Intent in) {
        for (String k : new String[] {EXTRA_PACKAGE, EXTRA_KEYS, EXTRA_TITLE_KEYS, EXTRA_FOLDER}) {
            String uri = in.getStringExtra(k);
            if (uri == null) continue;
            try {
                getContentResolver().releasePersistableUriPermission(Uri.parse(uri), Intent.FLAG_GRANT_READ_URI_PERMISSION);
            } catch (SecurityException ignored) { }
        }
    }

    /**
     * Compiler processes at once: the cores, but no more than the memory allows (the generator's four Python processes
     * run beside them at first, a compile takes up to about a GB, and Android stops apps that take too much).
     */
    private int jobs() {
        ActivityManager.MemoryInfo mi = new ActivityManager.MemoryInfo();
        getSystemService(ActivityManager.class).getMemoryInfo(mi);
        int gb = (int) (mi.totalMem >> 30), cores = Runtime.getRuntime().availableProcessors();
        return Math.max(1, Math.min(cores, gb - 4));
    }

    /**
     * The setup kit (tools/android_kit.py: Python's library, the generator, the compiler's headers) in files/kit,
     * unpacked from the APK when its version changed. The version file is written last: an interrupted unpack is
     * redone.
     */
    private File unpackKit() throws IOException, Stopped {
        File kit = new File(getFilesDir(), "kit"), stamp = new File(kit, ".version");
        String version;
        try (InputStream in = getAssets().open("setup-kit.version")) {
            version = new String(readAll(in), StandardCharsets.US_ASCII).trim();
        }
        if (stamp.isFile() && version.equals(new String(Files.readAllBytes(stamp.toPath()), StandardCharsets.US_ASCII).trim()))
            return kit;
        say(SetupStatus.PREPARING, "Preparing the tools…", 0);
        GameFolders.deleteTree(this, kit);
        if (!kit.mkdirs()) throw new IOException("Can't create " + kit);
        String root = kit.getCanonicalPath() + File.separator;
        int files = 0;
        try (ZipInputStream zip = new ZipInputStream(getAssets().open("setup-kit.zip"))) {
            byte[] buffer = new byte[1 << 16];
            for (ZipEntry e; (e = zip.getNextEntry()) != null; ) {
                File out = new File(kit, e.getName()).getCanonicalFile();
                if (!out.getPath().startsWith(root)) throw new IOException("Bad setup kit entry " + e.getName());
                if (e.isDirectory()) { out.mkdirs(); continue; }
                File parent = out.getParentFile();
                if (!parent.isDirectory() && !parent.mkdirs()) throw new IOException("Can't create " + parent);
                try (OutputStream o = new FileOutputStream(out)) {
                    for (int n; (n = zip.read(buffer)) > 0; ) o.write(buffer, 0, n);
                }
                if (cancelled) throw new Stopped();
                if (++files % 200 == 0) say(SetupStatus.PREPARING, "Preparing the tools…", 0);
            }
        }
        Files.write(stamp.toPath(), version.getBytes(StandardCharsets.US_ASCII));
        return kit;
    }

    private static byte[] readAll(InputStream in) throws IOException {
        java.io.ByteArrayOutputStream b = new java.io.ByteArrayOutputStream();
        byte[] buf = new byte[4096];
        for (int n; (n = in.read(buf)) > 0; ) b.write(buf, 0, n);
        return b.toByteArray();
    }

    // ------------------------------------------------------------------ the notification
    private void channel() {
        NotificationManager nm = getSystemService(NotificationManager.class);
        if (nm.getNotificationChannel(CHANNEL) == null)
            nm.createNotificationChannel(new NotificationChannel(CHANNEL, "Game setup", NotificationManager.IMPORTANCE_LOW));
    }

    private Notification notification(String text, float progress, boolean ongoing) {
        Context c = this;
        PendingIntent open = PendingIntent.getActivity(c, 0, new Intent(c, SetupActivity.class)
                                                           .setFlags(Intent.FLAG_ACTIVITY_NEW_TASK | Intent.FLAG_ACTIVITY_SINGLE_TOP),
                                                       PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT);
        Notification.Builder b = new Notification.Builder(c, CHANNEL)
            .setSmallIcon(android.R.drawable.stat_sys_download)
            .setContentTitle("Setting up the game")
            .setContentText(text)
            .setContentIntent(open)
            .setOnlyAlertOnce(true)
            .setOngoing(ongoing);
        if (ongoing) {
            b.setProgress(1000, Math.max(0, (int) (progress * 1000)), progress < 0);
            PendingIntent cancel = PendingIntent.getService(c, 1, new Intent(c, SetupService.class).setAction(ACTION_CANCEL),
                                                            PendingIntent.FLAG_IMMUTABLE);
            b.addAction(new Notification.Action.Builder(null, "Cancel", cancel).build());
        } else {
            b.setContentTitle("Game setup").setSmallIcon(android.R.drawable.stat_sys_download_done).setAutoCancel(true);
        }
        return b.build();
    }
}
