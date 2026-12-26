import QtQuick 2.6
import "FileIO.js" as IO
import AL2HMIBridge 1.0 as AL2HMIBridge

// SyncOSM - offline OpenStreetMap navigation for Ford Sync 3.
//
// The map itself is drawn by the native renderer `syncosm` (GLES2) in its own
// Screen window, which lies UNDER the HMI window - the same arrangement the
// stock navigation map and the rear camera use. This page therefore:
//   * starts syncosm (run.sh) and keeps telling it where the map area is
//     (/api/view every 500 ms; syncosm hides its window when that stops),
//   * stops syncosm when the page closes (/api/quit): syncosm then unsubscribes
//     from the NAV position stream. While the page exists but the map is
//     off (camera) it still sends /api/alive every 2 s; if syncosm hears
//     nothing for 20 s (QML died) it quits by itself.
//   * is transparent and temporarily hides the HMI wallpaper below itself,
//   * forwards drag / pinch / double tap to syncosm over HTTP,
//   * takes the map off the screen at once when the page is hidden, reverse
//     gear is engaged or a camera view is requested, because the syncosm
//     window is opaque and would cover the camera picture. HMI popups
//     (volume etc.) are drawn above the map and leave it on.
Rectangle {
    id: root
    objectName: "SyncOSM"
    anchors.fill: parent
    implicitWidth: 800
    implicitHeight: 480
    // The syncosm window lies below the HMI, so the page must let the map show
    // through. It stays transparent at all times (the HMI wallpaper is behind
    // it while the map is off), so that it can never cover a camera picture.
    color: "transparent"

    property string api: "http://127.0.0.1:8093"
    property string scriptPath: Qt.resolvedUrl("run.sh").toString().replace(/^file:\/\//, "")
    property string uiLog: "syncosm-ui.log"     // in <usb>/maps, only with log = 1
    // settings (syncosm.cfg) and the texts of the chosen language
    property string appDirUrl: Qt.resolvedUrl("syncosm.cfg").toString().replace(/syncosm\.cfg$/, "")
    property var cfg: ({})
    property var voiceCfg: ({})
    property bool logOn: false
    property string clock: Qt.formatTime(new Date(), "hh:mm")
    Timer { interval: 1000; running: true; repeat: true; onTriggered: root.clock = Qt.formatTime(new Date(), "hh:mm") }
    property var texts: ({})
    // text by key in the chosen language (English when missing); %1 -> a
    function t(k, a) {
        var s = root.texts[k];
        if (s === undefined) s = k;
        if (a !== undefined) s = s.replace("%1", a);
        return s;
    }
    function loadSettings() {
        try { cfg = IO.loadConfig(appDirUrl); } catch (e) { cfg = {}; }
        try { voiceCfg = IO.loadVoiceConfig(appDirUrl); } catch (e3) { voiceCfg = {}; }
        logOn = cfg.log === "1";
        try { texts = IO.loadLanguage(appDirUrl, cfg.language || "en"); } catch (e2) { texts = {}; }
    }
    property bool rendererUp: false
    property var st: ({})
    // voice prompts: syncosm decides and plays them itself (navigation channel); the page only switches them
    readonly property bool voiceAvail: st.voice !== undefined && st.voice.prompts > 0
    readonly property bool speedingAvail: st.voice !== undefined && st.voice.speeding === 1
    readonly property bool voiceOn: voiceAvail && st.voice !== undefined && st.voice.on === 1
    property int failCount: 0
    property string lastRect: ""

    // Where the syncosm window goes. The HMI window has z-order 100, so syncosm
    // is under it in both modes:
    //   under - ordinary window in the framebuffer, below the HMI
    //   pipe2 - hardware display layer 2, the one the stock map uses
    //           (do not use while the stock navigation map is on screen)
    // Pipelines 1 and 3 may belong to cameras; avoid selecting them on a vehicle.
    property var layerModes: ["under", "pipe2"]
    property string layerMode: "under"
    property int pipelineValue: -1
    property int zorderValue: 11
    property var pipelineValues: [-1, 0, 1, 2, 3, 4]
    property bool settingsOpen: false
    property string settingsTab: "settings"
    property var aboutMaps: []
    property string aboutWarnings: ""
    property string aboutCredit: ""
    property string settingsMessage: ""
    property var revealed: []
    property bool revealBusy: false
    property bool layerPending: true     // apply the layer once syncosm answers

    // ---- when the map must NOT be on screen -------------------------------
    // Root.qml of the HMI has "hasActivePopup"; it is found by walking up.
    property var hmiRoot: null
    property bool popupBaseline: false   // hasActivePopup when the page was created
    property bool popupActive: false
    property bool cameraActive: cameraState()
    // Popups (volume, notifications) are drawn by the HMI ABOVE the map
    // window, so the map stays; only the camera needs the map gone.
    property bool wantMap: visible && !cameraActive

    // Map theme follows the HMI day/night mode (as CanReader does).
    property bool hmiDay: dayModeState()
    property string wantTheme: hmiDay ? "day" : "night"
    function dayModeState() {
        try {
            var g = AL2HMIBridge.globalSource;
            if (g && g.dayMode !== undefined) return g.dayMode ? true : false;
        } catch (e) {}
        return true;
    }
    onWantThemeChanged: {
        log("HMI day mode = " + hmiDay + " -> theme " + wantTheme);
        if (rendererUp) request("/api/theme?name=" + wantTheme, function(d) { st = d; }, null);
    }

    // Called from a binding: every property read here re-evaluates it.
    function cameraState() {
        try {
            var g = AL2HMIBridge.globalSource;
            if (g) {
                if (g.transmissionStatus === 4) return true;     // TransmissionStatusReverse
                var p = g.reportedPlmState, q = g.requestedPlmState;
                // PLMStateRVC = 1, PLMStateHMIRVC = 2: a camera picture is (about to be) shown
                if (p === 1 || p === 2 || q === 1 || q === 2) return true;
            }
            var r = AL2HMIBridge.rvcSource;
            if (r && r.rearCameraOnDemandActive === true) return true;
        } catch (e) {}
        return false;
    }

    function findHmiRoot() {
        var found = null;
        try {
            var x = root.parent;
            while (x) {
                if (x.hasActivePopup !== undefined) found = x;
                x = x.parent;
            }
        } catch (e) {}
        return found;
    }

    Connections {
        target: root.hmiRoot
        ignoreUnknownSignals: true
        onHasActivePopupChanged: root.popupActive = !root.popupBaseline && root.hmiRoot && root.hmiRoot.hasActivePopup ? true : false
    }

    onCameraActiveChanged: log("camera/reverse active = " + cameraActive)
    onPopupActiveChanged: log("HMI popup active = " + popupActive)

    onWantMapChanged: {
        if (!wantMap) {
            // first take the opaque map window away, then give the HMI its
            // backgrounds back; syncosm also hides by itself 1.5 s after the
            // last heartbeat
            request("/api/hide", null, null);
            reveal(false);
            log("map off (visible " + visible + ", camera " + cameraActive + ", popup " + popupActive + ")");
        } else {
            layerPending = true;
            log("map on");
        }
    }

    function loadLayer() {
        try {
            var r = IO.readFirstMaps("syncosm_layer.txt");
            if (r) {
                var m = r.text.replace(/\s+/g, "");
                if (layerModes.indexOf(m) >= 0) layerMode = m;
            }
        } catch (e) {}
        pipelineValue = cfg.pipeline !== undefined ? parseInt(cfg.pipeline) : (layerMode === "pipe2" ? 2 : -1);
        if (pipelineValues.indexOf(pipelineValue) < 0) pipelineValue = -1;
        zorderValue = cfg.zorder !== undefined ? parseInt(cfg.zorder) : 11;
        if (isNaN(zorderValue)) zorderValue = 11;
    }

    function applyLayer() {
        try {
            request("/api/pipeline?p=" + pipelineValue, function(d) { st = d; }, null);
            request("/api/layer?z=" + zorderValue, function(d) { st = d; }, null);
            reveal(wantMap);
        } catch (e) {
            fail("applyLayer", e);
        }
    }

    function saveSetting(key, value) {
        var ok = false;
        try { ok = IO.setMapsConfigValue(key, value); } catch (e) {}
        settingsMessage = ok ? "" : t("settings_save_error");
        var copy = {};
        for (var k in cfg) copy[k] = cfg[k];
        copy[key] = "" + value;
        cfg = copy;
        return ok;
    }

    function setClusterMode(value) {
        if (saveSetting("cluster_mode", value))
            request("/api/cluster?mode=" + value, function(d) { st = d; }, null);
    }

    function chooseLanguage(code) {
        if (code === cfg.language) return;
        saveSetting("language", code);
        try { texts = IO.loadLanguage(appDirUrl, code); } catch (e) {}
        request("/api/language?code=" + code, function(d) { st = d; }, null);
        log("language -> " + code);
    }

    function setDebugLog(on) {
        logOn = on;
        saveSetting("log", on ? 1 : 0);
        request("/api/log?on=" + (on ? 1 : 0), function(d) { st = d; }, null);
        log("debug logging " + (on ? "on" : "off"));
    }

    function setSpeedingWarn(on) {
        if (!root.speedingAvail) return;
        var ok = false;
        try { ok = IO.setVoiceConfigValue("speeding_on", on ? 1 : 0, appDirUrl); } catch (e) {}
        settingsMessage = ok ? "" : t("settings_save_error");
        var copy = {};
        for (var k in voiceCfg) copy[k] = voiceCfg[k];
        copy.speeding_on = on ? "1" : "0";
        voiceCfg = copy;
        request("/api/speeding?on=" + (on ? 1 : 0), function(d) { st = d; }, null);
        log("speeding warning " + (on ? "on" : "off"));
    }

    function speedingTol() {
        var v = parseInt(root.voiceCfg.speeding_tolerance);
        if (isNaN(v)) v = 5;
        return Math.max(0, Math.min(50, v));
    }

    function setSpeedingTol(v) {
        if (!root.speedingAvail) return;
        v = Math.max(0, Math.min(50, v));
        var ok = false;
        try { ok = IO.setVoiceConfigValue("speeding_tolerance", v, appDirUrl); } catch (e) {}
        settingsMessage = ok ? "" : t("settings_save_error");
        var copy = {};
        for (var k in voiceCfg) copy[k] = voiceCfg[k];
        copy.speeding_tolerance = "" + v;
        voiceCfg = copy;
        request("/api/speeding?tol=" + v, function(d) { st = d; }, null);
        log("speeding tolerance " + v + " km/h");
    }

    /* Settings-only controls are disabled for now.
    function setPipeline(value) {
        pipelineValue = value;
        layerMode = value === 2 ? "pipe2" : "under";
        saveSetting("pipeline", value);
        request("/api/pipeline?p=" + value, function(d) { st = d; }, null);
        if (rendererUp) request("/api/layer?z=" + zorderValue, function(d) { st = d; }, null);
        try { IO.writeMaps("syncosm_layer.txt", (value === 2 ? "pipe2" : "under") + "\n"); } catch (e) {}
    }

    function setZorder(value) {
        zorderValue = Math.max(1, Math.min(99, value));
        saveSetting("zorder", zorderValue);
        request("/api/layer?z=" + zorderValue, function(d) { st = d; }, null);
    }
    */

    // ---- making the HMI transparent under the page (mode "under") --------
    // Only Rectangle colours and Image visibility are touched, only for items
    // that are painted below this page and cover most of the map area, and
    // everything is restored when the page hides or closes.

    function inOwnTree(it) {
        var x = it;
        while (x) { if (x === root) return true; x = x.parent; }
        return false;
    }

    function coversMap(it) {
        if (!it || !it.visible || it.width <= 0 || it.height <= 0) return false;
        try {
            var a = it.mapToItem(null, 0, 0);
            var m = mapArea.mapToItem(null, 0, 0);
            var x0 = Math.max(a.x, m.x), y0 = Math.max(a.y, m.y);
            var x1 = Math.min(a.x + it.width, m.x + mapArea.width), y1 = Math.min(a.y + it.height, m.y + mapArea.height);
            if (x1 <= x0 || y1 <= y0) return false;
            return (x1 - x0) * (y1 - y0) >= 0.5 * mapArea.width * mapArea.height;
        } catch (e) { return false; }
    }

    // Recognise items by their properties, not by class name: the HMI draws
    // its backgrounds with its own types (HmiImage, ...), whose names are
    // "HmiImage_QMLTYPE_.." and not "QQuickImage".
    function isImageLike(it) {
        return it.source !== undefined && it.status !== undefined &&
               (it.fillMode !== undefined || it.horizontalTileMode !== undefined);
    }
    function isRectangleLike(it) {
        return it.color !== undefined && it.radius !== undefined && it.border !== undefined;
    }

    // ancestor: our page is inside it, so it must never be hidden (that would
    // hide the page too); only a Rectangle background colour may be cleared
    function hideBackground(it, why, ancestor) {
        var name = String(it);
        if (!ancestor && isImageLike(it)) {
            revealed.push({ item: it, prop: "visible", val: it.visible });
            it.visible = false;
            log("under: hid image " + name + " " + Math.round(it.width) + "x" + Math.round(it.height) +
                " source " + it.source + " (" + why + ")");
        } else if (isRectangleLike(it) && it.color.a > 0) {
            revealed.push({ item: it, prop: "color", val: it.color });
            log("under: made transparent " + name + " colour " + it.color + " " +
                Math.round(it.width) + "x" + Math.round(it.height) + " (" + why + ")");
            it.color = "transparent";
        } else if (ancestor && isImageLike(it)) {
            log("under: WARNING ancestor " + name + " is an image (" + it.source + ") - cannot hide it without hiding the page");
        }
    }

    function visitBelow(it, depth, budget) {
        if (!it || budget.n <= 0 || depth > 8) return;
        budget.n--;
        if (inOwnTree(it)) return;
        if (coversMap(it)) hideBackground(it, "below", false);
        if (!it.visible) return;            /* hidden image: its children went with it */
        var kids = it.children;
        for (var k = 0; kids && k < kids.length; k++) visitBelow(kids[k], depth + 1, budget);
    }

    function reveal(on) {
        if (revealBusy) return;
        revealBusy = true;
        try {
            revealImpl(on);
        } catch (e) {
            fail("reveal(" + on + ")", e);
        }
        revealBusy = false;
    }

    function revealImpl(on) {
        if (!on) {
            for (var i = revealed.length - 1; i >= 0; i--) {
                var r = revealed[i];
                try { r.item[r.prop] = r.val; } catch (e) {}
            }
            if (revealed.length) log("under: restored " + revealed.length + " HMI item(s)");
            revealed = [];
            return;
        }
        if (revealed.length) return;
        var budget = { n: 600 };
        var child = root, anc = root.parent;
        while (anc) {
            // the ancestor paints below its children
            if (coversMap(anc)) hideBackground(anc, "ancestor", true);
            // siblings stacked below our branch
            var kids = anc.children, myIndex = -1;
            for (var k = 0; k < kids.length; k++) if (kids[k] === child) myIndex = k;
            for (k = 0; k < kids.length; k++) {
                var c = kids[k];
                if (c === child) continue;
                if (c.z < child.z || (c.z === child.z && k < myIndex)) visitBelow(c, 0, budget);
            }
            child = anc;
            anc = anc.parent;
        }
        log("under: " + revealed.length + " HMI item(s) changed");
    }

    property string uiError: ""

    function log(msg) {
        try {
            var line = new Date().toISOString() + " | " + msg;
            console.log("SyncOSM: " + line);
            if (logOn) IO.appendMaps(uiLog, line + "\n", 600);
        } catch (e) {
            console.log("SyncOSM: log failed: " + e);
        }
    }

    function fail(where, e) {
        uiError = where + ": " + e;
        log("ERROR " + uiError);
    }

    function runCommand(cmd) {
        try {
            var x = new XMLHttpRequest();
            x.open("PUT", "file:///fs/tmpfs/commands", false);
            x.send(cmd);
        } catch (e) {
            log("command failed: " + e);
        }
    }

    property string bootPath: "/fs/tmpfs/syncosm.boot"
    property string bootText: ""

    function startRenderer() {
        log("starting renderer: " + scriptPath);
        runCommand("sh \"" + scriptPath + "\" > " + bootPath + " 2>&1");
        bootTimer.restart();
    }

    // run.sh prints what happened (started / exited / missing binary);
    // copy it into syncosm-ui.log and onto the screen
    Timer {
        id: bootTimer
        interval: 3000
        onTriggered: {
            var t = "";
            try { t = IO.read(root.bootPath); } catch (e) { t = "(no " + root.bootPath + ": " + e + ")"; }
            root.bootText = t;
            root.log("run.sh output: " + (t.length ? t.replace(/\n+$/, "").replace(/\n/g, " | ") : "(empty)"));
        }
    }

    function loadAbout() {
        request("/api/about", function(d) {
            root.aboutMaps = d.maps || [];
            root.aboutWarnings = (d.warnings && d.warnings.length) ? d.warnings.join("\n") : "";
            root.aboutCredit = d.credit || "";
        }, null);
    }
    onSettingsOpenChanged: if (settingsOpen) loadAbout()
    onSettingsTabChanged: if (settingsOpen && settingsTab === "about") loadAbout()

    function request(path, onOk, onFail) {
        var x = new XMLHttpRequest();
        x.open("GET", api + path, true);
        x.onreadystatechange = function() {
            if (x.readyState !== XMLHttpRequest.DONE) return;
            if (x.status === 200) {
                try {
                    var d = JSON.parse(x.responseText);
                    if (onOk) onOk(d);
                } catch (e) {
                    if (onFail) onFail();
                }
            } else if (onFail) {
                onFail();
            }
        };
        x.send();
    }

    // Synchronous: used from onDestruction, where an async request may never leave.
    // syncosm hides its window, unsubscribes from GPS and exits. If it does not
    // answer, run.sh stops it with SIGTERM (same clean exit).
    function quitNow() {
        var ok = false;
        try {
            var x = new XMLHttpRequest();
            x.open("GET", api + "/api/quit", false);
            x.send();
            ok = x.status === 200;
        } catch (e) {}
        log("quit renderer: " + (ok ? "ok" : "no answer - run.sh stop"));
        if (!ok) runCommand("sh \"" + scriptPath + "\" stop > /dev/null 2>&1");
    }

    function mapRect() {
        var p = mapArea.mapToItem(null, 0, 0);
        return { x: Math.round(p.x), y: Math.round(p.y),
                 w: Math.round(mapArea.width), h: Math.round(mapArea.height) };
    }

    function heartbeat() {
        try { heartbeatImpl(); } catch (e) { fail("heartbeat", e); }
    }

    function heartbeatImpl() {
        if (!wantMap) return;
        var r = mapRect();
        var key = r.x + "," + r.y + "," + r.w + "," + r.h;
        if (key !== lastRect) {
            log("map area " + key);
            lastRect = key;
        }
        request("/api/view?x=" + r.x + "&y=" + r.y + "&w=" + r.w + "&h=" + r.h,
            function(d) {
                if (!root.wantMap) {
                    // the answer came after a camera / popup / hide: undo the show
                    root.request("/api/hide", null, null);
                    return;
                }
                if (!rendererUp || (st.stage !== d.stage)) log("renderer: stage " + d.stage + ", error '" + d.error + "'");
                if (!rendererUp) log("renderer answered: " + JSON.stringify(d));
                if (!rendererUp || layerPending) {
                    layerPending = false;
                    applyLayer();
                }
                if (d.theme !== undefined && d.theme !== root.wantTheme)
                    root.request("/api/theme?name=" + root.wantTheme, null, null);
                st = d;
                if (d.lang !== undefined && d.lang !== (root.cfg.language || "en"))
                    root.request("/api/language?code=" + (root.cfg.language || "en"), null, null);
                rendererUp = true;
                failCount = 0;
            },
            function() {
                if (rendererUp) log("renderer stopped answering");
                rendererUp = false;
                failCount++;
                // syncosm normally answers within a second; restart it if it does
                // not (3 s), but give it 20 s while it is still starting up
                var limit = st.stage !== undefined && st.stage !== "ready" ? 40 : 6;
                if (failCount === limit || failCount % 60 === 0) startRenderer();
            });
    }

    function zoom(d) { request("/api/zoom?d=" + d, function(s) { st = s; }, null); }

    Timer {
        id: heartbeatTimer
        interval: 500
        repeat: true
        running: root.wantMap
        triggeredOnStart: true
        onTriggered: root.heartbeat()
    }

    // map off but page still open: keep syncosm (and its GPS) alive
    Timer {
        id: aliveTimer
        interval: 2000
        repeat: true
        running: !root.wantMap
        onTriggered: root.request("/api/alive", function(d) { root.st = d; }, null)
    }

    onVisibleChanged: log("page visible = " + visible)

    Component.onCompleted: {
        loadSettings();
        log("SyncOSM UI started, script " + scriptPath + ", language " + (cfg.language || "en") + " (" + (texts.lang_name || "?") + ")");
        try { startRenderer(); } catch (e) { fail("startRenderer", e); }
        try { loadLayer(); } catch (e) { fail("loadLayer", e); }
        hmiRoot = findHmiRoot();
        // If a popup is already "active" now, it is the container this page
        // lives in: popups then cannot be told apart and are not watched.
        popupBaseline = hmiRoot && hmiRoot.hasActivePopup ? true : false;
        if (popupBaseline) log("WARNING: the page itself is shown as a popup - other popups are not detected");
        var plm = "?";
        try { plm = AL2HMIBridge.globalSource.reportedPlmState + "/" + AL2HMIBridge.globalSource.requestedPlmState +
                    ", gear " + AL2HMIBridge.globalSource.transmissionStatus; } catch (e) {}
        log("layer " + layerMode + ", HMI root " + (hmiRoot ? "found" : "NOT found (popups are not detected)") +
            ", popup " + popupActive + ", PLM " + plm + ", camera " + cameraActive);
    }

    Component.onDestruction: {
        log("SyncOSM UI closed");
        quitNow();
        try { reveal(false); } catch (e) {}
    }

    // ------------------------------------------------------------ navigation
    property bool searchOpen: false
    property var nav: st.nav !== undefined ? st.nav : ({})
    property var pin: st.pin !== undefined ? st.pin : ({ valid: 0 })
    property bool routing: nav.routing === 1
    property bool gpsOk: st.gps !== undefined && st.gps.valid === 1
    property real speedKmh: gpsOk && st.gps.speed_kmh >= 0 ? st.gps.speed_kmh : -1

    function fmtDist(m) {
        if (m === undefined || m < 0) return "";
        if (m < 1000) return (m < 100 ? Math.round(m / 5) * 5 : Math.round(m / 10) * 10) + " " + t("unit_m");
        if (m < 10000) return (m / 1000).toFixed(1) + " " + t("unit_km");
        return Math.round(m / 1000) + " " + t("unit_km");
    }
    function fmtDur(s) {
        var m = Math.round(s / 60);
        if (m < 60) return m + " " + t("unit_min");
        return Math.floor(m / 60) + " " + t("unit_h") + " " + (m % 60) + " " + t("unit_min");
    }
    function fmtEta(s) {
        var d = new Date(Date.now() + s * 1000);
        return d.getHours() + ":" + (d.getMinutes() < 10 ? "0" : "") + d.getMinutes();
    }
    function mvText(k, exitNo) {
        if (k === "roundabout") return t("mv_roundabout", exitNo);
        if (k === "none" || k === undefined || root.texts["mv_" + k] === undefined) return t("mv_straight");
        return t("mv_" + k);
    }
    function navErrText(e) {
        if (e === "start: no road nearby") return t("err_start_no_road");
        if (e === "destination: no road nearby") return t("err_dest_no_road");
        if (e === "no route found") return t("err_no_route");
        if (e === "no nav data") return t("err_no_nav");
        if (e === "nav data loading") return t("err_nav_loading");
        if (e === "destination in another map") return t("err_other_map");
        if (e === "waypoint: no road nearby") return t("err_via_no_road");
        return e;
    }
    function searchQuery(t) {
        searchPanel.busy = true;
        request("/api/search?q=" + encodeURIComponent(t), function(d) {
            searchPanel.busy = false;
            if (t === searchPanel.lastQuery || (t.charAt(0) !== "@" && searchPanel.text.indexOf(t) === 0)) searchPanel.results = d.results;
        }, function() { searchPanel.busy = false; });
    }
    function loadFavs() {
        request("/api/fav_list", function(d) { searchPanel.favorites = d.items || []; }, null);
    }
    function favDelete(i) {
        request("/api/fav_del?i=" + i, function(d) { searchPanel.favorites = d.items || []; }, null);
    }
    function loadRecs() {
        request("/api/rec_list", function(d) { searchPanel.recents = d.items || []; }, null);
    }
    function recDelete(i) {
        request("/api/rec_del?i=" + i, function(d) { searchPanel.recents = d.items || []; }, null);
    }
    function favToggle() {      // the pin into the favourites or out
        request("/api/fav_toggle", function(d) { st = d; }, null);
    }
   /* function pickResult(it) {
        searchOpen = false;
        request("/api/pin?lat=" + it.lat + "&lon=" + it.lon + "&title=" + encodeURIComponent(it.title) +
                "&sub=" + encodeURIComponent(it.sub) + ((it.kind !== 4 && it.kind !== 5) ? "&recent=1" : ""),
                function(d) { st = d; }, null);
    }*/
    function pickResult(it) {
        searchOpen = false;
        if (it.title) {
            var town = ((it.kind === 1 || it.kind === 2) && it.sub) ? it.sub + " " : "";
            searchPanel.text = town + it.title + " ";
        }
        request("/api/pin?lat=" + it.lat + "&lon=" + it.lon + "&title=" + encodeURIComponent(it.title) +
                "&sub=" + encodeURIComponent(it.sub),       // БЕЗ "&recent=1"
                function(d) { st = d; }, null);
    }
    function tapMap(x, y) {
        request("/api/tap?x=" + Math.round(x) + "&y=" + Math.round(y), function(d) { st = d; }, null);
    }
    function goThere() {
        request("/api/route_to", function(d) { st = d; }, null);
    }
    function goVia() {          // the pin as a stop on the active route
        request("/api/route_via", function(d) { st = d; }, null);
    }
    function cancelRoute() {
        request("/api/route_cancel", function(d) { st = d; }, null);
    }

    // ---------------------------------------------------------------- map area
    Item {
        id: mapArea
        anchors.fill: parent

        // Seen only while the renderer window is not on top of it.
        Column {
            anchors.centerIn: parent
            visible: !(root.st.visible === 1 && root.wantMap) && !root.cameraActive
            spacing: 10
            width: parent.width - 40
            Text {
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                color: "#38bdf8"
                font.pixelSize: 26
                font.bold: true
                text: !root.wantMap ? root.t("map_hidden") : (root.rendererUp ? root.t("map_loading") : root.t("renderer_starting"))
            }
            Text {
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                color: "#fca5a5"
                font.pixelSize: 18
                visible: text !== ""
                text: root.st.error ? root.st.error : (root.failCount > 10 ? root.t("renderer_no_answer") : "")
            }
            Text {
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                color: "#fbbf24"
                font.pixelSize: 14
                visible: text !== ""
                text: root.uiError
            }
            Text {
                width: parent.width
                horizontalAlignment: Text.AlignHCenter
                wrapMode: Text.Wrap
                color: "#cbd5e1"
                font.pixelSize: 14
                visible: !root.rendererUp && text !== ""
                text: root.bootText
            }
        }

        // Touches arrive here and are forwarded over HTTP: drag, pinch,
        // double tap = zoom in, single tap = marker with the address.
        PinchArea {
            anchors.fill: parent
            property real total: 1.0
            onPinchStarted: total = 1.0
            onPinchUpdated: total = pinch.scale
            onPinchFinished: {
                var d = Math.round(Math.log(total) / Math.LN2);
                if (d === 0 && total > 1.3) d = 1;
                if (d === 0 && total < 0.77) d = -1;
                if (d > 2) d = 2;
                if (d < -2) d = -2;
                if (d !== 0) root.zoom(d);
            }
        MouseArea {
            id: panArea
            anchors.fill: parent
            property real lx: 0
            property real ly: 0
            property real ax: 0
            property real ay: 0
            property real moved: 0
            property real tx: 0
            property real ty: 0
            onPressed: { lx = mouse.x; ly = mouse.y; moved = 0; }
            onPositionChanged: {
                ax += mouse.x - lx; ay += mouse.y - ly;
                moved += Math.abs(mouse.x - lx) + Math.abs(mouse.y - ly);
                lx = mouse.x; ly = mouse.y;
                if (!panTimer.running) panTimer.start();
            }
            onClicked: {
                if (moved > 14) return;
                tx = mouse.x; ty = mouse.y;
                tapTimer.restart();              // wait: maybe it is a double tap
            }
            onDoubleClicked: { tapTimer.stop(); root.zoom(1); }
            Timer {
                id: tapTimer
                interval: 320
                onTriggered: root.tapMap(panArea.tx, panArea.ty)
            }
            Timer {
                id: panTimer
                interval: 50
                onTriggered: {
                    if (panArea.ax !== 0 || panArea.ay !== 0) {
                        root.request("/api/pan?dx=" + Math.round(panArea.ax) + "&dy=" + Math.round(panArea.ay), null, null);
                        panArea.ax = 0;
                        panArea.ay = 0;
                    }
                }
            }
        }
        }
    }

    // ----------------------------------------------------------- overlays
    Item {
        id: overlay
        anchors.fill: parent
        visible: !root.cameraActive && !root.searchOpen && root.st.visible === 1

        // next maneuver, top centre
        Rectangle {
            id: mvPill
            MouseArea { anchors.fill: parent }   // panels are not map taps
            visible: root.routing
            anchors.horizontalCenter: parent.horizontalCenter
            anchors.horizontalCenterOffset: -60
            anchors.top: parent.top
            anchors.topMargin: 8
            height: 78
            width: Math.min(mvRow.width + 32, parent.width - 320)
            radius: 39
            color: "#d0141c2b"
            Row {
                id: mvRow
                anchors.centerIn: parent
                spacing: 10
                TurnIcon {
                    width: 60; height: 60
                    anchors.verticalCenter: parent.verticalCenter
                    kind: root.nav.mv !== undefined ? root.nav.mv : "straight"
                    angle: root.nav.mv_angle !== undefined ? root.nav.mv_angle : 0
                    exitNo: root.nav.mv_exit !== undefined ? root.nav.mv_exit : 0
                }
                Column {
                    anchors.verticalCenter: parent.verticalCenter
                    Text {
                        text: root.nav.arrived === 1 ? root.t("arrived") : root.fmtDist(root.nav.mv_dist)
                        color: "white"
                        font.pixelSize: 30
                        font.bold: true
                    }
                    Text {
                        width: Math.min(implicitWidth, 320)
                        elide: Text.ElideRight
                        visible: root.nav.arrived !== 1
                        text: root.mvText(root.nav.mv, root.nav.mv_exit) +
                              (root.nav.mv_street ? ", " + root.nav.mv_street : "")
                        color: "#c8d6e8"
                        font.pixelSize: 19
                    }
                }
            }
        }

        // turn lanes of the next maneuver (OSM turn:lanes), under the pill
        Rectangle {
            id: lanesPill
            MouseArea { anchors.fill: parent }
            property var lanes: root.nav.lanes ? root.nav.lanes.split("|") : []
            visible: root.routing && lanes.length > 0 && root.nav.arrived !== 1 &&
                     root.nav.mv_dist !== undefined && root.nav.mv_dist < 1000
            anchors.horizontalCenter: mvPill.horizontalCenter
            anchors.top: mvPill.bottom
            anchors.topMargin: 6
            height: 60
            width: lanesRow.width + 24
            radius: 14
            color: "#d0141c2b"
            Row {
                id: lanesRow
                anchors.centerIn: parent
                spacing: 2
                Repeater {
                    model: lanesPill.lanes
                    Row {
                        spacing: 2
                        Rectangle {          // lane divider
                            visible: index > 0
                            width: 2; height: 40
                            anchors.verticalCenter: parent.verticalCenter
                            color: "#40ffffff"
                        }
                        LaneIcon {
                            dirs: modelData
                            active: ((root.nav.lanes_mask || 0) & (1 << index)) !== 0
                        }
                    }
                }
            }
        }

        // top right: the clock; while routing the arrival time under it (in the route panel)
        Rectangle {
            id: clockPill
            visible: !root.routing
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.margins: 8
            width: 118; height: 52
            radius: 16
            color: "#c0141c2b"
            Text {
                anchors.centerIn: parent
                text: root.clock
                color: "white"
                font.pixelSize: 30
                font.bold: true
            }
        }

        // long press on "back to the car": reboot the head unit (when GPS is stuck)
        Rectangle {
            id: gpsDlg
            visible: false
            z: 50
            anchors.centerIn: parent
            width: Math.min(parent.width - 40, 520)
            height: gdCol.height + 32
            radius: 18
            color: "#f0141c2b"
            border.color: "#60ffffff"
            MouseArea { anchors.fill: parent }   // not a map tap
            Column {
                id: gdCol
                anchors.centerIn: parent
                width: parent.width - 32
                spacing: 12
                Text { width: parent.width; text: root.t("reboot_title"); color: "white"; font.pixelSize: 22; font.bold: true; wrapMode: Text.Wrap }
                Text { width: parent.width; text: root.t("reboot_text"); color: "#c8d4e0"; font.pixelSize: 16; wrapMode: Text.Wrap }
                Row {
                    spacing: 8
                    Repeater {
                        model: [ { w: "reboot", t: root.t("reboot_go") }, { w: "", t: root.t("cancel") } ]
                        Rectangle {
                            width: (gdCol.width - 8) / 2; height: 52; radius: 26
                            color: gda.pressed ? "#b91c1c" : (modelData.w !== "" ? "#dc2626" : "#475569")
                            Text {
                                anchors.centerIn: parent
                                width: parent.width - 12
                                horizontalAlignment: Text.AlignHCenter
                                fontSizeMode: Text.HorizontalFit
                                minimumPixelSize: 12
                                text: modelData.t
                                color: "white"
                                font.pixelSize: 18
                                font.bold: true
                            }
                            MouseArea {
                                id: gda
                                anchors.fill: parent
                                onClicked: {
                                    gpsDlg.visible = false;
                                    if (modelData.w === "reboot") {
                                        root.log("reboot requested by the user");
                                        root.runCommand("/fs/rwdata/dev/utserviceutility reboot");
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }

        // voice prompts on / off (bottom right)
        Rectangle {
            id: voiceBtn
            anchors.right: root.routing ? rightPanel.left : settingsBtn.left
            anchors.rightMargin: 10
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 10
            width: 60; height: 60; radius: 30
            color: voiceArea.pressed ? "#cc334155" : "#c0141c2b"
            Icon {
                anchors.centerIn: parent
                width: 36; height: 36
                name: root.voiceOn ? "speaker" : "speaker_off"
                color: root.voiceOn ? "white" : "#ff8a80"
            }
            MouseArea {
                id: voiceArea
                anchors.fill: parent
                enabled: root.voiceAvail
                onClicked: root.request("/api/voice?on=" + (root.voiceOn ? 0 : 1), function(d) { root.st = d; }, null)
            }
        }

        Rectangle {
            id: settingsBtn
            anchors.right: parent.right
            anchors.rightMargin: 10
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 10
            width: 60; height: 60; radius: 30
            visible: !root.routing
            z: 60
            color: settingsArea.pressed ? "#cc334155" : "#c0141c2b"
            Icon { anchors.centerIn: parent; width: 34; height: 34; name: "settings"; color: "white" }
            MouseArea { id: settingsArea; anchors.fill: parent; onClicked: { root.settingsTab = "settings"; root.settingsOpen = true; } }
        }

        Rectangle {
            id: settingsShade
            anchors.fill: parent
            visible: root.settingsOpen
            z: 100
            color: "#99000000"
            MouseArea { anchors.fill: parent; onClicked: root.settingsOpen = false }
            Rectangle {
                id: settingsDialog
                anchors.centerIn: parent
                width: 560
                height: 424
                radius: 18
                color: "#f0141c2b"
                border.color: "#668fd3ff"
                MouseArea { anchors.fill: parent }
                Column {
                    anchors.fill: parent
                    anchors.margins: 16
                    spacing: 10
                    Row {
                        width: parent.width
                        height: 42
                        spacing: 8
                        Repeater {
                            model: [ { id: "settings", label: root.t("settings_tab") }, { id: "about", label: root.t("about_tab") } ]
                            Rectangle {
                                width: (settingsDialog.width - 48) / 2
                                height: 40
                                radius: 12
                                color: root.settingsTab === modelData.id ? "#cc1d4ed8" : "#55334155"
                                Text { anchors.centerIn: parent; text: modelData.label; color: "white"; font.pixelSize: 17; font.bold: true }
                                MouseArea { anchors.fill: parent; onClicked: { root.settingsTab = modelData.id; settingsFlick.contentY = 0; } }
                            }
                        }
                    }
                    Flickable {
                        id: settingsFlick
                        width: parent.width
                        height: 294
                        contentWidth: width
                        contentHeight: settingsBody.height
                        clip: true
                        boundsBehavior: Flickable.StopAtBounds
                        flickableDirection: Flickable.VerticalFlick
                        Column {
                            id: settingsBody
                            width: settingsFlick.width
                            spacing: 10
                            Column {
                                width: parent.width
                                spacing: 9
                                visible: root.settingsTab === "settings"
                                Row {
                                    width: parent.width; height: 42; spacing: 8
                                    Text { width: 112; anchors.verticalCenter: parent.verticalCenter; text: root.t("settings_language"); color: "#d5deeb"; font.pixelSize: 16 }
                                    Repeater {
                                        model: [ { code: "en", label: "EN" }, { code: "ru", label: "RU" }, { code: "ro", label: "RO" } ]
                                        Rectangle {
                                            width: 58; height: 38; radius: 12
                                            color: root.cfg.language === modelData.code ? "#cc1d4ed8" : "#55334155"
                                            Text { anchors.centerIn: parent; text: modelData.label; color: "white"; font.pixelSize: 15; font.bold: true }
                                            MouseArea { anchors.fill: parent; onClicked: root.chooseLanguage(modelData.code) }
                                        }
                                    }
                                }
                                Row {
                                    width: parent.width; height: 44; spacing: 8
                                    Rectangle {
                                        width: 214; height: 40; radius: 12
                                        property bool avoid: root.st.avoid_toll === 1
                                        color: avoid ? "#cc1d4ed8" : "#55334155"
                                        Text { anchors.centerIn: parent; text: parent.avoid ? root.t("settings_no_tolls") : root.t("settings_tolls_ok"); color: "white"; font.pixelSize: 15; font.bold: parent.avoid }
                                        MouseArea { anchors.fill: parent; onClicked: root.request("/api/route_toll", function(d) { root.st = d; }, null) }
                                    }
                                    Rectangle {
                                        width: 214; height: 40; radius: 12
                                        color: "#55334155"
                                        Text { anchors.centerIn: parent; text: root.st.route_mode === "short" ? root.t("route_short") : root.t("route_fast"); color: "white"; font.pixelSize: 15; font.bold: true }
                                        MouseArea { anchors.fill: parent; onClicked: root.request("/api/route_mode", function(d) { root.st = d; }, null) }
                                    }
                                }
                                Rectangle { width: parent.width; height: 1; color: "#668fd3ff" }
                                Column {
                                    width: parent.width; spacing: 5
                                    Text { text: root.t("settings_cluster"); color: "#d5deeb"; font.pixelSize: 16 }
                                    Row {
                                        spacing: 8
                                        Repeater {
                                            model: [ { v: 0, label: root.t("settings_off") },
                                                     { v: 1, label: "Ford" },
                                                     { v: 2, label: "GAL + AA" } ]
                                            Rectangle {
                                                width: 105; height: 36; radius: 12
                                                color: (root.cfg.cluster_mode || "0") === ("" + modelData.v) ? "#cc1d4ed8" : "#55334155"
                                                Text { anchors.centerIn: parent; text: modelData.label; color: "white"; font.pixelSize: 14 }
                                                MouseArea { anchors.fill: parent; onClicked: root.setClusterMode(modelData.v) }
                                            }
                                        }
                                    }
                                    Text {
                                        width: parent.width; wrapMode: Text.Wrap
                                        visible: root.st.cluster_state === 2 || root.st.cluster_state === 3
                                        text: root.st.cluster_state === 2 ? root.t("cluster_gal_only") : root.t("cluster_send_error")
                                        color: "#fca5a5"; font.pixelSize: 13
                                    }
                                }
                                Row {
                                    width: parent.width; height: 40; spacing: 10
                                    Text { width: 270; anchors.verticalCenter: parent.verticalCenter; text: root.t("settings_debug_log"); color: "#d5deeb"; font.pixelSize: 16 }
                                    Rectangle {
                                        width: 100; height: 36; radius: 18
                                        color: root.logOn ? "#cc1d4ed8" : "#55334155"
                                        Text { anchors.centerIn: parent; text: root.logOn ? root.t("settings_on") : root.t("settings_off"); color: "white"; font.pixelSize: 14 }
                                        MouseArea { anchors.fill: parent; onClicked: root.setDebugLog(!root.logOn) }
                                    }
                                }
                                Row {
                                    width: parent.width; height: 40; spacing: 10
                                    opacity: root.speedingAvail ? 1.0 : 0.4
                                    property bool spOn: root.voiceCfg.speeding_on === undefined || ("" + root.voiceCfg.speeding_on) !== "0"
                                    Text { width: 270; anchors.verticalCenter: parent.verticalCenter; text: root.t("settings_speeding_warn"); color: "#d5deeb"; font.pixelSize: 16 }
                                    Rectangle {
                                        width: 100; height: 36; radius: 18
                                        color: parent.spOn ? "#cc1d4ed8" : "#55334155"
                                        Text { anchors.centerIn: parent; text: parent.parent.spOn ? root.t("settings_on") : root.t("settings_off"); color: "white"; font.pixelSize: 14 }
                                        MouseArea { anchors.fill: parent; enabled: root.speedingAvail; onClicked: root.setSpeedingWarn(!parent.parent.spOn) }
                                    }
                                }
                                Row {
                                    width: parent.width; height: 40; spacing: 8
                                    opacity: root.speedingAvail ? 1.0 : 0.4
                                    property int spTol: root.speedingTol()
                                    Text { width: 250; anchors.verticalCenter: parent.verticalCenter; text: root.t("settings_speeding_tol"); color: "#d5deeb"; font.pixelSize: 16 }
                                    Rectangle {
                                        width: 52; height: 36; radius: 18; color: tolMinus.pressed ? "#cc2563eb" : "#55334155"
                                        Text { anchors.centerIn: parent; text: "−"; color: "white"; font.pixelSize: 20; font.bold: true }
                                        MouseArea { id: tolMinus; anchors.fill: parent; enabled: root.speedingAvail; onClicked: root.setSpeedingTol(parent.parent.spTol - 1) }
                                    }
                                    Text { width: 86; anchors.verticalCenter: parent.verticalCenter; horizontalAlignment: Text.AlignHCenter; text: parent.spTol + " " + root.t("unit_kmh"); color: "white"; font.pixelSize: 16 }
                                    Rectangle {
                                        width: 52; height: 36; radius: 18; color: tolPlus.pressed ? "#cc2563eb" : "#55334155"
                                        Text { anchors.centerIn: parent; text: "+"; color: "white"; font.pixelSize: 20; font.bold: true }
                                        MouseArea { id: tolPlus; anchors.fill: parent; enabled: root.speedingAvail; onClicked: root.setSpeedingTol(parent.parent.spTol + 1) }
                                    }
                                }
                                /* zorder and pipeline controls disabled; keep for easy restoration.
                                Row {
                                    width: parent.width; height: 40; spacing: 8
                                    Text { width: 270; anchors.verticalCenter: parent.verticalCenter; text: root.t("settings_zorder") + ": " + root.zorderValue; color: "#d5deeb"; font.pixelSize: 16 }
                                    Repeater {
                                        model: [ { d: -1, label: "−" }, { d: 1, label: "+" } ]
                                        Rectangle {
                                            width: 56; height: 36; radius: 18; color: zArea.pressed ? "#cc2563eb" : "#55334155"
                                            Text { anchors.centerIn: parent; text: modelData.label; color: "white"; font.pixelSize: 20; font.bold: true }
                                            MouseArea { id: zArea; anchors.fill: parent; onClicked: root.setZorder(root.zorderValue + modelData.d) }
                                        }
                                    }
                                }
                                Row {
                                    width: parent.width; height: 40; spacing: 8
                                    Text { width: 270; anchors.verticalCenter: parent.verticalCenter; text: root.t("settings_pipeline") + ": " + (root.pipelineValue < 0 ? root.t("settings_auto") : root.pipelineValue); color: "#d5deeb"; font.pixelSize: 16 }
                                    Rectangle {
                                        width: 128; height: 36; radius: 18; color: pipeArea.pressed ? "#cc2563eb" : "#55334155"
                                        Text { anchors.centerIn: parent; text: root.t("settings_next"); color: "white"; font.pixelSize: 14 }
                                        MouseArea { id: pipeArea; anchors.fill: parent; onClicked: root.setPipeline(root.pipelineValues[(root.pipelineValues.indexOf(root.pipelineValue) + 1) % root.pipelineValues.length]) }
                                    }
                                }
                                */
                                Text { width: parent.width; visible: root.settingsMessage !== ""; text: root.settingsMessage; color: "#fca5a5"; font.pixelSize: 13 }
                            }
                            Column {
                                width: parent.width
                                visible: root.settingsTab === "about"
                                spacing: 10
                                Text { width: parent.width; horizontalAlignment: Text.AlignHCenter; text: "SyncOSM"; color: "white"; font.pixelSize: 25; font.bold: true }
                                Text { width: parent.width; visible: root.aboutCredit !== ""; horizontalAlignment: Text.AlignHCenter; text: root.aboutCredit; color: "#d5deeb"; font.pixelSize: 12 }
                                Text { width: parent.width; horizontalAlignment: Text.AlignHCenter; wrapMode: Text.Wrap; text: root.t("about_text"); color: "#d5deeb"; font.pixelSize: 18 }
                                Text { width: parent.width; visible: root.aboutWarnings !== ""; wrapMode: Text.Wrap; text: root.aboutWarnings; color: "#fca5a5"; font.pixelSize: 14 }
                                Text { width: parent.width; text: root.t("about_maps"); color: "white"; font.pixelSize: 16; font.bold: true }
                                Repeater {
                                    model: root.aboutMaps
                                    Text {
                                        width: parent.width
                                        wrapMode: Text.Wrap
                                        text: (modelData.origin_name || modelData.name)
                                            + (modelData.origin && modelData.origin !== "unknown" ? " [" + modelData.origin + "]" : "")
                                            + (modelData.created ? " \u2014 " + modelData.created : "")
                                        color: modelData.origin === "unofficial" ? "#fcd34d" : "#d5deeb"
                                        font.pixelSize: 14
                                    }
                                }
                                Text { width: parent.width; visible: root.aboutMaps.length === 0; text: root.t("about_no_maps"); color: "#d5deeb"; font.pixelSize: 14 }
                            }
                        }
                        Rectangle {
                            visible: settingsFlick.contentHeight > settingsFlick.height
                            width: 4; radius: 2; color: "#668fd3ff"
                            x: settingsFlick.width - width - 2
                            height: Math.max(24, settingsFlick.height * settingsFlick.height / Math.max(1, settingsFlick.contentHeight))
                            y: Math.max(0, Math.min(settingsFlick.height - height,
                                settingsFlick.visibleArea.yPosition * settingsFlick.height))
                        }
                    }
                    Rectangle {
                        width: 110; height: 36; radius: 18; anchors.horizontalCenter: parent.horizontalCenter
                        color: closeSettingsArea.pressed ? "#cc2563eb" : "#55334155"
                        Text { anchors.centerIn: parent; text: root.t("settings_close"); color: "white"; font.pixelSize: 15 }
                        MouseArea { id: closeSettingsArea; anchors.fill: parent; onClicked: root.settingsOpen = false }
                    }
                }
            }
        }

        // left: north up, 3D (course up), back to the car, zoom
        Rectangle {
            id: leftPill
            MouseArea { anchors.fill: parent }   // panels are not map taps
            anchors.left: parent.left
            anchors.leftMargin: 10
            anchors.verticalCenter: parent.verticalCenter
            anchors.verticalCenterOffset: -32
            width: 60
            height: col.height + 12
            radius: 30
            color: "#c0141c2b"
            Column {
                id: col
                anchors.centerIn: parent
                Repeater {
                    // kind: what the button does; on: lit when that mode is active
                    // orient: north up <-> map turns with the course; tilt: 2D <-> 3D; center: back to the car
                    model: [ { k: "orient" }, { k: "tilt" }, { k: "center" } ]
                    Item {
                        width: 60; height: 54
                        property bool on: modelData.k === "center" ? root.st.follow === 1 :
                                          modelData.k === "tilt" ? root.st.tilt === 1 : root.st.orient === "course"
                        Rectangle {
                            anchors.centerIn: parent
                            width: 46; height: 46; radius: 23
                            color: ba.pressed ? "#882f7cf6" : (parent.on ? "#cc2563eb" : "transparent")
                            border.color: parent.on ? "transparent" : "#40ffffff"
                        }
                        Icon {
                            anchors.centerIn: parent
                            width: 30; height: 30
                            name: modelData.k === "center" ? "center" : modelData.k === "tilt" ? "tilt" :
                                  (root.st.orient === "course" ? "course" : "north")
                        }
                        MouseArea {
                            id: ba
                            anchors.fill: parent
                            onClicked: {
                                var cb = function(s) { root.st = s; };
                                if (modelData.k === "center") root.request("/api/follow?on=1", cb, null);
                                else if (modelData.k === "tilt") root.request("/api/tilt?on=toggle", cb, null);
                                else root.request("/api/orient?mode=toggle", cb, null);
                            }
                            onPressAndHold: if (modelData.k === "center") gpsDlg.visible = true;   // reboot the head unit (GPS stuck)
                        }
                    }
                }
                Rectangle { width: 40; height: 1; color: "#30ffffff"; anchors.horizontalCenter: parent.horizontalCenter }
                Repeater {
                    model: [ { t: "plus", d: 1 }, { t: "minus", d: -1 } ]
                    Item {
                        width: 60; height: 54
                        Rectangle {
                            anchors.centerIn: parent
                            width: 46; height: 46; radius: 23
                            color: zArea.pressed ? "#552f7cf6" : "transparent"
                        }
                        Icon {
                            anchors.centerIn: parent
                            width: 30; height: 30
                            name: modelData.t
                        }
                        MouseArea { id: zArea; anchors.fill: parent; onClicked: root.zoom(modelData.d) }
                    }
                }
                Rectangle {                      // zoom level (for testing)
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: 52; height: 26; radius: 8
                    color: "#cc000000"
                    border.color: "#60ffffff"
                    Text {
                        anchors.centerIn: parent
                        text: root.st.zoom !== undefined ? "z" + Number(root.st.zoom).toFixed(1) : ""
                        color: "#ffd54f"
                        font.pixelSize: 15
                        font.bold: true
                    }
                }
            }
        }

        // bottom left: menu (search), speed limit, speed
        Rectangle {
            id: menuBtn
            anchors.left: parent.left
            anchors.leftMargin: 10
            anchors.bottom: parent.bottom
            anchors.bottomMargin: 10
            width: 60; height: 60; radius: 30
            color: menuArea.pressed ? "#cc2563eb" : "#c0141c2b"
            Icon {
                anchors.centerIn: parent
                width: 32; height: 32
                name: "search"
            }
            MouseArea {
                id: menuArea
                anchors.fill: parent
                onClicked: {
                    if (root.routing || searchPanel.text === "") searchPanel.reset();
                    else { searchPanel.showFav = false; searchPanel.showRec = false; searchPanel.keyboardShown = true; }
                    root.loadFavs(); root.loadRecs(); root.searchOpen = true;
                }
            }
        }
        Row {
            anchors.left: menuBtn.right
            anchors.leftMargin: 12
            anchors.verticalCenter: menuBtn.verticalCenter
            spacing: 8
            Rectangle {                          // speed limit sign
                visible: root.st.road !== undefined && root.st.road.maxspeed > 0
                width: 56; height: 56; radius: 28
                color: "white"
                border.color: "#e02020"
                border.width: 6
                Text {
                    anchors.centerIn: parent
                    text: root.st.road !== undefined ? root.st.road.maxspeed : ""
                    color: "black"
                    font.pixelSize: 22
                    font.bold: true
                }
            }
            Rectangle {
                visible: root.speedKmh >= 0
                height: 56
                width: spText.width + 28
                radius: 28
                color: "#c0141c2b"
                property bool over: root.st.road !== undefined && root.st.road.maxspeed > 0 &&
                                    root.speedKmh > root.st.road.maxspeed + 3
                Row {
                    id: spText
                    anchors.centerIn: parent
                    spacing: 4
                    Text {
                        text: Math.round(root.speedKmh)
                        color: parent.parent.over ? "#ff6b6b" : "white"
                        font.pixelSize: 28
                        font.bold: true
                    }
                    Text {
                        anchors.baseline: parent.children[0].baseline
                        text: root.t("unit_kmh")
                        color: "#c8d6e8"
                        font.pixelSize: 15
                    }
                }
            }
            Rectangle {                          // speed camera ahead
                id: camBadge
                property var cam: root.st.cam !== undefined ? root.st.cam : ({ dist: -1, maxspeed: 0 })
                property bool over: cam.maxspeed > 0 && root.speedKmh > cam.maxspeed + 3
                visible: cam.dist >= 0
                height: 56
                width: camRow.width + 24
                radius: 28
                color: over ? (blink.on ? "#e0d32f2f" : "#c0141c2b") : "#d01565c0"
                Timer { id: blink; property bool on: true; interval: 400; repeat: true; running: camBadge.visible && camBadge.over; onTriggered: on = !on; onRunningChanged: on = true }
                Row {
                    id: camRow
                    anchors.centerIn: parent
                    spacing: 8
                    Icon { width: 30; height: 30; name: "camera"; anchors.verticalCenter: parent.verticalCenter }
                    Rectangle {                  // its limit
                        visible: camBadge.cam.maxspeed > 0
                        anchors.verticalCenter: parent.verticalCenter
                        width: 40; height: 40; radius: 20
                        color: "white"
                        border.color: "#e02020"
                        border.width: 4
                        Text {
                            anchors.centerIn: parent
                            text: camBadge.cam.maxspeed > 0 ? camBadge.cam.maxspeed : ""
                            color: "black"
                            font.pixelSize: 16
                            font.bold: true
                        }
                    }
                    Text {
                        anchors.verticalCenter: parent.verticalCenter
                        text: root.fmtDist(camBadge.cam.dist)
                        color: "white"
                        font.pixelSize: 22
                        font.bold: true
                    }
                }
            }
            Rectangle {                          // current street
                visible: !root.routing && root.st.road !== undefined && root.st.road.name !== "" && !root.pin.valid
                height: 56
                anchors.verticalCenter: parent.verticalCenter
                width: Math.min(streetText.implicitWidth + 28, 360)
                radius: 28
                color: "#c0141c2b"
                Text {
                    id: streetText
                    anchors.centerIn: parent
                    width: parent.width - 28
                    elide: Text.ElideRight
                    horizontalAlignment: Text.AlignHCenter
                    text: root.st.road !== undefined ? root.st.road.name : ""
                    color: "white"
                    font.pixelSize: 17
                }
            }
        }

        // right panel while routing: arrival, time and distance left, cancel
        Rectangle {
            id: rightPanel
            MouseArea { anchors.fill: parent }   // panels are not map taps
            visible: root.routing
            anchors.right: parent.right
            anchors.top: parent.top
            anchors.bottom: parent.bottom
            anchors.margins: 8
            width: 124
            radius: 16
            color: "#c0141c2b"
            Column {
                anchors.top: parent.top
                anchors.topMargin: 8
                anchors.horizontalCenter: parent.horizontalCenter
                spacing: 2
                Text {                           // the clock
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: root.clock
                    color: "white"
                    font.pixelSize: 30
                    font.bold: true
                }
                Rectangle { width: 90; height: 1; color: "#30ffffff"; anchors.horizontalCenter: parent.horizontalCenter }
                Item { width: 1; height: 4 }
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: root.fmtEta(root.nav.left_s || 0)
                    color: "#8fd3ff"
                    font.pixelSize: 26
                    font.bold: true
                }
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: root.t("arrival")
                    color: "#90a4bc"
                    font.pixelSize: 13
                }
                Item { width: 1; height: 10 }
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: root.fmtDur(root.nav.left_s || 0)
                    color: "white"
                    font.pixelSize: 22
                }
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: root.fmtDist(root.nav.left_m || 0)
                    color: "#c8d6e8"
                    font.pixelSize: 18
                }
                Item { width: 1; height: 10 }
                Rectangle {                      // the fastest / the shortest way (tap: the other one, route again)
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: 104; height: 38; radius: 19
                    color: modeArea.pressed ? "#cc2563eb" : "#55334155"
                    border.color: "#668fd3ff"
                    Text {
                        anchors.centerIn: parent
                        width: parent.width - 10
                        horizontalAlignment: Text.AlignHCenter
                        fontSizeMode: Text.HorizontalFit
                        minimumPixelSize: 11
                        text: root.st.route_mode === "short" ? root.t("route_short") : root.t("route_fast")
                        color: "white"
                        font.pixelSize: 16
                        font.bold: true
                    }
                    MouseArea {
                        id: modeArea
                        anchors.fill: parent
                        onClicked: root.request("/api/route_mode", function(d) { root.st = d; }, null)
                    }
                }
            }
            Column {                             // the maneuver after the next one
                anchors.horizontalCenter: parent.horizontalCenter
                anchors.bottom: cancelBtn.top
                anchors.bottomMargin: 14
                visible: root.nav.mv2 !== undefined && root.nav.mv2 !== "none" && root.nav.mv2_gap < 2000
                spacing: 2
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: root.t("then")
                    color: "#90a4bc"
                    font.pixelSize: 16
                }
                TurnIcon {
                    anchors.horizontalCenter: parent.horizontalCenter
                    width: 64; height: 64
                    color: "#e2ecf8"
                    kind: root.nav.mv2 !== undefined ? root.nav.mv2 : "straight"
                }
                Text {
                    anchors.horizontalCenter: parent.horizontalCenter
                    text: root.fmtDist(root.nav.mv2_gap)
                    color: "#e2ecf8"
                    font.pixelSize: 21
                    font.bold: true
                }
            }
            Rectangle {
                id: cancelBtn
                anchors.bottom: parent.bottom
                anchors.bottomMargin: 10
                anchors.horizontalCenter: parent.horizontalCenter
                width: 96; height: 48; radius: 24
                color: cancelArea.pressed ? "#cce53935" : "#99e53935"
                Text {
                    anchors.centerIn: parent
                    text: root.t("cancel")
                    color: "white"
                    font.pixelSize: 17
                    font.bold: true
                }
                MouseArea { id: cancelArea; anchors.fill: parent; onClicked: root.cancelRoute() }
            }
        }

        // tapped point / search result: what is there, "go"
        Rectangle {
            id: sheet
            MouseArea { anchors.fill: parent }   // panels are not map taps
            visible: root.pin.valid === 1 || (root.nav.computing === 1 && !root.routing) || (root.nav.error !== undefined && root.nav.error !== "")
            // with a route: between the left buttons and the route panel, above
            // the speed signs (bottom left), so it covers neither
            anchors.bottom: parent.bottom
            anchors.bottomMargin: root.routing ? 80 : 10
            x: root.routing ? 80 : (parent.width - width) / 2 + 20
            width: root.routing ? parent.width - 80 - (rightPanel.width + 16) : Math.min(parent.width - 180, 520)
            height: 78
            radius: 18
            color: "#d8141c2b"
            Column {
                anchors.left: parent.left
                anchors.leftMargin: 16
                anchors.right: starBtn.visible ? starBtn.left : (viaBtn.visible ? viaBtn.left : goBtn.left)
                anchors.rightMargin: 8
                anchors.verticalCenter: parent.verticalCenter
                spacing: 2
                Text {
                    width: parent.width
                    elide: Text.ElideRight
                    text: root.nav.computing === 1 ? root.t("routing_busy") :
                          (root.nav.error ? root.navErrText(root.nav.error) : (root.pin.title || root.t("point_on_map")))
                    color: root.nav.error && root.nav.computing !== 1 ? "#ffb4b4" : "white"
                    font.pixelSize: 20
                    font.bold: true
                }
                Text {
                    width: parent.width
                    elide: Text.ElideRight
                    visible: text !== ""
                    text: root.nav.computing === 1 || root.nav.error ? "" :
                          (viaBtn.visible ? root.t("via_question") : (root.pin.sub || ""))
                    color: viaBtn.visible ? "#ffd54f" : "#a0b4c8"
                    font.pixelSize: 15
                }
            }
            // favourite: the star (filled when the point is saved)
            Rectangle {
                id: starBtn
                anchors.right: viaBtn.visible ? viaBtn.left : (goBtn.visible ? goBtn.left : closeBtn.left)
                anchors.rightMargin: 6
                anchors.verticalCenter: parent.verticalCenter
                width: 46; height: 46; radius: 23
                visible: root.pin.valid === 1 && root.nav.computing !== 1 && !(root.nav.error !== undefined && root.nav.error !== "")
                color: starArea.pressed ? "#33ffffff" : "transparent"
                Icon {
                    anchors.centerIn: parent
                    width: 32; height: 32
                    name: root.pin.fav === 1 ? "star_full" : "star"
                    color: "#fbbf24"
                }
                MouseArea { id: starArea; anchors.fill: parent; onClicked: root.favToggle() }
            }
            // a route is on: "stop here on the way" (main) or a new destination
            Rectangle {
                id: viaBtn
                anchors.right: goBtn.left
                anchors.rightMargin: 8
                anchors.verticalCenter: parent.verticalCenter
                width: 112; height: 52; radius: 26
                visible: goBtn.visible && root.routing && root.nav.arrived !== 1 && (root.nav.vias || 0) < 5
                color: viaArea.pressed ? "#1d4ed8" : "#2563eb"
                Text {
                    anchors.centerIn: parent
                    width: parent.width - 12
                    horizontalAlignment: Text.AlignHCenter
                    fontSizeMode: Text.HorizontalFit
                    minimumPixelSize: 13
                    text: root.t("via_here")
                    color: "white"
                    font.pixelSize: 20
                    font.bold: true
                }
                MouseArea { id: viaArea; anchors.fill: parent; onClicked: root.goVia() }
            }
            Rectangle {
                id: goBtn
                anchors.right: closeBtn.left
                anchors.rightMargin: 8
                anchors.verticalCenter: parent.verticalCenter
                width: 104; height: 52; radius: 26
                visible: root.pin.valid === 1 && root.nav.computing !== 1 && root.nav.db === 1
                color: root.routing ? (goArea.pressed ? "#334155" : "#475569") : (goArea.pressed ? "#1d4ed8" : "#2563eb")
                Text {
                    anchors.centerIn: parent
                    width: parent.width - 12
                    horizontalAlignment: Text.AlignHCenter
                    fontSizeMode: Text.HorizontalFit
                    minimumPixelSize: 13
                    text: root.routing ? root.t("new_route") : root.t("go_here")
                    color: "white"
                    font.pixelSize: 20
                    font.bold: true
                }
                MouseArea { id: goArea; anchors.fill: parent; onClicked: root.goThere() }
            }
            Rectangle {
                id: closeBtn
                anchors.right: parent.right
                anchors.rightMargin: 12
                anchors.verticalCenter: parent.verticalCenter
                width: 44; height: 44; radius: 22
                color: closeArea.pressed ? "#33ffffff" : "transparent"
                Icon { anchors.centerIn: parent; width: 24; height: 24; name: "close"; color: "#c0ffffff" }
                MouseArea { id: closeArea; anchors.fill: parent; onClicked: root.request("/api/pin_clear", function(s) { root.st = s; }, null) }
            }
        }
    }

    // ------------------------------------------------------------- search
    NavSearch {
        id: searchPanel
        anchors.fill: parent
        visible: root.searchOpen && !root.cameraActive
        onQuery: root.searchQuery(q)
        dbState: root.nav.db !== undefined ? root.nav.db : 1
        onPicked: root.pickResult(item)
        onFavDelete: root.favDelete(i)
        onRecDelete: root.recDelete(i)
        tr: root.texts
        langCode: root.cfg.language || "en"
        onClosed: root.searchOpen = false
    }
}
