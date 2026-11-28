package dev.lgpe.port;

import android.app.ActivityManager;
import android.content.Context;
import android.net.Uri;

import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.StandardCopyOption;
import java.util.Arrays;
import java.util.List;

/**
 * Copies a game's save out of the app's internal files and back in (SetupActivity's "Save data"). The file is the
 * game's own savedata.bin, as on a Switch, so it moves to and from other save tools as it is. Which folder it is in
 * follows the runtime (runtime/services/fs.c open_host_fs): save/ for Eevee, save-pikachu/ for Pikachu, with
 * "-<mod>" when a data hack that keeps its own save is on. Never while the game's process runs: it would write its own
 * save over an imported one. Copying (exportTo, read, write) is not for the UI thread.
 */
final class SaveTransfer {
    static final int SIZE = 0x100000;

    /** The data hack whose save the game plays now (runtime/mods.c mods_save_tag), or null for the game's own. */
    static String saveMod(Context ctx) {
        for (String m : ModImporter.active(ctx))
            if (!m.contains("/") && !m.contains("..")
                && new File(ModImporter.modsDir(ctx), m + "/" + ModImporter.INFO_FILE).isFile()) return m;
        return null;
    }

    private static File root(Context ctx, String title) {
        String mod = saveMod(ctx);
        return new File(ctx.getFilesDir(), ("eevee".equals(title) ? "save" : "save-pikachu") + (mod != null ? "-" + mod : ""));
    }

    static File file(Context ctx, String title) { return new File(root(ctx, title), "save_0/savedata.bin"); }

    static void exportTo(Context ctx, String title, Uri to) throws IOException {
        byte[] data = Files.readAllBytes(file(ctx, title).toPath());
        try (OutputStream out = ctx.getContentResolver().openOutputStream(to, "wt")) {
            if (out == null) throw new IOException("Cannot open the chosen file");
            out.write(data);
        }
    }

    /** The picked file's content, if it has a save's size. */
    static byte[] read(Context ctx, Uri from) throws IOException {
        try (InputStream in = ctx.getContentResolver().openInputStream(from)) {
            if (in == null) throw new IOException("Cannot open the chosen file");
            byte[] data = in.readNBytes(SIZE + 1);
            if (data.length != SIZE)
                throw new IOException("Not a Let's Go save: savedata.bin is exactly " + SIZE + " bytes.");
            return data;
        }
    }

    /** Replaces the save with data (from read); the one replaced stays as savedata.bin.bak beside save_0/. */
    static void write(Context ctx, String title, byte[] data) throws IOException {
        if (gameRunning(ctx)) throw new IOException("The game is still running. Close it first.");
        File save = file(ctx, title), root = root(ctx, title);
        Files.createDirectories(save.getParentFile().toPath());
        if (save.isFile() && !Arrays.equals(Files.readAllBytes(save.toPath()), data))
            Files.copy(save.toPath(), new File(root, "savedata.bin.bak").toPath(), StandardCopyOption.REPLACE_EXISTING);
        File temporary = new File(root, "savedata.bin.tmp");
        try {
            try (FileOutputStream out = new FileOutputStream(temporary)) {
                out.write(data);
                out.getFD().sync();
            }
            Files.move(temporary.toPath(), save.toPath(), StandardCopyOption.ATOMIC_MOVE,
                       StandardCopyOption.REPLACE_EXISTING);
        } finally {
            Files.deleteIfExists(temporary.toPath());
        }
    }

    private static boolean gameRunning(Context ctx) {
        List<ActivityManager.RunningAppProcessInfo> all =
            ctx.getSystemService(ActivityManager.class).getRunningAppProcesses();
        if (all != null)
            for (ActivityManager.RunningAppProcessInfo p : all)
                if (p.processName.equals(ctx.getPackageName() + ":game")) return true;
        return false;
    }
}
