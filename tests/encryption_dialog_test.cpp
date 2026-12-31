// SPDX-FileCopyrightText: 2026 Michael Beutler <mikebeutler84@gmail.com>
// SPDX-License-Identifier: LGPL-2.1-or-later

#include "credentials.h"
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QDBusConnection>
#include <QDBusContext>
#include <QPointer>
#include <QDBusUnixFileDescriptor>
#include <QDialogButtonBox>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRadioButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QScopeGuard>
#include <QTabBar>
#include <QTest>
#include <QTimer>
#include <QToolButton>

void manageCredentials(const QString &, const QString &, const QString &, const QString &);

class Service : public QObject, protected QDBusContext {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.kde.PlasmaSwap")
public:
    int inspections = 0;
    bool deny = false;
    QVariantMap info, next;
    QString result = "done";
    QStringList calls;
    Luks::Credentials keys;
public Q_SLOTS:
    QVariantMap ManageLuks(QString, QString) { ++inspections; return info; }
    QString Credential(QString number, QString uuid, QString stamp, QString op, int slot, int spare, QDBusUnixFileDescriptor packet)
    {
        if (number != "8:1" || uuid != "test-id" || stamp != info["stamp"].toString() || !keys.receive(packet.fileDescriptor()))
            qFatal("Invalid credential request");
        calls << op + QString(" %1 %2").arg(slot).arg(spare);
        if (deny) {
            sendErrorReply(QDBusError::AccessDenied, "denied");
            return {};
        }
        if (!next.isEmpty())
            info = std::exchange(next, {});
        return result;
    }
};

class DialogTest : public QObject {
    Q_OBJECT
    Service service;
    const QVariantMap single{{"stamp", "stamp"}, {"usable", QStringList{"0"}}, {"available", QStringList{"2"}},
                             {"recovery", QStringList{"0"}}, {"bootKnown", true}, {"reserved", QStringList{"hardware"}}};
    const QVariantMap multiple{{"usable", QStringList{"0", "1"}}, {"recovery", QStringList{"0", "1"}},
                               {"offline", true}, {"backups", QStringList{QString(64, 'a'), QString(64, 'b')}}};

    using Step = std::function<void(QDialog *, QTabBar *, QPushButton *)>;
    void open(const Step &inspect, int submissions = 0)
    {
        service.calls.clear();
        service.inspections = 0;
        bool resumed = false;
        const bool repair = service.next.contains("notice");
        QPointer<QDialog> window;
        QString action, slot;
        QStringList results;
        QTimer timer;
        connect(&timer, &QTimer::timeout, [&] {
            auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            if (!dialog)
                return;
            timer.stop();
            const auto cleanup = qScopeGuard([&] {
                if (QTest::currentTestFailed()) {
                    dialog->reject();
                    if (window && window->isVisible())
                        window->reject();
                    timer.start();
                }
            });
            if (auto *result = qobject_cast<QMessageBox *>(dialog)) {
                QVERIFY(window && window->isVisible());
                results << result->text();
                if (result->button(QMessageBox::Retry)) {
                    QVERIFY(!window->findChild<QTabBar *>());
                    service.info = single;
                    result->button(QMessageBox::Retry)->click();
                } else
                    result->accept();
                timer.start();
                return;
            }
            if (!window && results.isEmpty())
                window = dialog;
            QCOMPARE(dialog, window.data());
            auto *tabs = dialog->findChild<QTabBar *>();
            QVERIFY(tabs);
            if (!results.isEmpty())
                for (auto *field : dialog->findChildren<QLineEdit *>())
                    QVERIFY(field->text().isEmpty());
            if (service.calls.size() < submissions || !submissions) {
                inspect(dialog, tabs, dialog->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Ok));
                if (submissions && !QTest::currentTestFailed()) {
                    if (service.next.isEmpty()) {
                        action = dialog->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Ok)->text();
                        slot = dialog->findChild<QComboBox *>()->currentText();
                    }
                    timer.start();
                    return;
                }
            }
            if (submissions && !QTest::currentTestFailed()) {
                auto *box = dialog->findChild<QDialogButtonBox *>();
                QVERIFY(dialog->isVisible() && box->button(QDialogButtonBox::Ok)->isEnabled());
                QVERIFY(dialog->findChild<QLineEdit *>()->isVisible());
                if (!slot.isEmpty()) {
                    QCOMPARE(dialog->findChild<QComboBox *>()->currentText(), slot);
                    QCOMPARE(box->button(QDialogButtonBox::Ok)->text(), action);
                }
                resumed = true;
                box->button(QDialogButtonBox::Close)->click();
                QVERIFY(!dialog->isVisible());
            } else if (dialog->isVisible())
                dialog->reject();
        });
        timer.start(5);
        manageCredentials("/dev/test", "8:1", "test-id", {});
        QCOMPARE(service.calls.size(), submissions);
        if (submissions) {
            QVERIFY(results.contains(service.deny ? QString("Authorization denied. No settings changed.") : service.result));
            QVERIFY(resumed);
            QCOMPARE(results.contains("Cannot refresh this drive. Try again?"), repair);
            QCOMPARE(results.contains("Repair detected"), repair);
        }
    }

    static QString labels(QWidget *dialog)
    {
        QStringList text;
        for (auto *label : dialog->findChildren<QLabel *>())
            if (label->isVisible())
                text << label->text();
        return text.join(' ');
    }

private Q_SLOTS:
    void initTestCase()
    {
        auto bus = QDBusConnection::systemBus();
        QVERIFY(bus.registerService("org.kde.PlasmaSwap"));
        QVERIFY(bus.registerObject("/Swap", &service, QDBusConnection::ExportAllSlots));
    }

    void sections()
    {
        service.info = single;
        open([&](QDialog *dialog, QTabBar *tabs, QPushButton *submit) {
            QCOMPARE(tabs->count(), 3);
            QCOMPARE(tabs->currentIndex(), 1);
            QCOMPARE(submit->text(), "Verify passphrase");
            auto *details = dialog->findChildren<QToolButton *>().first();
            for (bool expanded : {false, true}) {
                QCOMPARE(labels(dialog).contains("test-id"), expanded);
                QCOMPARE(dialog->findChild<QPlainTextEdit *>()->isVisible(), expanded);
                QVERIFY(tabs->isVisible() && labels(dialog).contains("/dev/test"));
                QVERIFY(labels(dialog).contains("second passphrase"));
                for (auto *label : dialog->findChildren<QLabel *>())
                    if (label->isVisible() && label->text().contains("second passphrase")) {
                        QVERIFY(label->wordWrap());
                        QVERIFY(label->height() >= label->heightForWidth(label->width()));
                    }
                details->click();
            }
            const QStringList titles{"Recovery", "Passphrase", "Backup"};
            const QStringList hints{"we recommend a recovery key", "removing the old one", "Older passphrases"};
            const QStringList actions{"Generate recovery key…", "Add passphrase", "Back up header"};
            for (int i = 0; i < 3; ++i) {
                tabs->setCurrentIndex(i);
                QCOMPARE(tabs->tabText(i), titles[i]);
                if (i == 1)
                    dialog->findChild<QRadioButton *>("add")->click();
                auto *field = dialog->findChild<QLineEdit *>();
                QVERIFY(field->text().isEmpty());
                field->setText("test");
                QToolButton *help = nullptr;
                for (auto *button : dialog->findChildren<QToolButton *>())
                    if (button->accessibleName().contains(titles[i]))
                        help = button;
                QVERIFY(help && help->isVisible() && !help->icon().isNull());
                QVERIFY(!labels(dialog).contains(hints[i]));
                help->setFocus();
                QTest::keyClick(help, Qt::Key_Space);
                QVERIFY(labels(dialog).contains(hints[i]));
                if (i == 0) {
                    QVERIFY(labels(dialog).contains("current passphrase still works"));
                    QVERIFY(labels(dialog).contains("disk passphrase prompt"));
                    QVERIFY(labels(dialog).contains("Keep the key away"));
                } else if (i == 2)
                    QVERIFY(labels(dialog).contains("does not copy your files"));
                QVERIFY(dialog->width() >= 540);
                for (auto *label : dialog->findChildren<QLabel *>())
                    if (label->isVisible() && label->wordWrap())
                        QVERIFY(label->height() >= label->heightForWidth(label->width()));
                QTest::keyClick(help, Qt::Key_Space);
                QVERIFY(!labels(dialog).contains(hints[i]));
                QCOMPARE(field->text(), "test");
                QCOMPARE(submit->text(), actions[i]);
            }
        });
        QVERIFY(service.calls.isEmpty());
    }

    void shortWindow()
    {
        service.info = single;
        service.info.insert(multiple);
        service.info["boot"] = true;
        service.info["reserved"] = QStringList{"one", "two", "three", "four"};
        open([](QDialog *dialog, QTabBar *, QPushButton *submit) {
            dialog->findChild<QRadioButton *>("change")->click();
            for (auto *tool : dialog->findChildren<QToolButton *>())
                if (tool->text() == "Technical details" || tool->accessibleName() == "Help for Passphrase")
                    tool->click();
            QVERIFY(labels(dialog).contains("test-id") && labels(dialog).contains("removing the old one"));
            dialog->resize(dialog->width(), 440);
            QApplication::processEvents();
            QCOMPARE(dialog->height(), 440);
            auto *area = dialog->findChild<QScrollArea *>();
            QVERIFY(area && area->verticalScrollBar()->maximum() > 0);
            QVERIFY(!area->isAncestorOf(submit));
            auto *confirm = dialog->findChildren<QLineEdit *>().last();
            area->verticalScrollBar()->setValue(area->verticalScrollBar()->maximum());
            QVERIFY(confirm->isVisible() && area->viewport()->rect().contains(confirm->mapTo(area->viewport(), confirm->rect().bottomLeft())));
            QVERIFY(submit->isVisible() && dialog->rect().contains(submit->mapTo(dialog, submit->rect().bottomRight())));
        });
    }

    void eligibility()
    {
        auto check = [&](QVariantMap variant, QStringList pass, QStringList backup, bool generate) {
            service.info = single;
            service.info.insert(multiple);
            service.info.insert(variant);
            open([&](QDialog *dialog, QTabBar *tabs, QPushButton *submit) {
                QCOMPARE(tabs->currentIndex(), pass.isEmpty() && !backup.isEmpty() ? 2 : 1);
                for (int i : {1, 0, 2, 1}) {
                    tabs->setCurrentIndex(i);
                    QStringList actions;
                    for (auto *button : dialog->findChildren<QRadioButton *>())
                        if (button->isVisible())
                            actions << button->text();
                    if (actions.isEmpty() && submit->isVisible())
                        actions << submit->text();
                    const auto expected = i == 1 ? pass : i == 2 ? backup : generate ? QStringList{"Generate recovery key…"} : QStringList{};
                    QCOMPARE(actions, expected);
                    if (i == 1 && variant.value("pinned").toBool())
                        QVERIFY(labels(dialog).contains("specific slot"));
                    if (i == 2 && variant.contains("offline") && !variant.value("offline").toBool())
                        QVERIFY(labels(dialog).contains("closed secondary disk"));
                    QCOMPARE(submit->isEnabled(), !expected.isEmpty());
                    if (!expected.isEmpty())
                        QCOMPARE(submit->text(), expected.first());
                    else {
                        QVERIFY(!dialog->findChild<QLineEdit *>()->isVisible());
                        if (i == 0 && !pass.isEmpty())
                            QVERIFY(labels(dialog).contains("no free slot"));
                        const auto before = labels(dialog);
                        for (auto *tool : dialog->findChildren<QToolButton *>())
                            if (tool->accessibleName() == "Help for " + tabs->tabText(i) && tool->isVisible())
                                tool->click();
                        QVERIFY(labels(dialog) != before);
                        QVERIFY(!submit->isEnabled());
                    }
                }
                dialog->findChild<QDialogButtonBox *>()->button(QDialogButtonBox::Close)->click();
                QVERIFY(!dialog->isVisible());
            });
            QVERIFY(service.calls.isEmpty());
        };
        const QStringList base{"Verify passphrase", "Add passphrase"};
        const QStringList all = base + QStringList{"Change passphrase", "Remove passphrase"};
        const QStringList backup{"Back up header", "Restore header…"};
        check({}, all, backup, true);
        check({{"usable", QStringList{"0"}}, {"recovery", QStringList{"0"}}}, base, backup, true);
        check({{"pinned", true}}, base, backup, true);
        check({{"recovery", QStringList{}}}, base, backup, true);
        check({{"offline", false}}, all, {"Back up header"}, true);
        check({{"backups", QStringList{}}}, all, {"Back up header"}, true);
        check({{"usable", QStringList{}}, {"recovery", QStringList{}}}, {}, {"Restore header…"}, false);
        check({{"usable", QStringList{}}, {"offline", false}}, {}, {}, false);
        QVariantMap full{{"available", QStringList{}}, {"toggle", "start"}, {"newKey", true}};
        check(full, {"Verify passphrase", "Remove passphrase"}, backup, false);
        check({{"available", QStringList{}}, {"usable", QStringList{"0"}}, {"recovery", QStringList{"0"}},
               {"backups", QStringList{}}}, {"Verify passphrase"}, {"Back up header"}, false);
        full["newKey"] = false;
        check(full, {"Verify passphrase", "Remove passphrase", "Enable automatic mounting"}, backup, false);
        full["toggle"] = "stop";
        check(full, {"Verify passphrase", "Remove passphrase", "Disable automatic mounting"}, backup, false);
    }

    void selection()
    {
        service.info = single;
        service.info.insert(multiple);
        service.info["boot"] = true;
        service.info["recovery"] = QStringList{"0"};
        open([&](QDialog *dialog, QTabBar *tabs, QPushButton *submit) {
            const auto fields = dialog->findChildren<QLineEdit *>();
            const auto combos = dialog->findChildren<QComboBox *>();
            QCOMPARE(combos.size(), 3);
            auto *slot = combos[0], *archive = combos[1], *spare = combos[2];
            for (auto *field : fields)
                QCOMPARE(field->echoMode(), QLineEdit::Password);
            for (const auto &name : {"change", "remove"}) {
                dialog->findChild<QRadioButton *>(name)->click();
                QVERIFY(!submit->isEnabled());
                QVERIFY(labels(dialog).contains("different GRUB"));
                QCOMPARE(spare->count(), 0);
                fields.first()->setText("test");
                slot->setCurrentIndex(1);
                QVERIFY(fields.first()->text().isEmpty());
                QCOMPARE(spare->currentText(), "0");
                QVERIFY(submit->isEnabled());
                slot->setCurrentIndex(0);
            }
            tabs->setCurrentIndex(2);
            dialog->findChild<QRadioButton *>("restore")->click();
            QVERIFY(archive->isVisible() && !slot->isVisible());
            fields.first()->setText("test");
            archive->setCurrentIndex(1);
            QVERIFY(fields.first()->text().isEmpty());
        });
        service.info["usable"] = service.info["recovery"] = QStringList{"0", "1", "3"};
        open([](QDialog *dialog, QTabBar *tabs, QPushButton *) {
            dialog->findChild<QRadioButton *>("change")->click();
            auto *spare = dialog->findChildren<QComboBox *>().last();
            QCOMPARE(spare->count(), 2);
            QCOMPARE(spare->itemText(0), "1");
            QCOMPARE(spare->itemText(1), "3");
            auto fields = dialog->findChildren<QLineEdit *>();
            for (auto *field : fields)
                field->setText("test");
            spare->setCurrentIndex(1);
            QVERIFY(fields[1]->text().isEmpty());
            dialog->findChild<QRadioButton *>("add")->click();
            for (auto *field : fields)
                QVERIFY(field->text().isEmpty());
            fields.last()->setText("secret");
            tabs->setCurrentIndex(0);
            QVERIFY(fields.last()->text().isEmpty());
            QVERIFY(!spare->isVisible());
        });
    }

    void followUp()
    {
        service.info = single;
        service.info["toggle"] = "start";
        service.next = multiple;
        service.next["stamp"] = "updated";
        service.next["toggle"] = "stop";
        open([&](QDialog *dialog, QTabBar *tabs, QPushButton *submit) {
            if (service.calls.isEmpty()) {
                dialog->findChild<QRadioButton *>("add")->click();
                for (auto *field : dialog->findChildren<QLineEdit *>())
                    if (field->isVisible())
                        field->setText(field == dialog->findChild<QLineEdit *>() ? "test" : "new");
            } else {
                QCOMPARE(service.inspections, 2);
                QVERIFY(!dialog->findChild<QRadioButton *>("start"));
                QVERIFY(dialog->findChild<QRadioButton *>("stop")->isVisible());
                tabs->setCurrentIndex(2);
                QVERIFY(dialog->findChild<QRadioButton *>("restore")->isVisible());
                tabs->setCurrentIndex(1);
                auto *slot = dialog->findChild<QComboBox *>();
                QVERIFY(slot->isVisible());
                slot->setCurrentIndex(1);
                dialog->findChild<QLineEdit *>()->setText("new");
            }
            submit->click();
        }, 2);
        QCOMPARE(service.calls, QStringList({"add 0 -1", "verify 1 -1"}));
        QCOMPARE(service.inspections, 3);

        auto verify = [](QDialog *dialog, QTabBar *, QPushButton *submit) {
            dialog->findChild<QLineEdit *>()->setText("wrong");
            submit->click();
        };
        service.info = single;
        service.result = "Incorrect passphrase";
        service.next = {{"notice", "Repair detected"}};
        open(verify, 1);
        QCOMPARE(service.inspections, 3);
        service.result = "done";
        service.deny = true;
        open(verify, 1);
        QCOMPARE(service.inspections, 1);
        service.deny = false;
    }

    void submission()
    {
        for (const QString op : {"verify", "add", "generate", "change", "remove", "backup", "restore", "start", "stop"}) {
            service.info = single;
            service.info.insert(multiple);
            service.info["toggle"] = op == "stop" ? "stop" : "start";
            service.info["startup"] = "Confirm mounting";
            service.info["usable"] = service.info["recovery"] = QStringList{"0", "4", "7"};
            QByteArray generated;
            bool cancelled = false;
            open([&](QDialog *dialog, QTabBar *tabs, QPushButton *submit) {
                tabs->setCurrentIndex(op == "generate" ? 0 : op == "backup" || op == "restore" ? 2 : 1);
                auto *choice = dialog->findChild<QRadioButton *>(op);
                QVERIFY(choice);
                choice->click();
                const auto combos = dialog->findChildren<QComboBox *>();
                for (auto *combo : combos)
                    if (combo->isVisible())
                        combo->setCurrentIndex(1);
                const auto fields = dialog->findChildren<QLineEdit *>();
                if (!cancelled) {
                    QTimer::singleShot(0, [] { QApplication::activeModalWidget()->close(); });
                    submit->click();
                    QVERIFY(service.calls.isEmpty() && dialog->isVisible());
                }
                const bool retire = op == "change" || op == "remove";
                const bool add = op == "change" || op == "add";
                QCOMPARE(fields[1]->isVisible(), retire);
                QCOMPARE(fields[2]->isVisible(), add);
                QCOMPARE(fields[3]->isVisible(), add);
                fields.first()->setText("test");
                if (retire)
                    fields[1]->setText("other");
                if (add) {
                    fields[2]->setText("new");
                    fields[3]->setText("new");
                }
                if (retire || op == "restore" || op == "start" || op == "stop" || op == "generate") {
                    const bool accept = cancelled;
                    QTimer::singleShot(0, [&, accept] {
                        auto *modal = QApplication::activeModalWidget();
                        if (op == "generate") {
                            if (accept)
                                generated = modal->findChild<QLineEdit *>()->text().toLatin1();
                            QDialogButtonBox *box = nullptr;
                            for (auto *candidate : modal->findChildren<QDialogButtonBox *>())
                                if (candidate->button(QDialogButtonBox::Ok))
                                    box = candidate;
                            QVERIFY(box);
                            auto *ok = box->button(QDialogButtonBox::Ok);
                            QVERIFY(!ok->isEnabled());
                            modal->findChildren<QCheckBox *>().last()->click();
                            QVERIFY(ok->isEnabled());
                            box->button(accept ? QDialogButtonBox::Ok : QDialogButtonBox::Cancel)->click();
                        } else {
                            auto *review = qobject_cast<QMessageBox *>(modal);
                            QVERIFY(review);
                            review->button(accept ? QMessageBox::Ok : QMessageBox::Cancel)->click();
                        }
                    });
                    submit->click();
                    cancelled = !accept;
                    QVERIFY(service.calls.isEmpty());
                } else
                    submit->click();
                QVERIFY(dialog->isVisible());
            }, 1);
            QVERIFY(!cancelled);
            QCOMPARE(service.inspections, 2);
            const auto expected = (op == "generate" ? QString("add") : op) + (op == "change" || op == "remove" ? " 4 7" : op == "restore" ? " 0 -1" : " 4 -1");
            QCOMPARE(service.calls, QStringList{expected});
            QCOMPARE(QByteArray(service.keys.current), "test");
            QCOMPARE(QByteArray(service.keys.recovery), op == "change" || op == "remove" ? "other" : "");
            if (op == "generate") {
                QCOMPARE(generated.size(), 39);
                QVERIFY(generated == service.keys.replacement);
            } else
                QCOMPARE(QByteArray(service.keys.replacement), op == "restore" ? QByteArray(64, 'b') : QByteArray(op == "change" || op == "add" ? "new" : ""));
        }
    }
};

int main(int argc, char **argv)
{
    if (qEnvironmentVariableIsEmpty("DBUS_SESSION_BUS_ADDRESS"))
        qFatal("Run under dbus-run-session");
    qputenv("DBUS_SYSTEM_BUS_ADDRESS", qgetenv("DBUS_SESSION_BUS_ADDRESS"));
    QApplication app(argc, argv);
    DialogTest test;
    return QTest::qExec(&test, argc, argv);
}

#include "encryption_dialog_test.moc"
