// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Layouts
import org.kde.kcmutils as KCM
import org.kde.kirigami as Kirigami

KCM.SimpleKCM {
    id: page
    implicitWidth: Kirigami.Units.gridUnit * 36
    implicitHeight: Kirigami.Units.gridUnit * 30

    component Field: RowLayout {
        id: row
        required property var modelData
        Layout.fillWidth: true
        spacing: Kirigami.Units.largeSpacing

        Controls.Label {
            Layout.preferredWidth: Math.min(page.width * 0.32, Kirigami.Units.gridUnit * 12)
            Layout.alignment: Qt.AlignTop
            visible: text.length > 0
            text: row.modelData.label
            textFormat: Text.PlainText
            font.weight: Font.Medium
            wrapMode: Text.Wrap
            Accessible.ignored: true
        }
        Controls.Label {
            Layout.fillWidth: true
            text: row.modelData.value
            textFormat: Text.PlainText
            wrapMode: Text.Wrap
            Accessible.name: (row.modelData.label + " " + text).trim()
        }
    }

    Shortcut {
        sequence: "PgDown"
        enabled: page.visible && page.flickable.contentHeight > page.flickable.height
        onActivated: page.flickable.contentY = Math.min(page.flickable.contentHeight - page.flickable.height,
                                                       page.flickable.contentY + page.flickable.height * 0.9)
    }
    Shortcut {
        sequence: "PgUp"
        enabled: page.visible && page.flickable.contentHeight > page.flickable.height
        onActivated: page.flickable.contentY = Math.max(0, page.flickable.contentY - page.flickable.height * 0.9)
    }

    actions: [
        Kirigami.Action {
            text: i18nd("plasma-system-extensions", "Refresh")
            icon.name: "view-refresh"
            displayHint: Kirigami.DisplayHint.IconOnly
            shortcut: StandardKey.Refresh
            enabled: !kcm.busy && !kcm.needsSave
            onTriggered: kcm.refresh()
        },
        Kirigami.Action {
            objectName: "checkAsAdministrator"
            text: i18nd("plasma-system-extensions", "Check as Administrator…")
            icon.name: "dialog-password"
            displayHint: kcm.editable && page.width < Kirigami.Units.gridUnit * 32
                ? Kirigami.DisplayHint.IconOnly : Kirigami.DisplayHint.NoPreference
            enabled: !kcm.busy && !kcm.needsSave
            onTriggered: kcm.inspectSystem()
        },
        Kirigami.Action {
            id: enable
            objectName: "enableAction"
            visible: kcm.editable && !(kcm.sleepPage && kcm.setup.hibernation?.unknown)
            enabled: !kcm.busy && !!editor.item?.canToggle
            text: kcm.sleepPage ? i18nd("plasma-system-extensions", "Enable hibernation")
                : editor.item?.advanced ? i18nd("plasma-system-extensions", "Use this area now")
                : i18nd("plasma-system-extensions", "Enable swap")
            displayHint: Kirigami.DisplayHint.KeepVisible
            onTriggered: editor.item.toggle(!(editor.item.headerChecked ?? editor.item.enabledNow))
            displayComponent: Controls.Switch {
                objectName: "enableSwap"
                text: enable.text
                checked: !!(editor.item?.headerChecked ?? editor.item?.enabledNow)
                enabled: enable.enabled
                onToggled: editor.item.toggle(checked)
            }
        }
    ]

    ColumnLayout {
        spacing: Kirigami.Units.largeSpacing

        Controls.BusyIndicator {
            Layout.alignment: Qt.AlignHCenter
            running: kcm.busy
            visible: running
            Accessible.name: i18nd("plasma-system-extensions", "Reading system information")
        }

        Kirigami.InlineMessage {
            Layout.fillWidth: true
            visible: kcm.accessError.length > 0
            type: Kirigami.MessageType.Warning
            text: kcm.accessError
        }
        Kirigami.InlineMessage {
            Layout.fillWidth: true
            visible: kcm.privileged
            text: i18nd("plasma-system-extensions", "Showing administrator results. Choose Refresh to check again with your own permissions.")
        }

        Loader {
            id: editor
            active: kcm.editable
            visible: active
            Layout.fillWidth: true
            source: kcm.sleepPage ? "SleepSettings.qml" : "SwapSettings.qml"
        }

        Repeater {
            model: !editor.item || editor.item.overview ? kcm.sections : []
            delegate: ColumnLayout {
                id: group
                property alias expanded: details.checked
                objectName: group.modelData.registers ? "tpmDevice"
                    : group.modelData.details ? (kcm.editable ? "systemDetails" : "encryptedVolume") : ""
                required property var modelData
                required property int index
                Layout.fillWidth: true
                spacing: Kirigami.Units.smallSpacing

                Kirigami.Separator {
                    Layout.fillWidth: true
                    visible: group.index > 0
                }
                RowLayout {
                    Layout.fillWidth: true
                    Kirigami.Icon {
                        source: group.modelData.icon
                        implicitWidth: Kirigami.Units.iconSizes.smallMedium
                        implicitHeight: implicitWidth
                        Accessible.ignored: true
                    }
                    Kirigami.Heading {
                        level: 3
                        activeFocusOnTab: true
                        onActiveFocusChanged: if (activeFocus) page.ensureVisible(group, 0, 0)
                        color: activeFocus ? Kirigami.Theme.highlightColor : Kirigami.Theme.textColor
                        text: group.modelData.title
                        textFormat: Text.PlainText
                        wrapMode: Text.Wrap
                        Layout.fillWidth: true
                    }
                }
                Repeater {
                    model: group.modelData.rows
                    delegate: Field {}
                }
                Repeater {
                    model: group.modelData.drives ?? []
                    delegate: RowLayout {
                        id: drive
                        required property var modelData
                        Layout.fillWidth: true
                        Controls.Button {
                            objectName: "driveUnlock"
                            icon.name: "dialog-password"
                            display: page.width < Kirigami.Units.gridUnit * 24 ? Controls.AbstractButton.TextOnly : Controls.AbstractButton.TextBesideIcon
                            text: i18nd("plasma-system-extensions", "TPM unlock…")
                            Accessible.name: drive.modelData.systemDrive
                                ? i18nd("plasma-system-extensions", "TPM unlock for system drive %1…", drive.modelData.title)
                                : i18nd("plasma-system-extensions", "TPM unlock for %1…", drive.modelData.title)
                            Accessible.description: drive.modelData.unlockBlock ?? ""
                            enabled: !kcm.busy && !drive.modelData.unlockBlock
                            onClicked: kcm.manage(drive.modelData.title, drive.modelData.luks.number, drive.modelData.luks.uuid, "tpm")
                        }
                        Controls.Label {
                            objectName: "driveName"
                            Layout.fillWidth: true
                            Layout.preferredWidth: 1
                            text: drive.modelData.systemDrive ? i18nd("plasma-system-extensions", "System drive") + "\n" + drive.modelData.title
                                                              : drive.modelData.title
                            textFormat: Text.PlainText
                            wrapMode: Text.Wrap
                        }
                        Controls.Label {
                            objectName: "driveLocation"
                            Layout.fillWidth: true
                            Layout.preferredWidth: 1
                            text: drive.modelData.location ?? ""
                            textFormat: Text.PlainText
                            wrapMode: Text.Wrap
                        }
                    }
                }
                Controls.Label {
                    Layout.fillWidth: true
                    visible: !!group.modelData.unlockBlock
                    text: group.modelData.unlockBlock ?? ""
                    textFormat: Text.PlainText
                    wrapMode: Text.Wrap
                }
                Flow {
                    Layout.fillWidth: true
                    visible: !!group.modelData.details
                    spacing: Kirigami.Units.smallSpacing
                    Controls.Button {
                        objectName: "manageEncryption"
                        visible: !!group.modelData.luks
                        enabled: !kcm.busy
                        text: i18nd("plasma-system-extensions", "Manage encryption…")
                        icon.name: "dialog-password"
                        onClicked: kcm.manage(group.modelData.title, group.modelData.luks.number, group.modelData.luks.uuid, "")
                    }
                    Controls.Button {
                        objectName: "diskDriveUnlock"
                        visible: !!group.modelData.driveUnlock
                        Accessible.description: group.modelData.unlockBlock ?? ""
                        enabled: !kcm.busy && !group.modelData.unlockBlock
                        text: i18nd("plasma-system-extensions", "TPM unlock…")
                        icon.name: "security-high"
                        onClicked: kcm.manage(group.modelData.title, group.modelData.luks.number, group.modelData.luks.uuid, "tpm")
                    }
                    Controls.Button {
                        visible: !!group.modelData.securityKey
                        enabled: !kcm.busy
                        text: i18nd("plasma-system-extensions", "Security key…")
                        icon.name: "application-x-pem-key"
                        onClicked: kcm.manage(group.modelData.title, group.modelData.luks.number, group.modelData.luks.uuid, "fido")
                    }
                    Controls.ToolButton {
                        id: details
                        objectName: "showDetails"
                        checkable: true
                        onToggled: if (!checked) registers.checked = false
                        text: checked ? i18nd("plasma-system-extensions", "Hide details") : i18nd("plasma-system-extensions", "Show details")
                        icon.name: checked ? "arrow-down" : "arrow-right"
                        Accessible.name: text + " " + group.modelData.title
                    }
                }
                Repeater {
                    model: details.checked ? (group.modelData.details ?? []) : []
                    delegate: Field {}
                }
                Controls.ToolButton {
                    id: registers
                    objectName: "showRegisters"
                    visible: details.checked && !!group.modelData.registers?.length
                    checkable: true
                    icon.name: checked ? "arrow-down" : "arrow-right"
                    text: checked ? i18nd("plasma-system-extensions", "Hide registers") : i18nd("plasma-system-extensions", "Show registers")
                    Accessible.name: text + " " + group.modelData.title
                }
                Controls.Label {
                    Layout.fillWidth: true
                    visible: registers.visible && registers.checked
                    wrapMode: Text.Wrap
                    text: i18nd("plasma-system-extensions", "Platform configuration registers (PCRs) record measurements during startup. Firmware and software updates can change them. PCR 7 usually reflects the Secure Boot policy.")
                }
                Repeater {
                    model: registers.visible && registers.checked ? group.modelData.registers : []
                    delegate: Field {}
                }
            }
        }
    }
}
