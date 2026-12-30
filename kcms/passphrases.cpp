// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "credentials.h"
#include <KLocalizedString>
#include <QApplication>
#include <QComboBox>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QDBusUnixFileDescriptor>
#include <QDialogButtonBox>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPushButton>
#include <QPlainTextEdit>
#include <unistd.h>

namespace {
template<typename T>
T request(const QString &method, const QVariantList &args)
{
    auto message = QDBusMessage::createMethodCall("org.kde.PlasmaSwap", "/Swap", "org.kde.PlasmaSwap", method);
    message.setArguments(args);
    QApplication::setOverrideCursor(Qt::WaitCursor);
    QDBusPendingCallWatcher watcher(QDBusConnection::systemBus().asyncCall(message, 600000));
    QEventLoop loop;
    QObject::connect(&watcher, &QDBusPendingCallWatcher::finished, &loop, &QEventLoop::quit);
    if (!watcher.isFinished())
        loop.exec(QEventLoop::ExcludeUserInputEvents);
    QApplication::restoreOverrideCursor();
    QDBusPendingReply<T> reply = watcher;
    if (reply.isError()) {
        QMessageBox::warning(QApplication::activeWindow(), i18n("Disk Encryption"),
            reply.error().type() == QDBusError::AccessDenied ? i18n("Authorization denied. No settings changed.")
            : method == "InspectLuks" ? i18n("Cannot inspect the volume. Check that the Plasma System Extensions service is installed and up to date.")
            : i18n("No confirmation from the service. Check the slots before trying again."));
        return {};
    }
    if (reply.value().isEmpty())
        QMessageBox::warning(QApplication::activeWindow(), i18n("Disk Encryption"),
                             i18n("Could not confirm the volume and its header. Refresh and check the device and UUID."));
    return reply.value();
}

bool copyKey(QLineEdit &edit, char (&field)[4097])
{
    auto bytes = edit.text().toUtf8();
    const bool valid = !bytes.isEmpty() && bytes.size() < qsizetype(sizeof(field)) && !bytes.contains('\0');
    if (valid)
        memcpy(field, bytes.constData(), bytes.size());
    explicit_bzero(bytes.data(), bytes.size());
    return valid;
}
}

void manageCredentials(const QString &path, const QString &number, const QString &uuid)
{
    const auto info = request<QVariantMap>("InspectLuks", {number, uuid});
    if (info.isEmpty())
        return;
    const auto notice = info["notice"].toString();
    if (!notice.isEmpty())
        QMessageBox::information(QApplication::activeWindow(), i18n("Disk Encryption"), notice);
    if (info["stamp"].toString().isEmpty()) {
        QMessageBox::warning(QApplication::activeWindow(), i18n("Disk Encryption"),
                             i18n("Could not confirm the volume and its header. Refresh and check the device and UUID."));
        return;
    }
    QDialog dialog(QApplication::activeWindow());
    dialog.setWindowTitle(i18n("Manage Passphrases"));
    QFormLayout form(&dialog);
    const auto usable = info["usable"].toStringList();
    const auto available = info["available"].toStringList();
    const auto reserved = info["reserved"].toStringList();
    const auto candidates = info["recovery"].toStringList();
    const bool retire = usable.size() > 1 && !candidates.isEmpty() && !info["pinned"].toBool();
    auto detail = [&](QString title, QString value) {
        auto *label = new QLabel(value, &dialog);
        label->setTextFormat(Qt::PlainText);
        label->setWordWrap(true);
        label->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        form.addRow(title, label);
    };
    detail(i18n("Volume"), path + "\n" + uuid);
    detail(i18n("Encryption"), i18n("%1 · %2 · %3 bits", info["version"].toString(), info["cipher"].toString(), info["bits"].toInt()));
    detail(i18n("Passphrase slots"), usable.isEmpty() ? i18n("None") : usable.join(", "));
    detail(i18n("Free slots"), available.isEmpty() ? i18n("None") : available.join(", "));
    if (!reserved.isEmpty()) {
        auto *list = new QPlainTextEdit(&dialog);
        list->setReadOnly(true);
        list->setAccessibleName(i18n("Reserved"));
        list->setPlainText(reserved.join("\n"));
        list->setFixedHeight(list->fontMetrics().lineSpacing() * qMin<qsizetype>(4, reserved.size()) + 12);
        list->setTabChangesFocus(true);
        form.addRow(i18n("Reserved"), list);
    }
    if (!info["bootKnown"].toBool())
        detail(i18n("Startup"), i18n("Cannot trace the boot files. Check the boot mounts before changing or removing a passphrase."));
    else if (info["boot"].toBool())
        detail(i18n("Startup"), candidates.isEmpty()
            ? i18n("This volume contains boot files. No slot matches the supported GRUB settings. New passphrases may only work in Linux.")
            : i18n("Slots matching GRUB settings are %1. New passphrases use PBKDF2. Choose up to 254 printable ASCII characters you can type at startup.", candidates.join(", ")));
    if (!retire && !usable.isEmpty() && (info["pinned"].toBool() || !candidates.isEmpty()))
        detail(i18n("Recovery"), info["pinned"].toBool() ? i18n("Startup may require a fixed slot. Only verification and additions are available.")
               : i18n("You need two independent passphrases to change or remove one."));
    if (usable.isEmpty()) {
        detail(i18n("Passphrase slots"), i18n("No ordinary passphrase slots are available."));
        QDialogButtonBox close(QDialogButtonBox::Close);
        form.addRow(&close);
        QObject::connect(&close, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        dialog.exec();
        return;
    }
    QComboBox action, slot, survivor;
    action.addItem(i18n("Verify passphrase"), "verify");
    if (!available.isEmpty()) {
        action.addItem(i18n("Add passphrase"), "add");
        if (retire)
            action.addItem(i18n("Change passphrase"), "change");
    }
    if (retire)
        action.addItem(i18n("Remove passphrase"), "remove");
    slot.addItems(usable);
    form.addRow(i18n("&Action"), &action);
    form.addRow(i18n("&Current slot"), &slot);
    QLineEdit current, recovery, replacement, confirm;
    for (auto *field : {&current, &recovery, &replacement, &confirm})
        field->setEchoMode(QLineEdit::Password);
    form.addRow(i18n("Current &passphrase"), &current);
    form.addRow(i18n("&Recovery slot"), &survivor);
    form.addRow(i18n("Recovery passp&hrase"), &recovery);
    form.addRow(i18n("&New passphrase"), &replacement);
    form.addRow(i18n("Con&firm passphrase"), &confirm);
    QLabel warning(i18n("Choose a current slot that leaves a different GRUB recovery slot, or add a spare passphrase first."));
    warning.setWordWrap(true);
    form.addRow(&warning);
    QDialogButtonBox buttons(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    form.addRow(&buttons);
    const auto update = [&] {
        const auto op = action.currentData().toString();
        const bool keep = op == "change" || op == "remove";
        const bool add = op == "change" || op == "add";
        survivor.clear();
        for (const auto &n : candidates)
            if (n != slot.currentText())
                survivor.addItem(n);
        const bool blocked = keep && !survivor.count();
        form.setRowVisible(&warning, blocked);
        buttons.button(QDialogButtonBox::Ok)->setEnabled(!blocked);
        form.setRowVisible(&survivor, keep);
        form.setRowVisible(&recovery, keep);
        form.setRowVisible(&replacement, add);
        form.setRowVisible(&confirm, add);
        buttons.button(QDialogButtonBox::Ok)->setText(action.currentText());
        for (auto *field : {&current, &recovery, &replacement, &confirm})
            field->clear();
        dialog.adjustSize();
    };
    QObject::connect(&slot, &QComboBox::currentIndexChanged, update);
    QObject::connect(&action, &QComboBox::currentIndexChanged, update);
    QObject::connect(&survivor, &QComboBox::currentIndexChanged, &recovery, &QLineEdit::clear);
    QObject::connect(&buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QDBusUnixFileDescriptor packet;
    QObject::connect(&buttons, &QDialogButtonBox::accepted, [&] {
        if (replacement.text() != confirm.text()) {
            QMessageBox::warning(&dialog, dialog.windowTitle(), i18n("The new passphrases do not match."));
            return;
        }
        Luks::Credentials keys;
        if (!copyKey(current, keys.current) || (recovery.isVisible() && !copyKey(recovery, keys.recovery))
            || (replacement.isVisible() && !copyKey(replacement, keys.replacement))) {
            QMessageBox::warning(&dialog, dialog.windowTitle(), i18n("Enter each passphrase using 1 to 4096 UTF-8 bytes."));
            return;
        }
        if (recovery.isVisible()) {
            auto review = i18n("Remove slot %1 on %2 immediately? Slot %3 will remain. Check that startup and automatic unlock do not depend on the old passphrase.",
                               slot.currentText(), uuid, survivor.currentText());
            if (replacement.isVisible())
                review.prepend(i18n("The new passphrase will be verified in slot %1 first.", available.first()) + "\n");
            if (QMessageBox::warning(&dialog, action.currentText(), review, QMessageBox::Ok | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Ok)
                return;
        }
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) == 0) {
            packet.giveFileDescriptor(pair[1]);
            const bool sent = keys.sendTo(pair[0]);
            close(pair[0]);
            if (sent) {
                dialog.accept();
                return;
            }
        }
        QMessageBox::warning(&dialog, dialog.windowTitle(), i18n("Cannot send the passphrases. No changes were made."));
    });
    update();
    current.setFocus();
    if (!dialog.exec())
        return;
    const auto op = action.currentData().toString();
    for (auto *field : {&current, &recovery, &replacement, &confirm})
        field->clear();
    const auto result = request<QString>("Credential", {number, uuid, info["stamp"], op, slot.currentText().toInt(),
                                         op == "change" || op == "remove" ? survivor.currentText().toInt() : -1,
                                         QVariant::fromValue(packet)});
    if (!result.isEmpty())
        QMessageBox::information(dialog.parentWidget(), action.currentText(), result);
}
