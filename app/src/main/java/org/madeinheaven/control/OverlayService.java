package org.madeinheaven.control;

import android.app.Service;
import android.content.Context;
import android.content.Intent;
import android.graphics.PixelFormat;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

import java.math.BigDecimal;
import java.util.Locale;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicBoolean;

/** Small always-on-top control panel: rate +/- slider and shortcuts. */
public final class OverlayService extends Service {
    private static final String ACTION_TOGGLE = "org.madeinheaven.control.TOGGLE";
    private static final String ACTION_STOP = "org.madeinheaven.control.STOP";
    private static final AtomicBoolean running = new AtomicBoolean(false);

    private WindowManager wm;
    private View panel;
    private TextView rateLabel;
    private TextView statusLabel;
    private final ExecutorService worker = Executors.newSingleThreadExecutor();
    private final Handler ui = new Handler(Looper.getMainLooper());
    private Module module;
    private double rate = 1.0;

    static void toggle(Context ctx) {
        Intent i = new Intent(ctx, OverlayService.class).setAction(ACTION_TOGGLE);
        ctx.startService(i);
    }

    @Override
    public void onCreate() {
        super.onCreate();
        module = new Module(this);
        wm = (WindowManager) getSystemService(WINDOW_SERVICE);
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        String action = intent == null ? ACTION_TOGGLE : intent.getAction();
        if (ACTION_STOP.equals(action)) {
            stopSelf();
            return START_NOT_STICKY;
        }
        if (panel == null) showPanel();
        return START_STICKY;
    }

    private int dp(int v) { return Math.round(v * getResources().getDisplayMetrics().density); }

    private void showPanel() {
        if (panel != null) return;
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(10), dp(8), dp(10), dp(8));
        box.setBackgroundColor(0xE6202020);

        LinearLayout titleRow = new LinearLayout(this);
        titleRow.setOrientation(LinearLayout.HORIZONTAL);
        TextView title = new TextView(this);
        title.setText("天堂制造");
        title.setTextColor(0xFFFFFFFF);
        title.setTextSize(13);
        titleRow.addView(title, new LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f));
        Button close = new Button(this);
        close.setText("×");
        close.setOnClickListener(v -> stopSelf());
        titleRow.addView(close);
        box.addView(titleRow);

        rateLabel = new TextView(this);
        rateLabel.setTextColor(0xFFFFFFFF);
        rateLabel.setTextSize(20);
        rateLabel.setText(String.format(Locale.US, "%.2fx", rate));
        box.addView(rateLabel);

        LinearLayout btns = new LinearLayout(this);
        btns.setOrientation(LinearLayout.HORIZONTAL);
        Button dec = new Button(this);
        dec.setText("−");
        dec.setOnClickListener(v -> { rate = adjust(rate, -1); applyOverlayRate(); });
        btns.addView(dec);
        Button reset = new Button(this);
        reset.setText("1x");
        reset.setOnClickListener(v -> { rate = 1.0; applyOverlayRate(); });
        btns.addView(reset);
        Button inc = new Button(this);
        inc.setText("+");
        inc.setOnClickListener(v -> { rate = adjust(rate, 1); applyOverlayRate(); });
        btns.addView(inc);
        box.addView(btns);

        statusLabel = new TextView(this);
        statusLabel.setTextColor(0xFFAAAAAA);
        statusLabel.setTextSize(11);
        statusLabel.setText("读取中...");
        box.addView(statusLabel);

        WindowManager.LayoutParams params = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS,
                PixelFormat.TRANSLUCENT);
        params.gravity = Gravity.TOP | Gravity.START;
        params.x = dp(24);
        params.y = dp(180);

        final float[] down = new float[2];
        box.setOnTouchListener(new View.OnTouchListener() {
            @Override
            public boolean onTouch(View v, MotionEvent e) {
                if (e.getAction() == MotionEvent.ACTION_DOWN) {
                    down[0] = e.getRawX() - params.x;
                    down[1] = e.getRawY() - params.y;
                } else if (e.getAction() == MotionEvent.ACTION_MOVE) {
                    params.x = Math.round(e.getRawX() - down[0]);
                    params.y = Math.round(e.getRawY() - down[1]);
                    wm.updateViewLayout(box, params);
                }
                return true;
            }
        });

        wm.addView(box, params);
        panel = box;
        running.set(true);
        worker.execute(this::refresh);
    }

    private static double adjust(double r, int dir) {
        double[] steps = {0.01, 0.05, 0.1, 0.2, 0.3, 0.5, 0.8, 1, 1.2, 1.5, 2, 2.5, 3, 4, 5, 6, 8, 10, 12, 14, 16, 18, 20};
        int idx = 0;
        double best = Double.MAX_VALUE;
        for (int i = 0; i < steps.length; i++) {
            double d = Math.abs(steps[i] - r);
            if (d < best) { best = d; idx = i; }
        }
        idx = Math.max(0, Math.min(steps.length - 1, idx + dir));
        return steps[idx];
    }

    private static String num(double r) {
        BigDecimal bd = BigDecimal.valueOf(r).setScale(4, java.math.RoundingMode.HALF_UP).stripTrailingZeros();
        return bd.multiply(BigDecimal.valueOf(10000)).stripTrailingZeros().toBigInteger().toString();
    }

    private static String den(double r) {
        BigDecimal bd = BigDecimal.valueOf(r).setScale(4, java.math.RoundingMode.HALF_UP).stripTrailingZeros();
        if (bd.scale() <= 0) return "1";
        return BigDecimal.valueOf(10000).toBigInteger().toString();
    }

    private void applyOverlayRate() {
        final double r = rate;
        ui.post(() -> rateLabel.setText(String.format(Locale.US, "%.2fx", r)));
        worker.execute(() -> {
            String out = module.setRate(num(r), den(r));
            refresh();
            if (out != null && !out.isEmpty()) {
                ui.post(() -> statusLabel.setText(out.length() > 60 ? out.substring(0, 60) : out));
            }
        });
    }

    private void refresh() {
        String text = module.statusText();
        String rateStr = "未加载";
        for (String line : text.split("\n")) {
            if (line.startsWith("rate=")) rateStr = line.substring(5);
        }
        final String r = rateStr;
        final boolean loaded = module.isLoaded();
        ui.post(() -> {
            statusLabel.setText("模块: " + r + (loaded ? " ✓" : " 未加载"));
        });
    }

    @Override
    public void onDestroy() {
        running.set(false);
        if (panel != null) {
            try { wm.removeView(panel); } catch (Exception ignored) {}
            panel = null;
        }
        worker.shutdownNow();
        super.onDestroy();
    }

    @Override
    public IBinder onBind(Intent intent) { return null; }
}
