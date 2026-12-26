import QtQuick 2.6

// On-screen keyboard: Russian, English, Romanian. Emits typed(text),
// backspace() and done(). Keys are drawn in the app's dark, semi-transparent
// style.
Item {
    id: kb
    signal typed(string t)
    signal backspace()
    signal done()

    property int lang: 0                        // 0 ru, 1 en, 2 ro
    property string doneText: "Done"
    property var langNames: ["RU", "EN", "RO"]
    property var layouts: [
        ["1234567890", "йцукенгшщзх", "фывапролджэ", "ячсмитьбюъ"],
        ["1234567890", "qwertyuiop", "asdfghjkl-", "zxcvbnm,."],
        ["1234567890", "qwertyuiopă", "asdfghjklșț", "zxcvbnmâî-"]
    ]
    property real gap: 5
    property real keyH: (height - 4 * gap) / 5
    property color keyColor: "#cc1e293b"
    property color keyDown: "#cc2563eb"

    Column {
        anchors.fill: parent
        spacing: kb.gap

        Repeater {
            model: 4
            Row {
                id: row
                property string keys: kb.layouts[kb.lang][index]
                property bool last: index === 3
                spacing: kb.gap
                anchors.horizontalCenter: parent.horizontalCenter
                // the letter rows share one key width so they line up
                property real keyW: Math.min((kb.width - 11 * kb.gap) / 12, 70)

                Repeater {
                    model: row.keys.length
                    Rectangle {
                        width: row.keyW
                        height: kb.keyH
                        radius: 8
                        color: ka.pressed ? kb.keyDown : kb.keyColor
                        border.color: "#40ffffff"
                        Text {
                            anchors.centerIn: parent
                            text: row.keys.charAt(index)
                            color: "white"
                            font.pixelSize: Math.round(kb.keyH * 0.5)
                        }
                        MouseArea {
                            id: ka
                            anchors.fill: parent
                            onClicked: kb.typed(row.keys.charAt(index))
                        }
                    }
                }
                // backspace at the end of the last letter row
                Rectangle {
                    visible: row.last
                    width: row.keyW * 1.6
                    height: kb.keyH
                    radius: 8
                    color: bs.pressed ? kb.keyDown : kb.keyColor
                    border.color: "#40ffffff"
                    Icon {
                        anchors.centerIn: parent
                        width: Math.round(kb.keyH * 0.62); height: width
                        name: "backspace"
                    }
                    MouseArea {
                        id: bs
                        anchors.fill: parent
                        onClicked: kb.backspace()
                        onPressAndHold: repeatTimer.start()
                        onReleased: repeatTimer.stop()
                    }
                    Timer {
                        id: repeatTimer
                        interval: 90
                        repeat: true
                        onTriggered: kb.backspace()
                    }
                }
            }
        }

        // bottom row: language, space, done
        Row {
            spacing: kb.gap
            anchors.horizontalCenter: parent.horizontalCenter
            property real unit: Math.min((kb.width - 11 * kb.gap) / 12, 70)
            Rectangle {
                width: parent.unit * 1.8
                height: kb.keyH
                radius: 8
                color: la.pressed ? kb.keyDown : "#cc0f3d7a"
                border.color: "#40ffffff"
                Text {
                    anchors.centerIn: parent
                    text: kb.langNames[kb.lang]
                    color: "white"
                    font.pixelSize: Math.round(kb.keyH * 0.42)
                    font.bold: true
                }
                MouseArea {
                    id: la
                    anchors.fill: parent
                    onClicked: kb.lang = (kb.lang + 1) % 3
                }
            }
            Rectangle {
                width: parent.unit * 7
                height: kb.keyH
                radius: 8
                color: sp.pressed ? kb.keyDown : kb.keyColor
                border.color: "#40ffffff"
                Text {
                    anchors.centerIn: parent
                    text: kb.lang === 0 ? "пробел" : (kb.lang === 2 ? "spațiu" : "space")
                    color: "#b0ffffff"
                    font.pixelSize: Math.round(kb.keyH * 0.36)
                }
                MouseArea {
                    id: sp
                    anchors.fill: parent
                    onClicked: kb.typed(" ")
                }
            }
            Rectangle {
                width: parent.unit * 2.4
                height: kb.keyH
                radius: 8
                color: dn.pressed ? "#cc1d4ed8" : "#cc2563eb"
                Text {
                    anchors.centerIn: parent
                    text: kb.doneText
                    color: "white"
                    font.pixelSize: Math.round(kb.keyH * 0.38)
                    font.bold: true
                }
                MouseArea {
                    id: dn
                    anchors.fill: parent
                    onClicked: kb.done()
                }
            }
        }
    }
}
