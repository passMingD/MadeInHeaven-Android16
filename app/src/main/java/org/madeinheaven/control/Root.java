package org.madeinheaven.control;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.nio.charset.StandardCharsets;

/** Tiny helper that runs commands as root via KernelSU's su. */
final class Root {
    private static String suPath;

    private Root() {}

    private static String[] candidates() {
        return new String[]{"su", "/data/adb/ksu/bin/su", "/data/adb/ksud", "/system/bin/su"};
    }

    private static String pickSu() {
        if (suPath != null) return suPath;
        for (String c : candidates()) {
            String out = exec(c, new String[]{"-c", "id -u"}, 4000);
            if (out != null && out.trim().startsWith("0")) {
                suPath = c;
                return suPath;
            }
        }
        suPath = "su";
        return suPath;
    }

    private static String exec(String binary, String[] args, int timeoutMs) {
        try {
            String[] cmd = new String[args.length + 1];
            cmd[0] = binary;
            System.arraycopy(args, 0, cmd, 1, args.length);
            Process p = new ProcessBuilder(cmd).redirectErrorStream(true).start();
            StringBuilder sb = new StringBuilder();
            Thread reader = new Thread(() -> {
                try (BufferedReader r = new BufferedReader(
                        new InputStreamReader(p.getInputStream(), StandardCharsets.UTF_8))) {
                    String line;
                    while ((line = r.readLine()) != null) sb.append(line).append('\n');
                } catch (Exception ignored) {}
            });
            reader.start();
            boolean done = p.waitFor(timeoutMs > 0 ? timeoutMs : 15000, java.util.concurrent.TimeUnit.MILLISECONDS);
            if (!done) {
                p.destroy();
                reader.join(500);
            } else {
                reader.join(1500);
            }
            return sb.toString();
        } catch (Exception e) {
            return null;
        }
    }

    static String run(String command) {
        String su = pickSu();
        String out = exec(su, new String[]{"-c", command}, 20000);
        return out == null ? "" : out;
    }

    static boolean isRootAvailable() {
        String su = pickSu();
        String out = exec(su, new String[]{"-c", "id -u"}, 4000);
        return out != null && out.trim().startsWith("0");
    }
}
