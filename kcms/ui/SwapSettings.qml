// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Layouts
import org.kde.kirigami as Kirigami

ColumnLayout {
    id: form
    objectName: "swapSettings"
    spacing: Kirigami.Units.largeSpacing
    readonly property bool overview: tabs.currentIndex === 0
    readonly property bool advanced: tabs.currentIndex === 2
    readonly property var dataSet: kcm.setup
    readonly property var choices: dataSet.choices || []
    readonly property var target: choices[index] || null
    property int index: 0
    property bool enabledNow: false
    property bool atBoot: false
    property int priority: -1
    property int bootPriority: -1
    property bool linked: true
    property bool repairPriority: false
    property bool cache: false
    property bool explicitCache: false
    readonly property var zswap: dataSet.zswap || ({})
    property int cacheBoot: -1
    readonly property bool liveChanged: dataSet.compression >= 0 && cache !== !!dataSet.compression
    readonly property bool bootChanged: !!zswap.stamp && cacheBoot !== zswap.boot
    property bool hibernate: false
    property int sizeGiB: 1
    readonly property int suggested: hibernate ? dataSet.sleep || 1 : dataSet.normal || 1
    readonly property bool creating: !!target && target.create
    // A preselected file is ready to edit. Visiting Advanced alone must not queue creation.
    property bool newFileOff: false
    readonly property bool drafting: advanced && creating && !newFileOff
    readonly property bool headerChecked: !advanced && manual ? dataSet.active > 0 : enabledNow || drafting
    readonly property bool canToggle: !!target && (!manual || advanced)
    readonly property bool resizing: !!target?.size && enabledNow && sizeGiB !== target.size
    readonly property bool areaChanged: !!target && (repairPriority || enabledNow !== target.active || atBoot !== target.boot
        || (enabledNow && priority !== target.priority) || (atBoot && startupPriority !== target.bootPriority))
    readonly property bool settingsChanged: areaChanged || liveChanged || bootChanged
    readonly property bool changed: resizing || settingsChanged
    readonly property bool cacheOnly: changed && !resizing && !areaChanged
    readonly property bool repairInactive: repairPriority && !enabledNow && (!target?.file || !atBoot)
    readonly property int startupPriority: linked ? priority : bootPriority
    readonly property bool restart: !!target && target.active && (!enabledNow || priority !== target.priority)
    readonly property bool manual: !!dataSet.zram || dataSet.active > (target?.active ? 1 : 0)
    readonly property string issue: cacheOnly ? "" : dataSet.block || (!target ? i18nd("plasma-system-extensions", "No suitable swap area is available. Check Swap Methods.")
        : dataSet.protectAuto > (target.active || target.boot ? 1 : 0) && ((!target.active && enabledNow) || (!target.boot && atBoot))
            ? i18nd("plasma-system-extensions", "Sleep settings may depend on swap. Check Hibernation before adding another area.")
        : target.invalidPriority && !repairPriority ? i18nd("plasma-system-extensions", "Correct the invalid swap priority before applying changes.")
        : resizing && settingsChanged ? i18nd("plasma-system-extensions", "Apply other changes separately before resizing.")
        : resizing && target.guarded && !target.repairable ? i18nd("plasma-system-extensions", "Check the resume target in Hibernation before resizing.")
        : resizing && target.guarded && sizeGiB < dataSet.sleep ? i18nd("plasma-system-extensions", "Keep at least %1 GiB for hibernation.", dataSet.sleep)
        : (resizing || creating) && enabledNow && sizeGiB > dataSet.limit ? i18nd("plasma-system-extensions", "Choose at most %1 GiB to leave space for your files.", dataSet.limit)
        : target.guarded && (restart || (target.boot && !atBoot)) ? i18nd("plasma-system-extensions", "Resume may depend on this swap. Check Hibernation before disabling it or changing its priority.")
        : target.file && !target.active && !enabledNow && atBoot && (repairPriority || !target.boot || startupPriority !== target.bootPriority)
            ? i18nd("plasma-system-extensions", "Activate this file now to verify it before changing startup settings.")
        : (restart || resizing) && !target.headroom ? i18nd("plasma-system-extensions", "Close applications to free memory before stopping swap.")
        : creating && !enabledNow && changed ? i18nd("plasma-system-extensions", "Enable the new file before applying changes.") : "")
    readonly property bool pending: changed && kcm.installed && !kcm.busy

    function selectArea(i, selected) {
        repairPriority = false
        index = i
        newFileOff = false
        enabledNow = !!target?.active || (!!selected && creating)
        atBoot = target?.boot || false
        priority = target?.priority ?? -1
        bootPriority = target?.bootPriority ?? -1
        linked = !target?.configured || priority === bootPriority
        if (!selected) {
            explicitCache = false
            cacheBoot = zswap.boot ?? -1
        }
        if (!explicitCache)
            cache = dataSet.compression === 1
        hibernate = false
        sizeGiB = target?.size || suggested
    }
    function toggle(on) {
        newFileOff = creating && !on
        enabledNow = on
        if (!advanced || (creating && !on))
            atBoot = on
        if (!advanced && !explicitCache && dataSet.compression >= 0 && !dataSet.zram)
            cache = on || dataSet.compression === 1
    }
    Component.onCompleted: selectArea(dataSet.selected || 0)
    onPendingChanged: kcm.needsSave = pending
    Connections {
        target: kcm
        function onSnapshotChanged() { form.selectArea(form.dataSet.selected || 0) }
        function onResetRequested(recommended) {
            form.selectArea(form.dataSet.selected || 0)
            if (recommended && form.target && !form.manual) {
                form.enabledNow = true
                form.atBoot = true
                form.cache = form.dataSet.compression >= 0
            }
        }
        function onSaveRequested() {
            if (form.issue)
                kcm.result = form.issue
            else if (form.pending && form.resizing)
                kcm.resizeSwap(form.target.stamp, form.sizeGiB)
            else if (form.pending) {
                const area = form.areaChanged
                kcm.submit(area ? form.target.stamp : "", area && form.creating ? form.sizeGiB : 0,
                           area && form.enabledNow, area && form.atBoot, area ? form.priority : -1, area ? form.startupPriority : -1,
                           form.dataSet.compression < 0 ? -1 : Number(form.cache),
                           form.bootChanged ? form.zswap.stamp : "", form.bootChanged ? form.cacheBoot : -1)
            }
        }
    }

    Controls.TabBar {
        id: tabs
        objectName: "swapTabs"
        Layout.fillWidth: true
        Controls.TabButton { text: i18nd("plasma-system-extensions", "Overview"); icon.name: "memory" }
        Controls.TabButton { text: i18nd("plasma-system-extensions", "Swap Methods"); icon.name: "drive-harddisk" }
        Controls.TabButton { text: i18nd("plasma-system-extensions", "Advanced"); icon.name: "configure" }
    }

    component Note: Controls.Label {
        Layout.fillWidth: true
        textFormat: Text.PlainText
        wrapMode: Text.Wrap
    }
    Note {
        visible: text.length > 0
        text: kcm.result
        font.bold: true
    }
    Note {
        visible: !kcm.installed
        text: i18nd("plasma-system-extensions", "Preview only. Install the Plasma System Extensions service to apply changes.")
    }
    ColumnLayout {
        visible: tabs.currentIndex === 1
        Layout.fillWidth: true
        spacing: 0
        RowLayout {
            Layout.fillWidth: true
            Layout.margins: Kirigami.Units.smallSpacing
            Note { text: i18nd("plasma-system-extensions", "Method"); font.weight: Font.Medium }
            Controls.Label {
                id: availableTitle
                text: i18nd("plasma-system-extensions", "Available")
                font.weight: Font.Medium
            }
            Item { implicitWidth: Kirigami.Units.iconSizes.small }
        }
        Repeater {
            model: form.dataSet.methods || []
            delegate: ColumnLayout {
                id: method
                required property var modelData
                Layout.fillWidth: true
                spacing: 0
                readonly property var available: modelData.available
                Kirigami.Separator { Layout.fillWidth: true }
                Controls.ItemDelegate {
                    id: disclosure
                    objectName: "swapMethod"
                    Layout.fillWidth: true
                    checkable: true
                    horizontalPadding: Kirigami.Units.smallSpacing
                    text: method.modelData.name
                    Accessible.name: text + ", " + (method.available === true ? availableTitle.text
                        : method.available === false ? i18nd("plasma-system-extensions", "Unavailable") : i18nd("plasma-system-extensions", "Unknown"))
                    Accessible.description: checked ? method.modelData.detail : i18nd("plasma-system-extensions", "Show details")
                    contentItem: RowLayout {
                        Note { text: disclosure.text }
                        Item {
                            implicitWidth: availableTitle.implicitWidth
                            implicitHeight: status.implicitHeight
                            Kirigami.Icon {
                                id: status
                                objectName: "methodStatus"
                                anchors.centerIn: parent
                                implicitWidth: Kirigami.Units.iconSizes.smallMedium
                                implicitHeight: implicitWidth
                                source: method.available === true ? "dialog-ok-symbolic"
                                    : method.available === false ? "window-close-symbolic" : "question-symbolic"
                                isMask: true
                                color: method.available === true ? Kirigami.Theme.positiveTextColor
                                    : method.available === false ? Kirigami.Theme.negativeTextColor : Kirigami.Theme.textColor
                                Accessible.ignored: true
                            }
                        }
                        Kirigami.Icon {
                            implicitWidth: Kirigami.Units.iconSizes.small
                            implicitHeight: implicitWidth
                            source: disclosure.checked ? "arrow-down" : "arrow-right"
                            Accessible.ignored: true
                        }
                    }
                }
                Note {
                    visible: disclosure.checked
                    Layout.margins: Kirigami.Units.smallSpacing
                    text: method.modelData.detail
                }
            }
        }
    }
    ColumnLayout {
        Layout.fillWidth: true
        visible: form.advanced || form.overview
        enabled: !kcm.busy
        Note {
            visible: form.manual
            text: form.dataSet.zram
                ? i18nd("plasma-system-extensions", "Zram is active or configured. Adding disk swap in Advanced can slow the system under memory pressure.")
                : i18nd("plasma-system-extensions", "Swap is active elsewhere. Select an area in Advanced to change it.")
        }
        Controls.CheckBox {
            objectName: "repairPriority"
            visible: !!form.target?.invalidPriority && (!form.manual || form.advanced)
            text: i18nd("plasma-system-extensions", "Replace the invalid startup priority with the selected priority")
            checked: form.repairPriority
            onToggled: form.repairPriority = checked
        }
        Kirigami.FormLayout {
            Layout.fillWidth: true
            visible: !!form.target && (!form.manual || form.advanced)
            Controls.ComboBox {
                objectName: "swapArea"
                visible: form.advanced
                Kirigami.FormData.label: i18nd("plasma-system-extensions", "Swap area:")
                model: form.choices
                textRole: "label"
                currentIndex: form.index
                onActivated: i => form.selectArea(i, true)
            }
            Controls.Label {
                visible: !form.advanced && !form.target?.active
                Kirigami.FormData.label: i18nd("plasma-system-extensions", "Storage:")
                text: form.target?.label || ""
                textFormat: Text.PlainText
            }
            Controls.CheckBox {
                enabled: form.headerChecked
                visible: form.creating
                text: i18nd("plasma-system-extensions", "Allow space for hibernation")
                checked: form.hibernate
                onToggled: {
                    form.enabledNow = true
                    form.hibernate = checked
                    form.sizeGiB = form.suggested
                }
            }
            Controls.SpinBox {
                objectName: "swapSize"
                enabled: form.headerChecked
                visible: form.creating || !!form.target?.size
                Kirigami.FormData.label: i18nd("plasma-system-extensions", "Size (GiB):")
                editable: true
                from: 1
                to: 65536
                value: form.sizeGiB
                onValueModified: {
                    form.enabledNow = true
                    form.sizeGiB = value
                }
            }
            Controls.CheckBox {
                enabled: form.headerChecked
                visible: form.advanced
                text: i18nd("plasma-system-extensions", "Use at startup")
                checked: form.atBoot
                onToggled: {
                    form.enabledNow = true
                    form.atBoot = checked
                }
            }
            Controls.SpinBox {
                objectName: "swapPriority"
                visible: form.advanced
                enabled: form.headerChecked
                Kirigami.FormData.label: form.linked ? i18nd("plasma-system-extensions", "Priority (−1 for automatic):")
                    : i18nd("plasma-system-extensions", "Current priority:")
                from: -1
                to: 32767
                editable: true
                value: form.priority
                onValueModified: {
                    form.enabledNow = true
                    form.priority = value
                }
            }
            Controls.CheckBox {
                enabled: form.headerChecked
                visible: form.advanced && !form.repairInactive
                text: i18nd("plasma-system-extensions", "Use the same priority at startup")
                checked: form.linked
                objectName: "linkPriorities"
                onToggled: form.linked = checked
            }
            Controls.SpinBox {
                objectName: "startupPriorityEditor"
                visible: form.advanced && (!form.linked || form.repairInactive)
                enabled: form.repairInactive || (form.enabledNow && (form.atBoot || form.repairPriority))
                Kirigami.FormData.label: i18nd("plasma-system-extensions", "Startup priority:")
                from: -1
                to: 32767
                editable: true
                value: form.startupPriority
                onValueModified: {
                    form.bootPriority = value
                    form.linked = false
                }
            }
        }
        Note {
            visible: form.creating && (!form.manual || form.advanced)
            text: form.hibernate
                ? i18nd("plasma-system-extensions", "Suggested %1 GiB for rounded RAM plus 1 GiB. This reserves space only. Configure resume separately.", form.suggested)
                : i18nd("plasma-system-extensions", "Suggested %1 GiB for %2 GiB of RAM. Start with a quarter of RAM, between 2 and 8 GiB.", form.suggested, form.dataSet.ram || 0)
        }
        Note {
            visible: form.advanced && !!form.target
            text: i18nd("plasma-system-extensions", "Higher priorities are used first. Changing an active priority restarts that area. Selecting another area discards edits to this area.")
        }
        Kirigami.Separator {
            Layout.fillWidth: true
            visible: form.advanced && !!form.target && form.dataSet.compression >= 0
        }
        Kirigami.FormLayout {
            Layout.fillWidth: true
            visible: form.advanced && form.dataSet.compression >= 0
            Controls.CheckBox {
                objectName: "zswapNow"
                text: i18nd("plasma-system-extensions", "Use zswap now (system-wide)")
                checked: form.cache
                onToggled: {
                    form.explicitCache = true
                    form.cache = checked
                }
            }
            Controls.ComboBox {
                objectName: "zswapBoot"
                Kirigami.FormData.label: i18nd("plasma-system-extensions", "Zswap at startup:")
                readonly property var values: [-1, 1, 0]
                model: [i18nd("plasma-system-extensions", "System default"), i18nd("plasma-system-extensions", "On"), i18nd("plasma-system-extensions", "Off")]
                enabled: !!form.zswap.stamp
                currentIndex: values.indexOf(form.cacheBoot)
                displayText: currentIndex >= 0 ? currentText : i18nd("plasma-system-extensions", "Unknown")
                onActivated: i => form.cacheBoot = values[i]
            }
        }
        Note {
            visible: form.advanced && text.length > 0
            text: form.zswap.error || (form.cacheBoot === -2 && form.zswap.stamp
                  ? i18nd("plasma-system-extensions", "The zswap startup value is invalid. Choose a replacement.") : "")
        }
    }
    Note {
        visible: !!form.issue && tabs.currentIndex !== 1
        text: form.issue
        color: Kirigami.Theme.negativeTextColor
    }
    Note {
        visible: form.resizing && !form.issue
        text: i18nd("plasma-system-extensions", "Replace %1 (%2 GiB) with a %3 GiB file. Swap will stop briefly. Save your work first.", form.target?.path || "", form.target?.size || 0, form.sizeGiB)
            + (form.target?.guarded ? "\n" + i18nd("plasma-system-extensions", "Recalculate the resume offset and rebuild the boot files. Restart before hibernating.") : "")
    }
    Note {
        visible: form.settingsChanged && !form.issue
        text: i18nd("plasma-system-extensions", "Review before Apply")
        font.bold: true
    }
    Note {
        visible: form.areaChanged && !form.issue
        text: (form.creating ? i18nd("plasma-system-extensions", "Create %1 (%2 GiB).", form.target.path, form.sizeGiB) : form.target?.path || "") + "\n"
            + (form.enabledNow ? i18nd("plasma-system-extensions", "Active now") : i18nd("plasma-system-extensions", "Inactive now")) + " · "
            + (form.atBoot ? i18nd("plasma-system-extensions", "On at startup") : i18nd("plasma-system-extensions", "Off at startup")) + "\n"
            + (form.enabledNow && form.atBoot && form.startupPriority !== form.priority
                ? i18nd("plasma-system-extensions", "Current priority %1 · Startup priority %2", form.priority, form.startupPriority)
                : i18nd("plasma-system-extensions", "Priority %1", form.enabledNow ? form.priority : form.startupPriority))
            + (form.restart ? "\n" + i18nd("plasma-system-extensions", "Swap will stop temporarily or until enabled again. Save your work first.") : "")
            + "\n" + i18nd("plasma-system-extensions", "Disk swap may expose memory contents on unencrypted storage. Disabling swap keeps the file.")
    }
    Note {
        visible: form.liveChanged && !form.issue
        text: form.cache ? i18nd("plasma-system-extensions", "Enable zswap until restart.") : i18nd("plasma-system-extensions", "Disable zswap until restart.")
    }
    Note {
        visible: form.bootChanged && !form.issue
        text: form.cacheBoot < 0 ? i18nd("plasma-system-extensions", "Use the system default for zswap at startup.")
            : form.cacheBoot ? i18nd("plasma-system-extensions", "Enable zswap at startup.") : i18nd("plasma-system-extensions", "Disable zswap at startup.")
    }
    Kirigami.Separator { visible: form.overview; Layout.fillWidth: true }
}
