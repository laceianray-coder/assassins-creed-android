package ch.plum.acrecomp;

import android.content.Context;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.net.Uri;
import android.provider.OpenableColumns;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/**
 * Manages user-imported custom Vulkan drivers (standard Adrenotools .zip containing meta.json + .so,
 * or raw .so libraries) stored in app-private filesDir/drivers/.
 */
final class VulkanDriverManager {
    private static final String META_FILE = "driver_info.json";

    static final class CustomDriver {
        final String id;
        final String name;
        final String dirPath;
        final String libName;

        CustomDriver(String id, String name, String dirPath, String libName) {
            this.id = id;
            this.name = name;
            this.dirPath = dirPath;
            this.libName = libName;
        }
    }

    static File driversRoot(Context ctx) {
        File f = new File(ctx.getFilesDir(), "drivers");
        f.mkdirs();
        return f;
    }

    static List<CustomDriver> list(Context ctx) {
        List<CustomDriver> out = new ArrayList<>();
        File[] dirs = driversRoot(ctx).listFiles();
        if (dirs == null) return out;
        for (File d : dirs) {
            if (!d.isDirectory()) continue;
            File mf = new File(d, META_FILE);
            if (!mf.isFile()) continue;
            try (FileInputStream in = new FileInputStream(mf)) {
                byte[] b = new byte[(int) Math.min(mf.length(), 65536)];
                int n = in.read(b);
                if (n <= 0) continue;
                JSONObject j = new JSONObject(new String(b, 0, n, StandardCharsets.UTF_8));
                String name = j.optString("name", d.getName());
                String lib = j.optString("libraryName", "");
                if (!lib.isEmpty() && new File(d, lib).isFile()) {
                    out.add(new CustomDriver(d.getName(), name, d.getAbsolutePath(), lib));
                }
            } catch (Exception ignored) { }
        }
        out.sort((a, b) -> a.name.compareToIgnoreCase(b.name));
        return out;
    }

    static CustomDriver findSelected(Context ctx, SharedPreferences prefs) {
        String mode = prefs.getString("driver", "auto");
        if (!mode.startsWith("custom:")) return null;
        String want = mode.substring("custom:".length());
        for (CustomDriver d : list(ctx)) {
            if (d.id.equals(want)) return d;
        }
        return null;
    }

    static boolean remove(Context ctx, String id) {
        File d = new File(driversRoot(ctx), id);
        if (!d.exists()) return false;
        deleteRec(d);
        return true;
    }

    private static void deleteRec(File f) {
        File[] ch = f.listFiles();
        if (ch != null) for (File c : ch) deleteRec(c);
        f.delete();
    }

    private static String displayName(Context ctx, Uri uri) {
        try (Cursor c = ctx.getContentResolver().query(uri, new String[] { OpenableColumns.DISPLAY_NAME }, null, null, null)) {
            if (c != null && c.moveToFirst() && !c.isNull(0)) return c.getString(0);
        } catch (Exception ignored) { }
        String last = uri.getLastPathSegment();
        return last != null ? last : "custom_driver.zip";
    }

    static CustomDriver importUri(Context ctx, Uri uri) throws Exception {
        String rawName = displayName(ctx, uri);
        String lower = rawName.toLowerCase(Locale.ROOT);
        String id = "drv_" + System.currentTimeMillis();
        File dest = new File(driversRoot(ctx), id);
        dest.mkdirs();

        String niceName = rawName.replaceFirst("\\.(zip|so)$", "");
        String libName = null;

        try {
            if (lower.endsWith(".so")) {
                String base = new File(rawName).getName();
                if (base.isEmpty() || base.contains("..")) base = "libvulkan_custom.so";
                try (InputStream in = ctx.getContentResolver().openInputStream(uri);
                     FileOutputStream out = new FileOutputStream(new File(dest, base))) {
                    if (in == null) throw new Exception("cannot open stream");
                    byte[] buf = new byte[65536];
                    int n;
                    while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
                }
                libName = base;
            } else {
                String metaJson = null;
                String firstSo = null;
                try (InputStream in = ctx.getContentResolver().openInputStream(uri);
                     ZipInputStream zis = new ZipInputStream(in)) {
                    if (in == null) throw new Exception("cannot open stream");
                    ZipEntry e;
                    byte[] buf = new byte[65536];
                    while ((e = zis.getNextEntry()) != null) {
                        if (e.isDirectory()) continue;
                        String bn = new File(e.getName().replace('\\', '/')).getName();
                        if (bn.isEmpty() || bn.contains("..")) continue;
                        if ("meta.json".equalsIgnoreCase(bn)) {
                            ByteArrayOutputStream baos = new ByteArrayOutputStream();
                            int n;
                            while ((n = zis.read(buf)) > 0) baos.write(buf, 0, n);
                            metaJson = baos.toString(StandardCharsets.UTF_8.name());
                        } else if (bn.toLowerCase(Locale.ROOT).endsWith(".so")) {
                            try (FileOutputStream out = new FileOutputStream(new File(dest, bn))) {
                                int n;
                                while ((n = zis.read(buf)) > 0) out.write(buf, 0, n);
                            }
                            if (firstSo == null) firstSo = bn;
                        }
                    }
                }
                if (metaJson != null) {
                    JSONObject mj = new JSONObject(metaJson);
                    String n = mj.optString("name", "");
                    String l = new File(mj.optString("libraryName", "").replace('\\', '/')).getName();
                    if (!n.isEmpty()) niceName = n;
                    if (!l.isEmpty() && new File(dest, l).isFile()) libName = l;
                }
                if (libName == null) libName = firstSo;
            }

            File soFile = libName != null ? new File(dest, libName) : null;
            if (soFile == null || !isArm64Elf(soFile)) {
                throw new Exception(S.t(R.string.drv_import_no_so));
            }
            JSONObject info = new JSONObject();
            info.put("name", niceName);
            info.put("libraryName", libName);
            try (FileOutputStream out = new FileOutputStream(new File(dest, META_FILE))) {
                out.write(info.toString().getBytes(StandardCharsets.UTF_8));
            }
            return new CustomDriver(id, niceName, dest.getAbsolutePath(), libName);
        } catch (Exception e) {
            deleteRec(dest);
            throw e;
        }
    }

    private static boolean isArm64Elf(File f) {
        if (!f.isFile() || f.length() < 20) return false;
        try (FileInputStream in = new FileInputStream(f)) {
            byte[] hdr = new byte[20];
            if (in.read(hdr) < 20) return false;
            // ELF magic 7F 45 4C 46, class 64-bit (2), little-endian (1), e_machine EM_AARCH64 (183 = 0xB7)
            int machine = (hdr[18] & 0xFF) | ((hdr[19] & 0xFF) << 8);
            return hdr[0] == 0x7F && hdr[1] == 'E' && hdr[2] == 'L' && hdr[3] == 'F'
                    && hdr[4] == 2 && hdr[5] == 1 && machine == 183;
        } catch (Exception e) {
            return false;
        }
    }
}
