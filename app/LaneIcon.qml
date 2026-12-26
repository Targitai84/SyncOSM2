import QtQuick 2.6

// One lane of a turn-lanes row: the arrows of its directions (OSM turn:lanes
// tokens "left;through", "slight_right", ...). Lanes that fit the next
// maneuver are white, the others dim.
Canvas {
    id: li
    property string dirs: "through"      // ';' separated OSM tokens
    property bool active: false
    width: 40
    height: 48

    onDirsChanged: requestPaint()
    onActiveChanged: requestPaint()

    // degrees from straight up, + to the right
    function angleOf(t) {
        switch (t) {
        case "left": return -90;
        case "slight_left": return -45;
        case "sharp_left": return -135;
        case "right": return 90;
        case "slight_right": return 45;
        case "sharp_right": return 135;
        case "reverse": return -180;
        case "merge_to_left": return -30;
        case "merge_to_right": return 30;
        default: return 0;            // through, none, ""
        }
    }

    onPaint: {
        var ctx = getContext("2d");
        var w = width, h = height, cx = w / 2, base = h - 4, mid = h * 0.52;
        var col = active ? "#ffffff" : "#5c6f86";
        var toks = dirs.split(";");
        ctx.reset();
        ctx.strokeStyle = col;
        ctx.fillStyle = col;
        ctx.lineWidth = 4;
        ctx.lineCap = "round";
        ctx.lineJoin = "round";
        for (var i = 0; i < toks.length; i++) {
            var a = angleOf(toks[i]) * Math.PI / 180;
            var len = h * 0.36, ex, ey, hx, hy, ha;
            ctx.beginPath();
            ctx.moveTo(cx, base);
            if (toks[i] === "reverse") {             // U-turn: up, over to the left, down
                ctx.lineTo(cx, mid - 6);
                ctx.arc(cx - 8, mid - 6, 8, 0, Math.PI, true);
                ctx.lineTo(cx - 16, mid + 6);
                ex = cx - 16; ey = mid + 8; ha = Math.PI;
            } else {
                ctx.lineTo(cx, mid);
                ex = cx + Math.sin(a) * len;
                ey = mid - Math.cos(a) * len;
                if (ey < 6) ey = 6;
                ctx.lineTo(ex, ey);
                ha = a;
            }
            ctx.stroke();
            // arrow head pointing along ha
            hx = Math.sin(ha); hy = -Math.cos(ha);
            ctx.beginPath();
            ctx.moveTo(ex + hx * 7, ey + hy * 7);
            ctx.lineTo(ex - hy * 7 - hx * 3, ey + hx * 7 - hy * 3);
            ctx.lineTo(ex + hy * 7 - hx * 3, ey - hx * 7 - hy * 3);
            ctx.closePath();
            ctx.fill();
        }
    }
}
