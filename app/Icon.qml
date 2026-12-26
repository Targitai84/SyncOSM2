import QtQuick 2.6

// Small line icons drawn with Canvas, so the page needs no symbol glyphs
// from the head unit fonts (several are missing there) and no image files.
//   name: search, center, north, course, tilt, back, close, backspace,
//         plus, minus, town, street, house, camera, star, star_full, speaker, speaker_off, settings
Canvas {
    id: ic
    property string name: "search"
    property color color: "white"
    property color accent: "#ff5252"      // north needle
    width: 32
    height: 32

    onNameChanged: requestPaint()
    onColorChanged: requestPaint()
    onAccentChanged: requestPaint()
    onWidthChanged: requestPaint()
    onHeightChanged: requestPaint()

    onPaint: {
        var ctx = getContext("2d");
        var s = Math.min(width, height), ox = (width - s) / 2, oy = (height - s) / 2;
        function X(v) { return ox + v * s; }
        function Y(v) { return oy + v * s; }
        function line(x0, y0, x1, y1) { ctx.beginPath(); ctx.moveTo(X(x0), Y(y0)); ctx.lineTo(X(x1), Y(y1)); ctx.stroke(); }
        function circle(cx, cy, r, fill) {
            ctx.beginPath();
            ctx.arc(X(cx), Y(cy), r * s, 0, 2 * Math.PI, false);
            if (fill) ctx.fill(); else ctx.stroke();
        }
        function poly(pts, fill) {
            ctx.beginPath();
            ctx.moveTo(X(pts[0]), Y(pts[1]));
            for (var i = 2; i < pts.length; i += 2) ctx.lineTo(X(pts[i]), Y(pts[i + 1]));
            ctx.closePath();
            if (fill) ctx.fill(); else ctx.stroke();
        }

        ctx.reset();
        ctx.lineCap = "round";
        ctx.lineJoin = "round";
        ctx.strokeStyle = color;
        ctx.fillStyle = color;
        ctx.lineWidth = Math.max(2, s * 0.09);

        switch (name) {
        case "search":                      // magnifier
            circle(0.42, 0.42, 0.25, false);
            ctx.lineWidth = Math.max(3, s * 0.12);
            line(0.61, 0.61, 0.85, 0.85);
            break;
        case "center":                      // target: back to the car
            circle(0.5, 0.5, 0.27, false);
            circle(0.5, 0.5, 0.08, true);
            line(0.5, 0.06, 0.5, 0.2);
            line(0.5, 0.8, 0.5, 0.94);
            line(0.06, 0.5, 0.2, 0.5);
            line(0.8, 0.5, 0.94, 0.5);
            break;
        case "north":                       // compass needle, north half red
            ctx.fillStyle = accent;
            poly([0.5, 0.06, 0.66, 0.5, 0.34, 0.5], true);
            ctx.fillStyle = color;
            poly([0.5, 0.94, 0.66, 0.5, 0.34, 0.5], true);
            break;
        case "course":                      // navigation arrow: the map turns with the car
            poly([0.5, 0.08, 0.82, 0.88, 0.5, 0.68, 0.18, 0.88], true);
            break;
        case "tilt":                        // a ground plane seen at an angle
            ctx.lineWidth = Math.max(2, s * 0.07);
            poly([0.3, 0.25, 0.7, 0.25, 0.94, 0.8, 0.06, 0.8], false);
            line(0.5, 0.25, 0.5, 0.8);
            line(0.18, 0.52, 0.82, 0.52);
            break;
        case "back":                        // arrow to the left
            line(0.85, 0.5, 0.18, 0.5);
            line(0.18, 0.5, 0.42, 0.26);
            line(0.18, 0.5, 0.42, 0.74);
            break;
        case "close":
            line(0.25, 0.25, 0.75, 0.75);
            line(0.75, 0.25, 0.25, 0.75);
            break;
        case "backspace":                   // key shape with a cross
            ctx.lineWidth = Math.max(2, s * 0.07);
            poly([0.32, 0.22, 0.92, 0.22, 0.92, 0.78, 0.32, 0.78, 0.06, 0.5], false);
            line(0.48, 0.37, 0.74, 0.63);
            line(0.74, 0.37, 0.48, 0.63);
            break;
        case "plus":
            ctx.lineWidth = Math.max(3, s * 0.1);
            line(0.5, 0.2, 0.5, 0.8);
            line(0.2, 0.5, 0.8, 0.5);
            break;
        case "minus":
            ctx.lineWidth = Math.max(3, s * 0.1);
            line(0.2, 0.5, 0.8, 0.5);
            break;
        case "town":                        // search result: settlement
            circle(0.5, 0.5, 0.32, false);
            circle(0.5, 0.5, 0.14, true);
            break;
        case "street":                      // search result: street
            ctx.lineWidth = Math.max(2, s * 0.08);
            line(0.15, 0.3, 0.85, 0.3);
            line(0.15, 0.5, 0.85, 0.5);
            line(0.15, 0.7, 0.85, 0.7);
            break;
        case "house":                       // search result: house number
            ctx.lineWidth = Math.max(2, s * 0.08);
            poly([0.5, 0.12, 0.88, 0.46, 0.78, 0.46, 0.78, 0.86, 0.22, 0.86, 0.22, 0.46, 0.12, 0.46], false);
            break;
        case "camera":                      // speed camera: camcorder
            poly([0.08, 0.32, 0.62, 0.32, 0.62, 0.72, 0.08, 0.72], true);
            poly([0.62, 0.52, 0.92, 0.3, 0.92, 0.74], true);
            poly([0.16, 0.18, 0.4, 0.18, 0.4, 0.32, 0.16, 0.32], true);
            break;
        case "speaker":                     // voice prompts on / off (crossed out)
        case "speaker_off":
            poly([0.14, 0.38, 0.3, 0.38, 0.52, 0.18, 0.52, 0.82, 0.3, 0.62, 0.14, 0.62], true);
            ctx.lineWidth = Math.max(2, s * 0.07);
            if (name === "speaker") {
                ctx.beginPath(); ctx.arc(X(0.52), Y(0.5), 0.16 * s, -0.9, 0.9, false); ctx.stroke();
                ctx.beginPath(); ctx.arc(X(0.52), Y(0.5), 0.3 * s, -0.9, 0.9, false); ctx.stroke();
            } else {
                line(0.64, 0.36, 0.9, 0.64);
                line(0.9, 0.36, 0.64, 0.64);
            }
            break;
        case "settings":                    // eight-tooth settings gear
            var gp = [];
            for (var gi = 0; gi < 32; gi++) {
                var gr = [0.32, 0.32, 0.44, 0.44][gi % 4];
                var ga = -Math.PI / 2 + gi * Math.PI / 16;
                gp.push(0.5 + gr * Math.cos(ga), 0.5 + gr * Math.sin(ga));
            }
            poly(gp, false);
            circle(0.5, 0.5, 0.13, false);
            break;
        case "star":                        // favourite: outline (not saved) / filled (saved)
        case "star_full":
            var sp = [];
            for (var i = 0; i < 10; i++) {
                var r = (i % 2) ? 0.19 : 0.44, a = -Math.PI / 2 + i * Math.PI / 5;
                sp.push(0.5 + r * Math.cos(a), 0.54 + r * Math.sin(a));
            }
            poly(sp, name === "star_full");
            break;
        }
    }
}
