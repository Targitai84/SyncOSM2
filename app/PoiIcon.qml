import QtQuick 2.6

// POI category icon: white ring, coloured disc, white pictogram. The same
// shapes as the map icons (render.c, k_poi_icons), in px of a 28 px icon.
//   cls: poi_fuel, poi_charging, poi_parking, poi_hospital, poi_pharmacy,
//        poi_police, poi_hotel, poi_shop, poi_food, poi_car_repair, poi_car_wash, recent
Canvas {
    id: pi
    property string cls: "poi_fuel"
    width: 28
    height: 28
    readonly property var shapes: ({"poi_fuel":{"color":"#ef6c00","p":[["r",-5,-6,1,7],["r",1,-4,4,-2.5],["r",2.5,-4,4,4],["r",1,3,4,4.5]]},"poi_charging":{"color":"#2e7d32","p":[["t",1.5,-7,-5,1,0.5,1],["t",-0.5,-1,5,-1,-1.5,7]]},"poi_parking":{"color":"#1565c0","p":[["r",-4,-6,-1.6,7],["r",-4,-6,3,-3.8],["r",2.2,-5,4.6,0],["r",-4,-0.8,3,1.4],["r",2.2,-5.2,3.6,-3.8],["r",2.2,-0.8,3.6,0.6]]},"poi_hospital":{"color":"#d32f2f","p":[["r",-1.8,-6,1.8,6],["r",-6,-1.8,6,1.8]]},"poi_pharmacy":{"color":"#00897b","p":[["r",-1.8,-6,1.8,6],["r",-6,-1.8,6,1.8]]},"poi_police":{"color":"#283593","p":[["r",-5,-6,5,1],["t",-5,1,5,1,0,7]]},"poi_hotel":{"color":"#6a1b9a","p":[["r",-6,-4,-4,6],["r",-4,1,6,3.5],["r",-3.5,-2,-0.5,0.5],["r",4.5,3.5,6,6]]},"poi_shop":{"color":"#c2185b","p":[["r",-5,-2,5,6],["r",-3,-6,-1.5,-2],["r",1.5,-6,3,-2],["r",-3,-6,3,-4.5]]},"poi_food":{"color":"#f9a825","p":[["r",-4.5,-1,-3,6],["r",-6,-6,-5,-1],["r",-4.25,-6,-3.25,-1],["r",-2.5,-6,-1.5,-1],["r",-6,-2,-1.5,-0.5],["r",2,-6,3.5,6],["r",2,-6,5,0]]},"poi_car_repair":{"color":"#546e7a","p":[["t",-3.8686291501015235,6.1313708498984765,-6.1313708498984765,3.8686291501015235,3.1313708498984765,-0.8686291501015238],["t",-6.1313708498984765,3.8686291501015235,0.8686291501015238,-3.1313708498984765,3.1313708498984765,-0.8686291501015238],["c",3,-3,3.4]]},"poi_car_wash":{"color":"#0288d1","p":[["t",0,-7,-4.5,0.5,4.5,0.5],["c",0,1.5,4.6]]},"recent":{"color":"#2563eb","p":[["r",-1.2,-6.5,1.2,1.2],["r",-1.2,-1.2,5.5,1.2]]}})

    onClsChanged: requestPaint()
    onWidthChanged: requestPaint()
    onHeightChanged: requestPaint()

    onPaint: {
        var ctx = getContext("2d");
        var s = Math.min(width, height) / 28, cx = width / 2, cy = height / 2;
        var d = shapes[cls];
        ctx.reset();
        if (!d) return;
        ctx.fillStyle = "white";
        ctx.beginPath(); ctx.arc(cx, cy, 13 * s, 0, 2 * Math.PI, false); ctx.fill();
        ctx.fillStyle = d.color;
        ctx.beginPath(); ctx.arc(cx, cy, 11 * s, 0, 2 * Math.PI, false); ctx.fill();
        ctx.fillStyle = "white";
        for (var i = 0; i < d.p.length; i++) {
            var p = d.p[i];
            ctx.beginPath();
            if (p[0] === "r") ctx.rect(cx + p[1] * s, cy + p[2] * s, (p[3] - p[1]) * s, (p[4] - p[2]) * s);
            else if (p[0] === "c") ctx.arc(cx + p[1] * s, cy + p[2] * s, p[3] * s, 0, 2 * Math.PI, false);
            else { ctx.moveTo(cx + p[1] * s, cy + p[2] * s); ctx.lineTo(cx + p[3] * s, cy + p[4] * s); ctx.lineTo(cx + p[5] * s, cy + p[6] * s); ctx.closePath(); }
            ctx.fill();
        }
    }
}
