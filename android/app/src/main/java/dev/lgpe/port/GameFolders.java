package dev.lgpe.port;

import android.content.Context;

import java.io.File;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.FileVisitResult;
import java.nio.file.Files;
import java.nio.file.LinkOption;
import java.nio.file.Path;
import java.nio.file.SimpleFileVisitor;
import java.nio.file.StandardCopyOption;
import java.nio.file.attribute.BasicFileAttributes;

/**
 * The games on the app's external storage: files/games/<pikachu|eevee>, each with exefs/, romfs.bin, lasgame.so and
 * lasgame.so.id (the game code, built for one game library id: BuildConfig.GAMELIB_ID).
 *
 * A setup (SetupService) builds a game in files/games/.setup and only then puts it in place: the installed folder is
 * renamed to .old-<title>, the new one takes its name, and what the player kept in the old folder that the setup does
 * not make is moved across before the old one is deleted. Renames on one file system are atomic, so a folder under
 * its title's name is always a whole install, and an interruption between the two renames is undone by recover().
 * Saves are elsewhere (the app's internal files: save/, save-pikachu/) and are never touched here.
 */
final class GameFolders {
    static final String[] TITLES = {"pikachu", "eevee"};
    static final String STAGING = ".setup";
    private static final String OLD = ".old-";

    enum State { MISSING, NEEDS_BUILD, READY }

    private GameFolders() { }

    /** files/games on the app's external storage, or null when that storage is unavailable. */
    static File gamesDir(Context c) {
        File external = c.getExternalFilesDir(null);
        return external != null ? new File(external, "games") : null;
    }

    /** "pikachu" / "eevee" from the native setup's game name ("Pikachu", "Eevee"), else null. */
    static String titleKey(String game) {
        if (game == null) return null;
        String key = game.toLowerCase(java.util.Locale.ROOT);
        for (String t : TITLES) if (t.equals(key)) return key;
        return null;
    }

    /** Whether a game folder can be played, needs only its game code built again (another app version), or neither. */
    static State state(File game) {
        if (!new File(game, "exefs/main").isFile() || !new File(game, "exefs/main.npdm").isFile()
            || !new File(game, "romfs.bin").isFile()) return State.MISSING;
        if (!new File(game, "lasgame.so").isFile() || !BuildConfig.GAMELIB_ID.equals(readId(new File(game, "lasgame.so.id"))))
            return State.NEEDS_BUILD;
        return State.READY;
    }

    private static String readId(File f) {
        try {
            byte[] b = Files.readAllBytes(f.toPath());
            return new String(b, 0, Math.min(b.length, 128), StandardCharsets.US_ASCII).trim();
        } catch (IOException e) {
            return null;
        }
    }

    /**
     * Whether the game folder was brought up to date by this install of the app (files/games/<title>/.uptodate holds
     * the APK's update time, written by SetupService after each setup): after an app update the picker has the setup
     * check the game code and the shader cache once (SetupService "update").
     */
    static boolean upToDate(Context c, File game) {
        return appStamp(c).equals(readId(new File(game, ".uptodate")));
    }

    static void markUpToDate(Context c, File game) {
        try {
            Files.write(new File(game, ".uptodate").toPath(), appStamp(c).getBytes(StandardCharsets.US_ASCII));
        } catch (IOException e) {
            android.util.Log.w("LGPE", "setup: " + e);
        }
    }

    private static String appStamp(Context c) {
        try {
            android.content.pm.PackageInfo p = c.getPackageManager().getPackageInfo(c.getPackageName(), 0);
            return p.getLongVersionCode() + "/" + p.lastUpdateTime;
        } catch (Exception e) {
            return "";
        }
    }

    /** An install that stopped between its two renames: the previous game goes back under its name. */
    static void recover(Context c) {
        File games = gamesDir(c);
        if (games == null) return;
        for (String t : TITLES) {
            File target = new File(games, t), old = new File(games, OLD + t);
            if (!target.exists() && old.isDirectory() && !old.renameTo(target))
                android.util.Log.w("LGPE", "setup: could not restore " + old);
        }
    }

    /** Puts the finished setup in place of the title's folder (see the class comment). */
    static void install(Context c, File staging, String title) throws IOException {
        File games = gamesDir(c);
        if (games == null) throw new IOException("Game storage is unavailable.");
        File target = new File(games, title), old = new File(games, OLD + title);
        if (old.exists()) deleteTree(c, old);  // (an earlier install's, finished but not cleaned)
        boolean hadOld = target.exists();
        if (hadOld) Files.move(target.toPath(), old.toPath(), StandardCopyOption.ATOMIC_MOVE);
        try {
            Files.move(staging.toPath(), target.toPath(), StandardCopyOption.ATOMIC_MOVE);
        } catch (IOException e) {
            if (hadOld) Files.move(old.toPath(), target.toPath(), StandardCopyOption.ATOMIC_MOVE);
            throw e;
        }
        if (!hadOld) return;
        File[] kept = old.listFiles();
        if (kept != null) {
            for (File f : kept) {
                File to = new File(target, f.getName());
                // (the player's own files: what the setup made itself is new, and its hidden work folders are not kept)
                if (!f.getName().startsWith(".") && !to.exists()) Files.move(f.toPath(), to.toPath(), StandardCopyOption.ATOMIC_MOVE);
            }
        }
        deleteTree(c, old);
    }

    /**
     * Deletes a folder of the app's own (the games, the setup kit), links not followed. Refuses anything outside the
     * app's storage.
     */
    static void deleteTree(Context c, File dir) throws IOException {
        if (!Files.exists(dir.toPath(), LinkOption.NOFOLLOW_LINKS)) return;
        String path = dir.getCanonicalPath() + File.separator;
        File external = c.getExternalFilesDir(null);
        boolean ours = path.startsWith(c.getFilesDir().getCanonicalPath() + File.separator)
                       || (external != null && path.startsWith(external.getCanonicalPath() + File.separator));
        if (!ours) throw new IOException("Refusing to delete " + dir);
        Files.walkFileTree(dir.toPath(), new SimpleFileVisitor<Path>() {
            @Override
            public FileVisitResult visitFile(Path file, BasicFileAttributes attrs) throws IOException {
                Files.delete(file);
                return FileVisitResult.CONTINUE;
            }

            @Override
            public FileVisitResult postVisitDirectory(Path d, IOException e) throws IOException {
                if (e != null) throw e;
                Files.delete(d);
                return FileVisitResult.CONTINUE;
            }
        });
    }
}
