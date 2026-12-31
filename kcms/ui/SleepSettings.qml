// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later
import QtQuick
import QtQuick.Controls as Controls
import QtQuick.Layouts
import org.kde.kcmutils as KCM
import org.kde.kirigami as Kirigami

ColumnLayout {
    id: form
    objectName: "sleepSettings"
    spacing: Kirigami.Units.largeSpacing
    readonly property bool overview: true
    readonly property bool advanced: false
    readonly property var dataSet: kcm.setup
    readonly property var policy: dataSet.hibernation || ({})
    readonly property var choices: (dataSet.choices || []).filter(a => policy.policyOnly ? a.eligible && a.path === policy.path : a.eligible ||
        (a.create && a.uuid && !dataSet.zram && dataSet.limit >= dataSet.sleep))
    readonly property var area: choices[index] || null
    readonly property var modes: [""].concat(policy.modes || [])
    readonly property bool canToggle: !policy.error && !dataSet.block && (!!policy.enabled || (!!policy.supported && !!area))
    property bool enabledNow: false
    property string verified: ""
    onIndexChanged: verified = ""
    property int index: 0
    property int minutes: 0
    property bool invalidDelay: false
    property string mode: ""
    readonly property bool changed: enabledNow !== !!policy.enabled || (enabledNow &&
        (!!verified || invalidDelay !== !!policy.invalidDelay || (area && area.path !== policy.path) || minutes !== policy.minutes || mode !== policy.mode))
    readonly property string storageIssue: area || policy.error || policy.reason || dataSet.block ? "" : policy.automatic
        ? policy.mappingIssue || i18nd("plasma-system-extensions", "In Virtual Memory, use just one disk swap area now and at startup. It needs room for all of RAM.")
        : policy.policyOnly && !policy.path
        ? i18nd("plasma-system-extensions", "Cannot confirm a resume target. Check the boot settings.")
        : policy.policyOnly
        ? i18nd("plasma-system-extensions", "Check the current resume target %1 in Virtual Memory. It must be supported, active at startup and large enough for RAM.", policy.path)
        : i18nd("plasma-system-extensions", "Enable a single disk swap area at startup large enough for RAM in Virtual Memory.")
    readonly property string issue: policy.error || dataSet.block || policy.reason || ((invalidDelay || (enabledNow && minutes !== 0)) && !policy.suspend
        ? i18nd("plasma-system-extensions", "Sleep is unavailable. Clear the suspend option to use hibernation alone.")
        : invalidDelay && policy.invalidDelay ? policy.invalidDelay
        : enabledNow && !modes.includes(mode) ? i18nd("plasma-system-extensions", "The saved hibernation mode is unavailable. Select another mode or disable hibernation.")
        : storageIssue)
    readonly property bool canTest: enabledNow && !policy.automatic && !!policy.canRequest && (!minutes || !!policy.suspend) && !changed && !issue && !policy.pending && !!area?.eligible
        && area.path === policy.path && area.uuid === policy.uuid
    readonly property bool pending: changed && kcm.installed && !kcm.busy
    onPendingChanged: kcm.needsSave = pending
    function toggle(on) { enabledNow = on }
    function reset(defaults) {
        index = policy.path ? choices.findIndex(a => a.path === policy.path) : 0
        enabledNow = !!policy.enabled
        minutes = defaults ? 0 : policy.minutes || 0
        invalidDelay = !defaults && !!policy.invalidDelay
        mode = defaults ? "" : policy.mode || ""
        verified = ""
    }
    Component.onCompleted: reset(false)
    Connections {
        target: kcm
        function onSnapshotChanged() { form.reset(false) }
        function onResetRequested(defaults) { form.reset(defaults) }
        function onSaveRequested() {
            if (form.policy.error || form.dataSet.block || (form.enabledNow && form.issue))
                kcm.result = form.issue
            else if (form.pending)
                kcm.configureSleep(form.policy.stamp, form.enabledNow ? form.area.stamp : "",
                    form.enabledNow ? form.minutes : 0, form.enabledNow ? form.mode : "")
        }
    }
    component Message: Controls.Label {
        Layout.fillWidth: true
        visible: text.length > 0
        wrapMode: Text.Wrap
        textFormat: Text.PlainText
    }
    Message { text: kcm.result }
    Message {
        text: kcm.installed ? "" : i18nd("plasma-system-extensions", "Preview only. Install the Plasma System Extensions service to apply changes.")
    }
    Message { text: form.policy.reason || "" }
    Message {
        text: !form.policy.reason ? "" : form.policy.suspend
            ? i18nd("plasma-system-extensions", "Use Sleep for short breaks. It needs power. Save your work and shut down before the battery runs out.")
            : i18nd("plasma-system-extensions", "Save your work and shut down to avoid losing data when power runs out.")
    }
    Controls.Button {
        objectName: "powerSettings"
        visible: !!form.policy.reason && !!form.policy.suspend && kcm.powerSettingsAvailable()
        text: i18nd("plasma-system-extensions", "Open Power Management")
        onClicked: KCM.KCMLauncher.openSystemSettings("kcm_powerdevilprofilesconfig")
    }
    Message { text: form.issue === form.policy.reason ? "" : form.issue }
    Message { text: form.issue === form.storageIssue ? "" : form.storageIssue }
    Message { text: form.policy.warning || "" }
    Message { text: form.verified }
    Message {
        text: form.policy.automatic && form.area && !form.issue
            ? i18nd("plasma-system-extensions", "Linux can use %1 when you hibernate. Check that the startup image supports EFI resume.", form.area.path)
            : ""
    }
    Message {
        text: form.policy.pending ? i18nd("plasma-system-extensions", "Restart to use the new resume settings before testing hibernation.") : ""
    }
    Kirigami.FormLayout {
        Layout.fillWidth: true
        visible: !form.policy.unknown
        enabled: form.enabledNow && !kcm.busy && !form.policy.error && !form.dataSet.block && !!form.policy.supported && form.choices.length > 0
        Controls.ComboBox {
            objectName: "resumeArea"
            visible: !form.policy.policyOnly
            Kirigami.FormData.label: i18nd("plasma-system-extensions", "Resume from:")
            model: form.choices
            textRole: "label"
            currentIndex: form.index
            onActivated: i => form.index = i
        }
        Controls.CheckBox {
            objectName: "suspendFirst"
            visible: !!form.policy.suspend || form.minutes !== 0 || form.invalidDelay
            text: i18nd("plasma-system-extensions", "Suspend first, then hibernate")
            checked: form.minutes !== 0 || form.invalidDelay
            onToggled: {
                form.invalidDelay = false
                form.minutes = checked ? 120 : 0
            }
        }
        Controls.SpinBox {
            Kirigami.FormData.label: i18nd("plasma-system-extensions", "Delay (minutes):")
            visible: !!form.policy.suspend && (form.minutes !== 0 || form.invalidDelay)
            objectName: "sleepDelay"
            from: form.policy.automaticDelay || form.invalidDelay ? 0 : 1
            to: 1440
            textFromValue: (value, locale) => value !== 0 ? Number(value).toLocaleString(locale, "f", 0)
                : form.invalidDelay ? "—" : i18nd("plasma-system-extensions", "Automatic")
            value: Math.max(form.minutes, from)
            editable: true
            onValueModified: {
                if (value || form.policy.automaticDelay) {
                    form.minutes = value || -1
                    form.invalidDelay = false
                }
            }
        }
        Controls.ToolButton {
            id: advanced
            objectName: "sleepAdvanced"
            text: i18nd("plasma-system-extensions", "Advanced")
            icon.name: checked ? "arrow-down" : "arrow-right"
            checkable: true
        }
        Controls.ComboBox {
            visible: advanced.checked || !form.modes.includes(form.mode)
            Kirigami.FormData.label: i18nd("plasma-system-extensions", "Hibernation mode:")
            model: [i18nd("plasma-system-extensions", "System default")].concat(form.modes.slice(1))
            currentIndex: form.modes.indexOf(form.mode)
            onActivated: i => form.mode = form.modes[i]
        }
        Controls.Button {
            visible: kcm.installed && !form.policy.policyOnly && !!form.area && !form.area.create
            text: i18nd("plasma-system-extensions", "Review repair")
            onClicked: {
                const offset = kcm.review(form.area.stamp)
                form.verified = offset ? i18nd("plasma-system-extensions", "Verified %1 · UUID=%2 · Page offset %3",
                    form.area.path, form.area.uuid, offset) : ""
            }
        }
        Controls.Button {
            visible: kcm.installed && !!form.policy.enabled && !!form.policy.path && !form.policy.automatic
            enabled: form.canTest
            text: i18nd("plasma-system-extensions", "Test hibernation…")
            onClicked: kcm.testSleep()
        }
    }
    Message {
        text: !form.changed ? "" : form.policy.policyOnly
            ? i18nd("plasma-system-extensions", "Apply changes the sleep settings and keeps the current swap and boot configuration.")
            : !form.enabledNow
            ? i18nd("plasma-system-extensions", "Disable hibernation and rebuild the boot files. Keep all swap areas.")
            : (form.area?.create ? i18nd("plasma-system-extensions", "Create and enable %1 GiB at %2 for startup.", form.dataSet.sleep, form.area.path)
                : i18nd("plasma-system-extensions", "Use %1 (UUID=%2).", form.area?.path || "", form.area?.uuid || ""))
              + "\n" + i18nd("plasma-system-extensions", "Apply verifies the physical offset, updates sleep policy and rebuilds GRUB and the initial RAM disk. Restart before use. Unencrypted storage exposes saved memory.")
    }
    Kirigami.Separator { Layout.fillWidth: true }
}
