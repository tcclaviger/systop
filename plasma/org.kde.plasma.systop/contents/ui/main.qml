import QtQuick
import QtQuick.Layouts
import org.kde.plasma.plasmoid
import org.kde.plasma.core as PlasmaCore
import org.kde.plasma.components as PC3
import org.kde.plasma.plasma5support as P5Support
import org.kde.kirigami as Kirigami

PlasmoidItem {
    id: root

    // Latest snapshot from systopd, or null.
    property var snap: null
    property string error: ""
    property double lastTs: 0

    readonly property string socketPath: Plasmoid.configuration.socketPath || "/run/systop/systop.sock"

    // systopd hands out one JSON object per connection and closes it. QML has
    // no unix-socket client, so a tiny python3 reader does the connect.
    readonly property string readCmd:
        "python3 -c 'import socket,sys\n"
        + "s=socket.socket(socket.AF_UNIX);s.settimeout(2);s.connect(sys.argv[1])\n"
        + "sys.stdout.write(s.makefile().read())' " + shq(socketPath)

    function shq(s) { return "'" + String(s).replace(/'/g, "'\\''") + "'" }

    function fmtBytes(b) {
        const u = ["B", "KiB", "MiB", "GiB", "TiB"];
        let i = 0;
        while (b >= 1024 && i < u.length - 1) { b /= 1024; i++; }
        return (i ? b.toFixed(1) : b) + " " + u[i];
    }
    function fmtBits(bps) {
        const u = ["b/s", "Kb/s", "Mb/s", "Gb/s"];
        let i = 0;
        while (bps >= 1000 && i < u.length - 1) { bps /= 1000; i++; }
        return (i ? bps.toFixed(1) : bps) + " " + u[i];
    }
    // A sensor named in `absent` reads 0 but means "not there": show a dash.
    function sensor(card, key, suffix) {
        if (!card || (card.absent && card.absent.indexOf(key) >= 0) || card[key] === undefined)
            return "-";
        return card[key] + suffix;
    }
    function wantIface(name) {
        const f = (Plasmoid.configuration.interfaces || "").trim();
        if (!f) return true;
        return f.split(/[ ,]+/).indexOf(name) >= 0;
    }

    P5Support.DataSource {
        id: exec
        engine: "executable"
        connectedSources: []
        onNewData: (source, data) => {
            disconnectSource(source);
            if (data["exit code"] !== 0) {
                const err = String(data.stderr || "");
                if (err.indexOf("FileNotFoundError") >= 0 || err.indexOf("ConnectionRefused") >= 0)
                    root.error = i18n("systopd is not running (%1)", root.socketPath);
                else if (err.indexOf("PermissionError") >= 0)
                    root.error = i18n("No access to %1 — add your user to the 'adm' group", root.socketPath);
                else
                    root.error = err.trim().split("\n").pop() || i18n("Collector read failed");
                root.snap = null;
                return;
            }
            try {
                const d = JSON.parse(data.stdout);
                root.error = "";
                root.lastTs = d.timestamp_ms || 0;
                root.snap = d;
            } catch (e) {
                root.error = i18n("Bad JSON from collector");
            }
        }
    }

    Timer {
        interval: Math.max(250, Plasmoid.configuration.intervalMs)
        running: true
        repeat: true
        triggeredOnStart: true
        onTriggered: if (exec.connectedSources.length === 0) exec.connectSource(root.readCmd)
    }

    readonly property var cpu: snap ? snap.cpu : null
    readonly property var mem: snap ? snap.memory : null
    readonly property var gpus: snap ? snap.gpu : []
    readonly property var power: snap ? snap.power : null
    readonly property var nets: snap && Plasmoid.configuration.showNetwork
        ? snap.network.filter(n => wantIface(n.name)) : []

    Plasmoid.icon: "utilities-system-monitor"
    toolTipMainText: "systop"
    toolTipSubText: error ? error
        : snap ? i18n("CPU %1%  RAM %2%%3", cpu.avg_busy, mem.percent,
                      gpus.length ? i18n("  GPU %1%", gpus[0].usage) : "")
        : i18n("Waiting for systopd…")

    // On the desktop show the full view; in a panel, a compact readout.
    preferredRepresentation: Plasmoid.formFactor === PlasmaCore.Types.Planar
        ? fullRepresentation : compactRepresentation

    compactRepresentation: MouseArea {
        Layout.minimumWidth: compactRow.implicitWidth
        onClicked: root.expanded = !root.expanded
        RowLayout {
            id: compactRow
            anchors.centerIn: parent
            spacing: Kirigami.Units.smallSpacing
            Kirigami.Icon {
                source: "utilities-system-monitor"
                Layout.preferredWidth: Kirigami.Units.iconSizes.small
                Layout.preferredHeight: Kirigami.Units.iconSizes.small
                visible: !root.snap
            }
            PC3.Label {
                visible: !!root.snap
                font.features: { "tnum": 1 }
                text: root.snap
                    ? "C " + root.cpu.avg_busy + "%  M " + root.mem.percent + "%"
                      + (root.gpus.length ? "  G " + root.gpus[0].usage + "%" : "")
                    : ""
            }
        }
    }

    fullRepresentation: Item {
        Layout.minimumWidth: Kirigami.Units.gridUnit * 18
        Layout.minimumHeight: Kirigami.Units.gridUnit * 10
        Layout.preferredWidth: Kirigami.Units.gridUnit * 24
        Layout.preferredHeight: Math.min(content.implicitHeight, Kirigami.Units.gridUnit * 40)

        PC3.Label {
            anchors.centerIn: parent
            width: parent.width - Kirigami.Units.largeSpacing * 2
            visible: !root.snap
            wrapMode: Text.WordWrap
            horizontalAlignment: Text.AlignHCenter
            text: root.error || i18n("Waiting for systopd…")
        }

        PC3.ScrollView {
            id: scroller
            anchors.fill: parent
            visible: !!root.snap
            PC3.ScrollBar.horizontal.policy: PC3.ScrollBar.AlwaysOff

        ColumnLayout {
            id: content
            width: scroller.availableWidth
            spacing: Kirigami.Units.smallSpacing

            // ---- CPU
            Kirigami.Heading {
                level: 5
                text: root.cpu
                    ? i18n("CPU · %1C/%2T · %3 MHz · %4 · %5", root.cpu.core_count, root.cpu.thread_count,
                           root.cpu.avg_mhz,
                           root.cpu.pkg_temp ? root.cpu.pkg_temp + " °C" : "-",
                           root.power && root.power.available ? root.power.pkg_watt.toFixed(1) + " W" : "- W")
                    : "CPU"
            }
            Bar {
                Layout.fillWidth: true
                label: i18n("Busy")
                percent: root.cpu ? root.cpu.avg_busy : -1
                text: root.cpu ? root.cpu.avg_busy + " %" : "-"
            }
            Item {
                id: coreBox
                Layout.fillWidth: true
                Layout.preferredHeight: Kirigami.Units.gridUnit * 1.2
                visible: Plasmoid.configuration.showCores && !!root.cpu
                readonly property int n: root.cpu ? root.cpu.cores.length : 0
                readonly property real cellWidth:
                    n > 0 ? Math.max(2, (width - coreRow.spacing * (n - 1)) / n) : 0
                Row {
                    id: coreRow
                    spacing: 1
                    Repeater {
                        model: root.cpu ? root.cpu.cores.length : 0
                        Rectangle {
                            required property int index
                            readonly property var modelData: root.cpu.cores[index] || ({})
                            width: coreBox.cellWidth
                            height: Kirigami.Units.gridUnit * 1.2
                            color: Qt.alpha(Kirigami.Theme.textColor, 0.15)
                            Rectangle {
                                anchors.bottom: parent.bottom
                                width: parent.width
                                height: parent.height * Math.min(100, modelData.busy_percent) / 100
                                color: modelData.busy_percent >= 90 ? Kirigami.Theme.negativeTextColor
                                     : Kirigami.Theme.highlightColor
                            }
                        }
                    }
                }
            }
            PC3.Label {
                Layout.fillWidth: true
                visible: !!root.cpu && root.cpu.zones.length > 0
                opacity: 0.8
                wrapMode: Text.WordWrap
                text: root.cpu ? root.cpu.zones.map(z => z.label + " " + z.celsius + "°").join("  ") : ""
            }

            // ---- GPU
            Repeater {
                model: root.gpus.length
                ColumnLayout {
                    required property int index
                    readonly property var modelData: root.gpus[index] || ({})
                    Layout.fillWidth: true
                    spacing: Kirigami.Units.smallSpacing
                    Kirigami.Heading {
                        level: 5
                        Layout.fillWidth: true
                        elide: Text.ElideRight
                        text: "GPU" + modelData.index
                              + (modelData.integrated ? " · iGPU" : "")
                              + (modelData.name ? " · " + modelData.name : "")
                    }
                    Bar {
                        Layout.fillWidth: true
                        label: i18n("Busy")
                        percent: modelData.usage
                        text: modelData.usage + " %"
                    }
                    // A display iGPU reports only its firmware carve-out as
                    // VRAM and spills into GTT (system RAM) beyond it, so a
                    // full carve-out is normal, not a shortage. Show the
                    // total it holds against what it may address instead.
                    readonly property bool spills: !!modelData.integrated
                                                   && modelData.mem_model !== "unified"
                    readonly property real memUsed: spills
                        ? modelData.vram_used_bytes + modelData.gtt_used_bytes
                        : modelData.pool_used_bytes
                    readonly property real memTotal: spills
                        ? modelData.gtt_total_bytes : modelData.pool_total_bytes
                    Bar {
                        Layout.fillWidth: true
                        label: parent.spills ? i18n("Mem") : (modelData.mem_label || "VRAM")
                        percent: parent.memTotal > 0 ? 100 * parent.memUsed / parent.memTotal : -1
                        warn: !parent.spills
                        text: fmtBytes(parent.memUsed) + " / " + fmtBytes(parent.memTotal)
                    }
                    PC3.Label {
                        Layout.fillWidth: true
                        visible: parent.spills
                        opacity: 0.6
                        font: Kirigami.Theme.smallFont
                        text: i18n("carve-out %1 / %2 + GTT %3",
                                   fmtBytes(modelData.vram_used_bytes),
                                   fmtBytes(modelData.vram_total_bytes),
                                   fmtBytes(modelData.gtt_used_bytes))
                    }
                    PC3.Label {
                        Layout.fillWidth: true
                        opacity: 0.8
                        wrapMode: Text.WordWrap
                        // Sensors the card lacks are left out, not dashed.
                        text: {
                            const g = modelData, parts = [];
                            const has = k => sensor(g, k, "") !== "-";
                            if (has("temp_edge")) parts.push("edge " + g.temp_edge + "°");
                            if (has("temp_junction")) parts.push("jct " + g.temp_junction + "°");
                            if (has("temp_mem")) parts.push("mem " + g.temp_mem + "°");
                            if (has("power_avg_w"))
                                parts.push(g.power_avg_w + (has("power_cap_w") ? "/" + g.power_cap_w : "") + " W");
                            if (has("sclk_mhz")) parts.push(g.sclk_mhz + " MHz");
                            if (has("fan_rpm")) parts.push("fan " + g.fan_rpm + " rpm");
                            return parts.join("  ");
                        }
                    }
                }
            }

            // ---- Memory
            Kirigami.Heading { level: 5; text: i18n("Memory") }
            Bar {
                Layout.fillWidth: true
                label: "RAM"
                percent: root.mem ? root.mem.percent : -1
                text: root.mem ? fmtBytes(root.mem.used_kb * 1024) + " / " + fmtBytes(root.mem.total_kb * 1024) : "-"
            }
            Bar {
                Layout.fillWidth: true
                visible: !!root.mem && root.mem.swap_total_kb > 0
                label: "Swap"
                percent: root.mem && root.mem.swap_total_kb ? 100 * root.mem.swap_used_kb / root.mem.swap_total_kb : -1
                text: root.mem ? fmtBytes(root.mem.swap_used_kb * 1024) + " / " + fmtBytes(root.mem.swap_total_kb * 1024) : "-"
            }

            // ---- Network
            Kirigami.Heading {
                level: 5
                visible: Plasmoid.configuration.showNetwork && netRepeater.count > 0
                text: i18n("Network")
            }
            Repeater {
                id: netRepeater
                model: root.nets.length
                RowLayout {
                    required property int index
                    readonly property var modelData: root.nets[index] || ({})
                    Layout.fillWidth: true
                    PC3.Label {
                        text: modelData.name
                        Layout.fillWidth: true
                        elide: Text.ElideRight
                        opacity: 0.8
                    }
                    PC3.Label {
                        font.features: { "tnum": 1 }
                        text: "↓ " + fmtBits(modelData.rx_bps) + "   ↑ " + fmtBits(modelData.tx_bps)
                    }
                }
            }

        }
        }
    }
}
