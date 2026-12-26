import QtQuick 2.6

// Turn arrow for a syncosm maneuver ("left", "slight_right", "roundabout", ...)
// drawn with Canvas, so no image files and any size.
Canvas {
    id: c
    property string kind: "straight"
    property real angle: 0          // turn angle from syncosm, degrees, + = right
    property int exitNo: 0          // roundabout exit
    property color color: "#3b9dff"
    property color dim: "#80ffffff"
    width: 64
    height: 64

    onKindChanged: requestPaint()
    onAngleChanged: requestPaint()
    onExitNoChanged: requestPaint()
    onColorChanged: requestPaint()

    function dirAngle() {
        switch (kind) {
        case "left": return -90;
        case "right": return 90;
        case "slight_left": return -45;
        case "slight_right": return 45;
        case "sharp_left": return -135;
        case "sharp_right": return 135;
        case "keep_left": return -28;
        case "keep_right": return 28;
        default: return 0;
        }
    }

    function head(ctx, x, y, a, s) {
        // arrow head at (x, y) pointing along a (radians, 0 = up)
        ctx.beginPath();
        ctx.moveTo(x + Math.sin(a) * s, y - Math.cos(a) * s);
        ctx.lineTo(x + Math.sin(a + 2.3) * s * 0.9, y - Math.cos(a + 2.3) * s * 0.9);
        ctx.lineTo(x + Math.sin(a - 2.3) * s * 0.9, y - Math.cos(a - 2.3) * s * 0.9);
        ctx.closePath();
        ctx.fill();
    }

    onPaint: {
        var ctx = getContext("2d");
        var w = width, h = height, lw = Math.max(3, w * 0.12);
        ctx.reset();
        ctx.lineCap = "round";
        ctx.lineJoin = "round";
        ctx.strokeStyle = color;
        ctx.fillStyle = color;
        ctx.lineWidth = lw;

        if (kind === "via") {
            // waypoint: a flag in a ring (the route goes on)
            ctx.lineWidth = Math.max(2, w * 0.07);
            ctx.beginPath();
            ctx.arc(w * 0.5, h * 0.5, w * 0.44, 0, 2 * Math.PI);
            ctx.stroke();
            ctx.lineWidth = lw * 0.8;
            ctx.beginPath();
            ctx.moveTo(w * 0.38, h * 0.76);
            ctx.lineTo(w * 0.38, h * 0.24);
            ctx.stroke();
            ctx.beginPath();
            ctx.moveTo(w * 0.38, h * 0.24);
            ctx.lineTo(w * 0.72, h * 0.34);
            ctx.lineTo(w * 0.38, h * 0.46);
            ctx.closePath();
            ctx.fill();
            return;
        }
        if (kind === "arrive") {
            // flag
            ctx.beginPath();
            ctx.moveTo(w * 0.3, h * 0.9);
            ctx.lineTo(w * 0.3, h * 0.12);
            ctx.stroke();
            ctx.beginPath();
            ctx.moveTo(w * 0.3, h * 0.12);
            ctx.lineTo(w * 0.82, h * 0.27);
            ctx.lineTo(w * 0.3, h * 0.45);
            ctx.closePath();
            ctx.fill();
            return;
        }
        if (kind === "uturn") {
            ctx.beginPath();
            ctx.moveTo(w * 0.65, h * 0.92);
            ctx.lineTo(w * 0.65, h * 0.4);
            ctx.arc(w * 0.45, h * 0.4, w * 0.2, 0, Math.PI, true);
            ctx.lineTo(w * 0.25, h * 0.62);
            ctx.stroke();
            head(ctx, w * 0.25, h * 0.75, Math.PI, w * 0.17);
            return;
        }
        if (kind === "roundabout") {
            var cx = w * 0.5, cy = h * 0.48, r = w * 0.2;
            var a = (angle || 0) * Math.PI / 180;
            ctx.save();
            ctx.strokeStyle = dim;
            ctx.beginPath();
            ctx.arc(cx, cy, r, 0, 2 * Math.PI, false);
            ctx.stroke();
            ctx.restore();
            ctx.beginPath();
            ctx.moveTo(cx, h * 0.95);
            ctx.lineTo(cx, cy + r);
            ctx.stroke();
            // exit: from the circle in the direction of the turn
            var ex = cx + Math.sin(a) * r, ey = cy - Math.cos(a) * r;
            var tx = cx + Math.sin(a) * (r + w * 0.22), ty = cy - Math.cos(a) * (r + w * 0.22);
            ctx.beginPath();
            ctx.moveTo(ex, ey);
            ctx.lineTo(tx, ty);
            ctx.stroke();
            head(ctx, tx, ty, a, w * 0.15);
            if (exitNo > 0) {
                ctx.fillStyle = "white";
                ctx.font = "bold " + Math.round(h * 0.26) + "px sans-serif";
                ctx.textAlign = "center";
                ctx.textBaseline = "middle";
                ctx.fillText("" + exitNo, cx, cy + 1);
            }
            return;
        }
        // straight / turns / keep: stem up to the middle, then the new direction
        var d = dirAngle() * Math.PI / 180;
        var mx = w * 0.5, my = h * 0.55, len = w * 0.32;
        if (kind === "keep_left" || kind === "keep_right") {
            // the road we do not take, faint
            ctx.save();
            ctx.strokeStyle = dim;
            ctx.beginPath();
            ctx.moveTo(mx, my);
            ctx.lineTo(mx - Math.sin(d) * len, my - Math.cos(d) * len);
            ctx.stroke();
            ctx.restore();
        }
        var ex2 = mx + Math.sin(d) * len, ey2 = my - Math.cos(d) * len;
        ctx.beginPath();
        ctx.moveTo(mx, h * 0.95);
        ctx.lineTo(mx, my);
        ctx.lineTo(ex2, ey2);
        ctx.stroke();
        head(ctx, ex2 + Math.sin(d) * w * 0.04, ey2 - Math.cos(d) * w * 0.04, d, w * 0.16);
    }
}
