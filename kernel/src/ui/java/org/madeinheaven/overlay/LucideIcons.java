package org.madeinheaven.overlay;

import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;

/** Lucide v0.468.0; ISC. The complete notice is embedded as lucide-LICENSE. */
final class LucideIcons {
    static final int REFRESH_CW = 0, MINIMIZE_2 = 1, POWER = 2,
        MINUS = 3, PLUS = 4, CHEVRON_RIGHT = 5;
    private static final Path[] PATHS = paths();

    private static Path[] paths() {
        // Original Lucide 24-unit SVG paths, with elliptical arcs converted to cubics.
        Path[] paths = new Path[6];
        Path p = new Path();
        p.moveTo(3f, 12f);
        p.cubicTo(3f, 7.02944f, 7.02944f, 3f, 12f, 3f);
        p.cubicTo(14.51605f, 3.00947f, 16.93103f, 3.99122f, 18.74f, 5.74f);
        p.lineTo(21f, 8f);
        p.moveTo(21f, 3f); p.lineTo(21f, 8f); p.lineTo(16f, 8f);
        p.moveTo(21f, 12f);
        p.cubicTo(21f, 16.97056f, 16.97056f, 21f, 12f, 21f);
        p.cubicTo(9.48395f, 20.99053f, 7.06897f, 20.00878f, 5.26f, 18.26f);
        p.lineTo(3f, 16f);
        p.moveTo(8f, 16f); p.lineTo(3f, 16f); p.lineTo(3f, 21f);
        paths[REFRESH_CW] = p;

        p = new Path();
        p.moveTo(4f, 14f); p.lineTo(10f, 14f); p.lineTo(10f, 20f);
        p.moveTo(20f, 10f); p.lineTo(14f, 10f); p.lineTo(14f, 4f);
        p.moveTo(14f, 10f); p.lineTo(21f, 3f);
        p.moveTo(3f, 21f); p.lineTo(10f, 14f);
        paths[MINIMIZE_2] = p;

        p = new Path();
        p.moveTo(12f, 2f); p.lineTo(12f, 12f);
        p.moveTo(18.4f, 6.6f);
        p.cubicTo(21.90858f, 10.10987f, 21.91382f, 15.79751f, 18.41171f, 19.31384f);
        p.cubicTo(14.90961f, 22.83017f, 9.222f, 22.84798f, 5.69793f, 19.35366f);
        p.cubicTo(2.17387f, 15.85934f, 2.14348f, 10.17178f, 5.63f, 6.64f);
        paths[POWER] = p;

        p = new Path();
        p.moveTo(5f, 12f); p.lineTo(19f, 12f);
        paths[MINUS] = p;

        p = new Path();
        p.moveTo(5f, 12f); p.lineTo(19f, 12f);
        p.moveTo(12f, 5f); p.lineTo(12f, 19f);
        paths[PLUS] = p;

        p = new Path();
        p.moveTo(9f, 18f); p.lineTo(15f, 12f); p.lineTo(9f, 6f);
        paths[CHEVRON_RIGHT] = p;
        return paths;
    }

    static void draw(Canvas canvas, Paint paint, int name, float centerX,
            float centerY, float size) {
        canvas.save();
        canvas.translate(centerX-size/2, centerY-size/2);
        canvas.scale(size/24, size/24);
        paint.setStyle(Paint.Style.STROKE); paint.setColor(Color.WHITE);
        paint.setStrokeWidth(2); paint.setStrokeCap(Paint.Cap.ROUND);
        paint.setStrokeJoin(Paint.Join.ROUND);
        canvas.drawPath(PATHS[name], paint);
        canvas.restore();
    }

    private LucideIcons() { }
}
