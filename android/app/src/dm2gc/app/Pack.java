package dm2gc.app;

import android.content.Context;
import android.net.Uri;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.io.RandomAccessFile;
import java.nio.charset.StandardCharsets;
import java.util.HashMap;
import java.util.HashSet;
import java.util.Map;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

/** The game pack the PC launcher makes (dm2gclauncher.py android-pack): a zip with pack.txt, libgame.so
 *  and game.iso. Imported into the app's own storage (files/pack); the old pack stays until the new one
 *  is complete and checked. */
final class Pack {
    static final String GAME = "GBXE51";
    static final int ABI = 1;                          // dm2gclauncher.PACK_ABI
    static final long ISO_SIZE = 1459978240L;          // dm2gclauncher.DUMP_SIZE

    interface Progress { void at(long done, long total); }

    static File dir(Context c) { return new File(c.getFilesDir(), "pack"); }

    /** An import stopped between its two renames (process killed): put the old pack back. */
    static synchronized void recover(Context c) {
        File cur = dir(c), old = new File(c.getFilesDir(), "pack.old");
        if (!cur.exists() && old.isDirectory()) old.renameTo(cur);
    }

    static boolean installed(Context c) {
        recover(c);
        File d = dir(c);
        return new File(d, "game.iso").isFile() && new File(d, "libgame.so").isFile() && new File(d, "pack.txt").isFile();
    }

    /** Copies the zip at uri into files/pack.new, checks it, then puts it in place of files/pack.
     *  Throws IOException with a message for the player when the zip is not a matching game pack. */
    private static final Object IMPORT = new Object();   // one import at a time; the UI only takes Pack.class, briefly

    static void importFrom(Context c, Uri uri, Progress p) throws IOException {
        synchronized (IMPORT) { importLocked(c, uri, p); }
    }

    private static void importLocked(Context c, Uri uri, Progress p) throws IOException {
        File tmp = new File(c.getFilesDir(), "pack.new"), cur = dir(c), old = new File(c.getFilesDir(), "pack.old");
        if (!c.getApplicationInfo().nativeLibraryDir.contains("arm64"))
            throw new IOException("game packs are made for 64-bit ARM phones: this device runs another kind");
        delete(tmp);
        recover(c);
        if (old.exists() && !cur.exists()) throw new IOException("the previous pack could not be put back from " + old);
        delete(old);                                      // a leftover beside a complete pack
        if (old.exists()) throw new IOException("cannot clear " + old);
        if (!tmp.mkdirs()) throw new IOException("cannot make " + tmp);
        try {
            long total = -1;
            try (android.content.res.AssetFileDescriptor fd = c.getContentResolver().openAssetFileDescriptor(uri, "r")) {
                if (fd != null) total = fd.getLength();
            } catch (Exception e) { /* size unknown */ }
            HashSet<String> seen = new HashSet<>();
            long done = 0;
            byte[] buf = new byte[1 << 20];
            try (InputStream raw = c.getContentResolver().openInputStream(uri)) {
                if (raw == null) throw new IOException("the file could not be opened");
                ZipInputStream z = new ZipInputStream(new java.io.BufferedInputStream(raw, 1 << 20));
                for (ZipEntry e; (e = z.getNextEntry()) != null; ) {
                    String n = e.getName();
                    if (!(n.equals("pack.txt") || n.equals("libgame.so") || n.equals("game.iso")) || e.isDirectory())
                        throw new IOException("this zip holds " + n + ": it is not a Dave Mirra 2 GameCube game pack");
                    if (!seen.add(n)) throw new IOException("this zip holds " + n + " twice");
                    try (OutputStream out = new FileOutputStream(new File(tmp, n))) {
                        long limit = n.equals("game.iso") ? ISO_SIZE : n.equals("pack.txt") ? 4096 : 64L << 20, got = 0;
                        for (int k; (k = z.read(buf)) > 0; ) {
                            got += k;
                            if (got > limit) throw new IOException(n + " is too big: not a matching game pack");
                            out.write(buf, 0, k);
                            done += k;
                            if (p != null) p.at(done, total);
                        }
                    }
                }
            }
            check(tmp, seen);
            // swap: the old pack goes only once the new one is complete
            synchronized (Pack.class) {
                if (cur.exists() && !cur.renameTo(old)) throw new IOException("cannot move the old pack aside");
                if (!tmp.renameTo(cur)) {
                    if (old.exists() && !old.renameTo(cur)) throw new IOException("cannot put the new pack in place; the old one is in " + old);
                    throw new IOException("cannot put the new pack in place");
                }
            }
            delete(old);
        } finally {
            delete(tmp);
        }
    }

    /** pack.txt must name this game, ABI and runtime; libgame.so must be an arm64 ELF; game.iso the full USA disc. */
    private static void check(File d, HashSet<String> seen) throws IOException {
        if (seen.size() != 3) throw new IOException("the pack is missing a file: make it again with the PC launcher");
        Map<String, String> kv = new HashMap<>();
        for (String line : new String(java.nio.file.Files.readAllBytes(new File(d, "pack.txt").toPath()), StandardCharsets.UTF_8).split("\n")) {
            int i = line.indexOf('=');
            if (i > 0) kv.put(line.substring(0, i).trim(), line.substring(i + 1).trim());
        }
        if (!GAME.equals(kv.get("game"))) throw new IOException("the pack is for another game");
        if (!String.valueOf(ABI).equals(kv.get("abi")) || !BuildInfo.RUNTIME.equals(kv.get("runtime")))
            throw new IOException("the pack was made by another version: make it again with the PC launcher of this version");
        byte[] h = new byte[20];
        try (RandomAccessFile f = new RandomAccessFile(new File(d, "libgame.so"), "r")) { f.readFully(h); }
        if (h[0] != 0x7F || h[1] != 'E' || h[2] != 'L' || h[3] != 'F' || h[4] != 2 || h[18] != (byte) 0xB7 || h[19] != 0)
            throw new IOException("libgame.so is not for this phone (64-bit ARM)");
        File iso = new File(d, "game.iso");
        byte[] id = new byte[6];
        try (RandomAccessFile f = new RandomAccessFile(iso, "r")) { f.readFully(id); }
        if (iso.length() != ISO_SIZE || !GAME.equals(new String(id, StandardCharsets.US_ASCII)))
            throw new IOException("game.iso is not the full USA disc image");
        if (!dolHash(iso).equals(kv.get("dol")))
            throw new IOException("libgame.so was made from another disc image than game.iso: make the pack again");
        if (!sha16(new File(d, "libgame.so")).equals(kv.get("lib")))
            throw new IOException("libgame.so is damaged or from another pack: make the pack again");
    }

    /** sha256 of a file, first 16 hex digits (pack.txt's lib=). */
    static String sha16(File f) throws IOException {
        try (InputStream in = new java.io.FileInputStream(f)) {
            java.security.MessageDigest md = java.security.MessageDigest.getInstance("SHA-256");
            byte[] buf = new byte[1 << 16];
            for (int n; (n = in.read(buf)) > 0; ) md.update(buf, 0, n);
            return hex16(md.digest());
        } catch (java.security.NoSuchAlgorithmException e) { throw new IOException(e); }
    }

    private static String hex16(byte[] d) {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < 8; i++) sb.append(String.format("%02x", d[i]));
        return sb.toString();
    }

    /** sha256 of main.dol on the disc, as dm2gclauncher.read_dol finds it (first 16 hex digits). */
    static String dolHash(File iso) throws IOException {
        try (RandomAccessFile f = new RandomAccessFile(iso, "r")) {
            f.seek(0x420);
            long off = f.readInt() & 0xFFFFFFFFL;
            if (off < 0x2440 || off + 0x100 > f.length()) throw new IOException("game.iso has no main.dol");
            byte[] h = new byte[0x100];
            f.seek(off); f.readFully(h);
            java.nio.ByteBuffer b = java.nio.ByteBuffer.wrap(h);
            long end = 0x100;
            for (int i = 0; i < 18; i++) {
                long o = b.getInt(i * 4) & 0xFFFFFFFFL, s = b.getInt(0x90 + i * 4) & 0xFFFFFFFFL;
                if (s != 0) end = Math.max(end, o + s);
            }
            if (end > 0x1000000 || off + end > f.length()) throw new IOException("game.iso ends inside main.dol");
            byte[] dol = new byte[(int) end];
            f.seek(off); f.readFully(dol);
            return hex16(java.security.MessageDigest.getInstance("SHA-256").digest(dol));
        } catch (java.security.NoSuchAlgorithmException e) { throw new IOException(e); }
    }

    static void delete(File f) {
        if (f.isDirectory()) { File[] l = f.listFiles(); if (l != null) for (File x : l) delete(x); }
        f.delete();
    }

    private Pack() {}
}
