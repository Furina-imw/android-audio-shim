package de.maxhenkel.shim;

import java.io.*;
import java.security.MessageDigest;

public class NativeAudio {

    private static boolean loaded = false;
    private static String loadError = null;

    static {
        Throwable lastErr = null;
        byte[] data = null;
        try (InputStream is = NativeAudio.class.getResourceAsStream("/natives/libaudioshim.so")) {
            if (is != null) {
                ByteArrayOutputStream bos = new ByteArrayOutputStream();
                byte[] buf = new byte[8192];
                int n;
                while ((n = is.read(buf)) != -1) bos.write(buf, 0, n);
                data = bos.toByteArray();
            }
        } catch (Throwable t) { lastErr = t; }

        if (data == null) {
            if (lastErr == null) lastErr = new IOException("natives/libaudioshim.so missing from jar");
        } else {
            // The file name carries a hash of the bundled library. An older .so left over from a
            // previous version can therefore never be loaded by mistake (its JNI signatures differ,
            // and calling it with the new Java side crashes the JVM).
            String name = "libaudioshim-" + hash(data) + ".so";
            String[] dirs = {
                System.getProperty("java.io.tmpdir"),
                "/data/data/git.artdeell.mojo/files",
                System.getProperty("user.dir"),
            };
            for (String dir : dirs) {
                if (dir == null) continue;
                try {
                    File d = new File(dir);
                    File f = new File(d, name);
                    if (!f.exists() || f.length() != data.length) {
                        d.mkdirs();
                        File tmp = new File(d, name + ".tmp");
                        try (FileOutputStream fos = new FileOutputStream(tmp)) { fos.write(data); }
                        if (!tmp.renameTo(f)) throw new IOException("rename failed: " + f);
                    }
                    f.setExecutable(true, false);
                    System.load(f.getAbsolutePath());
                    loaded = true;
                    removeStale(d, name);
                    break;
                } catch (Throwable t) { lastErr = t; }
            }
        }
        if (!loaded && lastErr != null) loadError = lastErr.toString();
    }

    private static String hash(byte[] data) {
        try {
            byte[] h = MessageDigest.getInstance("SHA-1").digest(data);
            StringBuilder sb = new StringBuilder();
            for (int i = 0; i < 6; i++) sb.append(String.format("%02x", h[i]));
            return sb.toString();
        } catch (Throwable t) {
            return Integer.toHexString(data.length);
        }
    }

    /** Best-effort removal of libraries extracted by older versions of the shim. */
    private static void removeStale(File dir, String keep) {
        try {
            File[] files = dir.listFiles();
            if (files == null) return;
            for (File x : files) {
                String n = x.getName();
                if (n.startsWith("libaudioshim") && !n.equals(keep)) x.delete();
            }
        } catch (Throwable ignored) {}
    }

    public static boolean isAvailable() { return loaded; }
    public static String getLoadError() { return loadError; }

    /** Returns a stream handle (>= 0) or a negative AAudio error code. */
    public static native int open(int sampleRate, int framesPerBuffer);
    public static native int start(int handle);
    public static native int stop(int handle);
    public static native int close(int handle);
    public static native int read(int handle, byte[] buf, int offset, int length);
}
