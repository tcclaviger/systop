import QtQuick
import QtQuick.Layouts
import org.kde.kirigami as Kirigami
import org.kde.plasma.components as PC3

// One labelled meter: "LABEL [=====     ] text"
RowLayout {
    id: bar
    property string label
    property real percent: 0          // 0..100; < 0 means "no reading"
    property string text
    property bool warn: true          // false: never turn amber/red
    property int labelWidth: Kirigami.Units.gridUnit * 3

    spacing: Kirigami.Units.smallSpacing

    PC3.Label {
        text: bar.label
        Layout.preferredWidth: bar.labelWidth
        elide: Text.ElideRight
        opacity: 0.8
    }
    Rectangle {
        Layout.fillWidth: true
        Layout.preferredHeight: Kirigami.Units.smallSpacing * 2
        radius: height / 2
        color: Qt.alpha(Kirigami.Theme.textColor, 0.15)
        Rectangle {
            visible: bar.percent >= 0
            width: parent.width * Math.max(0, Math.min(100, bar.percent)) / 100
            height: parent.height
            radius: parent.radius
            color: bar.warn && bar.percent >= 90 ? Kirigami.Theme.negativeTextColor
                 : bar.warn && bar.percent >= 70 ? Kirigami.Theme.neutralTextColor
                 : Kirigami.Theme.highlightColor
            Behavior on width { NumberAnimation { duration: Kirigami.Units.shortDuration } }
        }
    }
    PC3.Label {
        text: bar.text
        Layout.minimumWidth: Kirigami.Units.gridUnit * 7
        horizontalAlignment: Text.AlignRight
        font.features: { "tnum": 1 }
    }
}
