package dev.lgpe.port;

import android.app.PendingIntent;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageInfo;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.content.pm.Signature;
import android.content.pm.SigningInfo;
import android.util.Log;

import org.json.JSONArray;
import org.json.JSONException;
import org.json.JSONObject;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Arrays;
import java.util.HashSet;
import java.util.Locale;
import java.util.Set;
import java.util.concurrent.atomic.AtomicBoolean;

/**
 * Updates from the project's latest GitHub release: asking for it, reading its notes, downloading its APK, checking it
 * and handing it to the system's installer. No UI (UpdatePrompt has that). Everything that reaches the network or the
 * disk blocks: call it off the UI thread.
 *
 * A release carries the APK (the one asset ending in .apk) and whatsnew.txt, a short form of the patch notes that the
 * versions before it show. Its tag is the version ("v1.1").
 */
final class Updater {
    private static final String LATEST = "https://api.github.com/repos/teton-dev/Cerulean/releases/latest";
    private static final String NOTES_ASSET = "whatsnew.txt";
    private static final String AGENT = "Cerulean-updater";
    private static final String PREFS = "updates", NEXT_CHECK = "next_check_ms", SKIPPED = "skipped_tag";
    private static final long INTERVAL_MS = 24L * 60 * 60 * 1000;
    private static final int TIMEOUT_MS = 15000;
    private static final int MAX_JSON_BYTES = 1 << 20, MAX_NOTES_BYTES = 16 << 10;
    private static final long MAX_APK_BYTES = 1L << 30;
    private static final int NOTES_LINES = 14, NOTES_CHARS = 900;

    static final class Release {
        String tag, version, notes, apkUrl, sha256;  // (sha256: lower case hex, or null when GitHub gives none)
        long apkSize;
    }

    interface Progress { void at(long done, long total); }

    // ---------------------------------------------------------------- the user's choices

    /** The switch (the sidebar's, in the game's process): a marker file, which every process sees at once. */
    private static File offMarker(Context c) { return new File(c.getFilesDir(), "no_update_check"); }

    static boolean enabled(Context c) { return !offMarker(c).exists(); }

    static void setEnabled(Context c, boolean on) {
        try {
            if (on) Files.deleteIfExists(offMarker(c).toPath());
            else if (!offMarker(c).exists()) Files.createFile(offMarker(c).toPath());
        } catch (IOException e) {
            Log.w("lgpe", "updates: " + e);
        }
    }

    private static SharedPreferences prefs(Context c) { return c.getSharedPreferences(PREFS, Context.MODE_PRIVATE); }

    static boolean due(Context c) {
        long next = prefs(c).getLong(NEXT_CHECK, 0), now = System.currentTimeMillis();
        // (a time further ahead than the interval: the clock was set back)
        return enabled(c) && (now >= next || next - now > INTERVAL_MS);
    }

    /** Nothing to ask about until tomorrow. */
    static void later(Context c) {
        prefs(c).edit().putLong(NEXT_CHECK, System.currentTimeMillis() + INTERVAL_MS).apply();
    }

    static void skip(Context c, Release r) { prefs(c).edit().putString(SKIPPED, r.tag).apply(); }

    // ---------------------------------------------------------------- the check

    /** The latest release when it is newer than this app and not skipped, else null. */
    static Release check(Context c) throws IOException {
        delete(apk(c));  // (an earlier download: installed by now, or given up)
        try {
            JSONObject json = new JSONObject(text(c, endpoint(c), MAX_JSON_BYTES));
            Release r = new Release();
            r.tag = json.getString("tag_name");
            r.version = r.tag.startsWith("v") ? r.tag.substring(1) : r.tag;
            if (json.optBoolean("draft") || json.optBoolean("prerelease") || !newer(r.version, BuildConfig.VERSION_NAME)
                    || r.tag.equals(prefs(c).getString(SKIPPED, null)))
                return null;
            String notesUrl = null;
            JSONArray assets = json.getJSONArray("assets");
            for (int i = 0; i < assets.length(); i++) {
                JSONObject a = assets.getJSONObject(i);
                String name = a.getString("name"), url = a.getString("browser_download_url");
                if (name.equals(NOTES_ASSET)) notesUrl = url;
                else if (name.toLowerCase(Locale.ROOT).endsWith(".apk")) {
                    r.apkUrl = url;
                    r.apkSize = a.getLong("size");
                    String digest = a.isNull("digest") ? "" : a.optString("digest");
                    r.sha256 = digest.startsWith("sha256:") ? digest.substring(7).toLowerCase(Locale.ROOT) : null;
                }
            }
            if (r.apkUrl == null) return null;  // (a release without an app: nothing to offer)
            if (r.apkSize <= 0 || r.apkSize > MAX_APK_BYTES) throw new IOException("APK size " + r.apkSize);
            String notes = null;
            if (notesUrl != null) {
                try {
                    notes = text(c, notesUrl, MAX_NOTES_BYTES);
                } catch (IOException e) {
                    Log.w("lgpe", "updates: " + NOTES_ASSET + ": " + e);
                }
            }
            // (without whatsnew.txt: the start of the release's own notes)
            if (notes == null || notes.trim().isEmpty()) notes = json.isNull("body") ? "" : json.optString("body");
            r.notes = shorten(withoutHeading(notes, r.version));
            return r;
        } catch (JSONException e) {
            throw new IOException("release information: " + e.getMessage());
        }
    }

    /** Is version a (numbers with dots) after version b? Anything else in a part counts as its end. */
    static boolean newer(String a, String b) {
        String[] x = a.split("\\."), y = b.split("\\.");
        for (int i = 0; i < Math.max(x.length, y.length); i++) {
            long m = i < x.length ? number(x[i]) : 0, n = i < y.length ? number(y[i]) : 0;
            if (m != n) return m > n;
        }
        return false;
    }

    private static long number(String part) {
        long v = 0;
        for (int i = 0; i < part.length() && i < 12; i++) {
            char ch = part.charAt(i);
            if (ch < '0' || ch > '9') break;
            v = v * 10 + (ch - '0');
        }
        return v;
    }

    /** Without a first line that only names the version (whatsnew.txt has one: the pop-up's title says it already). */
    private static String withoutHeading(String notes, String version) {
        String[] parts = notes.replace("\uFEFF", "").trim().split("\n", 2);
        return parts.length == 2 && parts[0].trim().equalsIgnoreCase("Cerulean " + version) ? parts[1] : notes;
    }

    /** The notes for a pop-up: the first lines, with "…" when there is more. */
    static String shorten(String notes) {
        String[] lines = notes.replace("\uFEFF", "").replace("\r", "").trim().split("\n");
        StringBuilder out = new StringBuilder();
        for (int i = 0; i < lines.length; i++) {
            int room = NOTES_CHARS - out.length();
            if (i == NOTES_LINES || lines[i].length() > room) {
                if (i < NOTES_LINES && out.length() == 0) out.append(lines[i], 0, room);
                return out.toString().trim() + "\n…";
            }
            out.append(lines[i]).append('\n');
        }
        return out.toString().trim();
    }

    // ---------------------------------------------------------------- download, verify, install

    private static File apk(Context c) { return new File(new File(c.getCacheDir(), "update"), "cerulean.apk"); }

    /**
     * The release's APK, downloaded and checked: its size (and SHA-256 when GitHub gives one), that it is this app in
     * a later version, signed with the same key. Null when cancelled. A failure's message is for the user.
     */
    static File download(Context c, Release r, AtomicBoolean cancel, Progress progress) throws IOException {
        File file = apk(c);
        if (!file.getParentFile().isDirectory() && !file.getParentFile().mkdirs())
            throw new IOException("The download folder could not be made.");
        if (file.getParentFile().getUsableSpace() < 3 * r.apkSize)  // (the file, and the installer's copies)
            throw new IOException("Not enough free space: about " + (3 * r.apkSize >> 20) + " MB are needed.");
        boolean ok = false;
        try {
            MessageDigest sha = MessageDigest.getInstance("SHA-256");
            HttpURLConnection h = open(c, r.apkUrl);
            long done = 0;
            try (InputStream in = h.getInputStream(); OutputStream out = new FileOutputStream(file)) {
                byte[] buffer = new byte[1 << 16];
                for (int n; (n = in.read(buffer)) > 0; ) {
                    if (cancel.get()) return null;
                    done += n;
                    if (done > r.apkSize) break;
                    out.write(buffer, 0, n);
                    sha.update(buffer, 0, n);
                    progress.at(done, r.apkSize);
                }
            } finally {
                h.disconnect();
            }
            if (done != r.apkSize) throw new IOException("The download is incomplete. Try again.");
            if (r.sha256 != null && !r.sha256.equals(hex(sha.digest())))
                throw new IOException("The download is damaged. Try again.");
            verify(c, file);
            ok = !cancel.get();
            return ok ? file : null;
        } catch (NoSuchAlgorithmException e) {
            throw new IOException(e);
        } finally {
            if (!ok) delete(file);
        }
    }

    private static void verify(Context c, File file) throws IOException {
        PackageManager pm = c.getPackageManager();
        int flags = PackageManager.GET_SIGNING_CERTIFICATES;
        PackageInfo next = pm.getPackageArchiveInfo(file.getPath(), flags), now;
        try {
            now = pm.getPackageInfo(c.getPackageName(), flags);
        } catch (PackageManager.NameNotFoundException e) {
            throw new IOException(e);
        }
        if (next == null || !c.getPackageName().equals(next.packageName))
            throw new IOException("The downloaded file is not Cerulean.");
        if (next.getLongVersionCode() <= now.getLongVersionCode())
            throw new IOException("The downloaded app is not newer than this one.");
        if (!certificates(now).equals(certificates(next)))
            throw new IOException("The update is signed with a different key than this copy of Cerulean (for example a "
                                  + "debug build), so Android cannot install it over this one. Don't uninstall "
                                  + "Cerulean to get around that: your saves would be deleted.");
    }

    private static Set<String> certificates(PackageInfo p) throws IOException {
        SigningInfo s = p.signingInfo;
        Signature[] signers = s != null ? s.getApkContentsSigners() : null;
        if (signers == null || signers.length == 0) throw new IOException("The app's signature could not be read.");
        Set<String> out = new HashSet<>();
        for (Signature one : signers) out.add(one.toCharsString());
        return out;
    }

    /**
     * Hands the APK to the system's installer. The result comes as a broadcast of the action (in this package), with
     * PackageInstaller's status extras: first STATUS_PENDING_USER_ACTION with the screen that asks the user.
     */
    static void install(Context c, File file, String action) throws IOException {
        PackageInstaller installer = c.getPackageManager().getPackageInstaller();
        PackageInstaller.SessionParams params =
                new PackageInstaller.SessionParams(PackageInstaller.SessionParams.MODE_FULL_INSTALL);
        params.setAppPackageName(c.getPackageName());
        params.setSize(file.length());
        int id = installer.createSession(params);
        boolean committed = false;
        try (PackageInstaller.Session session = installer.openSession(id)) {
            try (InputStream in = new FileInputStream(file);
                 OutputStream out = session.openWrite("cerulean.apk", 0, file.length())) {
                in.transferTo(out);
                session.fsync(out);
            }
            // (mutable: the installer adds the status to the intent)
            PendingIntent result = PendingIntent.getBroadcast(c, id, new Intent(action).setPackage(c.getPackageName()),
                    PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_MUTABLE);
            session.commit(result.getIntentSender());
            committed = true;
        } finally {
            if (!committed) installer.abandonSession(id);
            delete(file);  // (the session has its own copy)
        }
    }

    // ---------------------------------------------------------------- network

    /** The release's address. A debug build reads another from files/update_url.txt, for testing without GitHub. */
    private static String endpoint(Context c) throws IOException {
        File override = new File(c.getFilesDir(), "update_url.txt");
        if (BuildConfig.DEBUG && override.isFile())
            return new String(Files.readAllBytes(override.toPath()), StandardCharsets.UTF_8).trim();
        return LATEST;
    }

    /** A GET that answered 200, over https from GitHub (a debug build with the override: from anywhere). */
    private static HttpURLConnection open(Context c, String address) throws IOException {
        boolean testing = BuildConfig.DEBUG && new File(c.getFilesDir(), "update_url.txt").isFile();
        URL url = new URL(address);
        if (!testing) requireGitHub(url);
        HttpURLConnection h = (HttpURLConnection) url.openConnection();
        h.setConnectTimeout(TIMEOUT_MS);
        h.setReadTimeout(TIMEOUT_MS);
        h.setRequestProperty("User-Agent", AGENT);
        boolean ok = false;
        try {
            int code = h.getResponseCode();
            if (code != HttpURLConnection.HTTP_OK) throw new IOException("The server answered " + code + ".");
            if (!testing) requireGitHub(h.getURL());  // (downloads are redirected to GitHub's file hosts)
            ok = true;
            return h;
        } finally {
            if (!ok) h.disconnect();
        }
    }

    private static void requireGitHub(URL url) throws IOException {
        String host = url.getHost().toLowerCase(Locale.ROOT);
        if (!"https".equals(url.getProtocol())
                || !(host.equals("github.com") || host.equals("api.github.com") || host.endsWith(".githubusercontent.com")))
            throw new IOException("Unexpected address: " + url.getProtocol() + "://" + host);
    }

    private static String text(Context c, String address, int max) throws IOException {
        HttpURLConnection h = open(c, address);
        try (InputStream in = h.getInputStream()) {
            byte[] data = in.readNBytes(max + 1);
            if (data.length > max) throw new IOException("Too large: over " + max + " bytes.");
            return new String(data, StandardCharsets.UTF_8);
        } finally {
            h.disconnect();
        }
    }

    private static String hex(byte[] data) {
        StringBuilder s = new StringBuilder();
        for (byte b : data) s.append(String.format(Locale.ROOT, "%02x", b & 0xFF));
        return s.toString();
    }

    private static void delete(File f) {
        if (f.exists() && !f.delete()) Log.w("lgpe", "updates: could not delete " + f);
    }
}
