package dev.lgpe.port;

import android.content.Context;
import android.net.Uri;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Custom Vulkan drivers (Cerulean's GPU driver section). A driver is the usual adrenotools package: a .zip with a
 * meta.json ("name", "libraryName", "driverVersion", ...) and the driver library (Mesa Turnip's libvulkan_freedreno.so,
 * Qualcomm builds' vulkan.adreno.so). Imported into files/gpu_drivers/<folder>/ (internal storage: the linker refuses
 * libraries on shared storage), where the runtime loads it with libadrenotools (runtime/nvn/vulkan/gpu_driver.c). The
 * choice is the runtime's (larecomp.ini gpu_driver), applied when the game process starts.
 */
final class GpuDrivers {
    static final class Driver {
        String id, name, version, author, vendor;
    }

    static final class Result {
        boolean ok;
        String id, name, message;
    }

    private interface Source { InputStream open() throws IOException; }

    static File dir(Context ctx) { return new File(ctx.getFilesDir(), "gpu_drivers"); }

    /** The installed drivers (folders with a meta.json or a .so), sorted by folder. */
    static List<Driver> installed(Context ctx) {
        List<Driver> out = new ArrayList<>();
        File[] dirs = dir(ctx).listFiles();
        if (dirs == null) return out;
        java.util.Arrays.sort(dirs);
        for (File d : dirs) {
            if (!d.isDirectory() || d.getName().startsWith(".")) continue;
            String meta = read(new File(d, "meta.json"));
            String[] libs = d.list((x, n) -> n.endsWith(".so"));
            if (libs == null || libs.length == 0) continue;
            Driver r = new Driver();
            r.id = d.getName();
            r.name = field(meta, "name", r.id);
            r.version = field(meta, "driverVersion", null);
            r.author = field(meta, "author", null);
            r.vendor = field(meta, "vendor", null);
            out.add(r);
        }
        return out;
    }

    static Result importZip(Context ctx, Uri uri) {
        return importFrom(ctx, () -> ctx.getContentResolver().openInputStream(uri));
    }

    private static Result fail(String message) {
        Result r = new Result();
        r.message = message;
        return r;
    }

    private static Result importFrom(Context ctx, Source src) {
        // ---- pass 1: meta.json and the libraries' names
        String meta = null;
        List<String> libs = new ArrayList<>();
        try (ZipInputStream zin = new ZipInputStream(src.open())) {
            for (ZipEntry e; (e = zin.getNextEntry()) != null; ) {
                String n = e.getName().replace('\\', '/');
                if (e.isDirectory() || n.endsWith("/")) continue;
                String base = n.substring(n.lastIndexOf('/') + 1);
                if (base.equals("meta.json") && meta == null) {
                    ByteArrayOutputStream bo = new ByteArrayOutputStream();
                    byte[] buf = new byte[8192];
                    for (int k; (k = zin.read(buf)) > 0 && bo.size() < 65536; ) bo.write(buf, 0, k);
                    meta = bo.toString("UTF-8");
                } else if (base.endsWith(".so")) {
                    libs.add(n);
                }
            }
        } catch (IOException | IllegalArgumentException e) {
            return fail("Couldn't read the file as a .zip archive.");
        }
        if (libs.isEmpty()) return fail("No driver library (.so) in this archive: it isn't a GPU driver package.");
        String libName = meta != null ? field(meta, "libraryName", null) : null;
        String libEntry = null;
        for (String l : libs) if (libName != null && l.substring(l.lastIndexOf('/') + 1).equals(libName)) libEntry = l;
        if (libEntry == null && libName != null) return fail("meta.json names " + libName + ", which isn't in the archive.");
        if (libEntry == null && libs.size() == 1) libEntry = libs.get(0);
        if (libEntry == null) return fail("This archive has several libraries and no meta.json saying which is the driver.");
        String libBase = libEntry.substring(libEntry.lastIndexOf('/') + 1);
        if (libBase.contains("..")) return fail("The archive has unsafe paths. Not imported.");

        String name = meta != null ? field(meta, "name", null) : null;
        if (name == null || name.trim().isEmpty()) name = libBase.substring(0, libBase.length() - 3);
        String id = name.trim().replaceAll("[^A-Za-z0-9._-]+", "_").replaceAll("^[._]+", "");
        if (id.length() > 60) id = id.substring(0, 60);
        if (id.isEmpty()) id = "driver";

        // ---- pass 2: the library (and meta.json) into gpu_drivers/.import, then renamed into place
        File root = dir(ctx), tmp = new File(root, ".import"), dst = new File(root, id);
        deleteTree(tmp);
        if (!tmp.mkdirs()) return fail("Couldn't write to the app's driver folder.");
        try (ZipInputStream zin = new ZipInputStream(src.open())) {
            byte[] buf = new byte[65536];
            for (ZipEntry e; (e = zin.getNextEntry()) != null; ) {
                String n = e.getName().replace('\\', '/');
                if (!n.equals(libEntry)) continue;
                File out = new File(tmp, libBase);
                try (OutputStream os = new FileOutputStream(out)) {
                    for (int k; (k = zin.read(buf)) > 0; ) os.write(buf, 0, k);
                }
                //noinspection ResultOfMethodCallIgnored
                out.setReadOnly();
            }
            if (!new File(tmp, libBase).isFile()) throw new IOException("the library wasn't unpacked");
            String m = meta != null ? meta : "{\"name\": \"" + name.replace("\"", "") + "\", \"libraryName\": \"" + libBase + "\"}";
            File mf = new File(tmp, "meta.json");
            try (OutputStream os = new FileOutputStream(mf)) {
                os.write(m.getBytes(StandardCharsets.UTF_8));
            }
            //noinspection ResultOfMethodCallIgnored
            mf.setReadOnly();
        } catch (IOException e) {
            deleteTree(tmp);
            return fail("Couldn't unpack the driver: " + e.getMessage());
        }
        deleteTree(dst);
        if (!tmp.renameTo(dst)) { deleteTree(tmp); return fail("Couldn't install the driver into the app's driver folder."); }
        Result r = new Result();
        r.ok = true;
        r.id = id;
        r.name = name.trim();
        r.message = r.name + " imported.";
        return r;
    }

    /** Removes an installed driver (only folders under files/gpu_drivers). */
    static void remove(Context ctx, String id) {
        if (id == null || id.isEmpty() || id.contains("/") || id.contains("..")) return;
        deleteTree(new File(dir(ctx), id));
    }

    /** A string field of a small JSON object (meta.json), or def. */
    static String field(String json, String key, String def) {
        if (json == null) return def;
        Matcher m = Pattern.compile("\"" + Pattern.quote(key) + "\"\\s*:\\s*\"((?:[^\"\\\\]|\\\\.)*)\"").matcher(json);
        return m.find() ? m.group(1).replace("\\\"", "\"").replace("\\\\", "\\") : def;
    }

    private static String read(File f) {
        try (InputStream in = new FileInputStream(f)) {
            ByteArrayOutputStream bo = new ByteArrayOutputStream();
            byte[] buf = new byte[8192];
            for (int k; (k = in.read(buf)) > 0 && bo.size() < 65536; ) bo.write(buf, 0, k);
            return bo.toString("UTF-8");
        } catch (IOException e) {
            return null;
        }
    }

    private static void deleteTree(File f) {
        File[] kids = f.listFiles();
        if (kids != null) for (File k : kids) deleteTree(k);
        //noinspection ResultOfMethodCallIgnored
        f.delete();
    }

    private GpuDrivers() { }
}
