package org.madeinheaven.control;

import android.app.Activity;
import android.graphics.Color;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.InputType;
import android.view.Gravity;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

import java.math.BigDecimal;
import java.math.RoundingMode;
import java.util.Map;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class MainActivity extends Activity {
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final Handler ui = new Handler(Looper.getMainLooper());
    private TextView statusView;
    private TextView messageView;
    private EditText rateInput;
    private Button loadButton;
    private Button overlayButton;
    private Module module;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        module = new Module(this);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(dp(16), dp(16), dp(16), dp(16));

        TextView title = new TextView(this);
        title.setText("MadeInHeaven 天堂制造 — 安卓16 / 6.12.81");
        title.setTextSize(18);
        title.setTextColor(Color.BLACK);
        root.addView(title);

        messageView = new TextView(this);
        messageView.setTextSize(13);
        messageView.setTextColor(Color.DKGRAY);
        messageView.setText("就绪");
        root.addView(messageView);

        LinearLayout row1 = new LinearLayout(this);
        row1.setOrientation(LinearLayout.HORIZONTAL);
        loadButton = new Button(this);
        loadButton.setText("加载模块");
        loadButton.setOnClickListener(v -> runAsync(() -> {
            String out = module.isLoaded() ? module.unload() : module.load();
            show(out);
            refreshStatus();
        }));
        row1.addView(loadButton, lp(0, 1));
        Button refresh = new Button(this);
        refresh.setText("刷新状态");
        refresh.setOnClickListener(v -> runAsync(this::refreshStatus));
        row1.addView(refresh, lp(0, 1));
        overlayButton = new Button(this);
        overlayButton.setText("悬浮窗");
        overlayButton.setOnClickListener(v -> toggleOverlay());
        row1.addView(overlayButton, lp(0, 1));
        root.addView(row1);

        LinearLayout row2 = new LinearLayout(this);
        row2.setOrientation(LinearLayout.HORIZONTAL);
        rateInput = new EditText(this);
        rateInput.setInputType(InputType.TYPE_CLASS_NUMBER | InputType.TYPE_NUMBER_FLAG_DECIMAL);
        rateInput.setHint("倍速 如 2 / 0.5 / 20");
        rateInput.setText("2");
        row2.addView(rateInput, lp(0, 1));
        Button apply = new Button(this);
        apply.setText("应用");
        apply.setOnClickListener(v -> applyRate());
        row2.addView(apply, lp(0, 1));
        root.addView(row2);

        LinearLayout presets = new LinearLayout(this);
        presets.setOrientation(LinearLayout.HORIZONTAL);
        presets.setWeightSum(6f);
        for (String r : new String[]{"0.25", "0.5", "1", "2", "4", "10"}) {
            Button b = new Button(this);
            b.setText(r + "x");
            b.setPadding(0, 0, 0, 0);
            b.setOnClickListener(v -> runAsync(() -> show(module.setRate(num(r), den(r)))));
            presets.addView(b, lp(1, 1));
        }
        root.addView(presets);

        Button restore = new Button(this);
        restore.setText("恢复 1x（清除倍速）");
        restore.setOnClickListener(v -> runAsync(() -> show(module.restore())));
        root.addView(restore);

        TextView hint = new TextView(this);
        hint.setTextSize(12);
        hint.setTextColor(Color.DKGRAY);
        hint.setText("说明：模块为内存加载，重启后自动消失。\n"
                + "速率格式：rate <分子> <分母>；例如 2 倍 = 2/1，0.5 倍 = 1/2。\n"
                + "首次调速会自动做 timerfd 自检。");
        root.addView(hint);

        statusView = new TextView(this);
        statusView.setTextSize(12);
        statusView.setTextColor(Color.BLACK);
        statusView.setTypeface(android.graphics.Typeface.MONOSPACE);
        statusView.setText("读取状态...");
        ScrollView scroll = new ScrollView(this);
        scroll.addView(statusView);
        LinearLayout.LayoutParams slp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f);
        root.addView(scroll, slp);

        setContentView(root);
        runAsync(this::refreshStatus);
    }

    private static LinearLayout.LayoutParams lp(int width, float weight) {
        return new LinearLayout.LayoutParams(width == 0
                ? LinearLayout.LayoutParams.MATCH_PARENT : width, LinearLayout.LayoutParams.WRAP_CONTENT, weight);
    }

    private int dp(int v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }

    private static String num(String rate) {
        BigDecimal bd = new BigDecimal(rate).setScale(6, RoundingMode.HALF_UP).stripTrailingZeros();
        if (bd.scale() <= 0) return bd.toBigInteger().toString();
        BigDecimal hundred = bd.multiply(BigDecimal.valueOf(1_000_000)).stripTrailingZeros();
        return hundred.toBigInteger().toString();
    }

    private static String den(String rate) {
        BigDecimal bd = new BigDecimal(rate).setScale(6, RoundingMode.HALF_UP).stripTrailingZeros();
        if (bd.scale() <= 0) return "1";
        return BigDecimal.valueOf(1_000_000).toBigInteger().toString();
    }

    private void applyRate() {
        String text = rateInput.getText().toString().trim();
        if (text.isEmpty()) return;
        runAsync(() -> show(module.setRate(num(text), den(text)) + "\n已请求速率 " + text + "x"));
    }

    private void toggleOverlay() {
        if (!android.provider.Settings.canDrawOverlays(this)) {
            startActivity(new android.content.Intent(
                    android.provider.Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                    android.net.Uri.parse("package:" + getPackageName())));
            show("请授予「显示在其他应用上层」权限后再点悬浮窗");
            return;
        }
        OverlayService.toggle(this);
    }

    private void refreshStatus() {
        String text = module.statusText();
        Map<String, String> m = Module.parse(text);
        String rate = m.getOrDefault("rate", "?");
        String active = m.getOrDefault("active", "?");
        String offset = m.getOrDefault("offset_ns", "?");
        String gate = m.getOrDefault("vdso_gate_active", "?");
        String missed = m.getOrDefault("compat_missed", "?");
        String summary = (module.isLoaded() ? "模块已加载" : "模块未加载")
                + "   rate=" + rate + "  active=" + active
                + "  vdso_gate=" + gate + "  missed=" + missed + "\n";
        show(summary);
        ui.post(() -> {
            statusView.setText(text);
            loadButton.setText(module.isLoaded() ? "卸载模块" : "加载模块");
        });
    }

    private void runAsync(Runnable task) {
        worker.execute(() -> {
            try {
                task.run();
            } catch (Exception e) {
                show("出错: " + e);
            }
        });
    }

    private void show(String text) {
        ui.post(() -> messageView.setText(text == null || text.isEmpty() ? "完成" : text.trim()));
    }
}
