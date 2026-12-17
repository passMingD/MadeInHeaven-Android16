package org.madeinheaven.control;

import android.content.Context;

import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.LinkedHashMap;
import java.util.Map;

/** Wraps the kernel module: asset extraction, load/unload, rate commands, status. */
final class Module {
    static final String KO_NAME = "madeinheaven.ko";
    static final String MHCTL_NAME = "mihctl";
    static final String DEVICE = "/dev/madeinheaven";
    private static final String TMP = "/data/local/tmp";

    private final Context ctx;

    Module(Context context) {
        this.ctx = context.getApplicationContext();
    }

    /** Copy assets to app-private storage, then to /data/local/tmp (executable). */
    private void ensureAssets() {
        File dir = new File(ctx.getFilesDir(), "mih");
        if (!dir.exists()) dir.mkdirs();
        File ko = new File(dir, KO_NAME);
        File mihctl = new File(dir, MHCTL_NAME);
        copyAsset(KO_NAME, ko);
        copyAsset(MHCTL_NAME, mihctl);
        // App data dirs are noexec on Android 10+; stage in /data/local/tmp.
        Root.run("cp " + sh(ko.getAbsolutePath()) + " " + TMP + "/" + KO_NAME
                + " && cp " + sh(mihctl.getAbsolutePath()) + " " + TMP + "/" + MHCTL_NAME
                + " && chmod 644 " + TMP + "/" + KO_NAME
                + " && chmod 755 " + TMP + "/" + MHCTL_NAME);
    }

    private void copyAsset(String name, File dst) {
        try {
            if (dst.exists() && dst.length() > 0) return;
            try (InputStream in = ctx.getAssets().open(name);
                 OutputStream out = new FileOutputStream(dst)) {
                byte[] buf = new byte[32768];
                int n;
                while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            }
        } catch (Exception ignored) {}
    }

    static String sh(String value) {
        return "'" + value.replace("'", "'\\''") + "'";
    }

    boolean isLoaded() {
        return Root.run("test -e " + DEVICE + " && echo yes || echo no").trim().equals("yes");
    }

    String load() {
        ensureAssets();
        String ko = TMP + "/" + KO_NAME;
        String ksud = "/data/adb/ksud";
        String out = Root.run("(test -x " + ksud + " && " + ksud + " insmod " + ko
                + " ui_helper=) || insmod " + ko + " ui_helper= 2>&1").trim();
        if (isLoaded()) return "模块已加载\n" + out;
        return "加载失败:\n" + out;
    }

    String unload() {
        String out = Root.run("toybox rmmod madeinheaven 2>&1 || rmmod madeinheaven 2>&1").trim();
        if (!isLoaded()) return "已卸载\n" + out;
        return "卸载失败:\n" + out;
    }

    String setRate(String num, String den) {
        ensureAssets();
        return Root.run(TMP + "/" + MHCTL_NAME + " rate " + num + " " + den + " 2>&1").trim();
    }

    String restore() {
        ensureAssets();
        return Root.run(TMP + "/" + MHCTL_NAME + " restore 2>&1").trim();
    }

    String raw(String text) {
        ensureAssets();
        return Root.run(TMP + "/" + MHCTL_NAME + " raw " + sh(text) + " 2>&1").trim();
    }

    String statusText() {
        return Root.run("cat " + DEVICE + " 2>&1");
    }

    static Map<String, String> parse(String text) {
        Map<String, String> map = new LinkedHashMap<>();
        if (text == null) return map;
        for (String line : text.split("\n")) {
            int eq = line.indexOf('=');
            if (eq > 0) map.put(line.substring(0, eq), line.substring(eq + 1));
        }
        return map;
    }
}
