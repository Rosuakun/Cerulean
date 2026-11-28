package dev.lgpe.port;

import android.content.Context;
import android.net.Uri;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Properties;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Cerulean's mod / ROM hack importer.
 * Supports importing generic Let's Go mods from ZIP archives containing RomFS files.
 */
final class ModImporter {
    static final String PIKACHU_TITLE = "010003F003A34000", EEVEE_TITLE = "0100187003A36000";
    static final String INFO_FILE = "cerulean-mod.properties";

    /** RomFS folders containing game data. */
    static final String[] DATA_FOLDERS = {
        "bin/pokelib/personal/", "bin/pokelib/waza/", "bin/pokelib/evolution/",
        "bin/field/param/encount/", "bin/trainer/trainer_data/", "bin/trainer/trainer_poke/",
    };

    static final class Known {
        final String id, name, author, summary, readme;
        final String[] required;

        Known(String id, String name, String author, String summary, String readme, String... required) {
            this.id = id;
            this.name = name;
            this.author = author;
            this.summary = summary;
            this.readme = readme;
            this.required = required;
        }
    }

    static final Known[] KNOWN = {
        new Known("polished-pikachu-enhanced-eevee", "Polished Pikachu & Enhanced Eevee", "Dio Vento",
                  "Reworked boss trainers, 75% EXP, all 151 in the wild, trade evolutions at Lv. 42, "
                  + "partner moves rebalanced.",
                  "polished_pikachu_enhanced_eevee",
                  "bin/pokelib/personal/personal_total.bin", "bin/pokelib/waza/waza_data.bin",
                  "bin/field/param/encount/encount_data_p.bin", "bin/field/param/encount/encount_data_e.bin"),
    };

    static final class Result {
        boolean ok;
        String id, name, message;
        int files;
    }

    static final class Installed {
        String id, name, author, summary;
    }

    private interface Source {
        InputStream open() throws IOException;
    }

    static File modsDir(Context ctx) {
        return new File(ctx.getFilesDir(), "mods");
    }

    static List<String> active(Context ctx) {
        List<String> out = new ArrayList<>();
        try (java.io.BufferedReader r = new java.io.BufferedReader(
                 new java.io.FileReader(new File(ctx.getFilesDir(), "larecomp.ini")))) {
            for (String l; (l = r.readLine()) != null; ) {
                l = l.trim();
                if (!l.startsWith("mod") || !l.substring(3).trim().startsWith("=")) continue;
                out.clear();
                for (String m : l.substring(l.indexOf('=') + 1).split("\\|"))
                    if (!m.trim().isEmpty()) out.add(m.trim());
            }
        } catch (IOException ignored) { }
        return out;
    }

    static List<Installed> installed(Context ctx) {
        List<Installed> out = new ArrayList<>();
        File[] dirs = modsDir(ctx).listFiles();
        if (dirs == null) return out;
        java.util.Arrays.sort(dirs);
        for (File d : dirs) {
            if (!d.isDirectory() || d.getName().startsWith(".") || !new File(d, "romfs").isDirectory()) continue;
            Installed m = new Installed();
            m.id = d.getName();
            m.name = m.id;
            Properties p = new Properties();
            try (InputStream in = new FileInputStream(new File(d, INFO_FILE))) {
                p.load(new java.io.InputStreamReader(in, java.nio.charset.StandardCharsets.UTF_8));
                m.name = p.getProperty("name", m.id);
                m.author = p.getProperty("author");
                m.summary = p.getProperty("summary");
            } catch (IOException ignored) { }
            out.add(m);
        }
        return out;
    }

    static Result importZip(Context ctx, Uri uri, boolean pikachu) {
        String filename = null;
        try (android.database.Cursor c = ctx.getContentResolver().query(
                 uri, new String[] {android.provider.OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (c != null && c.moveToFirst()) filename = c.getString(0);
        } catch (RuntimeException ignored) { }
        if (filename == null || filename.trim().isEmpty()) filename = uri.getLastPathSegment();
        if (filename == null || filename.trim().isEmpty()) filename = "mod.zip";
        final String zipName = filename;
        return importFrom(ctx, () -> ctx.getContentResolver().openInputStream(uri), pikachu, zipName);
    }

    private static Result fail(String message) {
        Result r = new Result();
        r.message = message;
        return r;
    }

    private static String sanitizeId(String filename) {
        String name = filename.replaceAll("(?i)\\.zip$", "");
        String id = name.toLowerCase(Locale.ROOT).replaceAll("[^a-z0-9_-]", "-");
        id = id.replaceAll("-+", "-");
        if (id.isEmpty()) id = "mod";
        return id;
    }

    private static Result importFrom(Context ctx, Source src, boolean pikachu, String filename) {
        // ---- pass 1: archive names, romfs folders, and mod identification
        Map<String, List<String>> byRoot = new HashMap<>();
        Map<String, Long> sizes = new HashMap<>();
        String readme = "";

        try (ZipInputStream zin = new ZipInputStream(src.open())) {
            for (ZipEntry e; (e = zin.getNextEntry()) != null; ) {
                String n = e.getName().replace('\\', '/');
                if (e.isDirectory() || n.endsWith("/")) continue;

                String lower = n.toLowerCase(Locale.ROOT);
                if (lower.endsWith(".txt") && lower.contains("readme"))
                    readme += " " + lower;

                int at = lower.startsWith("romfs/") ? 0 : lower.indexOf("/romfs/") + 1;
                if (at <= 0 && !lower.startsWith("romfs/")) continue;

                String root = n.substring(0, at + 6);
                String rel = n.substring(at + 6);
                if (rel.isEmpty()) continue;

                if (rel.contains("..") || rel.startsWith("/"))
                    return fail("The archive has unsafe paths. Not imported.");

                byRoot.computeIfAbsent(root, k -> new ArrayList<>()).add(rel);

                long size = e.getSize();
                if (size < 0) {
                    size = 0;
                    byte[] buf = new byte[65536];
                    for (int k; (k = zin.read(buf)) > 0; ) size += k;
                }
                sizes.put(n, size);
            }
        } catch (IOException | IllegalArgumentException e) {
            return fail("Couldn't read the file as a .zip archive.");
        }

        if (byRoot.isEmpty())
            return fail("No romfs/ folder in this archive: it isn't a Let's Go mod.");

        String mine = pikachu ? PIKACHU_TITLE : EEVEE_TITLE;
        String other = pikachu ? EEVEE_TITLE : PIKACHU_TITLE;
        String root = null;

        for (String r : byRoot.keySet())
            if (r.toUpperCase(Locale.ROOT).contains(mine)) root = r;

        if (root == null)
            for (String r : byRoot.keySet())
                if (r.toUpperCase(Locale.ROOT).contains(other)) root = r;

        if (root == null && byRoot.size() == 1)
            root = byRoot.keySet().iterator().next();

        if (root == null)
            return fail("This archive has several romfs/ folders and none for Let's Go.");

        List<String> files = byRoot.get(root);

        // Recognize known mods; otherwise, create a generic mod from the ZIP filename.
        Known known = null;

        for (Known k : KNOWN) {
            boolean all = true;
            for (String req : k.required) all &= files.contains(req);
            if (all || readme.contains(k.readme)) {
                known = k;
                break;
            }
        }

        boolean generic = known == null;
        if (generic) {
            String name = filename.replaceAll("(?i)\\.zip$", "");
            String id = sanitizeId(filename);

            known = new Known(
                id,
                name,
                "Unknown",
                "Imported mod",
                ""
            );
        }

        // Required files are only enforced for recognized mods.
        if (!generic) {
            for (String req : known.required) {
                if (!files.contains(req))
                    return fail(known.name + ": " + req + " is missing. The archive may be incomplete.");
            }
        }

        Long personal = sizes.get(root + "bin/pokelib/personal/personal_total.bin");
        if (personal != null && (personal == 0 || personal % 0x54 != 0))
            return fail(known.name + ": personal_total.bin has an unexpected size. Not imported.");

        // ---- pass 2: extract the selected romfs into mods/.import
        File mods = modsDir(ctx);
        File tmp = new File(mods, ".import");
        File dst = new File(mods, known.id);

        deleteTree(tmp);
        if (!new File(tmp, "romfs").mkdirs())
            return fail("Couldn't write to the app's mods folder.");

        int count = 0;

        try (ZipInputStream zin = new ZipInputStream(src.open())) {
            byte[] buf = new byte[65536];

            for (ZipEntry e; (e = zin.getNextEntry()) != null; ) {
                String n = e.getName().replace('\\', '/');

                if (e.isDirectory() || n.endsWith("/") || !n.startsWith(root)) continue;

                String rel = n.substring(root.length());
                if (rel.isEmpty() || rel.contains("..")) continue;

                File out = new File(tmp, "romfs/" + rel);
                File parent = out.getParentFile();

                if (parent != null && !parent.isDirectory() && !parent.mkdirs())
                    throw new IOException("mkdir " + parent);

                try (OutputStream os = new FileOutputStream(out)) {
                    for (int k; (k = zin.read(buf)) > 0; ) os.write(buf, 0, k);
                }
                count++;
            }

            // A generic mod (a translation, textures) gets no info file: the runtime treats a mod folder with
            // cerulean-mod.properties as a data hack with its own save file (runtime/mods.c: mods_save_tag).
            if (!generic) {
                Properties p = new Properties();
                p.setProperty("name", known.name);
                p.setProperty("author", known.author);
                p.setProperty("summary", known.summary);
                p.setProperty("game", pikachu ? "pikachu" : "eevee");
                try (OutputStream os = new FileOutputStream(new File(tmp, INFO_FILE))) {
                    p.store(new java.io.OutputStreamWriter(os, java.nio.charset.StandardCharsets.UTF_8),
                            "Cerulean mod");
                }
            }

        } catch (IOException e) {
            deleteTree(tmp);
            return fail("Couldn't unpack the mod: " + e.getMessage());
        }

        deleteTree(dst);
        if (!tmp.renameTo(dst)) {
            deleteTree(tmp);
            return fail("Couldn't install the mod into the app's mods folder.");
        }

        Result r = new Result();
        r.ok = true;
        r.id = known.id;
        r.name = known.name;
        r.files = count;
        r.message = known.name + " imported (" + count + " files).";
        return r;
    }

    static void remove(Context ctx, String id) {
        if (id == null || id.isEmpty() || id.contains("/") || id.contains("..")) return;
        deleteTree(new File(modsDir(ctx), id));
    }

    private static void deleteTree(File f) {
        File[] kids = f.listFiles();
        if (kids != null) for (File k : kids) deleteTree(k);
        //noinspection ResultOfMethodCallIgnored
        f.delete();
    }
}
