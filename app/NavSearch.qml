import QtQuick 2.6

// Search panel: typed text, results, keyboard. The page does the HTTP part:
// it listens to query(text) and fills `results` (syncosm /api/search answer).
Rectangle {
    id: sp
    color: "#e00b1220"
    signal query(string q)
    signal picked(var item)
    signal closed()
    signal favDelete(int i)
    signal recDelete(int i)

    property string text: ""
    property var results: []
    property bool busy: false
    property int dbState: 1                     // syncosm: 0 loading, 1 ready, -1 no .nav
    property bool keyboardShown: true
    property var tr: ({})                       // texts of the page language (lang/*.txt)
    property string langCode: "en"              // first keyboard layout
    function t(k) { var s = sp.tr[k]; return s === undefined ? k : s; }
    property string hint: t("search_hint")
    property string category: ""                // "poi_fuel": the nearest of a category are shown
    property string lastQuery: ""               // what was asked last (text or "@poi_fuel")
    property string suggest: ""                 // typed text names a category: a button for it above the results
    property var favorites: []                  // /api/fav_list items
    property bool showFav: false                // the favourites list is open
    property var recents: []                    // /api/rec_list items
    property bool showRec: false                // the recent list is open
    readonly property var categories: ["poi_fuel", "poi_charging", "poi_parking", "poi_food", "poi_hotel", "poi_shop",
                                       "poi_pharmacy", "poi_hospital", "poi_car_repair", "poi_car_wash", "poi_police"]

    function reset() { text = ""; category = ""; suggest = ""; showFav = false; showRec = false; results = []; keyboardShown = true; kb.lang = langCode === "ru" ? 0 : (langCode === "ro" ? 2 : 1); }
    function ask(q) { lastQuery = q; query(q); }
    function pickCategory(c) { text = ""; suggest = ""; category = c; results = []; keyboardShown = false; ask("@" + c); }
    function itemTitle(it) { return it.title !== "" ? it.title : (it.kind === 3 ? t(it.cls) : ""); }

    // a typed category word ("заправка", "азс") offers the category
    function plain(x) {                         // lower case, no Romanian diacritics, trimmed
        return x.toLowerCase().replace(/[ăâ]/g, "a").replace(/î/g, "i").replace(/[șş]/g, "s").replace(/[țţ]/g, "t")
                .replace(/ё/g, "е").replace(/^\s+|\s+$/g, "");
    }
    function categoryOf(txt) {
        var q = plain(txt);
        if (q.length < 3) return "";
        for (var i = 0; i < categories.length; i++) {
            var words = (t(categories[i]) + "," + t(categories[i] + "_syn")).split(",");
            for (var j = 0; j < words.length; j++) {
                var w = plain(words[j]);
                if (w.length && (w === q || (q.length >= 4 && w.indexOf(q) === 0))) return categories[i];
            }
        }
        return "";
    }

    onTextChanged: { if (text.length) { category = ""; showFav = false; showRec = false; } debounce.restart(); }
    Timer {
        id: debounce
        interval: 350
        onTriggered: {
            if (sp.text.replace(/\s+/g, "").length < 2) { sp.suggest = ""; if (sp.category === "") sp.results = []; return; }
            sp.suggest = sp.categoryOf(sp.text);
            sp.ask(sp.text);
        }
    }

    function fmtDist(m) {
        if (m === undefined) return "";
        if (m < 1000) return Math.round(m / 10) * 10 + " " + t("unit_m");
        if (m < 10000) return (m / 1000).toFixed(1) + " " + t("unit_km");
        return Math.round(m / 1000) + " " + t("unit_km");
    }

    // input line
    Rectangle {
        id: bar
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: parent.top
        anchors.margins: 8
        height: 52
        radius: 12
        color: "#cc1e293b"
        border.color: "#552f7cf6"

        Rectangle {                              // back
            id: back
            width: 52; height: 52; radius: 12
            color: backArea.pressed ? "#33ffffff" : "transparent"
            Icon { anchors.centerIn: parent; width: 30; height: 30; name: "back" }
            MouseArea { id: backArea; anchors.fill: parent; onClicked: sp.closed() }
        }
        Text {
            id: field
            anchors.left: back.right
            anchors.right: clear.left
            anchors.verticalCenter: parent.verticalCenter
            anchors.leftMargin: 6
            elide: Text.ElideLeft
            font.pixelSize: 24
            color: sp.text.length ? "white" : "#80ffffff"
            text: sp.text.length ? sp.text + (cursor.on ? "|" : " ") :
                  (sp.showFav ? sp.t("favorites") : (sp.showRec ? sp.t("recent") : (sp.category !== "" ? sp.t(sp.category) : sp.hint)))
            Timer { id: cursor; property bool on: true; interval: 500; repeat: true; running: sp.visible; onTriggered: on = !on }
            MouseArea { anchors.fill: parent; onClicked: sp.keyboardShown = true }
        }
        Rectangle {                              // clear
            id: clear
            anchors.right: parent.right
            width: 52; height: 52; radius: 12
            visible: sp.text.length > 0 || sp.category !== "" || sp.showFav || sp.showRec
            color: clearArea.pressed ? "#33ffffff" : "transparent"
            Icon { anchors.centerIn: parent; width: 26; height: 26; name: "close"; color: "#c0ffffff" }
            MouseArea { id: clearArea; anchors.fill: parent; onClicked: { sp.text = ""; sp.category = ""; sp.showFav = false; sp.showRec = false; sp.results = []; } }
        }
    }

    // results
    ListView {
        id: list
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.top: bar.bottom
        anchors.bottom: sp.keyboardShown ? kb.top : parent.bottom
        anchors.margins: 8
        visible: !sp.showFav && !sp.showRec
        clip: true
        spacing: 4
        model: sp.results
        header: Item {                           // "the nearest fuel" when the text names a category
            width: list.width
            height: sp.suggest !== "" && sp.text.length ? 60 : 0
            visible: height > 0
            Rectangle {
                width: parent.width
                height: 56
                radius: 10
                color: sa.pressed ? "#cc2563eb" : "#cc1d4ed8"
                PoiIcon {
                    id: sic
                    anchors.left: parent.left
                    anchors.leftMargin: 11
                    anchors.verticalCenter: parent.verticalCenter
                    width: 28; height: 28
                    cls: sp.suggest
                }
                Text {
                    anchors.left: sic.right
                    anchors.right: parent.right
                    anchors.leftMargin: 8
                    anchors.verticalCenter: parent.verticalCenter
                    text: sp.t("poi_nearest") + ": " + sp.t(sp.suggest)
                    color: "white"
                    font.pixelSize: 20
                    elide: Text.ElideRight
                }
                MouseArea { id: sa; anchors.fill: parent; onClicked: sp.pickCategory(sp.suggest) }
            }
        }
        delegate: Rectangle {
            width: list.width
            height: 56
            radius: 10
            color: ra.pressed ? "#cc2563eb" : "#99223047"
            Icon {                               // kind marker: town, street, house
                id: mark
                anchors.left: parent.left
                anchors.leftMargin: 12
                anchors.verticalCenter: parent.verticalCenter
                width: 26; height: 26
                visible: modelData.kind !== 3
                name: modelData.kind === 0 ? "town" : (modelData.kind === 2 ? "house" : "street")
                color: modelData.kind === 0 ? "#fbbf24" : "#7cb7ff"
            }
            PoiIcon {                            // POI: its category
                anchors.centerIn: mark
                width: 28; height: 28
                visible: modelData.kind === 3
                cls: modelData.cls !== undefined ? modelData.cls : ""
            }
            Column {
                anchors.left: mark.right
                anchors.right: dist.left
                anchors.leftMargin: 6
                anchors.verticalCenter: parent.verticalCenter
                Text {
                    width: parent.width
                    text: sp.itemTitle(modelData)
                    color: "white"
                    font.pixelSize: 20
                    elide: Text.ElideRight
                }
                Text {
                    width: parent.width
                    visible: text !== ""
                    text: modelData.kind === 3 && modelData.title !== "" ? sp.t(modelData.cls) + (modelData.sub !== "" ? " · " + modelData.sub : "") : modelData.sub
                    color: "#a0b4c8"
                    font.pixelSize: 15
                    elide: Text.ElideRight
                }
            }
            Text {
                id: dist
                anchors.right: parent.right
                anchors.rightMargin: 12
                anchors.verticalCenter: parent.verticalCenter
                text: sp.fmtDist(modelData.dist_m)
                color: "#a0b4c8"
                font.pixelSize: 16
            }
            MouseArea {
                id: ra
                anchors.fill: parent
                onClicked: sp.picked({ kind: modelData.kind, lat: modelData.lat, lon: modelData.lon,
                                       title: sp.itemTitle(modelData), sub: modelData.sub })
            }
        }
        onMovementStarted: sp.keyboardShown = false
    }
    // nothing typed: the categories (nearest fuel, parking, ...)
    Flickable {
        id: cats
        anchors.fill: list
        visible: sp.text.length === 0 && sp.category === "" && !sp.showFav && !sp.showRec && sp.dbState === 1
        contentHeight: catCol.height
        clip: true
        onMovementStarted: sp.keyboardShown = false
        Column {
        id: catCol
        width: cats.width
        spacing: 8
        Row {                                    // favourites + recent side by side
            width: catCol.width
            spacing: 8
            Rectangle {                          // the favourites
                width: (parent.width - parent.spacing) / 2
                height: 54
                radius: 10
                color: fa.pressed ? "#cc2563eb" : "#99223047"
                border.color: "#66fbbf24"
                Icon {
                    id: fic
                    anchors.left: parent.left
                    anchors.leftMargin: 12
                    anchors.verticalCenter: parent.verticalCenter
                    width: 28; height: 28
                    name: "star_full"
                    color: "#fbbf24"
                }
                Text {
                    anchors.left: fic.right
                    anchors.right: parent.right
                    anchors.leftMargin: 8
                    anchors.rightMargin: 6
                    anchors.verticalCenter: parent.verticalCenter
                    text: sp.t("favorites") + " (" + sp.favorites.length + ")"
                    color: "white"
                    font.pixelSize: 19
                    elide: Text.ElideRight
                }
                MouseArea { id: fa; anchors.fill: parent; onClicked: { sp.showFav = true; sp.showRec = false; sp.keyboardShown = false; } }
            }
            Rectangle {                          // recent search results
                width: (parent.width - parent.spacing) / 2
                height: 54
                radius: 10
                color: rca.pressed ? "#cc2563eb" : "#99223047"
                border.color: "#6660a5fa"
                PoiIcon {
                    id: ric
                    anchors.left: parent.left
                    anchors.leftMargin: 12
                    anchors.verticalCenter: parent.verticalCenter
                    width: 28; height: 28
                    cls: "recent"
                }
                Text {
                    anchors.left: ric.right
                    anchors.right: parent.right
                    anchors.leftMargin: 8
                    anchors.rightMargin: 6
                    anchors.verticalCenter: parent.verticalCenter
                    text: sp.t("recent") + " (" + sp.recents.length + ")"
                    color: "white"
                    font.pixelSize: 19
                    elide: Text.ElideRight
                }
                MouseArea { id: rca; anchors.fill: parent; onClicked: { sp.showRec = true; sp.showFav = false; sp.keyboardShown = false; } }
            }
        }
        Grid {
            id: catGrid
            width: cats.width
            columns: Math.max(2, Math.floor(cats.width / 230))
            spacing: 6
            Repeater {
                model: sp.categories
                delegate: Rectangle {
                    width: (catGrid.width - (catGrid.columns - 1) * catGrid.spacing) / catGrid.columns
                    height: 54
                    radius: 10
                    color: ca.pressed ? "#cc2563eb" : "#99223047"
                    PoiIcon {
                        id: cic
                        anchors.left: parent.left
                        anchors.leftMargin: 10
                        anchors.verticalCenter: parent.verticalCenter
                        width: 32; height: 32
                        cls: modelData
                    }
                    Text {
                        anchors.left: cic.right
                        anchors.right: parent.right
                        anchors.leftMargin: 10
                        anchors.verticalCenter: parent.verticalCenter
                        text: sp.t(modelData)
                        color: "white"
                        font.pixelSize: 19
                        elide: Text.ElideRight
                    }
                    MouseArea { id: ca; anchors.fill: parent; onClicked: sp.pickCategory(modelData) }
                }
            }
        }
        }
    }

    // favourites & recent: tap to show, cross to delete
    ListView {
        id: favList
        anchors.fill: list
        visible: sp.showFav || sp.showRec
        clip: true
        spacing: 4
        model: sp.showFav ? sp.favorites : sp.recents
        onMovementStarted: sp.keyboardShown = false
        delegate: Rectangle {
            width: favList.width
            height: 56
            radius: 10
            color: fra.pressed ? "#cc2563eb" : "#99223047"
            Icon {
                id: fmark
                anchors.left: parent.left
                anchors.leftMargin: 12
                anchors.verticalCenter: parent.verticalCenter
                width: 26; height: 26
                visible: sp.showFav
                name: "star_full"
                color: "#fbbf24"
            }
            PoiIcon {
                anchors.centerIn: fmark
                width: 26; height: 26
                visible: sp.showRec
                cls: "recent"
            }
            Column {
                anchors.left: fmark.right
                anchors.right: fdist.left
                anchors.leftMargin: 8
                anchors.verticalCenter: parent.verticalCenter
                Text {
                    width: parent.width
                    text: modelData.title !== "" ? modelData.title : sp.t("point_on_map")
                    color: "white"
                    font.pixelSize: 20
                    elide: Text.ElideRight
                }
                Text {
                    width: parent.width
                    visible: text !== ""
                    text: modelData.sub
                    color: "#a0b4c8"
                    font.pixelSize: 15
                    elide: Text.ElideRight
                }
            }
            Text {
                id: fdist
                anchors.right: fdel.left
                anchors.rightMargin: 6
                anchors.verticalCenter: parent.verticalCenter
                text: sp.fmtDist(modelData.dist_m)
                color: "#a0b4c8"
                font.pixelSize: 16
            }
            MouseArea {
                id: fra
                anchors.fill: parent
                onClicked: sp.picked({ kind: sp.showFav ? 4 : 5, lat: modelData.lat, lon: modelData.lon,
                                       title: modelData.title, sub: modelData.sub })
            }
            Rectangle {                          // delete (above the row's MouseArea)
                id: fdel
                anchors.right: parent.right
                anchors.rightMargin: 4
                anchors.verticalCenter: parent.verticalCenter
                width: 48; height: 48; radius: 24
                color: fda.pressed ? "#55dc2626" : "transparent"
                Icon { anchors.centerIn: parent; width: 22; height: 22; name: "close"; color: "#ff8a80" }
                MouseArea { id: fda; anchors.fill: parent; onClicked: sp.showFav ? sp.favDelete(modelData.i) : sp.recDelete(modelData.i) }
            }
        }
    }
    Text {
        anchors.centerIn: list
        visible: (sp.showFav && sp.favorites.length === 0) || (sp.showRec && sp.recents.length === 0) ||
                 (sp.results.length === 0 && !cats.visible && !sp.showFav && !sp.showRec && !(sp.suggest !== "" && sp.text.length))
        color: "#80ffffff"
        font.pixelSize: 18
        text: sp.showFav ? sp.t("fav_empty") :
              sp.showRec ? sp.t("recent_empty") :
              sp.dbState === 0 ? sp.t("search_loading") :
              sp.dbState < 0 ? sp.t("search_no_nav") :
              sp.busy ? sp.t("searching") : (sp.text.replace(/\s+/g, "").length >= 2 || sp.category !== "" ? sp.t("nothing_found") : "")
    }

    NavKeyboard {
        id: kb
        visible: sp.keyboardShown
        anchors.left: parent.left
        anchors.right: parent.right
        anchors.bottom: parent.bottom
        anchors.margins: 8
        height: Math.min(250, parent.height * 0.55)
        onTyped: sp.text += t
        onBackspace: if (sp.text.length) sp.text = sp.text.substring(0, sp.text.length - 1)
        onDone: sp.keyboardShown = false
        doneText: sp.t("kb_hide")
    }
}
