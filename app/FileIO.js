.pragma library


function url(path) {
    return path.indexOf("file:") === 0 ? path : "file://" + path;
}
// XMLHttpRequest over file:// has no HTTP status on QNX: a successful read or
// write reports 0. Accept 0 as well as 200, otherwise every call would throw.
function read(path) {
    var request = new XMLHttpRequest();
    request.open("GET", url(path), false);
    request.send(null);
    if (request.status !== 0 && request.status !== 200)
        throw new Error("Read failed: " + path);
    return request.responseText;
}
function write(path, text) {
    var request = new XMLHttpRequest();
    request.open("PUT", url(path), false);
    request.send(text);
    if (request.status !== 0 && request.status !== 200)
        throw new Error("Write failed: " + path);
}

// ---- SyncOSM: settings and logs live in <usb>/maps -------------------------
var USB_MAPS = ["file:///fs/usb0/maps", "file:///fs/usb1/maps", "file:///fs/usb2/maps", "file:///fs/usb3/maps"];
var MAPS_ROOTS = USB_MAPS.slice();

function tryRead(path) {
    try { return read(path); } catch (e) { return ""; }
}

// first readable <usb>/maps/<name>
function readFirstMaps(name) {
    for (var i = 0; i < USB_MAPS.length; i++) {
        var t = tryRead(USB_MAPS[i] + "/" + name);
        if (t && t.length) return { root: USB_MAPS[i], text: t };
    }
    return null;
}

function writeMaps(name, text) {
    for (var i = 0; i < USB_MAPS.length; i++) {
        try { write(USB_MAPS[i] + "/" + name, text); return true; } catch (e) {}
    }
    return false;
}

// "key = value" lines, '#' comments (also after a value), into obj
function parseKeyValues(text, obj) {
    var lines = (text || "").split(/\r?\n/);
    for (var i = 0; i < lines.length; i++) {
        var l = lines[i].replace(/^\s+/, "");
        if (!l.length || l.charAt(0) === "#" || l.charAt(0) === ";") continue;
        var eq = l.indexOf("=");
        if (eq <= 0) continue;
        var k = l.substring(0, eq).replace(/\s+$/, "");
        var v = l.substring(eq + 1).replace(/\s+#.*$/, "").replace(/^\s+|\s+$/g, "");
        obj[k] = v;
    }
    return obj;
}

// syncosm.cfg: the installed one, then <usb>/maps/syncosm.cfg on top
function loadConfig(appDirUrl) {
    var cfg = {};
    parseKeyValues(tryRead(appDirUrl + "syncosm.cfg"), cfg);
    var u = readFirstMaps("syncosm.cfg");
    if (u) parseKeyValues(u.text, cfg);
    return cfg;
}

// Save one setting into the first maps override that already exists, or create
// it on the first writable maps volume. This preserves unrelated user options.
function setMapsConfigValue(key, value) {
    var found = readFirstMaps("syncosm.cfg");
    var root = found ? found.root : null;
    var text = found ? found.text : "";
    if (!root) {
        for (var i = 0; i < USB_MAPS.length; i++) {
            try { write(USB_MAPS[i] + "/syncosm.cfg", ""); root = USB_MAPS[i]; break; } catch (e) {}
        }
    }
    if (!root) return false;
    var lines = text ? text.split(/\r?\n/) : [];
    var escaped = key.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
    var re = new RegExp("^\\s*" + escaped + "\\s*=.*$", "");
    var updated = false;
    for (var j = 0; j < lines.length; j++) {
        if (re.test(lines[j])) { lines[j] = key + " = " + value; updated = true; }
    }
    if (!updated) lines.push(key + " = " + value);
    try { write(root + "/syncosm.cfg", lines.join("\n") + "\n"); return true; } catch (e2) { return false; }
}

// voice/voice.cfg: the maps folder(s), then the app folder.
function readVoiceConfig(appDirUrl) {
    var paths = [];
    for (var i = 0; i < MAPS_ROOTS.length; i++) paths.push(MAPS_ROOTS[i] + "/voice/voice.cfg");
    if (appDirUrl) {
        paths.push(appDirUrl + "../voice/voice.cfg");
        paths.push(appDirUrl + "voice/voice.cfg");
    }
    for (var j = 0; j < paths.length; j++) {
        var t = tryRead(paths[j]);
        if (t && t.length) return { path: paths[j], text: t };
    }
    return null;
}

function loadVoiceConfig(appDirUrl) {
    var cfg = {};
    var f = readVoiceConfig(appDirUrl);
    if (f) parseKeyValues(f.text, cfg);
    return cfg;
}

// save one key into voice.cfg, keeping the other lines
function setVoiceConfigValue(key, value, appDirUrl) {
    var f = readVoiceConfig(appDirUrl);
    if (!f) return false;
    var lines = f.text.replace(/\r\n/g, "\n").replace(/\r/g, "\n").split("\n");
    while (lines.length && lines[lines.length - 1] === "") lines.pop();
    var escaped = key.replace(/[.*+?^${}()|[\]\\]/g, "\\$&");
    var re = new RegExp("^\\s*" + escaped + "\\s*=.*$", "");
    var updated = false;
    for (var j = 0; j < lines.length; j++) {
        if (re.test(lines[j])) { lines[j] = key + " = " + value; updated = true; }
    }
    if (!updated) lines.push(key + " = " + value);
    try { write(f.path, lines.join("\n") + "\n"); return true; } catch (e) { return false; }
}

// texts for a language: English first (the fallback), then the language;
// each from the app folder and then <usb>/maps/lang
function loadLanguage(appDirUrl, code) {
    var t = {};
    var codes = code && code !== "en" ? ["en", code] : ["en"];
    for (var i = 0; i < codes.length; i++) {
        parseKeyValues(tryRead(appDirUrl + "lang/" + codes[i] + ".txt"), t);
        var u = readFirstMaps("lang/" + codes[i] + ".txt");
        if (u) parseKeyValues(u.text, t);
    }
    return t;
}

function appendMaps(name, text, maxLines) {
    for (var i = 0; i < USB_MAPS.length; i++) {
        try {
            var path = USB_MAPS[i] + "/" + name;
            var lines = (tryRead(path) + text).split("\n");
            var limit = maxLines || 1200;
            if (lines.length > limit) lines = lines.slice(lines.length - limit);
            write(path, lines.join("\n"));
            return true;
        } catch (e) {}
    }
    return false;
}
