import QtQuick
import QtQuick.Controls as QQC2
import org.kde.kirigami as Kirigami
import org.kde.kcmutils as KCM

KCM.SimpleKCM {
    property alias cfg_socketPath: socketPath.text
    property alias cfg_intervalMs: intervalMs.value
    property alias cfg_showCores: showCores.checked
    property alias cfg_showNetwork: showNetwork.checked
    property alias cfg_interfaces: interfaces.text

    Kirigami.FormLayout {
        QQC2.TextField {
            id: socketPath
            Kirigami.FormData.label: i18n("Collector socket:")
            placeholderText: "/run/systop/systop.sock"
        }
        QQC2.SpinBox {
            id: intervalMs
            Kirigami.FormData.label: i18n("Refresh (ms):")
            from: 250
            to: 60000
            stepSize: 250
        }
        QQC2.CheckBox {
            id: showCores
            Kirigami.FormData.label: i18n("Show:")
            text: i18n("Per-core CPU bars")
        }
        QQC2.CheckBox {
            id: showNetwork
            text: i18n("Network interfaces")
        }
        QQC2.TextField {
            id: interfaces
            Kirigami.FormData.label: i18n("Interfaces:")
            placeholderText: i18n("all (comma-separated to filter)")
        }
    }
}
