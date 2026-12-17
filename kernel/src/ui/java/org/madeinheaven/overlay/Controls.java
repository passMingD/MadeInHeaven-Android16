package org.madeinheaven.overlay;

import android.content.Context;
import android.graphics.Color;
import android.graphics.Canvas;
import android.graphics.Paint;
import android.graphics.PixelFormat;
import android.graphics.Point;
import android.graphics.RectF;
import android.hardware.display.DisplayManager;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.os.VibratorManager;
import android.util.Log;
import android.view.Display;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.WindowManager;
import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.math.BigDecimal;
import java.math.RoundingMode;
import java.util.ArrayList;
import java.util.Map;

public final class Controls {
    private static final String TAG = "MadeInHeavenUI";
    private static final String TITLE = "MadeInHeaven controls";
    private static final String[] RATES = {
        "0.01", "0.05", "0.1", "0.2", "0.3", "0.5", "0.6", "0.8", "0.9", "1",
        "1.1", "1.2", "1.5", "1.7", "2", "2.5", "3", "3.5", "4", "5", "6", "7",
        "8", "10", "12", "14", "16", "18", "20"
    };
    private static Controls instance;
    private static Handler handler;
    private static HandlerThread thread;
    private static native long physicalNanos();
    private static native int registerThread();
    private static native int command(String text);
    private static native String status();
    private static native void report(int state, int layer, String text);

    private Context context;
    private WindowManager windows;
    private WindowManager.LayoutParams params;
    private OverlayView root;
    private Vibrator haptics;
    private HandlerThread hapticThread;
    private Handler hapticHandler;
    private Object service, lock, display, token, surface, parent;
    private boolean hiddenFromCapture = false;
    private int layer = Integer.MAX_VALUE - 1;
    private volatile boolean stopped;
    private boolean expanded = true, dragging, sliding, calendarEnabled;
    private int pointer = -1, startX, startY;
    private int target;
    private float downX, downY;
    private long downTime;
    private BigDecimal rate = BigDecimal.ONE;
    private long nextState, nextLayer;
    private volatile int hapticGeneration;
    private final Object hapticLock = new Object();
    private static final int NONE = 0, SLIDER = 1, CALENDAR = 2, DATE_RESET = 3,
        RESET = 4, MINIMIZE = 5, UNLOAD = 6, DECREASE = 7, CENTER = 8, INCREASE = 9,
        CAPTURE = 10;
    private static final String CAPTURE_LABEL = "\u9690\u85cf\u5728\u622a\u5c4f\u5f55\u5c4f\u4e2d";
    private static final int PANEL_WIDTH = 184, PANEL_HEIGHT = 164,
        COMPACT_WIDTH = 144, COMPACT_HEIGHT = 40;
    private static final float PADDING = 12, LABEL_SIZE = 14, RATE_SIZE = 15,
        ICON_SIZE = 18, SLIDER_START = 14, SLIDER_END = 118, SLIDER_Y = 20;
    private static final RectF SLIDER_BOUNDS = new RectF(8, 4, 126, 36),
        CALENDAR_BOUNDS = new RectF(8, 38, PANEL_WIDTH-8, 70),
        DATE_BOUNDS = new RectF(8, 70, PANEL_WIDTH-8, 102),
        CAPTURE_BOUNDS = new RectF(8, 102, PANEL_WIDTH-8, 134),
        RESET_BOUNDS = new RectF(8, 134, 64, PANEL_HEIGHT),
        MINIMIZE_BOUNDS = new RectF(64, 134, 120, PANEL_HEIGHT),
        UNLOAD_BOUNDS = new RectF(120, 134, PANEL_WIDTH-8, PANEL_HEIGHT),
        DECREASE_BOUNDS = new RectF(0, 0, 40, COMPACT_HEIGHT),
        CENTER_BOUNDS = new RectF(40, 0, COMPACT_WIDTH-40, COMPACT_HEIGHT),
        INCREASE_BOUNDS = new RectF(COMPACT_WIDTH-40, 0, COMPACT_WIDTH, COMPACT_HEIGHT);
    private final ArrayList<Object[]> watermarkMoves = new ArrayList<>();

    private static Field field(Class<?> type, String name) throws Exception {
        for (Class<?> c = type; c != null; c = c.getSuperclass()) {
            try { Field f = c.getDeclaredField(name); f.setAccessible(true); return f; }
            catch (NoSuchFieldException ignored) { }
        }
        throw new NoSuchFieldException(type.getName() + "." + name);
    }
    private static Object get(Object object, String name) throws Exception {
        return field(object.getClass(), name).get(object);
    }
    private static Method method(Class<?> type, String name, int count) throws Exception {
        for (Class<?> c = type; c != null; c = c.getSuperclass()) {
            for (Method m : c.getDeclaredMethods()) {
                if (m.getName().equals(name) && m.getParameterTypes().length == count) {
                    m.setAccessible(true); return m;
                }
            }
        }
        throw new NoSuchMethodException(type.getName() + "." + name);
    }
    private static Object invoke(Object object, String name, Object... args) throws Exception {
        return method(object.getClass(), name, args.length).invoke(object, args);
    }
    private static Object staticInvoke(String name, String action, Object... args) throws Exception {
        return method(Class.forName(name), action, args.length).invoke(null, args);
    }
    private int dp(float n) { return Math.round(n * context.getResources().getDisplayMetrics().density); }

    public static synchronized void start() {
        if (instance != null || handler != null) return;
        thread = new HandlerThread("MadeInHeavenUI");
        thread.start();
        handler = new Handler(thread.getLooper());
        handler.postAtFrontOfQueue(() -> {
            Controls controls = new Controls();
            instance = controls;
            try {
                int result = registerThread();
                if (result != 0) throw new IllegalStateException("physical thread: " + result);
                controls.install();
            } catch (Throwable error) { controls.fail(error); }
        });
    }
    public static synchronized void stop() {
        if (handler == null) return;
        handler.postAtFrontOfQueue(() -> {
            if (instance != null) instance.remove();
            instance = null;
            HandlerThread old = thread;
            handler = null; thread = null;
            if (old != null) old.quitSafely();
        });
    }

    private void install() throws Exception {
        Object activity = staticInvoke("android.app.ActivityThread", "currentActivityThread");
        try { context = (Context)invoke(activity, "getSystemUiContext"); }
        catch (ReflectiveOperationException error) { context = (Context)invoke(activity, "getSystemContext"); }
        windows = (WindowManager)context.getSystemService(Context.WINDOW_SERVICE);
        service = staticInvoke("android.os.ServiceManager", "getService", "window");
        lock = get(service, "mGlobalLock");
        synchronized (lock) {
            display = invoke(service, "getDefaultDisplayContentLocked");
            parent = invoke(display, "getOverlayLayer");
        }
        createWindow();
        root.addOnAttachStateChangeListener(new View.OnAttachStateChangeListener() {
            public void onViewDetachedFromWindow(View view) { }
            public void onViewAttachedToWindow(View view) {
                view.removeOnAttachStateChangeListener(this);
                handler.post(() -> {
                    if (stopped) return;
                    try { attached(); } catch (Throwable error) { fail(error); }
                });
            }
        });
        windows.addView(root, params);
    }

    private void createWindow() throws Exception {
        root = new OverlayView(context);
        prepareHaptics();
        params = new WindowManager.LayoutParams(dp(PANEL_WIDTH), dp(PANEL_HEIGHT), 2010,
            WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE | WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN,
            PixelFormat.TRANSLUCENT);
        params.setTitle(TITLE);
        params.gravity = Gravity.TOP | Gravity.LEFT;
        params.x = dp(20); params.y = dp(160);
        params.packageName = "android";
        if (Build.VERSION.SDK_INT >= 28) params.layoutInDisplayCutoutMode = 1;
        try { invoke(params, "setFitInsetsTypes", 0); } catch (ReflectiveOperationException ignored) { }
        Field privateFlags = field(params.getClass(), "privateFlags");
        int flags = privateFlags.getInt(params);
        try { flags |= field(params.getClass(), "PRIVATE_FLAG_TRUSTED_OVERLAY").getInt(null); }
        catch (ReflectiveOperationException ignored) { }
        try { flags |= field(params.getClass(), "SYSTEM_FLAG_SHOW_FOR_ALL_USERS").getInt(null); }
        catch (ReflectiveOperationException ignored) { }
        privateFlags.setInt(params, flags);
    }

    private void attached() throws Exception {
        synchronized (lock) {
            Object viewRoot = invoke(root, "getViewRootImpl");
            if (viewRoot == null) throw new IllegalStateException("view root unavailable after attach");
            Object client = get(viewRoot, "mWindow");
            IBinder binder = (IBinder)invoke(client, "asBinder");
            Map<?, ?> map = (Map<?, ?>)get(service, "mWindowMap");
            Object window = map.get(binder);
            if (window == null) throw new IllegalStateException("window token not found");
            token = get(window, "mToken");
            surface = invoke(token, "getSurfaceControl");
            elevate();
        }
        root.addOnLayoutChangeListener((v,l,t,r,b,ol,ot,or,ob) -> clamp());
        DisplayManager displays = (DisplayManager)context.getSystemService(Context.DISPLAY_SERVICE);
        displays.registerDisplayListener(listener, handler);
        poll();
        report(1, layer, "touchable display overlay; watermark reserved above");
    }

    private final class OverlayView extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint.FontMetrics metrics = new Paint.FontMetrics();
        private final RectF box = new RectF();
        OverlayView(Context c) { super(c); setLayerType(View.LAYER_TYPE_SOFTWARE, null); }
        private void text(Canvas c, String s, float x, float centerY, float size,
                int color, Paint.Align align) {
            paint.setStyle(Paint.Style.FILL); paint.setColor(color); paint.setTextSize(size);
            paint.setTextAlign(align); paint.getFontMetrics(metrics);
            c.drawText(s, x, centerY-(metrics.ascent+metrics.descent)/2, paint);
        }
        private void icon(Canvas c, int name, RectF bounds) {
            LucideIcons.draw(c, paint, name, bounds.centerX(), bounds.centerY(), ICON_SIZE);
        }
        private void toggleRow(Canvas c, String label, RectF bounds, boolean enabled) {
            text(c, label, PADDING, bounds.centerY(), LABEL_SIZE, Color.WHITE, Paint.Align.LEFT);
            text(c, enabled ? "\u5f00\u542f" : "\u5173\u95ed", PANEL_WIDTH-PADDING,
                bounds.centerY(), LABEL_SIZE, enabled ? 0xFF63DB7F : 0xFFFF6464, Paint.Align.RIGHT);
        }
        @Override protected void onDraw(Canvas c) {
            float scale = context.getResources().getDisplayMetrics().density;
            c.save(); c.scale(scale, scale);
            float w = getWidth() / scale, h = getHeight() / scale;
            paint.setStyle(Paint.Style.FILL); paint.setColor(0xC4000000);
            box.set(0, 0, w, h); c.drawRoundRect(box, 8, 8, paint);
            if (!expanded) {
                icon(c, LucideIcons.MINUS, DECREASE_BOUNDS);
                icon(c, LucideIcons.PLUS, INCREASE_BOUNDS);
                text(c, rate.toPlainString()+"\u00D7", CENTER_BOUNDS.centerX(),
                    CENTER_BOUNDS.centerY(), RATE_SIZE, Color.WHITE, Paint.Align.CENTER);
            } else {
                paint.setColor(0xFF686868); paint.setStrokeWidth(2);
                paint.setStrokeCap(Paint.Cap.ROUND);
                c.drawLine(SLIDER_START, SLIDER_Y, SLIDER_END, SLIDER_Y, paint);
                float thumb = SLIDER_START+(SLIDER_END-SLIDER_START)
                    * selectedRate()/(RATES.length-1f);
                paint.setColor(Color.WHITE);
                c.drawLine(SLIDER_START, SLIDER_Y, thumb, SLIDER_Y, paint);
                paint.setStyle(Paint.Style.FILL); c.drawCircle(thumb, SLIDER_Y, 4.5f, paint);
                text(c, rate.toPlainString()+"\u00D7", PANEL_WIDTH-PADDING, SLIDER_Y,
                    RATE_SIZE, Color.WHITE, Paint.Align.RIGHT);
                toggleRow(c, "\u4f2a\u88c5\u65f6\u95f4", CALENDAR_BOUNDS, calendarEnabled);
                text(c, "\u8fd8\u539f\u65f6\u95f4", PADDING, DATE_BOUNDS.centerY(),
                    LABEL_SIZE, Color.WHITE, Paint.Align.LEFT);
                LucideIcons.draw(c, paint, LucideIcons.CHEVRON_RIGHT,
                    PANEL_WIDTH-PADDING-ICON_SIZE/2, DATE_BOUNDS.centerY(), ICON_SIZE);
                toggleRow(c, CAPTURE_LABEL, CAPTURE_BOUNDS, hiddenFromCapture);
                icon(c, LucideIcons.REFRESH_CW, RESET_BOUNDS);
                icon(c, LucideIcons.MINIMIZE_2, MINIMIZE_BOUNDS);
                icon(c, LucideIcons.POWER, UNLOAD_BOUNDS);
            }
            c.restore();
        }
        @Override public boolean onTouchEvent(MotionEvent event) { return touch(event); }
        @Override public boolean performClick() { super.performClick(); return true; }
    }
    private int hit(float px, float py) {
        float density = context.getResources().getDisplayMetrics().density;
        float x = px/density, y = py/density;
        if (!expanded) {
            if (DECREASE_BOUNDS.contains(x, y)) return DECREASE;
            if (INCREASE_BOUNDS.contains(x, y)) return INCREASE;
            return CENTER_BOUNDS.contains(x, y) ? CENTER : NONE;
        }
        if (SLIDER_BOUNDS.contains(x, y)) return SLIDER;
        if (CALENDAR_BOUNDS.contains(x, y)) return CALENDAR;
        if (DATE_BOUNDS.contains(x, y)) return DATE_RESET;
        if (CAPTURE_BOUNDS.contains(x, y)) return CAPTURE;
        if (RESET_BOUNDS.contains(x, y)) return RESET;
        if (MINIMIZE_BOUNDS.contains(x, y)) return MINIMIZE;
        if (UNLOAD_BOUNDS.contains(x, y)) return UNLOAD;
        return NONE;
    }
    private int selectedRate() {
        int best = 0;
        BigDecimal distance = new BigDecimal(RATES[0]).subtract(rate).abs();
        for (int i=1; i<RATES.length; i++) {
            BigDecimal next = new BigDecimal(RATES[i]).subtract(rate).abs();
            if (next.compareTo(distance)<0) { best=i; distance=next; }
        }
        return best;
    }
    private void slide(float x) {
        float density = context.getResources().getDisplayMetrics().density;
        int i = Math.max(0, Math.min(RATES.length-1,
            Math.round((x/density-SLIDER_START)/(SLIDER_END-SLIDER_START)*(RATES.length-1))));
        setRate(new BigDecimal(RATES[i]));
    }
    private void setRate(BigDecimal value) {
        if (value.compareTo(rate)==0) return;
        int scale = Math.max(0, value.scale());
        if (apply("rate " + value.movePointRight(scale).toPlainString() + " "
                + BigDecimal.TEN.pow(scale).toPlainString())) {
            readState(); vibrate();
        }
    }
    private void step(int direction) {
        int selected = direction > 0 ? RATES.length - 1 : 0;
        if (direction > 0) {
            for (int i = 0; i < RATES.length; i++) {
                if (new BigDecimal(RATES[i]).compareTo(rate) > 0) { selected = i; break; }
            }
        } else {
            for (int i = RATES.length - 1; i >= 0; i--) {
                if (new BigDecimal(RATES[i]).compareTo(rate) < 0) { selected = i; break; }
            }
        }
        setRate(new BigDecimal(RATES[selected]));
    }
    private void updateDrag(MotionEvent event, int index) {
        float dx = event.getRawX() - downX;
        float dy = event.getRawY() - downY;
        if (index != 0) {
            dx += event.getX(index) - event.getX(0);
            dy += event.getY(index) - event.getY(0);
        }
        if (!dragging) {
            int slop = ViewConfiguration.get(context).getScaledTouchSlop();
            if (dx * dx + dy * dy <= slop * slop) return;
            dragging = true;
        }
        moveTo(startX + Math.round(dx), startY + Math.round(dy));
    }
    private boolean touch(MotionEvent event) {
        int action = event.getActionMasked();
        if (action == MotionEvent.ACTION_DOWN) {
            root.requestUnbufferedDispatch(event);
            pointer = event.getPointerId(0);
            downX = event.getRawX(); downY = event.getRawY();
            startX = params.x; startY = params.y;
            downTime = physicalNanos();
            dragging = false; target = hit(event.getX(), event.getY());
            sliding = target == SLIDER;
            if (sliding) slide(event.getX());
            return true;
        }
        if (pointer == -1 || action == MotionEvent.ACTION_POINTER_DOWN) return true;
        int index = event.findPointerIndex(pointer);
        if (action == MotionEvent.ACTION_CANCEL || index < 0) {
            pointer = -1; sliding = dragging = false; target = NONE;
            return true;
        }
        if (action == MotionEvent.ACTION_POINTER_UP && event.getActionIndex() != index) return true;
        // The release can be the first sample beyond the drag threshold.
        if (action == MotionEvent.ACTION_MOVE || action == MotionEvent.ACTION_UP
                || action == MotionEvent.ACTION_POINTER_UP) {
            if (sliding) slide(event.getX(index));
            else updateDrag(event, index);
            if (action == MotionEvent.ACTION_MOVE) return true;
            boolean clicked = action == MotionEvent.ACTION_UP && !dragging && !sliding
                && hit(event.getX(index), event.getY(index)) == target;
            pointer = -1;
            if (clicked) {
                root.performClick();
                switch (target) {
                    case DECREASE: step(-1); break;
                    case INCREASE: step(1); break;
                    case CENTER:
                        if (physicalNanos()-downTime >= 1000000000L) change("restore");
                        else resize(true);
                        break;
                    case MINIMIZE: resize(false); break;
                    case CALENDAR: change("wallclock " + (calendarEnabled ? "on" : "off")); break;
                    case DATE_RESET: change("wallclock reset"); break;
                    case CAPTURE: toggleCapture(); break;
                    case RESET:
                        boolean restored = apply("restore");
                        boolean dateReset = apply("wallclock reset");
                        readState(); if (restored || dateReset) vibrate(); break;
                    case UNLOAD: vibrate(); apply("unload"); break;
                    default: break;
                }
            }
            sliding = false; target = NONE;
            return true;
        }
        return true;
    }
    private void resize(boolean value) {
        expanded = value;
        params.width = dp(value ? PANEL_WIDTH : COMPACT_WIDTH);
        params.height = dp(value ? PANEL_HEIGHT : COMPACT_HEIGHT);
        windows.updateViewLayout(root, params); root.post(this::clamp); root.invalidate();
    }
    private void change(String command) { if (apply(command)) { readState(); vibrate(); } }
    private void prepareHaptics() {
        try {
            // A separate manager owns the cancellation token for this overlay only.
            if (Build.VERSION.SDK_INT >= 31) {
                java.lang.reflect.Constructor<?> ctor = Class.forName("android.os.SystemVibratorManager")
                    .getDeclaredConstructor(Context.class);
                ctor.setAccessible(true);
                VibratorManager manager = (VibratorManager)ctor.newInstance(context);
                int[] ids = manager.getVibratorIds();
                if (ids.length > 0) haptics = manager.getVibrator(ids[0]);
            } else {
                java.lang.reflect.Constructor<?> ctor = Class.forName("android.os.SystemVibrator")
                    .getDeclaredConstructor(Context.class);
                ctor.setAccessible(true); haptics = (Vibrator)ctor.newInstance(context);
            }
            hapticThread = new HandlerThread("MadeInHeavenHaptic"); hapticThread.start();
            hapticHandler = new Handler(hapticThread.getLooper());
        } catch (Throwable error) { Log.w(TAG, "private haptic service", error); }
    }
    private void vibrate() {
        if (haptics == null || hapticHandler == null) return;
        final long duration = rate.abs().multiply(BigDecimal.valueOf(12))
            .setScale(0, RoundingMode.CEILING).max(BigDecimal.ONE)
            .min(BigDecimal.valueOf(Long.MAX_VALUE)).longValue();
        final int generation = ++hapticGeneration;
        // This worker deliberately stays on mapped time, like VibrationThread.
        hapticHandler.postAtFrontOfQueue(() -> {
            try {
                synchronized (hapticLock) {
                    if (stopped || generation != hapticGeneration) return;
                    // Keep the actuator on even when the scaled period rounds to 1ms.
                    // Only our physical deadline ends this private-token waveform.
                    haptics.vibrate(VibrationEffect.createWaveform(new long[] { duration },
                        new int[] { VibrationEffect.DEFAULT_AMPLITUDE }, 0));
                    final long deadline = physicalNanos() + 12000000L;
                    Handler current = handler;
                    if (current != null) current.postAtFrontOfQueue(() -> finishHaptic(generation, deadline));
                }
            } catch (Throwable error) { Log.w(TAG, "haptic", error); }
        });
    }
    private void finishHaptic(int generation, long deadline) {
        synchronized (hapticLock) {
            if (generation != hapticGeneration) return;
            long remaining = deadline-physicalNanos();
            if (!stopped && remaining>0) {
                handler.postDelayed(() -> finishHaptic(generation, deadline), Math.max(1,(remaining+999999)/1000000));
                return;
            }
            try { haptics.cancel(); } catch (Throwable error) { Log.w(TAG, "haptic stop", error); }
        }
    }
    private boolean apply(String text) {
        int result = command(text);
        Log.i(TAG, "command=" + text + " result=" + result);
        if (result != 0) report(-2, layer, text + ": " + result);
        return result == 0;
    }
    private String value(String text, String key) {
        String prefix = key + "=";
        for (String line : text.split("\n")) if (line.startsWith(prefix)) return line.substring(prefix.length());
        return "";
    }
    private void readState() {
        String text = status();
        if (text == null) { remove(); return; }
        try {
            String[] fraction = value(text, "rate").split("/");
            rate = new BigDecimal(fraction[0]).divide(new BigDecimal(fraction[1]), 8, RoundingMode.HALF_UP).stripTrailingZeros();
            calendarEnabled = value(text, "wallclock_real").equals("0");
            root.setContentDescription(rate.toPlainString()+"\u500d\uff0c\u4f2a\u88c5\u65f6\u95f4"
                +(calendarEnabled ? "\u5f00\u542f" : "\u5173\u95ed") + "\uff0c" + CAPTURE_LABEL
                +(hiddenFromCapture ? "\u5f00\u542f" : "\u5173\u95ed"));
            root.invalidate();
        } catch (Throwable error) { Log.w(TAG, "state", error); }
    }
    private void poll() {
        if (stopped) return;
        long now = physicalNanos();
        if (now >= nextState) { nextState = now+50000000L; readState(); }
        if (stopped) return;
        if (now >= nextLayer) {
            nextLayer = now+100000000L;
            try { synchronized (lock) { elevate(); } } catch (Throwable error) { fail(error); return; }
        }
        root.invalidate();
        handler.postDelayed(this::poll, 16);
    }
    private final DisplayManager.DisplayListener listener = new DisplayManager.DisplayListener() {
        public void onDisplayAdded(int id) { }
        public void onDisplayRemoved(int id) { }
        public void onDisplayChanged(int id) { if (id == Display.DEFAULT_DISPLAY) clamp(); }
    };
    private void clamp() {
        if (stopped || root == null || params == null) return;
        moveTo(params.x, params.y);
    }
    private void moveTo(int requestedX, int requestedY) {
        Point size = new Point();
        windows.getDefaultDisplay().getRealSize(size);
        int width = params.width;
        int height = params.height;
        int x = Math.max(0, Math.min(requestedX, Math.max(0, size.x - width)));
        int y = Math.max(0, Math.min(requestedY, Math.max(0, size.y - height)));
        if (x != params.x || y != params.y) {
            params.x = x; params.y = y; windows.updateViewLayout(root, params);
        }
    }

    private void toggleCapture() {
        if (surface == null) return;
        boolean hide = !hiddenFromCapture;
        try (AutoCloseable transaction = (AutoCloseable)Class.forName(
                "android.view.SurfaceControl$Transaction").getConstructor().newInstance()) {
            invoke(transaction, "setSkipScreenshot", surface, hide);
            // Refresh the mirror's visible region in the same transaction. The panel
            // already has transparent 8dp corners, so this 1px clip changes no pixels.
            invoke(transaction, "setCornerRadius", surface, hide ? 1f : 0f);
            invoke(transaction, "apply");
            hiddenFromCapture = hide;
            Log.i(TAG, "hiddenFromCapture=" + hide);
            root.invalidate();
            vibrate();
        } catch (Exception error) {
            Log.w(TAG, "capture visibility change failed", error);
        }
    }

    private void elevate() throws Exception {
        Object transaction = Class.forName("android.view.SurfaceControl$Transaction").getConstructor().newInstance();
        try {
            invoke(transaction, "reparent", surface, parent);
            invoke(transaction, "setLayer", surface, layer);
            invoke(transaction, "show", surface);
            reserveWatermark(transaction);
            invoke(transaction, "apply");
        } finally { try { invoke(transaction, "close"); } catch (ReflectiveOperationException ignored) { } }
    }
    private void reserveWatermark(Object transaction) throws Exception {
        /* Preserve the native watermark as the sole reserved higher layer. */
        try {
            Object watermark = get(service, "mWatermark");
            if (watermark != null) {
                Object control = get(watermark, "mSurfaceControl");
                if (!alreadyReserved(control)) {
                    int original = field(Class.forName("android.view.WindowManagerPolicyConstants"), "WATERMARK_LAYER").getInt(null);
                    watermarkMoves.add(new Object[] {control, null, original});
                }
                invoke(transaction, "setLayer", control, Integer.MAX_VALUE);
            }
        } catch (NoSuchFieldException ignored) { }
        Map<?, ?> map = (Map<?, ?>)get(service, "mWindowMap");
        for (Object window : map.values()) {
            WindowManager.LayoutParams attrs = (WindowManager.LayoutParams)get(window, "mAttrs");
            String title = String.valueOf(attrs.getTitle()).toLowerCase(java.util.Locale.ROOT);
            if (!title.contains("safemode") && !title.contains("safe mode") && !title.contains("\u5b89\u5168\u6a21\u5f0f")) continue;
            Object otherToken = get(window, "mToken");
            Object control = invoke(otherToken, "getSurfaceControl");
            if (!alreadyReserved(control)) {
                Object oldParent = invoke(invoke(otherToken, "getParent"), "getSurfaceControl");
                int oldLayer = field(otherToken.getClass(), "mLastLayer").getInt(otherToken);
                watermarkMoves.add(new Object[] {control, oldParent, oldLayer});
            }
            invoke(transaction, "reparent", control, parent);
            invoke(transaction, "setLayer", control, Integer.MAX_VALUE);
        }
    }
    private boolean alreadyReserved(Object control) {
        for (Object[] entry : watermarkMoves) if (entry[0] == control) return true;
        return false;
    }
    private void fail(Throwable error) {
        Log.e(TAG, "overlay failed", error);
        report(-1, layer, error.toString());
        remove();
    }
    private void remove() {
        if (stopped) return;
        synchronized (hapticLock) {
            stopped = true; hapticGeneration++;
            try { if (haptics != null) haptics.cancel(); } catch (Throwable ignored) { }
        }
        if (hapticThread != null) hapticThread.quitSafely();
        try { ((DisplayManager)context.getSystemService(Context.DISPLAY_SERVICE)).unregisterDisplayListener(listener); }
        catch (Throwable ignored) { }
        try {
            if (lock != null) synchronized (lock) {
                Object t = Class.forName("android.view.SurfaceControl$Transaction").getConstructor().newInstance();
                for (Object[] entry : watermarkMoves) {
                    if (entry[1] != null) invoke(t, "reparent", entry[0], entry[1]);
                    invoke(t, "setLayer", entry[0], entry[2]);
                }
                invoke(t, "apply"); invoke(t, "close");
            }
        } catch (Throwable error) { Log.w(TAG, "watermark restore", error); }
        try { if (windows != null && root != null) windows.removeViewImmediate(root); }
        catch (Throwable error) { Log.w(TAG, "remove", error); }
        report(0, layer, "removed");
    }
}
