// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "credentials.h"
#include <KLocalizedString>
#include <QApplication>
#include <QButtonGroup>
#include <QComboBox>
#include <QRadioButton>
#include <QScreen>
#include <QScrollArea>
#include <QStyle>
#include <QTabBar>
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
#include <QProgressDialog>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <QCheckBox>
#include <QFileDialog>
#include <QPainter>
#include <QPrintDialog>
#include <QPrinter>
#include <QRegularExpression>
#include <QToolButton>

namespace {
template<typename T>
T request(const QString &method, const QVariantList &args, bool *denied = nullptr)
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
        if (denied)
            *denied = reply.error().type() == QDBusError::AccessDenied;
        QMessageBox::warning(QApplication::activeWindow(), i18n("Disk Encryption"),
            reply.error().type() == QDBusError::AccessDenied ? i18n("Authorization denied. No settings changed.")
            : (method.startsWith("Inspect") || method == "ManageLuks") ? i18n("Cannot inspect the volume. Check that the Plasma System Extensions service is installed and up to date.")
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

bool exportKey(const char *key, const QString &path)
{
    QFile file(path);
    const int fd = open(QFile::encodeName(path).constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return false;
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077)) {
        close(fd);
        return false;
    }
    if (!file.open(fd, QIODevice::WriteOnly, QFileDevice::AutoCloseHandle)) {
        close(fd);
        return false;
    }
    return file.write(key) == qint64(strlen(key)) && file.flush() && fsync(fd) == 0;
}

bool saveRecovery(QWidget *parent, Luks::Credentials &keys)
{
    if (!keys.generate()) {
        QMessageBox::warning(parent, i18n("Recovery key"), i18n("Could not generate a recovery key."));
        return false;
    }
    QDialog dialog(parent);
    dialog.setWindowTitle(i18n("Recovery key"));
    QFormLayout form(&dialog);
    QLabel note(i18n("Keep a private copy away from this disk. The key will only work after the service confirms enrollment."));
    note.setWordWrap(true);
    form.addRow(&note);
    QLineEdit display;
    display.setReadOnly(true);
    display.setEchoMode(QLineEdit::Password);
    display.setText(QString::fromLatin1(keys.replacement));
    display.setMinimumWidth(display.fontMetrics().horizontalAdvance(QString(40, 'M')));
    form.addRow(i18n("Recovery key"), &display);
    QCheckBox reveal(i18n("Show key"));
    QObject::connect(&reveal, &QCheckBox::toggled, [&](bool show) {
        display.setEchoMode(show ? QLineEdit::Normal : QLineEdit::Password);
    });
    form.addRow(&reveal);
    QDialogButtonBox copies;
    auto *save = copies.addButton(i18n("Export…"), QDialogButtonBox::ActionRole);
    auto *print = copies.addButton(i18n("Print…"), QDialogButtonBox::ActionRole);
    form.addRow(&copies);
    QObject::connect(save, &QPushButton::clicked, [&] {
        auto path = QFileDialog::getSaveFileName(&dialog, i18n("Save a private copy"), {}, {}, nullptr, QFileDialog::DontConfirmOverwrite);
        if (!path.isEmpty() && !exportKey(keys.replacement, path))
            QMessageBox::warning(&dialog, dialog.windowTitle(), i18n("Could not save the key. Choose a new file in a private folder. Existing files cannot be replaced."));
    });
    QObject::connect(print, &QPushButton::clicked, [&] {
        if (QMessageBox::warning(&dialog, dialog.windowTitle(), i18n("Printers and print queues can retain copies of your key. Continue?"),
                                 QMessageBox::Ok | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Ok)
            return;
        QPrinter printer;
        QPrintDialog options(&printer, &dialog);
        options.setOption(QAbstractPrintDialog::PrintToFile, false);
        if (!options.exec())
            return;
        if (printer.outputFormat() != QPrinter::NativeFormat || !printer.outputFileName().isEmpty() || printer.printerName().isEmpty()) {
            QMessageBox::warning(&dialog, dialog.windowTitle(), i18n("Choose a printer. To save a private file, use Export."));
            return;
        }
        QPainter painter(&printer);
        if (painter.isActive())
            painter.drawText(painter.viewport(), Qt::AlignCenter | Qt::TextWrapAnywhere, display.text());
        if (!painter.isActive() || !painter.end() || printer.printerState() == QPrinter::Error)
            QMessageBox::warning(&dialog, dialog.windowTitle(), i18n("Could not print the key."));
    });
    QCheckBox saved(i18n("I checked my saved copy"));
    form.addRow(&saved);
    QDialogButtonBox buttons(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    auto *enroll = buttons.button(QDialogButtonBox::Ok);
    enroll->setText(i18n("Add recovery key"));
    enroll->setEnabled(false);
    QObject::connect(&saved, &QCheckBox::toggled, enroll, &QPushButton::setEnabled);
    QObject::connect(&buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(&buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    form.addRow(&buttons);
    return dialog.exec() == QDialog::Accepted;
}

QDBusUnixFileDescriptor sendKeys(const Luks::Credentials &keys)
{
    QDBusUnixFileDescriptor packet;
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) == 0) {
        packet.giveFileDescriptor(pair[1]);
        const bool sent = keys.sendTo(pair[0]);
        close(pair[0]);
        if (sent)
            return packet;
    }
    return {};
}

void driveUnlock(const QString &path, const QString &number, const QString &uuid, const QVariantMap &info, const QString &method)
{
    const bool key = method == "fido";
    QDialog dialog(QApplication::activeWindow());
    dialog.setWindowTitle(key ? i18n("Security Key") : i18n("TPM Drive Unlock"));
    QFormLayout form(&dialog);
    auto note = [&](const QString &text) {
        auto *label = new QLabel(text, &dialog);
        label->setTextFormat(Qt::PlainText);
        label->setWordWrap(true);
        form.addRow(label);
    };
    note(path);
    const auto ids = info[method + "Ids"].toStringList();
    const auto pins = info[method + "Pins"].toStringList();
    const auto unknown = info[method + "Unknown"].toStringList();
    const auto removable = info[method + "Remove"].toStringList();
    const auto usable = info["usable"].toStringList();
    const bool root = info["root"].toBool();
    const bool ready = info[method + "Ready"].toBool();
    const bool tool = info[method + "Tool"].toBool();
    const bool empty = ids.isEmpty() && unknown.isEmpty();
    QComboBox action, slot, token;
    for (const auto &id : ids) {
        QString label = key ? (pins.contains(id) ? i18n("Security key %1 with PIN", id) : i18n("Security key %1 without PIN", id))
                            : (pins.contains(id) ? i18n("TPM token %1 with PIN", id) : i18n("TPM token %1 without PIN", id));
        const auto policy = info["tpmPolicies"].toStringList().value(token.count());
        if (!key && !policy.isEmpty())
            label += " — " + policy;
        token.addItem(label, id);
    }
    if (ids.size() > 1)
        form.addRow(i18n("&Method"), &token);
    else if (ids.size() == 1)
        note(token.currentText());
    if (!unknown.isEmpty())
        note(key ? i18n("Unknown security key settings for tokens %1.", unknown.join(", "))
                 : i18n("Unknown TPM settings for tokens %1.", unknown.join(", ")));
    if (!info.contains(method + "Ids"))
        note(i18n("Unlock status unknown. Update the system service and try again."));
    else if (info["version"] != "LUKS2")
        note(i18n("This unlock method requires LUKS2."));
    else if (root && !info["bootIssue"].toString().isEmpty())
        note(info["bootIssue"].toString());
    else if ((root && key) || (!root && !info["offline"].toBool()))
        note(i18n("Choose a data drive without startup dependencies. Unmount and lock it first, then refresh."));
    else {
        if (empty)
            note(key ? i18n("No security key set up.") : i18n("No TPM method set up."));
        if (!ready || (empty && !tool))
            note(!key ? i18n("Check the TPM and install systemd-cryptsetup, or use your passphrase.")
                 : empty && !tool ? i18n("Install systemd-cryptenroll 257 or later with FIDO2 support.")
                 : i18n("Connect just one FIDO2 key with touch and hmac-secret support, then reopen this dialog. Check that the systemd FIDO2 plug-in is installed."));
        if (!root && ready && !ids.isEmpty())
            action.addItem(key ? i18n("Unlock with security key") : i18n("Unlock with TPM"), method + "-unlock");
        if (usable.isEmpty())
            note(i18n("No ordinary passphrase slots are available."));
        else {
            if (empty && ready && tool) {
                if (!info["tokenSpace"].toBool() || info["available"].toStringList().isEmpty())
                    note(i18n("Setup requires a free slot and a free token."));
                else if (key)
                    action.addItem(i18n("Add security key"), "fido-enroll");
                else {
                    action.addItem(i18n("Set up TPM with PIN"), "tpm-pin");
                    action.addItem(i18n("Set up TPM without PIN"), "tpm-enroll");
                }
            }
            if (!root && !key)
                action.addItem(i18n("Unlock with passphrase"), "unlock");
            if (!removable.isEmpty())
                action.addItem(key ? i18n("Remove security key") : i18n("Remove TPM method"), method + "-remove");
        }
    }
    if (ready && removable.size() < ids.size())
        note(i18n("Only methods with their own slot can be removed."));
    if (!action.count()) {
        QDialogButtonBox close(QDialogButtonBox::Close);
        form.addRow(&close);
        QObject::connect(&close, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        dialog.exec();
        return;
    }
    slot.addItems(usable);
    form.addRow(i18n("&Action"), &action);
    form.setRowVisible(&action, action.count() > 1);
    form.addRow(i18n("&Current slot"), &slot);
    QLineEdit pass, pin, confirm;
    for (auto *field : {&pass, &pin, &confirm})
        field->setEchoMode(QLineEdit::Password);
    form.addRow(i18n("Current &passphrase"), &pass);
    form.addRow(key ? i18n("Security key P&IN") : i18n("P&IN"), &pin);
    form.addRow(i18n("Con&firm PIN"), &confirm);
    QToolButton advanced;
    advanced.setText(i18n("Advanced"));
    advanced.setCheckable(true);
    advanced.setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    advanced.setArrowType(Qt::RightArrow);
    QCheckBox firmware(i18n("Also require the current firmware (PCR 0)"));
    form.addRow(&advanced);
    form.addRow(&firmware);
    QObject::connect(&advanced, &QToolButton::toggled, [&](bool show) {
        advanced.setArrowType(show ? Qt::DownArrow : Qt::RightArrow);
        form.setRowVisible(&firmware, show);
        dialog.adjustSize();
    });
    QLabel hint;
    hint.setWordWrap(true);
    form.addRow(&hint);
    QDialogButtonBox buttons(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    form.addRow(&buttons);
    const auto update = [&] {
        const auto op = action.currentData().toString();
        const bool use = op.endsWith("-unlock"), remove = op.endsWith("-remove"), setupPin = op == "tpm-pin";
        const bool setup = setupPin || op.endsWith("-enroll");
        const bool blocked = remove && !removable.contains(token.currentData().toString());
        form.setRowVisible(&slot, !use && slot.count() > 1);
        form.setRowVisible(&pass, !use);
        form.setRowVisible(&pin, setupPin || (key && setup && info["fidoPin"].toBool()) || (use && pins.contains(token.currentData().toString())));
        form.setRowVisible(&confirm, setupPin);
        form.setRowVisible(&advanced, !root && !key && setup);
        if (!setup || root || key) {
            advanced.setChecked(false);
            firmware.setChecked(false);
        }
        form.setRowVisible(&firmware, advanced.isChecked());
        for (auto *field : {&pass, &pin, &confirm})
            field->clear();
        hint.setText(blocked ? i18n("This method does not have its own slot.")
            : remove ? i18n("Removal revokes this method immediately. You can set it up again after refreshing.")
            : key && setup ? i18n("Keep your passphrase for recovery. Touch the key when it flashes, including during verification.")
                + (info["fidoPin"].toBool() ? " " + i18n("Use the key’s existing PIN.") : " " + i18n("Anyone with this key can unlock the drive."))
            : key ? i18n("Touch the key when it flashes. Unlocking leaves the drive unmounted.")
            : setup ? i18n("Keep your passphrase. Changes to the Secure Boot policy (PCR 7) or the selected firmware can prevent unlock.")
                + " " + (setupPin ? i18n("Use 4 to 64 digits for your PIN.") : i18n("This computer can unlock the drive without a secret."))
            : i18n("Unlocking leaves the drive unmounted."));
        buttons.button(QDialogButtonBox::Ok)->setText(action.currentText());
        buttons.button(QDialogButtonBox::Ok)->setEnabled(!blocked);
        dialog.adjustSize();
    };
    for (auto *box : {&action, &slot, &token})
        QObject::connect(box, &QComboBox::currentIndexChanged, update);
    QObject::connect(&firmware, &QCheckBox::toggled, [&](bool checked) {
        advanced.setText(checked ? i18n("Advanced — firmware required") : i18n("Advanced"));
        dialog.adjustSize();
    });
    QObject::connect(&buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QDBusUnixFileDescriptor packet;
    QObject::connect(&buttons, &QDialogButtonBox::accepted, [&] {
        Luks::Credentials keys;
        if (confirm.isVisible() && (pin.text() != confirm.text() || !QRegularExpression("^[0-9]{4,64}$").match(pin.text()).hasMatch())) {
            QMessageBox::warning(&dialog, dialog.windowTitle(), i18n("Enter the same PIN twice using 4 to 64 digits."));
            return;
        }
        if ((pass.isVisible() && !copyKey(pass, keys.current))
            || (pin.isVisible() && !copyKey(pin, pass.isVisible() ? keys.replacement : keys.current))) {
            QMessageBox::warning(&dialog, dialog.windowTitle(), i18n("Enter each passphrase using 1 to 4096 UTF-8 bytes."));
            return;
        }
        if (action.currentData().toString().endsWith("-remove") && QMessageBox::warning(&dialog, dialog.windowTitle(),
            i18n("Remove %1 from %2 now?", token.currentText(), uuid), QMessageBox::Ok | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Ok)
            return;
        if (root && action.currentData() != "tpm-remove" && QMessageBox::warning(&dialog, dialog.windowTitle(),
            i18n("%1 for the system drive %2? Keep a passphrase you can type at startup. PCR 7 alone does not protect against changes to the startup image.", action.currentText(), uuid),
            QMessageBox::Ok | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Ok)
            return;
        packet = sendKeys(keys);
        if (packet.isValid())
            dialog.accept();
        else
            QMessageBox::warning(&dialog, dialog.windowTitle(), i18n("Cannot send the passphrases. No changes were made."));
    });
    update();
    if (!dialog.exec())
        return;
    for (auto *field : {&pass, &pin, &confirm})
        field->clear();
    const auto op = action.currentData().toString();
    QProgressDialog touch(i18n("Touch your security key whenever it flashes."), QString(), 0, 0, dialog.parentWidget());
    touch.setWindowTitle(dialog.windowTitle());
    if (key && op != "fido-remove")
        touch.show();
    const auto result = request<QString>("Credential", {number, uuid, info["stamp"], root ? "boot-" + op.mid(4) : op,
        op.endsWith("-unlock") ? -1 : slot.currentText().toInt(),
        op.endsWith("-unlock") || op.endsWith("-remove") ? token.currentData().toInt() : (firmware.isChecked() ? 0 : -1), QVariant::fromValue(packet)});
    touch.hide();
    if (!result.isEmpty())
        QMessageBox::information(dialog.parentWidget(), action.currentText(), result);
}

QVariantMap inspectDrive(const QString &number, const QString &uuid, const QString &method)
{
    const auto info = request<QVariantMap>(method.isEmpty() ? "ManageLuks" : method == "fido" ? "InspectSecurityKey" : "InspectLuks",
                                           {number, uuid});
    if (info.isEmpty())
        return {};
    const auto notice = info["notice"].toString();
    if (!notice.isEmpty())
        QMessageBox::information(QApplication::activeWindow(), i18n("Disk Encryption"), notice);
    if (info["stamp"].toString().isEmpty()) {
        QMessageBox::warning(QApplication::activeWindow(), i18n("Disk Encryption"),
                             i18n("Could not confirm the volume and its header. Refresh and check the device and UUID."));
        return {};
    }
    return info;
}

void manageVolume(QDialog &dialog, const QString &path, const QString &number, const QString &uuid, QVariantMap &snapshot, int &page)
{
    const auto &info = snapshot;
    QVBoxLayout layout(&dialog);
    QScrollArea area;
    area.setFrameShape(QFrame::NoFrame);
    area.setWidgetResizable(true);
    auto *content = new QWidget;
    area.setWidget(content);
    layout.addWidget(&area);
    QFormLayout form(content);
    form.setContentsMargins(0, 0, 0, 0);
    QDialogButtonBox buttons(QDialogButtonBox::Ok | QDialogButtonBox::Close);
    layout.addWidget(&buttons);
    const auto fit = [&] {
        const auto margins = layout.contentsMargins();
        const int width = dialog.isVisible() ? dialog.width() : dialog.minimumWidth();
        const int height = form.totalHeightForWidth(width - margins.left() - margins.right())
            + margins.top() + margins.bottom() + layout.spacing() + buttons.sizeHint().height();
        dialog.resize(width, qMin(height, dialog.screen()->availableGeometry().height() * 9 / 10));
    };
    form.setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    form.setRowWrapPolicy(QFormLayout::WrapLongRows);
    const auto usable = info["usable"].toStringList();
    const auto available = info["available"].toStringList();
    const auto reserved = info["reserved"].toStringList();
    const auto candidates = info["recovery"].toStringList();
    const bool retire = usable.size() > 1 && !candidates.isEmpty() && !info["pinned"].toBool();
    QToolButton details;
    details.setText(i18n("Technical details"));
    details.setToolButtonStyle(Qt::ToolButtonTextBesideIcon);
    details.setArrowType(Qt::RightArrow);
    details.setCheckable(true);
    auto valueLabel = [&](const QString &value) {
        auto *label = new QLabel(value, content);
        label->setTextFormat(Qt::PlainText);
        label->setWordWrap(true);
        label->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        return label;
    };
    auto *volume = new QHBoxLayout;
    volume->addWidget(new QLabel(i18n("Volume"), content));
    volume->addWidget(valueLabel(path), 1);
    volume->addWidget(&details);
    form.addRow(volume);
    auto detail = [&](const QString &title, const QString &value) {
        form.addRow(title, valueLabel(value));
    };
    const int first = form.rowCount();
    detail(i18n("UUID"), uuid);
    detail(i18n("Encryption"), i18n("%1 · %2 · %3 bits", info["version"].toString(), info["cipher"].toString(), info["bits"].toInt()));
    detail(i18n("Passphrase slots"), usable.isEmpty() ? i18n("None") : usable.join(", "));
    detail(i18n("Free slots"), available.isEmpty() ? i18n("None") : available.join(", "));
    if (!reserved.isEmpty()) {
        auto *list = new QPlainTextEdit(content);
        list->setReadOnly(true);
        list->setAccessibleName(i18n("Reserved"));
        list->setPlainText(reserved.join("\n"));
        list->setFixedHeight(list->fontMetrics().lineSpacing() * qMin<qsizetype>(4, reserved.size()) + 12);
        list->setTabChangesFocus(true);
        form.addRow(i18n("Reserved"), list);
    }
    const int end = form.rowCount();
    auto expand = [&](bool show) {
        details.setArrowType(show ? Qt::DownArrow : Qt::RightArrow);
        for (int i = first; i < end; ++i)
            form.setRowVisible(i, show);
        fit();
    };
    QObject::connect(&details, &QToolButton::toggled, expand);
    expand(false);
    if (!info["bootKnown"].toBool())
        detail(i18n("Startup"), i18n("Cannot trace the boot files. Check the boot mounts before changing or removing a passphrase."));
    else if (info["boot"].toBool())
        detail(i18n("Startup"), candidates.isEmpty()
            ? i18n("This volume contains boot files. No slot matches the supported GRUB settings. New passphrases may only work in Linux.")
            : i18n("Slots matching GRUB settings are %1. New passphrases use PBKDF2. Choose up to 254 printable ASCII characters you can type at startup.", candidates.join(", ")));
    const auto backups = info["backups"].toStringList();
    const bool restore = !backups.isEmpty() && info["offline"].toBool();
    QTabBar tabs;
    const int recoveryTab = tabs.addTab(i18n("Recovery"));
    const int passphraseTab = tabs.addTab(i18n("Passphrase"));
    const int backupTab = tabs.addTab(i18n("Backup"));
    tabs.setCurrentIndex(page < 0 ? (usable.isEmpty() && restore ? backupTab : passphraseTab) : page);
    QToolButton help;
    help.setIcon(QIcon::fromTheme("help-contextual", dialog.style()->standardIcon(QStyle::SP_MessageBoxQuestion)));
    help.setCheckable(true);
    auto *heading = new QHBoxLayout;
    heading->addWidget(&tabs, 1);
    heading->addWidget(&help);
    form.addRow(heading);
    QLabel summary, explanation;
    for (auto *label : {&summary, &explanation}) {
        label->setWordWrap(true);
        form.addRow(label);
    }
    QObject::connect(&help, &QToolButton::toggled, [&](bool show) {
        form.setRowVisible(&explanation, show);
        fit();
    });
    const int mounting = form.rowCount();
    if (info["toggle"] == "start" && info["newKey"].toBool() && available.isEmpty())
        detail(i18n("Automatic mounting"), i18n("A free slot is required for the startup key."));
    else if (info["toggle"] == "start")
        detail(i18n("Automatic mounting"), i18n("Off"));
    else if (info["toggle"] == "stop")
        detail(i18n("Automatic mounting"), i18n("On"));
    else if (!info["startup"].toString().isEmpty())
        detail(i18n("Automatic mounting"), info["startup"].toString());
    const int afterMounting = form.rowCount();
    QButtonGroup choices[3];
    auto addAction = [&](int page, const QString &text, const QString &op) {
        auto *button = new QRadioButton(text, content);
        button->setObjectName(op);
        choices[page].addButton(button);
        form.addRow(button);
    };
    if (!usable.isEmpty()) {
        addAction(passphraseTab, i18n("Verify passphrase"), "verify");
        if (!available.isEmpty()) {
            addAction(recoveryTab, i18n("Generate recovery key…"), "generate");
            addAction(passphraseTab, i18n("Add passphrase"), "add");
            if (retire)
                addAction(passphraseTab, i18n("Change passphrase"), "change");
        }
        if (retire)
            addAction(passphraseTab, i18n("Remove passphrase"), "remove");
        if (info["toggle"] == "start" && (!info["newKey"].toBool() || !available.isEmpty()))
            addAction(passphraseTab, i18n("Enable automatic mounting"), "start");
        if (info["toggle"] == "stop")
            addAction(passphraseTab, i18n("Disable automatic mounting"), "stop");
        addAction(backupTab, i18n("Back up header"), "backup");
    }
    if (restore)
        addAction(backupTab, i18n("Restore header…"), "restore");
    QComboBox slot, survivor;
    QComboBox archive;
    for (const auto &id : backups)
        archive.addItem(id.left(16), id);
    slot.addItems(usable);
    form.addRow(i18n("&Current slot"), &slot);
    form.addRow(i18n("Backup (newest first)"), &archive);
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
    auto *submit = buttons.button(QDialogButtonBox::Ok);
    QString op;
    const auto update = [&] {
        auto *action = choices[tabs.currentIndex()].checkedButton();
        op = action ? action->objectName() : QString();
        submit->setVisible(action);
        if (action)
            submit->setText(action->text());
        form.setRowVisible(&current, action);
        const bool keep = op == "change" || op == "remove";
        const bool add = op == "change" || op == "add";
        form.setRowVisible(&archive, op == "restore");
        form.setRowVisible(&slot, action && op != "restore" && (usable.size() > 1 || keep));
        static_cast<QLabel *>(form.labelForField(&current))->setText(op == "restore" ? i18n("Backup &passphrase") : i18n("Current &passphrase"));
        survivor.clear();
        for (const auto &n : candidates)
            if (n != slot.currentText())
                survivor.addItem(n);
        const bool blocked = keep && !survivor.count();
        form.setRowVisible(&warning, blocked);
        submit->setEnabled(action && !blocked);
        form.setRowVisible(&survivor, keep);
        form.setRowVisible(&recovery, keep);
        form.setRowVisible(&replacement, add);
        form.setRowVisible(&confirm, add);
        for (auto *field : {&current, &recovery, &replacement, &confirm})
            field->clear();
        fit();
    };
    QObject::connect(&archive, &QComboBox::currentIndexChanged, &current, &QLineEdit::clear);
    QObject::connect(&slot, &QComboBox::currentIndexChanged, update);
    const auto selectTab = [&](int page) {
        help.setChecked(false);
        const auto title = i18n("Help for %1", tabs.tabText(page));
        help.setToolTip(title);
        help.setAccessibleName(title);
        form.setRowVisible(&explanation, false);
        for (int row = mounting; row < afterMounting; ++row)
            form.setRowVisible(row, page == passphraseTab);
        QString note;
        if (page == recoveryTab) {
            note = i18n("A recovery key unlocks this drive if you forget your passphrase. Your current passphrase still works.");
            if (available.isEmpty())
                note += "\n" + i18n("There is no free slot for a recovery key.");
            explanation.setText(i18n("If you have only one way to unlock this drive, we recommend a recovery key. "
                                     "Enter it at the disk passphrase prompt, even if automatic unlock fails. "
                                     "Keep the key away from the drive. Anyone with the key can unlock it."));
        } else if (page == passphraseTab) {
            if (info["pinned"].toBool())
                note = i18n("Startup may depend on a specific slot, so you cannot change or remove passphrases here.");
            else if (available.isEmpty())
                note = i18n("There is no free slot to add or change a passphrase.");
            else if (!retire && !candidates.isEmpty())
                note = i18n("To avoid losing access, add a second passphrase or a recovery key before changing or removing this passphrase.");
            explanation.setText(i18n("Each slot holds one unlock method. You can test a passphrase without opening the drive. "
                                     "Adding a passphrase keeps the old one. Changing it tests the new one before removing the old one. "
                                     "To change or remove one, you also need a different working passphrase or recovery key."));
        } else {
            note = i18n("A header backup saves the encryption settings for this drive. It does not copy your files.");
            if (!backups.isEmpty() && !restore)
                note += "\n" + i18n("Restore requires a closed secondary disk without startup dependencies.");
            explanation.setText(i18n("Back up the header before changing unlock methods. Keep the backup private. "
                                     "Restore the header to return to the saved set of keys. Older passphrases can work again. Keys added since the backup will stop working."));
        }
        if (usable.isEmpty() && !(page == backupTab && restore))
            note = i18n("No ordinary passphrase slots are available.") + (page == backupTab ? "\n" + note : QString());
        summary.setText(note);
        form.setRowVisible(&summary, !note.isEmpty());
        for (int i = 0; i < tabs.count(); ++i) {
            const auto actions = choices[i].buttons();
            for (auto *button : actions)
                form.setRowVisible(button, i == page && actions.size() > 1);
        }
        const auto actions = choices[page].buttons();
        if (actions.isEmpty() || actions.first()->isChecked())
            update();
        else
            actions.first()->setChecked(true);
    };
    for (auto &group : choices)
        QObject::connect(&group, &QButtonGroup::buttonToggled, [&](QAbstractButton *, bool checked) {
            if (checked)
                update();
        });
    QObject::connect(&tabs, &QTabBar::currentChanged, selectTab);
    QObject::connect(&survivor, &QComboBox::currentIndexChanged, &recovery, &QLineEdit::clear);
    QObject::connect(&buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QEventLoop wait;
    QObject::connect(&dialog, &QDialog::finished, &wait, &QEventLoop::quit);
    QDBusUnixFileDescriptor packet;
    QObject::connect(&buttons, &QDialogButtonBox::accepted, [&] {
        if (!submit->isEnabled())
            return;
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
            if (QMessageBox::warning(&dialog, submit->text(), review, QMessageBox::Ok | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Ok)
                return;
        }
        if (op == "generate" && !saveRecovery(&dialog, keys))
            return;
        if (op == "restore") {
            const auto id = archive.currentData().toString().toLatin1();
            if (id.size() != 64 || QMessageBox::warning(&dialog, submit->text(),
                i18n("Replace the header on %1 (%2) with backup %3? This removes newer keys and can reactivate old ones. Keep the disk closed.", path, uuid, QString::fromLatin1(id)),
                QMessageBox::Ok | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Ok)
                return;
            memcpy(keys.replacement, id.constData(), 64);
        }
        if ((op == "start" || op == "stop") && QMessageBox::warning(&dialog, submit->text(),
                info["startup"].toString(), QMessageBox::Ok | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Ok)
            return;
        packet = sendKeys(keys);
        if (packet.isValid()) {
            wait.quit();
            return;
        }
        QMessageBox::warning(&dialog, dialog.windowTitle(), i18n("Cannot send the passphrases. No changes were made."));
    });
    selectTab(tabs.currentIndex());
    dialog.show();
    while (dialog.isVisible()) {
        current.setFocus();
        wait.exec();
        if (!dialog.isVisible())
            return;
        if (!packet.isValid()) {
            dialog.reject();
            return;
        }
        for (auto *field : {&current, &recovery, &replacement, &confirm})
            field->clear();
        bool denied = false;
        const auto result = request<QString>("Credential", {number, uuid, info["stamp"], op == "generate" ? QString("add") : op, slot.currentText().toInt(),
                                              op == "change" || op == "remove" ? survivor.currentText().toInt() : -1,
                                              QVariant::fromValue(packet)}, &denied);
        packet = {};
        if (denied)
            continue;
        if (!result.isEmpty())
            QMessageBox::information(&dialog, submit->text(), result);
        // An error can follow a partial change. Only reuse the form if inspection still agrees.
        auto fresh = inspectDrive(number, uuid, {});
        if (fresh != info) {
            page = tabs.currentIndex();
            snapshot = std::move(fresh);
            return;
        }
    }
}
}

void manageCredentials(const QString &path, const QString &number, const QString &uuid, const QString &method)
{
    auto info = inspectDrive(number, uuid, method);
    if (info.isEmpty())
        return;
    if (!method.isEmpty())
        return driveUnlock(path, number, uuid, info, method);

    QDialog dialog(QApplication::activeWindow());
    dialog.setWindowTitle(i18n("Manage Encryption"));
    dialog.setMinimumWidth(qMax(540, dialog.fontMetrics().horizontalAdvance(QString(64, '0'))));
    dialog.setModal(true);
    int page = -1;
    do {
        manageVolume(dialog, path, number, uuid, info, page);
        while (dialog.isVisible() && info.isEmpty()) {
            if (QMessageBox::question(&dialog, dialog.windowTitle(), i18n("Cannot refresh this drive. Try again?"),
                                      QMessageBox::Retry | QMessageBox::Close, QMessageBox::Close) != QMessageBox::Retry)
                return;
            info = inspectDrive(number, uuid, {});
        }
    } while (dialog.isVisible());
}
